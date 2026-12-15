// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Runs the offline qualification once per launch, while Home is idle.
@MainActor
final class SpeechCheckRunner {
    private let version: SpeechSilentCheck.Version
    private let defaults: UserDefaults
    private let makeRenderer: @MainActor () -> any SpeechRendering
    private let inventory: SpeechVoiceInventory
    private let now: @MainActor () -> TimeInterval
    private var attempted = false
    private var loadingVoices = false
    private var attempt: Attempt?
    private var thermalObserver: NSObjectProtocol?

    init(version: SpeechSilentCheck.Version, defaults: UserDefaults = .standard,
         makeRenderer: @escaping @MainActor () -> any SpeechRendering = { SpeechRenderer(alternate: false) },
         voiceList: @escaping @Sendable () -> [SpeechVoice] = SpeechRenderer.availableVoices,
         now: @escaping @MainActor () -> TimeInterval = { SpeechClock.now() }) {
        self.version = version
        self.defaults = defaults
        self.makeRenderer = makeRenderer
        inventory = SpeechVoiceInventory(enumerate: voiceList)
        self.now = now
    }

    isolated deinit {
        if let thermalObserver { NotificationCenter.default.removeObserver(thermalObserver) }
        cancel()
    }

    func observeThermalChanges(_ changed: @escaping @MainActor @Sendable () -> Void) {
        guard thermalObserver == nil else { return }
        thermalObserver = NotificationCenter.default.addObserver(
            forName: ProcessInfo.thermalStateDidChangeNotification, object: nil, queue: .main
        ) { _ in MainActor.assumeIsolated { changed() } }
    }

    var passed: Bool { SpeechSilentCheck.result(for: version, defaults: defaults)?.passed == true }

    func update(home: Bool, runActive: Bool, foreground: Bool, thermal: HostThermalState) {
        guard home, !runActive, foreground, thermal <= .fair else { cancel(); return }
        let previous = SpeechSilentCheck.result(for: version, defaults: defaults)
        guard SpeechSilentCheck.canStart(
            home: home, runActive: runActive, foreground: foreground, thermal: thermal,
            triedThisLaunch: attempted, previous: previous)
        else { return }
        attempted = true
        loadingVoices = true
        inventory.onChange = { [weak self] list in self?.qualify(list, previous: previous) }
        inventory.loadIfIdle()
    }

    private func qualify(_ list: [SpeechVoice], previous: SpeechSilentCheck.Result?) {
        guard loadingVoices else { return }
        loadingVoices = false
        var voices = SpeechVoices()
        voices.update(list)
        guard let english = voices.select("en-US", silentCheck: true),
              let chinese = voices.select("zh-CN", silentCheck: true)
        else {
            store(previous: previous, voicesAvailable: false, latencies: [], elapsed: 0,
                  stopsEffective: true, failed: false)
            return
        }
        let attempt = Attempt(renderer: makeRenderer(), english: english, chinese: chinese, now: now)
        self.attempt = attempt
        attempt.start { [weak self, weak attempt] failed, stopsEffective in
            guard let self, let attempt, self.attempt === attempt else { return }
            self.attempt = nil
            self.store(previous: previous, voicesAvailable: true, latencies: attempt.latencies,
                       elapsed: self.now() - attempt.started, stopsEffective: stopsEffective, failed: failed)
        }
    }

    func cancel() {
        loadingVoices = false
        let cancelled = attempt
        attempt = nil
        cancelled?.end()
    }

    private func store(previous: SpeechSilentCheck.Result?, voicesAvailable: Bool, latencies: [TimeInterval],
                       elapsed: TimeInterval, stopsEffective: Bool, failed: Bool) {
        if let result = SpeechSilentCheck.assess(
            version: version, previous: previous, latencies: latencies, elapsed: elapsed,
            voicesAvailable: voicesAvailable, stopsEffective: stopsEffective, failed: failed, interrupted: false) {
            SpeechSilentCheck.store(result, defaults: defaults)
        }
    }

    @MainActor
    private final class Attempt {
        private static let english = String(repeating:
            "The morning train arrives on time and leaves for the coast. ", count: 5)
        private static let chinese = String(repeating:
            "今天早上的火车准时到达了，乘客们带着行李走出车站，沿着河边的小路慢慢走向市中心。", count: 4)
        let started: TimeInterval
        private(set) var latencies: [TimeInterval] = []
        private let renderer: any SpeechRendering
        private let english: SpeechVoice
        private let chinese: SpeechVoice
        private let now: @MainActor () -> TimeInterval
        private var token: UInt64 = 0
        private var began: TimeInterval = 0
        private var waitingForOutput = false
        private var finish: ((Bool, Bool) -> Void)?
        private var deadline: Task<Void, Never>?
        private var next: Task<Void, Never>?

        init(renderer: any SpeechRendering, english: SpeechVoice, chinese: SpeechVoice,
             now: @escaping @MainActor () -> TimeInterval) {
            self.renderer = renderer
            self.english = english
            self.chinese = chinese
            self.now = now
            started = now()
        }

        func start(finish: @escaping (Bool, Bool) -> Void) {
            self.finish = finish
            deadline = Task { [weak self] in
                try? await Task.sleep(for: .seconds(SpeechSilentCheck.duration))
                if !Task.isCancelled { self?.complete(failed: true) }
            }
            renderNext()
        }

        func end() {
            finish = nil
            deadline?.cancel()
            next?.cancel()
            renderer.release()
        }

        private func renderNext() {
            guard finish != nil else { return }
            guard now() - started < SpeechSilentCheck.duration else { complete(failed: true); return }
            token += 1
            let englishTurn = token.isMultiple(of: 2)
            guard renderer.prepare(voice: englishTurn ? english : chinese, token: token, prewarm: false) != nil
            else { complete(failed: true); return }
            waitingForOutput = true
            renderer.render(englishTurn ? Self.english : Self.chinese,
                            rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                            submitted: { self.began = self.now() }) { [weak self] token, event in
                self?.receive(event, token: token)
            }
        }

        private func receive(_ event: SpeechRenderEvent, token: UInt64) {
            guard finish != nil else { return }
            if case .lateAfterStop = event { complete(failed: false, stopsEffective: false); return }
            guard token == self.token, waitingForOutput else { return }
            switch event {
            case .pcm(_, nonSilent: true, reserved: _):
                waitingForOutput = false
                // Prime with one stop so every measured start follows a stop.
                if token > 1 { latencies.append(now() - began) }
                renderer.stop(token: token)
                let last = latencies.count == SpeechSilentCheck.sampleCount
                next = Task { [weak self] in
                    // Leave time for the last stop's late-buffer check.
                    if last { try? await Task.sleep(for: .milliseconds(1010)) }
                    guard !Task.isCancelled, let self else { return }
                    self.next = nil
                    if last { self.complete(failed: false) }
                    else { self.renderNext() }
                }
            case .finished, .failed, .truncated:
                complete(failed: true)
            case .firstBuffer, .pcm, .word, .lateAfterStop:
                break
            }
        }

        private func complete(failed: Bool, stopsEffective: Bool = true) {
            let reply = finish
            end()
            reply?(failed, stopsEffective)
        }
    }
}

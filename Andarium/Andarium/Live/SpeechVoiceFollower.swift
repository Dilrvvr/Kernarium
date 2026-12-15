// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AVFoundation
import Foundation
import Synchronization
import UIKit

/// Finds the voice a person chose in VoiceOver, so Android speaks text in that voice's language with it.
///
/// A render with the assistive settings on speaks with that voice whatever voice it names, and a render without
/// them speaks with the voice it names. One hidden phrase rendered both ways identifies the voice: the first
/// installed voice of the phone's language whose plain render has the same waveform up to the level VoiceOver's
/// volume sets. Detection renders into buffers on a synthesizer of its own and never plays. It runs below
/// everything else, stops the moment a request for speech arrives, and starts again after a quiet while. The
/// result lives in memory only. With VoiceOver off, no match, or an error, nothing is followed.
@MainActor
final class SpeechVoiceFollower {
    struct Environment {
        var makeSynthesizer: @MainActor () -> any SpeechSynthesizing
        var voiceOverRunning: @MainActor () -> Bool
        var phoneLanguage: @MainActor () -> String
        var sleep: @Sendable (Duration) async throws -> Void
        var renderTimeout: Duration = .seconds(3)
        var utterance: @MainActor (_ identifier: String, _ assistive: Bool) -> AVSpeechUtterance? = {
            SpeechVoiceFollower.utterance(for: $0, assistive: $1)
        }

        static let live = Environment(
            makeSynthesizer: { SpeechRenderer.makeDefaultSynthesizer() },
            voiceOverRunning: { UIAccessibility.isVoiceOverRunning },
            phoneLanguage: { AVSpeechSynthesisVoice.currentLanguageCode() },
            sleep: { try await Task.sleep(for: $0) })
    }

    struct Plan: Equatable {
        /// The voice the assistive render names. Another language than the candidates', so that a candidate can
        /// only match by being the voice VoiceOver chose.
        let reference: String
        let candidates: [String]
    }

    static let phrase = "1."
    /// Not the default rate, which VoiceOver replaces with its own, so both renders run at the same speed.
    static let rate = AVSpeechUtteranceDefaultSpeechRate.nextDown
    static let candidateLimit = 16
    /// How far two renders of one voice may differ in length and in step, in frames.
    static let lengthSlack = 1100
    static let maxLag = 8
    private static let pause = Duration.milliseconds(50)
    private static let quiet = Duration.seconds(2)

    private let environment: Environment
    private var synthesizer: (any SpeechSynthesizing)?
    private var voices: [SpeechVoice] = []
    private var generation = 0
    private var capture: Capture?
    private var resume: Task<Void, Never>?
    private(set) var found: String?
    private(set) var scanning = false
    /// The last search ran to its end, so asking again without `force` has nothing new to look for.
    private var settled = false
    var onChange: (@MainActor (String?) -> Void)?

    init(environment: Environment) { self.environment = environment }

    /// Looks again, as VoiceOver, the installed voices or the app's state may have changed the choice. Without
    /// `force`, a search that ran to its end stands.
    func refresh(voices: [SpeechVoice], force: Bool = true) {
        self.voices = voices
        if !force, settled { return }
        restart()
    }

    /// A request for speech arrived: nothing of detection may run beside it.
    func abandon() {
        guard scanning || resume != nil else { return }
        interrupt()
        resume?.cancel()
        resume = Task { [weak self, sleep = environment.sleep] in
            do { try await sleep(Self.quiet) } catch { return }
            self?.restart()
        }
    }

    func stop() {
        interrupt()
        resume?.cancel()
        resume = nil
    }

    static func utterance(for identifier: String, assistive: Bool) -> AVSpeechUtterance? {
        guard let voice = AVSpeechSynthesisVoice(identifier: identifier) else { return nil }
        let utterance = AVSpeechUtterance(string: phrase)
        utterance.voice = voice
        utterance.prefersAssistiveTechnologySettings = assistive
        utterance.rate = rate
        return utterance
    }

    static func plan(voices: [SpeechVoice], phoneLanguage: String) -> Plan? {
        // A Chinese phone calls its language "cmn-CN" while its voices say "zh-CN"; Cantonese voices belong to it.
        func language(_ tag: String) -> String {
            let word = SpeechVoices.language(of: tag)
            return word == "yue" ? "zh" : word
        }
        let home = language(phoneLanguage)
        let usable = voices.filter { !$0.isEloquence }
        let candidates = usable.filter { language($0.tag) == home }.sorted {
            ($0.systemChoice ? 0 : 1, -$0.quality.rawValue, $0.identifier)
                < ($1.systemChoice ? 0 : 1, -$1.quality.rawValue, $1.identifier)
        }.prefix(candidateLimit)
        guard let first = candidates.first else { return nil }
        let abroad = usable.filter { language($0.tag) != home }
        let reference = abroad.first { $0.systemChoice } ?? abroad.first ?? first
        return Plan(reference: reference.identifier, candidates: candidates.map(\.identifier))
    }

    /// Both are the same render, one at a level the volume setting may have scaled. With the volume below its
    /// full setting the render also arrives as whole blocks of 1024 frames, cut short and a frame or two out of
    /// step, so the comparison runs over the frames the two share.
    static func matches(_ reference: [Float], _ other: [Float]) -> Bool {
        guard !reference.isEmpty, !other.isEmpty, abs(reference.count - other.count) <= lengthSlack else {
            return false
        }
        return (-maxLag...maxLag).contains { correlation(reference, other, lag: $0) >= 0.999 }
    }

    /// The normalized correlation of `reference[i]` with `other[i + lag]` over the frames both have.
    private static func correlation(_ reference: [Float], _ other: [Float], lag: Int) -> Double {
        let first = max(0, -lag)
        let end = min(reference.count, other.count - lag)
        guard end - first >= min(reference.count, other.count) / 2 else { return 0 }
        var cross: Double = 0, left: Double = 0, right: Double = 0
        for index in first..<end {
            let a = Double(reference[index]), b = Double(other[index + lag])
            cross += a * b
            left += a * a
            right += b * b
        }
        guard left > 0, right > 0 else { return 0 }
        return cross / (left * right).squareRoot()
    }

    private func restart() {
        settled = false
        interrupt()
        resume?.cancel()
        resume = nil
        guard environment.voiceOverRunning() else {
            publish(nil)
            return
        }
        guard let plan = Self.plan(voices: voices, phoneLanguage: environment.phoneLanguage()) else {
            publish(nil)
            return
        }
        scanning = true
        let mine = generation
        Task(priority: .utility) { [weak self] in await self?.scan(plan, generation: mine) }
    }

    private func interrupt() {
        generation += 1
        scanning = false
        capture?.finish(nil)
        capture = nil
        synthesizer?.stop()
    }

    private func scan(_ plan: Plan, generation mine: Int) async {
        guard let reference = await render(plan.reference, assistive: true, generation: mine) else {
            // An error leaves the system's voice, unless a request ended the scan.
            if mine == generation { finish(nil) }
            return
        }
        for candidate in plan.candidates {
            do { try await environment.sleep(Self.pause) } catch { return }
            guard mine == generation else { return }
            guard let sample = await render(candidate, assistive: false, generation: mine) else {
                if mine == generation { finish(nil) }
                return
            }
            if Self.matches(reference, sample) {
                finish(candidate)
                return
            }
        }
        finish(nil)
    }

    private func finish(_ identifier: String?) {
        scanning = false
        settled = true
        capture = nil
        publish(identifier)
    }

    private func publish(_ identifier: String?) {
        guard identifier != found else { return }
        found = identifier
        onChange?(identifier)
    }

    private func render(_ identifier: String, assistive: Bool, generation mine: Int) async -> [Float]? {
        guard mine == generation, let utterance = environment.utterance(identifier, assistive) else { return nil }
        let synth = synthesizer ?? environment.makeSynthesizer()
        synthesizer = synth
        let capture = Capture()
        self.capture = capture
        let timeout = Task { [limit = environment.renderTimeout] in
            do { try await Task.sleep(for: limit) } catch { return }
            capture.finish(nil)
        }
        // `write` renders into the callback and never plays.
        synth.write(utterance, buffer: { capture.append($0) }, markers: { _ in })
        let samples = await capture.wait()
        timeout.cancel()
        return mine == generation ? samples : nil
    }

    private final class Capture: Sendable {
        private enum Outcome { case pending, finished([Float]?) }
        private struct State {
            var samples: [Float] = []
            var outcome = Outcome.pending
            var waiter: CheckedContinuation<[Float]?, Never>?
        }

        private static let capacity = 48_000 * 6
        private let state = Mutex(State())

        func append(_ buffer: AVAudioBuffer) {
            guard let pcm = buffer as? AVAudioPCMBuffer else { return finish(nil) }
            let count = Int(pcm.frameLength)
            if count == 0 { return finish(state.withLock { $0.samples }) }
            let converted: [Float]
            if let samples = pcm.floatChannelData?[0] {
                converted = Array(UnsafeBufferPointer(start: samples, count: count))
            } else if let samples = pcm.int16ChannelData?[0] {
                converted = UnsafeBufferPointer(start: samples, count: count).map { Float($0) / 32_768 }
            } else {
                return finish(nil)
            }
            let overflow = state.withLock { state -> Bool in
                guard case .pending = state.outcome else { return false }
                state.samples.append(contentsOf: converted)
                return state.samples.count > Self.capacity
            }
            if overflow { finish(nil) }
        }

        func finish(_ samples: [Float]?) {
            let waiter = state.withLock { state -> CheckedContinuation<[Float]?, Never>? in
                guard case .pending = state.outcome else { return nil }
                state.outcome = .finished(samples)
                state.samples = []
                defer { state.waiter = nil }
                return state.waiter
            }
            waiter?.resume(returning: samples)
        }

        func wait() async -> [Float]? {
            await withCheckedContinuation { continuation in
                let ready = state.withLock { state -> [Float]?? in
                    if case .finished(let samples) = state.outcome { return .some(samples) }
                    state.waiter = continuation
                    return nil
                }
                if let ready { continuation.resume(returning: ready) }
            }
        }
    }
}

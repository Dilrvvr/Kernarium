// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AVFoundation
import Foundation

/// A run's connector, renderer and availability inputs. Each socket gets its
/// own session and writer; callbacks from an earlier socket cannot send.
@MainActor
final class SpeechBridge {
    static let processResources = SpeechHostResources()

    private let opener: any GuestStreamOpener
    private let work: SpeechHostResources
    private let clock: @MainActor () -> TimeInterval
    private let readRecording: @MainActor () -> Bool
    private let inventory: SpeechVoiceInventory
    private let renderer: any SpeechRendering
    private let startupTags: @MainActor () -> [String]
    private let warmup: SpeechEngineWarmup
    private let center: NotificationCenter
    private var observers: [NSObjectProtocol] = []
    private var session: SpeechSession?
    private var timer: Task<Void, Never>?
    private var due: TimeInterval?
    private var ended = false

    private lazy var connection = SpeechConnection(opener: opener) { [weak self] in self?.received($0) }

    var generation: UInt32? { session?.isPaired == true ? session?.generation : nil }
    var connectionEpoch: UInt64? { connection.epoch }
    var connected: Bool { connection.epoch != nil }
    var counters: SpeechCounters { work.counters }

    init(opener: any GuestStreamOpener = SpeechConnector(), renderer: (any SpeechRendering)? = nil,
         work: SpeechHostResources? = nil, center: NotificationCenter = .default,
         now: @escaping @MainActor () -> TimeInterval = SpeechClock.now,
         recording: @escaping @MainActor () -> Bool = { AVAudioSession.sharedInstance().category == .playAndRecord },
         voiceList: @escaping @Sendable () -> [SpeechVoice] = SpeechRenderer.availableVoices,
         startupTags: @escaping @MainActor () -> [String] = { [] }) {
        self.opener = opener
        let renderer = renderer ?? SpeechRenderer()
        let work = work ?? SpeechHostResources()
        self.renderer = renderer
        self.work = work
        self.startupTags = startupTags
        warmup = SpeechEngineWarmup(work: work, renderer: renderer, now: now)
        self.center = center
        self.clock = now
        self.readRecording = recording
        inventory = SpeechVoiceInventory(enumerate: voiceList)
        inventory.onChange = { [weak self] list in self?.voicesChanged(list) }
        warmup.onChange = { [weak self] in self?.schedule() }
    }

    /// The phone's language and English: the voices a guest's first sentences most likely need.
    static func startupVoiceTags() -> [String] {
        var tags = [AVSpeechSynthesisVoice.currentLanguageCode()]
        if !tags[0].lowercased().hasPrefix("en") { tags.append("en-US") }
        return tags
    }

    isolated deinit { end() }

    func guestWillStart() {
        if observers.isEmpty {
            observers = [
                center.addObserver(forName: AVAudioSession.routeChangeNotification, object: nil, queue: .main) {
                    [weak self] _ in MainActor.assumeIsolated { self?.recordingChanged() }
                },
                center.addObserver(forName: AVSpeechSynthesizer.availableVoicesDidChangeNotification,
                                   object: nil, queue: .main) { [weak self] _ in
                    MainActor.assumeIsolated { self?.inventory.refresh() }
                },
            ]
        }
        inventory.loadIfIdle()
        recordingChanged()
        connection.guestWillStart()
    }

    func guestDidStop() { connection.guestDidStop() }

    func setAskable(_ canBeAsked: Bool) { connection.setAskable(canBeAsked) }

    func memoryWarning() {
        if let session { session.memoryWarning() }
        else {
            warmup.cancel()
            work.holdMemory(at: clock())
            work.counters.record(.memory)
            release()
        }
        schedule()
    }

    func refresh() {
        if let session { session.poll() }
        else {
            warmup.poll()
            let now = clock()
            work.expireMemory(at: now)
            if let at = work.retention.releaseAt, now >= at { release() }
        }
        schedule()
    }

    func end() {
        guard !ended else { return }
        ended = true
        warmup.cancel()
        for observer in observers { center.removeObserver(observer) }
        observers.removeAll()
        session?.close()
        session = nil
        connection.guestDidStop()
        timer?.cancel()
        timer = nil
        release()
    }

    private func received(_ event: SpeechConnection.Event) {
        guard !ended else { return }
        switch event {
        case .opened(let epoch):
            guard let generation = UInt32(exactly: epoch), generation != 0 else {
                connection.drop(epoch: epoch)
                return
            }
            work.counters.record(.connected)
            warmup.cancel()
            session = SpeechSession(generation: generation, work: work, environment: Environment(owner: self, epoch: epoch))
        case .frame(let epoch, let bytes):
            if connection.epoch == epoch { session?.receive(bytes) }
        case .attemptFailed:
            work.counters.record(.connectFailed)
        case .closed:
            session?.close()
            session = nil
        }
        schedule()
    }

    private func send(_ frame: SpeechProtocol.Frame, epoch: UInt64) {
        guard let data = try? frame.encoded(direction: .toGuest) else {
            connection.drop(epoch: epoch)
            return
        }
        if case .helloHost = frame.body, session?.isPaired == true { connection.didPair(epoch: epoch) }
        connection.send(data, epoch: epoch)
    }

    private func recordingChanged() {
        if let session { session.recordingChanged() }
        else { work.setRecording(readRecording()) }
        schedule()
    }

    private func voicesChanged(_ list: [SpeechVoice]) {
        guard !ended else { return }
        if let session { session.voicesChanged(list) }
        else {
            work.updateVoices(list, renderer: renderer)
            warmup.begin(tags: startupTags())
        }
        schedule()
    }

    private func release() {
        renderer.release()
        work.retention.released()
    }

    private func schedule() {
        guard !ended else { return }
        connection.setReadingPaused(session?.isAwaitingVoice == true)
        let next = session?.deadline
            ?? (session == nil ? [work.retention.releaseAt, work.memoryUntil, warmup.deadline].compactMap { $0 }.min() : nil)
        guard next != due else { return }
        timer?.cancel()
        timer = nil
        due = next
        guard let next else { return }
        let delay = max(0, next - clock())
        timer = Task { [weak self] in
            try? await Task.sleep(for: .seconds(delay))
            guard !Task.isCancelled, let self else { return }
            self.due = nil
            self.refresh()
        }
    }

    @MainActor
    private final class Environment: SpeechSessionEnvironment {
        private weak var owner: SpeechBridge?
        private let epoch: UInt64
        let renderer: any SpeechRendering

        init(owner: SpeechBridge, epoch: UInt64) {
            self.owner = owner
            self.epoch = epoch
            renderer = owner.renderer
        }

        var now: TimeInterval { owner?.clock() ?? 0 }
        var recording: Bool { owner?.readRecording() ?? false }
        func requestVoiceInventory(excluding unavailableID: String?) {
            if let unavailableID { owner?.inventory.refresh(excluding: unavailableID) }
            else { owner?.inventory.loadIfIdle() }
        }

        func send(_ frame: SpeechProtocol.Frame) { owner?.send(frame, epoch: epoch) }
        func protocolError() { owner?.connection.drop(epoch: epoch) }
        func schedule() { owner?.schedule() }
    }
}

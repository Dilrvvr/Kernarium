// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AVFoundation
import Foundation
import UIKit

/// Whether Android's speech engine paired with the app in an earlier run of this guest's data, which is what
/// lets the engine load while the guest boots. A run takes the hint once at its start, a pairing writes it again,
/// and the loss of the engine's connection takes it back (`InstanceFiles.speechUsedMarker`).
struct SpeechUseHint {
    var take: @MainActor () -> Bool
    var note: @MainActor () -> Void
    var forget: @MainActor () -> Void

    init(
        take: @escaping @MainActor () -> Bool, note: @escaping @MainActor () -> Void,
        forget: @escaping @MainActor () -> Void = {}
    ) {
        self.take = take
        self.note = note
        self.forget = forget
    }

    init(files: InstanceFiles) {
        take = { files.takeSpeechUsed() }
        note = { files.noteSpeechUsed() }
        forget = { files.forgetSpeechUsed() }
    }
}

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
    private let follower: SpeechVoiceFollower?
    private let center: NotificationCenter
    private var observers: [NSObjectProtocol] = []
    private var session: SpeechSession?
    private var timer: Task<Void, Never>?
    private var due: TimeInterval?
    private var ended = false
    /// The engine loads at the guest's start only where Android's speech engine paired in an earlier run, so a
    /// bridge that has no hint attached renders nothing before the guest asks.
    private var pairedBefore = false
    private var noteUse: (@MainActor () -> Void)?
    private var forgetUse: (@MainActor () -> Void)?
    private var pairingNoted = false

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
         startupTags: @escaping @MainActor () -> [String] = { [] },
         follow: SpeechVoiceFollower.Environment? = nil) {
        self.opener = opener
        let renderer = renderer ?? SpeechRenderer()
        let work = work ?? SpeechHostResources()
        let watch = SpeechRequestWatch(renderer)
        self.renderer = watch
        self.work = work
        self.startupTags = startupTags
        warmup = SpeechEngineWarmup(work: work, renderer: renderer, now: now)
        follower = follow.map(SpeechVoiceFollower.init)
        if let follow { work.followAllowed = follow.voiceOverRunning }
        // The resources outlive a bridge, and the voice an earlier one found is not this run's.
        work.voices.follow(nil)
        self.center = center
        self.clock = now
        self.readRecording = recording
        inventory = SpeechVoiceInventory(enumerate: voiceList)
        inventory.onChange = { [weak self] list in self?.voicesChanged(list) }
        warmup.onChange = { [weak self] in self?.schedule() }
        follower?.onChange = { [weak self] identifier in self?.followed(identifier) }
        watch.onRequest = { [weak self] in self?.follower?.setIdle(false) }
        watch.onRelease = { [weak self] in self?.follower?.drop() }
    }

    /// Takes the run's hint once; a pairing in this run writes it again, and the loss of the connection takes it
    /// back.
    func attach(hint: SpeechUseHint) {
        pairedBefore = hint.take()
        noteUse = hint.note
        forgetUse = hint.forget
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
                center.addObserver(
                    forName: UIAccessibility.voiceOverStatusDidChangeNotification,
                    object: nil, queue: .main
                ) { [weak self] _ in
                    MainActor.assumeIsolated { self?.follower?.invalidate() }
                },
                center.addObserver(
                    forName: UIApplication.didBecomeActiveNotification,
                    object: nil, queue: .main
                ) { [weak self] _ in
                    MainActor.assumeIsolated {
                        self?.follower?.setActive(true)
                        self?.follower?.invalidate()
                    }
                },
                center.addObserver(
                    forName: UIApplication.willResignActiveNotification,
                    object: nil, queue: .main
                ) { [weak self] _ in
                    MainActor.assumeIsolated { self?.follower?.setActive(false) }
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
        follower?.stop()
        work.voices.follow(nil)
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
        case .lost:
            // Android's engine may be gone, as when a person moves Android to another speech engine: the next run
            // has no reason to load it. A pairing, in this run or later, writes the hint again.
            forgetUse?()
            pairingNoted = false
        case .closed:
            session?.close()
            session = nil
            // A pause is the time a person changes the voice in Settings: whatever was found is withdrawn.
            follower?.setIdle(false)
            follower?.invalidate()
        }
        schedule()
    }

    private func send(_ frame: SpeechProtocol.Frame, epoch: UInt64) {
        guard let data = try? frame.encoded(direction: .toGuest) else {
            connection.drop(epoch: epoch)
            return
        }
        if case .helloHost = frame.body, session?.isPaired == true {
            connection.didPair(epoch: epoch)
            if !pairingNoted {
                pairingNoted = true
                noteUse?()
            }
        }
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
            warmup.begin(tags: pairedBefore ? startupTags() : [])
        }
        follower?.update(voices: work.voices.eligible)
        schedule()
    }

    private func followed(_ identifier: String?) {
        work.voices.follow(identifier)
        guard let identifier, let voice = work.voices.eligible.first(where: { $0.identifier == identifier }) else {
            return
        }
        session?.voiceFollowChanged(tag: voice.tag)
        schedule()
    }

    private func release() {
        renderer.release()
        work.retention.released()
    }

    private func schedule() {
        guard !ended else { return }
        // The voice a person chose in VoiceOver is looked for only once Android's speech engine has paired and
        // has nothing to render, as no other request would use it.
        follower?.setIdle(session?.isIdle == true)
        connection.setReadingPaused(session?.isAwaitingVoice == true)
        let next = session?.deadline
            ?? (session == nil
                ? [work.retention.releaseAt, work.memoryUntil, warmup.deadline].compactMap { $0 }.min() : nil)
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

/// Tells the bridge that a request for the renderer arrived, whichever request it is.
@MainActor
private final class SpeechRequestWatch: SpeechRendering {
    private let renderer: any SpeechRendering
    var onRequest: (@MainActor () -> Void)?
    var onRelease: (@MainActor () -> Void)?

    init(_ renderer: any SpeechRendering) { self.renderer = renderer }

    func prepare(voice: SpeechVoice, token: UInt64, prewarm: Bool) -> SpeechProtocol.StartClass? {
        onRequest?()
        return renderer.prepare(voice: voice, token: token, prewarm: prewarm)
    }

    func render(
        _ text: String, rate: SpeechRate, token: UInt64, room: SpeechPCMRoom?,
        submitted: @escaping @MainActor () -> Void,
        receive: @escaping @MainActor (UInt64, SpeechRenderEvent) -> Void
    ) {
        renderer.render(text, rate: rate, token: token, room: room, submitted: submitted, receive: receive)
    }

    func firstBufferTime(token: UInt64) -> TimeInterval? { renderer.firstBufferTime(token: token) }
    func stop(token: UInt64) { renderer.stop(token: token) }
    func cancelPrewarm(token: UInt64) { renderer.cancelPrewarm(token: token) }
    func replaceAfterStopTimeout(token: UInt64) { renderer.replaceAfterStopTimeout(token: token) }
    func retainVoices(_ identifiers: Set<String>) { renderer.retainVoices(identifiers) }
    func keepWarmDue(for voice: SpeechVoice) -> [TimeInterval] { renderer.keepWarmDue(for: voice) }
    func release() {
        onRelease?()
        renderer.release()
    }
}

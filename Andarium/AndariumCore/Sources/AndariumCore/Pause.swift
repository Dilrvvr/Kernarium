// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

/// A file that outlives the process and says Andarium was out of the
/// foreground, with a guest paused, when it ended.
///
/// iOS can end a suspended application without running any of its code, and
/// the guest it hosted is then gone: the next launch boots it again. The
/// application cannot observe that ending, so it records the edge it can
/// observe: written as the guest pauses, removed once the application is back
/// in the foreground and the guest runs again, or when it will terminate on
/// its own account. A marker found at launch therefore means the previous
/// process ended while paused.
public struct PauseMarker: Sendable {
    struct Record: Codable, Equatable {
        var pausedAt: Date
    }

    public let url: URL

    public init(url: URL) {
        self.url = url
    }

    /// Records that the guest paused at `date`. Returns whether the marker
    /// reached storage.
    @discardableResult
    public func arm(at date: Date = Date()) -> Bool {
        do {
            try FileManager.default.createDirectory(
                at: url.deletingLastPathComponent(), withIntermediateDirectories: true
            )
            let encoder = JSONEncoder()
            encoder.dateEncodingStrategy = .secondsSince1970
            try encoder.encode(Record(pausedAt: date)).write(to: url, options: .atomic)
            return true
        } catch {
            return false
        }
    }

    public func disarm() {
        try? FileManager.default.removeItem(at: url)
    }

    /// Whether a previous process left the marker, removed so that it is
    /// reported once. A file that cannot be read still counts.
    public func consume() -> Bool {
        guard FileManager.default.fileExists(atPath: url.path) else { return false }
        disarm()
        return true
    }
}

/// What pausing the guest does to the runtime, behind one seam so the policy
/// is tested without it. The runtime calls run on a serial queue the
/// application owns, in the order asked.
@MainActor
public protocol PauseEffects: SpacePauseEffects {
    /// Holds every guest GPU request: iOS revokes the host GPU a few seconds
    /// after the application leaves the foreground, and a request that
    /// reaches it then makes the guest's Vulkan device lost for good. A camera
    /// video the guest runs ends first, and the call waits (bounded) until the
    /// guest has stopped it, so what it takes counts against the edge's
    /// budget.
    func holdGuestGPU()
    func releaseGuestGPU()
    /// Writes the guest's storage back and leaves it running. Waits for the
    /// write-back until `deadline`, or not at all when it is nil.
    func flushGuest(until deadline: DispatchTime?)
    /// Writes the guest's storage back and suspends it.
    func quiesceGuest(reason: String, until deadline: DispatchTime?)
    /// Settles the host's GPU and video work for the process the system is
    /// about to end, for a guest that is suspended already. Waits until
    /// `deadline`, or not at all when it is nil.
    func settleHostForTermination(until deadline: DispatchTime?)
}

/// Whether the guest can be asked something over adb (`PauseController.guestCanBeAsked`),
/// readable from any thread: the freezer asks it off the main actor, where a
/// hop to the controller could wait behind the main actor's own work. The
/// controller sets it at every step.
public final class GuestAskability: @unchecked Sendable {
    private let lock = NSLock()
    private var value = false

    public var canBeAsked: Bool { lock.withLock { value } }

    func set(_ canBeAsked: Bool) { lock.withLock { value = canBeAsked } }
}

/// Decides what happens to the guest at each lifecycle edge. A guest runs in
/// the foreground only, except in the media mode (`BackgroundMode.media`)
/// while Android's own media plays (`MediaRule`): then it keeps running with
/// its screen off, and pauses when the media stops; in Picture in Picture
/// while iOS shows the window, which it keeps until the person closes it. Every
/// other edge pauses the guest. The edge holds the GPU first and releases it
/// only once the guest is running again (for a window, once iOS has shown it),
/// which keeps the GPU safe. The edge's budget starts with the edge: the hold is
/// part of it, and the write-back gets what the hold leaves.
///
/// A guest can also be paused in the foreground, for want of space on the
/// device (`RunSpace`). It stays paused until the person resumes it: a
/// lifecycle edge never wakes it, and none writes its storage again, because
/// writing it back would end the suspension.
///
/// Every decision is the pure `BackgroundMediaMachine`'s: this class feeds it
/// the application's inputs with the settings and the time, and carries out
/// the effects it returns on the runtime, the timers and the clock, in order.
@MainActor
public final class PauseController {
    public enum Phase: Equatable, Sendable {
        case foreground
        /// Out of the foreground with the guest paused.
        case paused
        /// Out of the foreground with the guest running behind its screen,
        /// kept for Android's media (`MediaBackground`). It ends in `.paused`
        /// when the media stops, and in `.foreground` at the return.
        case media
        /// Out of the foreground with the guest running for the Picture in
        /// Picture window, waiting for iOS to show it or with it up. It ends in
        /// `.paused` when the window closes or does not show, and in
        /// `.foreground` at the return.
        case pictureInPicture
    }

    /// What an edge's own work may take: the watchdog answers to the edge
    /// handler as a whole.
    public nonisolated static let edgeBudget = DispatchTimeInterval.seconds(4)

    public var phase: Phase { machine.phase }
    /// The guest runs behind the edge: for Android's media, or for the window
    /// of Picture in Picture.
    public var keepsGuestRunning: Bool {
        switch phase {
        case .media, .pictureInPicture: true
        case .foreground, .paused: false
        }
    }
    public var isPausedForSpace: Bool { space.isPaused }
    /// The guest can be asked something: the application is in the
    /// foreground and no resume is still under way. Opening a connection to a
    /// guest that is being resumed races a frozen kernel.
    public var guestIsAwake: Bool { machine.guestIsAwake }
    /// Runs when a resume has finished and the guest can be asked something
    /// again: whoever put work off for want of an awake guest does it now.
    public var onGuestAwake: (@MainActor () -> Void)?
    /// The guest can be asked something over the adb connection: it is awake,
    /// or it runs behind its screen for media and no resume is under way. The
    /// media channel asks it for the media session while the media plays.
    public var guestCanBeAsked: Bool { machine.guestCanBeAsked }
    /// Runs at every change of `guestCanBeAsked`, with the new value, whatever
    /// input changed it: an edge, the end of the media's grace, a remote Play,
    /// a resume that finishes. Whoever acts only while the guest can be asked
    /// follows the value here and nowhere else; it is first read when that
    /// one starts following.
    public var onGuestCanBeAskedChanged: (@MainActor (Bool) -> Void)?
    /// `guestCanBeAsked`, as of the last step, readable off the main actor.
    public nonisolated let askability = GuestAskability()
    /// The guest run now under way. The media channel reads it before it
    /// reads the guest and passes it back with what it read
    /// (`mediaSessionDidChange`), so that a frame of an earlier run, still on
    /// its way when the guest restarted, is not taken for the new one's.
    public var guestRun: Int { machine.runGeneration }
    /// What the host knows of Android's media, updated by `mediaSessionDidChange`
    /// and `audioEvent`.
    public var mediaState: MediaState { machine.media }
    /// Whether the guest's vCPUs run at the system's background priority: a
    /// guest that runs unseen is throttled only while no sound reaches the
    /// output.
    public var isThrottled: Bool { machine.throttled }
    /// Whether the guest's vCPUs run at the user-initiated quality of service:
    /// exactly while a guest that runs unseen is not throttled, which is the
    /// lift for its sound.
    public var isBoosted: Bool { machine.boosted }
    /// Runs on the main actor after an input changed what the host knows of
    /// the media or the phase, once its effects were carried out: whoever
    /// shows the media (the Now Playing card) takes the new state from here.
    public var onMediaChanged: (@MainActor () -> Void)?
    /// What the rule says now, over the state the host has read.
    public var mediaVerdict: MediaVerdict {
        guard let media else { return .refuse(.noSession) }
        var run = media.run()
        if space.isPaused { run.pausedForSpace = true }
        return MediaRule.verdict(run: run, state: machine.media, now: media.now())
    }

    private let effects: any PauseEffects
    private let marker: PauseMarker
    /// Stops while the guest is paused, so timers on the guest's running time
    /// (the adb operations') do not run out meanwhile.
    private let runClock: GuestRunClock?
    /// The guest paused for want of space, which only the person ends.
    private let space: SpacePauser
    /// How the media phase reads and acts, or nil where the application keeps
    /// no media (every edge then pauses the guest, as before the phase).
    private let media: MediaBackground?
    private var machine = BackgroundMediaMachine()
    /// A hold of a guest that keeps running was watched for waiters to freeze
    /// in this run: what it froze is thawed at every release, and forgotten
    /// when the run ends. False for every run that never held its GPU for
    /// media or a window: the controller then does nothing about freezing.
    private var freezeOutstanding = false
    /// A hold that keeps the guest running is being watched: its read loop
    /// runs until the release, or until the guest stops being kept.
    private var watchingHeldWaiters = false
    /// A release is waiting for the guest to be asked: the thaw follows at the
    /// first input that leaves it can be asked.
    private var thawPending = false
    /// A thaw was asked of the effects and has not ended. The release does not
    /// wait for it: the wake key does, up to `HeldGPUFreezePolicy.thawWait`.
    private var thawInFlight = false
    /// Which run's thaw it is: the end of a run drops what it was waiting for,
    /// and an answer that comes after must not touch the next run's.
    private var thawEpoch = 0
    /// The wake key is due and waits for the thaw to end, or for its bound.
    private var keyWaitingForThaw = false
    private var thawKeyHandle: (any PauseTimerHandle)?
    /// The next try of a process that Android did not thaw, while the
    /// application stays in front.
    private var thawRetryHandle: (any PauseTimerHandle)?
    /// The timers the machine armed, by kind, with the token they were armed
    /// under: a callback delivered after its timer was withdrawn must not
    /// unregister the timer armed since.
    private var timerHandles: [BackgroundMediaMachine.TimerKind: (token: Int, handle: any PauseTimerHandle)] = [:]
    private var assertionHandles: [BackgroundMediaMachine.AssertionKind: any PauseTimerHandle] = [:]
    /// Inputs that arrived while the effects of an earlier one ran (a resume
    /// that finishes at once, say): they follow it, in order.
    private var queued: [(input: BackgroundMediaMachine.Input, now: Double)] = []
    private var draining = false
    private var spaceResumeFinished: (@MainActor () -> Void)?
    /// The retry of a space pause waits for its wake: the continuation is
    /// handed to the effect that carries the wake out, and answered when the
    /// resume returns, however late.
    private var spaceRetryRequest: CheckedContinuation<Bool, Never>?
    private var spaceRetries: [Int: CheckedContinuation<Bool, Never>] = [:]

    /// `spaceWait` is how the confirmation of a pause for space waits between
    /// its readings (`SpacePauser`): real time unless a test says otherwise.
    public init(
        effects: any PauseEffects, marker: PauseMarker, runClock: GuestRunClock? = nil,
        spaceWait: @escaping (Duration) async -> Void = { try? await Task.sleep(for: $0) },
        media: MediaBackground? = nil
    ) {
        self.effects = effects
        self.marker = marker
        self.runClock = runClock
        self.media = media
        space = SpacePauser(effects: effects, wait: spaceWait)
        askability.set(machine.guestCanBeAsked)
    }

    /// What is held for the machine ends with the controller: no timer fires
    /// for it, no assertion keeps the process scheduled, and no retry waits
    /// for it.
    isolated deinit {
        thawKeyHandle?.cancel()
        thawRetryHandle?.cancel()
        for entry in timerHandles.values { entry.handle.cancel() }
        for handle in assertionHandles.values { handle.cancel() }
        answerSpaceRetries()
        spaceRetryRequest?.resume(returning: false)
    }

    /// The retry's wake waits for a resume that the runtime may never return
    /// (the guest ended meanwhile): a pause that ends answers every wait of
    /// it, so no retry stays suspended behind a callback that does not come.
    /// The retry then sees its pause is not its own and returns nil; a
    /// callback that does come later finds nothing to answer.
    private func answerSpaceRetries() {
        let waiting = spaceRetries
        spaceRetries = [:]
        for continuation in waiting.values { continuation.resume(returning: false) }
    }

    // MARK: Lifecycle

    /// The runtime is running a guest. A guest that starts after the
    /// application left the foreground is paused at once, as at the edge.
    public func guestDidStart() { feed(.guestDidStart) }

    public func guestDidEnd() {
        // The guest the processes were frozen in is gone: nothing to thaw.
        forgetFrozenWaiters()
        feed(.guestDidEnd)
    }

    /// Focus is lost but the process runs on: storage is written back and
    /// the guest keeps running, because stalling a user about to come straight
    /// back helps nothing.
    public func willResignActive() { feed(.willResignActive) }

    public func didEnterBackground() { feed(.didEnterBackground) }

    /// The application is active again: a Picture in Picture window that is
    /// still up has done its work and is closed.
    public func didBecomeActive() {
        guard media != nil else { return }
        feed(.didBecomeActive)
    }

    // MARK: The window and the task

    /// The Picture in Picture window is on screen: the guest it kept running
    /// waits no longer, and the GPU is iOS's to keep.
    public func windowDidStart() {
        guard media != nil else { return }
        feed(.windowStarted)
    }

    /// iOS would not show the window.
    public func windowDidFailToStart() {
        guard media != nil else { return }
        feed(.windowFailed)
    }

    /// The person closed the window.
    public func windowDidStop() {
        guard media != nil else { return }
        feed(.windowStopped)
    }

    /// The person chose another background mode while the guest runs
    /// (`BackgroundModeChange` says what else the change does). The next leave
    /// reads the new mode; a window that the new mode does not want is closed.
    public func backgroundModeChanged() {
        guard media != nil else { return }
        feed(.modeChanged)
    }

    /// The system's list of calls changed: a call began or ended. A guest kept
    /// running is paused at once while one is connected, whether or not the
    /// audio session was interrupted; the end of a call starts nothing.
    public func callStateChanged() {
        guard media != nil else { return }
        feed(.callChanged)
    }

    /// Returns to the foreground. The marker stays while the resume is under
    /// way: a guest whose hibernated RAM cannot be restored ends the process
    /// inside it, and the next launch should still say the guest restarted.
    public func willEnterForeground() { feed(.willEnterForeground) }

    /// The application will exit: the marker goes, since the next launch is
    /// the user's own, and the guest's storage is written back with the
    /// whole of the edge budget.
    public func willTerminate() { feed(.willTerminate) }

    /// The guest restarted itself and its new kernel is up. Nothing the host
    /// knew of the old kernel's media holds: its session, its output and what
    /// waited for it are forgotten, and a guest kept running behind its screen
    /// needs fresh evidence within the grace period to be kept.
    public func guestDidRestart() {
        guard media != nil else { return }
        forgetFrozenWaiters()
        feed(.guestDidRestart)
    }

    // MARK: A pause for space

    /// The device is nearly out of space: the guest counts as paused for
    /// space from now, so no lifecycle edge touches it, and
    /// `settleSpacePause` suspends it. Returns whether it began: not for a
    /// guest that is not running, is already paused, or whose application is
    /// out of the foreground with the guest paused. A guest kept running for
    /// media stops being kept: the pause ends the media phase, the GPU hold
    /// stays, and `settleSpacePause` suspends it.
    @discardableResult
    public func beginSpacePause() -> Bool {
        guard machine.canBeginSpacePause else { return false }
        feed(.beginSpacePause)
        return true
    }

    /// Suspends the guest of a begun pause and confirms it (`SpacePauser`),
    /// without holding the GPU, because a suspended guest makes no request and
    /// the foreground's GPU is valid.
    ///
    /// Returns `.held` once the guest holds still. A guest that still runs
    /// after the last attempt is left running and no longer counts as paused,
    /// so that the next edge treats it as any running guest, and this returns
    /// `.running`. Returns nil when the pause was ended meanwhile: the guest's
    /// run ended, or the person resumed it.
    public func settleSpacePause() async -> SpaceSuspension? {
        guard let outcome = await space.settle(wake: { [weak self] in await self?.wakeForSpaceRetry() ?? false }) else {
            return nil
        }
        if outcome == .running { feed(.spacePauseRunning) }
        return outcome
    }

    /// The person resumes a guest paused for space. `finished` runs on the
    /// main actor once the guest is back. Returns whether a resume began: not
    /// when no pause is held or the application is out of the foreground,
    /// and `finished` does not run then. The marker needs no change, because
    /// only a background edge arms it and a foreground resume follows none.
    @discardableResult
    public func resumeFromSpacePause(finished: @escaping @MainActor () -> Void) -> Bool {
        guard space.isPaused, machine.inForeground, machine.canResumeFromSpacePause else { return false }
        spaceResumeFinished = finished
        feed(.resumeFromSpacePause)
        return true
    }

    /// The pauser's retry wakes the guest, as one more resume: the machine
    /// counts it and refuses it when the bound has no room.
    private func wakeForSpaceRetry() async -> Bool {
        guard machine.canWakeForSpaceRetry else { return false }
        return await withCheckedContinuation { (continuation: CheckedContinuation<Bool, Never>) in
            spaceRetryRequest = continuation
            feed(.spaceRetryWake)
            // Not carried out: the machine had no room for it.
            if let unanswered = spaceRetryRequest {
                spaceRetryRequest = nil
                unanswered.resume(returning: false)
            }
        }
    }

    // MARK: Android's media

    /// The media session the host reads from Android changed, or went away
    /// (nil). `uptimeMs` is Android's elapsed real time when it was read, or
    /// nil. `guestRun` is the run (`guestRun`) the reader saw before it read:
    /// a frame of another run is dropped, and a frame says which run it is of.
    public func mediaSessionDidChange(_ session: MediaSession?, uptimeMs: Int64?, guestRun: Int) {
        guard media != nil else { return }
        feed(.mediaSession(session, uptimeMs: uptimeMs, guestRun: guestRun))
    }

    /// The host's audio output reported something: the stream started or
    /// stopped, another app took the session, a route went away. The facts
    /// the runtime delivers as levels (stream, silence) are taken as the
    /// current state whatever intermediate events a slow receiver missed.
    ///
    /// The delivery the policy needs: one registration for each guest run, so
    /// that an event is of the run it arrives in; an interruption's beginning
    /// as an edge of its own (a level would hide a beginning that follows an
    /// end at once); and a stream's start and stop stamped when the host
    /// receives them, not when the stream changed.
    public func audioEvent(_ event: AudioEvent) {
        guard media != nil else { return }
        feed(.audio(event))
    }

    /// A command from the Lock Screen, Control Center, AirPods or CarPlay.
    /// It reaches the session the card names, and only if the session offers
    /// it. A command to a guest that paused in the background resumes the guest
    /// first; a pause or a stop to one that is paused is already done.
    ///
    /// `card` is the card iOS gave the command for. A command whose card is no
    /// longer the selected session of this run (another session became current
    /// while the command waited its turn) reaches nobody; one with no card is
    /// for whatever is selected.
    public func remoteCommand(_ command: RemoteCommand, for card: RemoteCardBinding? = nil) {
        guard media != nil else { return }
        feed(.remote(command, card: card))
    }

    // MARK: Carrying out

    /// A resume returned: the machine settles what waited for it. Whoever put
    /// work off for want of an awake guest is told when the completion is
    /// processed (`step`), not here, where it may only be queued behind the
    /// input whose effects are still being carried out.
    private func resumeFinished(_ generation: Int) {
        feed(.resumeCompleted(generation: generation))
    }

    private func feed(_ input: BackgroundMediaMachine.Input) {
        queued.append((input, media?.now() ?? 0))
        guard !draining else { return }
        draining = true
        let before = (machine.media, machine.phase)
        while !queued.isEmpty {
            let next = queued.removeFirst()
            step(next.input, at: next.now)
        }
        draining = false
        if machine.media != before.0 || machine.phase != before.1 { onMediaChanged?() }
    }

    private func environment(for input: BackgroundMediaMachine.Input) -> BackgroundMediaMachine.Environment {
        guard let media else { return .init() }
        var environment = BackgroundMediaMachine.Environment(mode: media.mode(), run: media.run())
        // A call is asked of the system at every input: the audio session
        // reports one only while the application runs through it.
        environment.callActive = media.callActive()
        environment.cushionMilliseconds = media.effects.cushionMilliseconds
        // The display is read where it can decide something: at an edge that
        // may keep the guest, and where the screen is given back.
        var reads = machine.screenTurnedOff
        // The window is read where it decides the edge.
        var edge = false
        switch input {
        case .didEnterBackground, .guestDidStart: edge = true
        case .didBecomeActive, .modeChanged: environment.window = media.window()
        default: break
        }
        if edge {
            reads = reads || environment.mode == .media
            environment.window = media.window()
        }
        if reads { environment.displayActive = media.effects.guestDisplayActive }
        return environment
    }

    private func step(_ input: BackgroundMediaMachine.Input, at now: Double) {
        let deadline = DispatchTime.now() + Self.edgeBudget
        // The person leaves again while the wake key waits for a thaw: the key
        // goes first, as it would have gone at the return, so that the sleep
        // key that follows leaves the screen off.
        if keyWaitingForThaw, case .didEnterBackground = input { sendWakeKey() }
        let wasAwake = machine.guestIsAwake
        let couldBeAsked = machine.guestCanBeAsked
        let result = machine.handle(input, env: environment(for: input), at: now)
        var waited = false
        for effect in result {
            if perform(effect, deadline: deadline) { waited = true }
        }
        // The wait for the screen may have outlasted the sound window.
        if waited { queued.append((.look, media?.now() ?? 0)) }
        thawIfReady()
        stopWatchingIfNotKept()
        askability.set(machine.guestCanBeAsked)
        // A completion the machine accepted that leaves the guest of this run
        // awake, and only that: one of an earlier run changes nothing, and a
        // guest that was awake already did not just wake.
        if case .resumeCompleted = input, !wasAwake, machine.guestIsAwake { onGuestAwake?() }
        let canBeAsked = machine.guestCanBeAsked
        if canBeAsked != couldBeAsked { onGuestCanBeAskedChanged?(canBeAsked) }
    }

    /// Returns whether it waited for the display.
    private func perform(_ effect: BackgroundMediaMachine.Effect, deadline: DispatchTime) -> Bool {
        switch effect {
        case .armGPUHold(let seconds):
            media?.effects.armGuestGPUHold(after: seconds)
        case .pressPowerKey:
            // A thaw that waited for the guest is begun first, and the wake
            // key waits for its end: a screen that wakes while a process still
            // waits on the GPU shows nothing from it. Only the key that wakes
            // the screen waits (the guest is back in front); the one that turns
            // it off, as the application leaves, does not.
            thawIfReady()
            if thawInFlight, machine.inForeground, let media {
                keyWaitingForThaw = true
                thawKeyHandle?.cancel()
                thawKeyHandle = media.timers.schedule(after: HeldGPUFreezePolicy.thawWait.timeInterval) { [weak self] in
                    self?.thawKeyBoundReached()
                }
            } else {
                media?.effects.pressPowerKey()
            }
        case .waitDisplayOff:
            let limit = min(deadline, DispatchTime.now() + .milliseconds(1500))
            _ = media?.effects.waitForGuestDisplayOff(until: limit)
            return true
        case .holdGPU:
            effects.holdGuestGPU()
            watchHeldWaitersIfKept()
        case .holdGPUWhenIdle(let quiet):
            if let media {
                media.effects.holdGuestGPUWhenIdle(quiet: quiet)
                watchHeldWaitersIfKept()
            } else {
                effects.holdGuestGPU()
            }
        case .releaseGPU:
            effects.releaseGuestGPU()
            watchingHeldWaiters = false
            // Before anything else of the return, the wake key above all:
            // the hold ends here, and what waited on the GPU is thawed as soon
            // as the gate is open, without the main actor waiting for it.
            if freezeOutstanding, media?.effects.releaseHeldGPUWaiters() == true {
                thawPending = true
                thawIfReady()
            }
        case .flush(let wait):
            effects.flushGuest(until: wait ? deadline : nil)
        case .quiesce(let reason, let wait):
            effects.quiesceGuest(reason: reason, until: wait ? deadline : nil)
        case .settleHost(let wait):
            effects.settleHostForTermination(until: wait ? deadline : nil)
        case .resumeGuest(let generation):
            effects.resumeGuest { [weak self] in self?.resumeFinished(generation) }
        case .wakeForSpaceRetry(let generation):
            if let continuation = spaceRetryRequest {
                spaceRetryRequest = nil
                spaceRetries[generation] = continuation
            }
            effects.resumeGuest { [weak self] in
                guard let self else { return }
                self.resumeFinished(generation)
                self.spaceRetries.removeValue(forKey: generation)?.resume(returning: true)
            }
        case .beginSpacePauser:
            space.begin()
        case .endSpacePauser:
            space.end()
            answerSpaceRetries()
        case .resumeSpacePauser(let generation):
            let finished = spaceResumeFinished
            spaceResumeFinished = nil
            _ = space.resume { [weak self] in
                self?.resumeFinished(generation)
                finished?()
            }
            answerSpaceRetries()
        case .setTrim(let enabled):
            media?.effects.setPageCacheTrimming(enabled)
        case .setThrottle(let enabled):
            media?.effects.setBackgroundThrottle(enabled)
        case .setBoost(let raised):
            media?.effects.setBackgroundBoost(raised)
        case .setMicClosed(let closed):
            media?.effects.setMicrophoneClosed(closed)
        case .setAudio(let mode):
            media?.effects.setAudioBackground(mode)
        case .setMediaPaused(let paused):
            media?.effects.setMediaSessionPaused(paused)
        case .cushion(let command):
            media?.effects.sendCushionCommand(command)
        case .dispatch(let op, let package):
            media?.effects.dispatchMedia(op, package: package)
        case .stopWindow:
            media?.effects.stopPictureInPicture()
        case .armMarker:
            marker.arm()
        case .disarmMarker:
            marker.disarm()
        case .pauseRunClock:
            runClock?.pause()
        case .resumeRunClock:
            runClock?.resume()
        case .beginAssertion(let kind):
            guard let media else { break }
            assertionHandles[kind] = media.timers.keepScheduled(named: Self.name(of: kind))
        case .endAssertion(let kind):
            assertionHandles.removeValue(forKey: kind)?.cancel()
        case .armTimer(let kind, let seconds, let token, let deadline):
            guard let media else { break }
            timerHandles.removeValue(forKey: kind)?.handle.cancel()
            // A timer for a time on the machine's clock counts what is left of
            // it: the effects before this one may have waited.
            let delay = deadline.map { max($0 - media.now(), 0) } ?? seconds
            let handle = media.timers.schedule(after: delay) { [weak self] in
                guard let self else { return }
                if self.timerHandles[kind]?.token == token { self.timerHandles.removeValue(forKey: kind) }
                self.feed(.timer(kind, token: token))
            }
            timerHandles[kind] = (token, handle)
        case .cancelTimer(let kind):
            timerHandles.removeValue(forKey: kind)?.handle.cancel()
        }
        return false
    }

    /// A hold that keeps the guest running is watched for the processes that
    /// wait on it: frozen until the release. A hold of a paused guest is not.
    private func watchHeldWaitersIfKept() {
        guard keepsGuestRunning, let media else { return }
        freezeOutstanding = true
        watchingHeldWaiters = true
        media.effects.watchHeldGPUWaiters()
    }

    /// The media ended and the guest is paused behind the GPU that is still
    /// held: nobody reads the waiters any more, and what is frozen stays
    /// booked for the release.
    private func stopWatchingIfNotKept() {
        guard watchingHeldWaiters, !keepsGuestRunning else { return }
        watchingHeldWaiters = false
        media?.effects.stopWatchingHeldGPUWaiters()
    }

    /// Starts the thaw that a release asked for, once the guest can be asked
    /// something. One thaw runs at a time: a release that comes while it runs
    /// is thawed when it ends.
    private func thawIfReady() {
        guard thawPending, !thawInFlight, machine.guestCanBeAsked, let media else { return }
        thawPending = false
        thawRetryHandle?.cancel()
        thawRetryHandle = nil
        thawInFlight = true
        let epoch = thawEpoch
        media.effects.thawHeldGPUWaiters { [weak self] stillFrozen in
            self?.thawFinished(stillFrozen: stillFrozen, epoch: epoch)
        }
    }

    /// The thaw ended, with `stillFrozen` processes that Android did not
    /// thaw: a release that waited for it is thawed, the wake key goes once no
    /// thaw runs (the key follows the last of them, or its own bound), and
    /// what stayed frozen is tried again after an interval.
    private func thawFinished(stillFrozen: Int, epoch: Int) {
        guard epoch == thawEpoch else { return }
        thawInFlight = false
        let followed = thawPending
        if followed { thawIfReady() }
        if keyWaitingForThaw, !thawInFlight { sendWakeKey() }
        if !followed, stillFrozen > 0 { armThawRetry() }
    }

    private func sendWakeKey() {
        keyWaitingForThaw = false
        thawKeyHandle?.cancel()
        thawKeyHandle = nil
        media?.effects.pressPowerKey()
    }

    /// The thaw is not over at its bound: the key goes without it.
    private func thawKeyBoundReached() {
        thawKeyHandle = nil
        guard keyWaitingForThaw else { return }
        sendWakeKey()
    }

    private func armThawRetry() {
        guard freezeOutstanding, let media else { return }
        thawRetryHandle?.cancel()
        thawRetryHandle = media.timers.schedule(after: HeldGPUFreezePolicy.thawRetryInterval.timeInterval) { [weak self] in
            self?.thawRetryFired()
        }
    }

    /// A process that Android did not thaw is tried again: now if the guest
    /// can be asked, or when it can be.
    private func thawRetryFired() {
        thawRetryHandle = nil
        guard freezeOutstanding else { return }
        thawPending = true
        thawIfReady()
    }

    private func forgetFrozenWaiters() {
        guard freezeOutstanding else { return }
        freezeOutstanding = false
        watchingHeldWaiters = false
        thawPending = false
        thawInFlight = false
        thawEpoch += 1
        keyWaitingForThaw = false
        thawKeyHandle?.cancel()
        thawKeyHandle = nil
        thawRetryHandle?.cancel()
        thawRetryHandle = nil
        media?.effects.forgetHeldGPUWaiters()
    }

    private static func name(of kind: BackgroundMediaMachine.AssertionKind) -> String {
        switch kind {
        case .mediaGrace: "media-grace"
        case .mediaRemote: "media-remote"
        case .mediaQuiesce: "media-quiesce"
        case .window: "picture-in-picture"
        }
    }
}

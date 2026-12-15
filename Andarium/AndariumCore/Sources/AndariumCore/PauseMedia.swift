// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

/// What the host's audio output does while Andarium is out of the foreground
/// (`set_audio_background` of the runtime).
public enum AudioBackground: Int, Sendable {
    /// In the foreground: the output plays and releases as it always has.
    case front = 0
    /// Paused at the edge: the output plays nothing and releases the audio
    /// session, so that iOS suspends the application even if a quiesce failed
    /// and Android kept sounding.
    case paused = 1
    /// Media kept: the output keeps the audio session active across a stream
    /// release until the guest is quiesced, and claims it again at once when
    /// a remote Play arrives.
    case media = 2
}

/// What keeping Android's media playing does to the guest and the host,
/// behind one seam so the policy is tested without the runtime. It is the
/// media phase's addition to `PauseEffects`, whose calls it uses beside these
/// in the order `PauseController` asks. The runtime calls run on the serial
/// queue the application owns.
@MainActor
public protocol MediaBackgroundEffects: AnyObject {
    /// Arms a bound on the GPU hold the edge takes: the hold lands by itself
    /// this many seconds after the call, from a timer off the main thread,
    /// unless it was taken or released first. A screen that is still drawing
    /// when the hold lands leaves its threads waiting on a GPU that does not
    /// answer, so the hold waits for the screen to go off, and this bound is
    /// what the wait cannot delay. Releasing the hold withdraws the bound.
    func armGuestGPUHold(after seconds: TimeInterval)
    /// Holds the guest's GPU requests once they have been quiet for `quiet`
    /// seconds, and at the latest when the bound armed by `armGuestGPUHold`
    /// would take the hold (at once when none is armed): the hold after
    /// Android's screen went off, whose windows are still finishing their
    /// requests. It is `holdGuestGPU` in the end, which it withdraws the bound
    /// after, and the camera's wait stays inside the bound.
    func holdGuestGPUWhenIdle(quiet: TimeInterval)
    /// Whether Android's display is on, or nil when the runtime cannot say.
    var guestDisplayActive: Bool? { get }
    /// Presses and releases Android's power key, which turns its screen off
    /// or on.
    func pressPowerKey()
    /// Waits until `deadline` for the display to go off and returns whether it
    /// did. The wait ends at once when it is off already.
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool
    /// Asks the guest to trim its page cache while it runs unseen.
    func setPageCacheTrimming(_ enabled: Bool)
    /// Runs the guest's vCPUs at the system's background priority while it
    /// runs unseen.
    func setBackgroundThrottle(_ enabled: Bool)
    /// Runs the guest's vCPUs at the user-initiated quality of service while
    /// it runs unseen and its sound is lifted (`raised`), and gives them back
    /// the one they had.
    func setBackgroundBoost(_ raised: Bool)
    /// Closes the guest's microphone while it runs unseen: the guest records
    /// silence. `false` restores what the person's switch says.
    func setMicrophoneClosed(_ closed: Bool)
    func setAudioBackground(_ mode: AudioBackground)
    /// Tells the output whether the media session the guest is kept for is
    /// paused: its Now Playing card shows paused (`set_audio_media_paused` of
    /// the runtime). The output then pauses its engine once the guest has
    /// written only silence for a moment, and starts it again with the first
    /// sound or when this is withdrawn.
    func setMediaSessionPaused(_ paused: Bool)
    /// The depth of the output's media cushion in milliseconds, 0 for none
    /// (`set_audio_cushion` of the runtime): the policy tells the cushion to
    /// hold, resume and flush (`sendCushionCommand`) only when there is one.
    var cushionMilliseconds: Int { get }
    /// Tells the output's media cushion what became of the media it holds:
    /// paused, playing again, or a seek (`audio_cushion_command`).
    func sendCushionCommand(_ command: CushionCommand)
    /// Closes the Picture in Picture window, which a window that is up over a
    /// guest that is paused would leave showing a picture that no longer moves.
    /// It does nothing while no window is up.
    func stopPictureInPicture()
    /// Asks Android's media session of `package` for `op`. The package names
    /// the session the host chose, so the command reaches it and no other.
    func dispatchMedia(_ op: AndroidMediaOp, package: String)
    /// The GPU is held and the guest keeps running behind it (Keep media
    /// playing, or Picture in Picture before its window shows): the guest
    /// processes that wait on it are frozen with Android's freezer until the
    /// release (`HeldGPUFreezeSession`). Asked only after a hold of such a
    /// guest, never for a guest that is paused.
    func watchHeldGPUWaiters()
    /// The guest no longer keeps running behind the held GPU (the media ended
    /// and it is paused): the waiters are read no more. What is frozen stays
    /// booked for the release.
    func stopWatchingHeldGPUWaiters()
    /// A release ends the hold: nothing more is frozen for it. Says whether
    /// anything may be frozen, which is whether a thaw is due. It asks the
    /// guest nothing and returns at once.
    func releaseHeldGPUWaiters() -> Bool
    /// Thaws what the releases left frozen, off the main actor, and returns at
    /// once. `done` runs on the main actor when the thaw is over, with the
    /// number of processes that are still frozen (Android did not confirm
    /// their thaw).
    func thawHeldGPUWaiters(done: @escaping @MainActor (_ stillFrozen: Int) -> Void)
    /// The run ended or the guest restarted: what was frozen is forgotten.
    func forgetHeldGPUWaiters()
}

extension MediaBackgroundEffects {
    // An application that freezes nothing (the tests of the policy that are
    // not about it) takes the defaults.
    public func watchHeldGPUWaiters() {}
    public func stopWatchingHeldGPUWaiters() {}
    public func releaseHeldGPUWaiters() -> Bool { false }
    public func thawHeldGPUWaiters(done: @escaping @MainActor (_ stillFrozen: Int) -> Void) { done(0) }
    public func forgetHeldGPUWaiters() {}
}

/// A timer or an assertion that can be withdrawn.
@MainActor
public protocol PauseTimerHandle: AnyObject {
    func cancel()
}

/// The clock of the media phase: timers on a monotonic clock, and the
/// assertion that keeps the process scheduled while the policy waits on iOS.
/// A test supplies its own and moves time by hand.
@MainActor
public protocol PauseTimers: AnyObject {
    /// Runs `action` once, `seconds` from now, on the main actor: never sooner,
    /// and later by whatever the process is busy with; timers that are all due
    /// by then run in no set order.
    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle
    /// Keeps the process scheduled (a background task) until the handle is
    /// cancelled, or iOS expires it.
    func keepScheduled(named name: String) -> any PauseTimerHandle
}

/// Timers on the system's continuous clock. It begins no background task:
/// the application passes its own `PauseTimers` where it has one.
@MainActor
public final class SystemPauseTimers: PauseTimers {
    @MainActor
    private final class Handle: PauseTimerHandle {
        var task: Task<Void, Never>?
        func cancel() { task?.cancel() }
    }

    /// Waits until the instant it is given: the continuous clock's sleep, or a
    /// test's own.
    private let sleep: @Sendable (ContinuousClock.Instant) async throws -> Void

    public convenience init() {
        self.init { try await Task.sleep(until: $0, clock: .continuous) }
    }

    init(sleep: @escaping @Sendable (ContinuousClock.Instant) async throws -> Void) {
        self.sleep = sleep
    }

    public func schedule(
        after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void
    ) -> any PauseTimerHandle {
        // The deadline is read here, where the timer is asked for: the task
        // below starts after whatever the main actor is busy with (an edge's
        // write-back waits on it), and a sleep that began there would count
        // its seconds from the end of that wait.
        let deadline = ContinuousClock.now + .seconds(max(seconds, 0))
        let handle = Handle()
        let sleep = self.sleep
        handle.task = Task { @MainActor in
            try? await sleep(deadline)
            guard !Task.isCancelled else { return }
            action()
        }
        return handle
    }

    public func keepScheduled(named name: String) -> any PauseTimerHandle {
        Handle()
    }
}

/// What the media phase of `PauseController` reads and does, handed over when
/// the application builds the controller.
@MainActor
public struct MediaBackground {
    public var effects: any MediaBackgroundEffects
    public var timers: any PauseTimers
    /// The guest's background mode, read at each edge and each command.
    public var mode: () -> BackgroundMode
    /// What the run is doing, for the rule's first condition.
    public var run: () -> MediaRunConditions
    /// Whether the Picture in Picture window can show, read where it can decide
    /// something: at an edge, and where the application is active again.
    public var window: () -> BackgroundWindowState
    /// Whether the system says a call is connected, read at every input; nil
    /// when it cannot say.
    public var callActive: () -> Bool?
    /// Seconds on a monotonic clock, the one `MediaState` is given.
    public var now: () -> Double

    public init(
        effects: any MediaBackgroundEffects, timers: any PauseTimers = SystemPauseTimers(),
        mode: @escaping () -> BackgroundMode, run: @escaping () -> MediaRunConditions,
        window: @escaping () -> BackgroundWindowState = { .none },
        callActive: @escaping () -> Bool? = { nil },
        now: @escaping () -> Double = { MonotonicClock.continuousSeconds() }
    ) {
        self.effects = effects
        self.timers = timers
        self.mode = mode
        self.run = run
        self.window = window
        self.callActive = callActive
        self.now = now
    }
}

extension MediaBackgroundEffects {
    /// An output with no cushion: the policy says nothing to it.
    public var cushionMilliseconds: Int { 0 }
    public func sendCushionCommand(_ command: CushionCommand) {}
}

/// A command of the person's (or the system's) waiting for a guest that cannot
/// be asked yet. It names the session it was given for and what it asks, and
/// is resolved against the media the host knows at the time it goes out.
struct PendingCommand: Equatable, Sendable {
    var command: RemoteCommand
    var package: String
}

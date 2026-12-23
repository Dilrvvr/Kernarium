// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// The edges of the mode that keeps a guest running for something of its own:
// Picture in Picture (a window iOS shows). The order of every edge, the bound of
// the window's start, and what ends it are checked against the controller with
// an injected clock.

// MARK: Fakes

@MainActor
private final class Log {
    var calls: [String] = []
    /// The throttle and the vCPU raise in the order they were asked, with the
    /// quiesce that must come after the end of both.
    var lift: [String] = []
}

@MainActor
private final class KeptPauseFake: PauseEffects {
    let log: Log
    var flushDeadlines: [DispatchTime?] = []
    var pendingResume: (@MainActor () -> Void)?
    var resumesAtOnce = false
    /// What the write-back does to the clock while it waits.
    var onFlush: (@MainActor () -> Void)?

    init(_ log: Log) { self.log = log }

    func holdGuestGPU() { log.calls.append("hold") }
    func releaseGuestGPU() { log.calls.append("release") }
    func flushGuest(until deadline: DispatchTime?) {
        log.calls.append(deadline == nil ? "flush" : "flush-wait")
        flushDeadlines.append(deadline)
        onFlush?()
    }
    func quiesceGuest(reason: String, until deadline: DispatchTime?) {
        log.calls.append("quiesce(\(reason),\(deadline == nil ? "nowait" : "wait"))")
        log.lift.append("quiesce")
    }
    func settleHostForTermination(until deadline: DispatchTime?) {
        log.calls.append("settle-host(\(deadline == nil ? "nowait" : "wait"))")
    }
    func resumeGuest(finished: @escaping @MainActor () -> Void) {
        log.calls.append("resume")
        pendingResume = finished
        if resumesAtOnce { finished() }
    }
    func suspendGuestResident(reason: String, finished: @escaping @MainActor () -> Void) {
        log.calls.append("suspend(\(reason),resident)")
        finished()
    }
    func guestProcessorTime() async -> UInt64? { 5 }
}

@MainActor
private final class KeptMediaFake: MediaBackgroundEffects {
    let log: Log
    var display: Bool? = true
    var waitDeadlines: [DispatchTime] = []
    var armed: [TimeInterval] = []
    var ops: [AndroidMediaOp] = []

    init(_ log: Log) { self.log = log }

    func armGuestGPUHold(after seconds: TimeInterval) {
        armed.append(seconds)
        log.calls.append("arm-hold(\(seconds))")
    }
    func holdGuestGPUWhenIdle(quiet: TimeInterval) { log.calls.append("hold-when-idle(\(quiet))") }
    var guestDisplayActive: Bool? { display }
    func pressPowerKey() {
        log.calls.append("power-key")
        display = !(display ?? true)
    }
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool {
        log.calls.append("wait-display-off")
        waitDeadlines.append(deadline)
        return display == false
    }
    func setPageCacheTrimming(_ enabled: Bool) { log.calls.append("trim(\(enabled))") }
    func setBackgroundThrottle(_ enabled: Bool) {
        log.calls.append("throttle(\(enabled))")
        log.lift.append("throttle(\(enabled))")
    }
    func setBackgroundBoost(_ raised: Bool) { log.lift.append("boost(\(raised))") }
    func setMicrophoneClosed(_ closed: Bool) { log.calls.append(closed ? "mic(closed)" : "mic(open)") }
    func setAudioBackground(_ mode: AudioBackground) {
        log.calls.append("audio(\(["front", "paused", "media"][mode.rawValue]))")
    }
    /// Every word the output was told about the media session's pause.
    var mediaPausedWords: [Bool] = []
    func setMediaSessionPaused(_ paused: Bool) { mediaPausedWords.append(paused) }
    func stopPictureInPicture() { log.calls.append("stop-window") }
    func dispatchMedia(_ op: AndroidMediaOp, package: String) {
        ops.append(op)
        log.calls.append("dispatch(\(op.dispatchKeyword ?? "seek"))")
    }
}

@MainActor
private final class KeptHandle: PauseTimerHandle {
    var cancelled = false
    var fired = false
    var onCancel: (() -> Void)?
    func cancel() {
        guard !cancelled else { return }
        cancelled = true
        if !fired { onCancel?() }
    }
}

@MainActor
private final class KeptTimers: PauseTimers {
    private struct Entry {
        var due: Double
        var action: @MainActor () -> Void
        var handle: KeptHandle
    }
    let log: Log
    var now = 1_000.0
    private var entries: [Entry] = []

    init(_ log: Log) { self.log = log }

    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle {
        let handle = KeptHandle()
        entries.append(Entry(due: now + seconds, action: action, handle: handle))
        return handle
    }

    func keepScheduled(named name: String) -> any PauseTimerHandle {
        log.calls.append("task:\(name)")
        let handle = KeptHandle()
        handle.onCancel = { [log] in log.calls.append("task-end:\(name)") }
        return handle
    }

    var pending: Int { entries.filter { !$0.handle.cancelled }.count }

    func advance(by seconds: Double) {
        let target = now + seconds
        while let next = entries.filter({ !$0.handle.cancelled && $0.due <= target }).min(by: { $0.due < $1.due }) {
            now = max(now, next.due)
            entries.removeAll { $0.handle === next.handle }
            next.handle.fired = true
            next.action()
        }
        now = target
    }
}

@MainActor
private final class KeptSettings {
    var mode = BackgroundMode.pictureInPicture
    var window = BackgroundWindowState.possible
    /// What the system says of a call where the application returns: none
    /// connected unless a test says one is, or that it cannot say (nil).
    var callActive: Bool? = false
}

@MainActor
private struct Rig {
    let controller: PauseController
    let effects: KeptPauseFake
    let media: KeptMediaFake
    let timers: KeptTimers
    let marker: PauseMarker
    let log: Log
    let settings: KeptSettings
    let clock: GuestRunClock
    /// The marker's directory, removed when the rig goes.
    private let scratch: ScratchDirectory

    init(mode: BackgroundMode) throws {
        log = Log()
        effects = KeptPauseFake(log)
        media = KeptMediaFake(log)
        timers = KeptTimers(log)
        settings = KeptSettings()
        settings.mode = mode
        clock = GuestRunClock()
        scratch = try ScratchDirectory("andarium-pause-kept-")
        marker = PauseMarker(url: scratch.url.appendingPathComponent("pause.json"))
        let settings = settings
        let timers = timers
        controller = PauseController(
            effects: effects, marker: marker, runClock: clock, spaceWait: { _ in },
            media: MediaBackground(
                effects: media, timers: timers, mode: { settings.mode }, run: { MediaRunConditions() },
                window: { settings.window },
                callActive: { settings.callActive }, now: { timers.now }))
        controller.guestDidStart()
        // The start says its level (`MediaModelTests`): a flow is read from here.
        log.calls.removeAll()
    }

    var calls: [String] { log.calls }
    var markerArmed: Bool { FileManager.default.fileExists(atPath: marker.url.path) }
    var lift: [String] { log.lift }
    func clearCalls() {
        log.calls.removeAll()
        log.lift.removeAll()
    }

    /// Android plays something, as it may while the guest is kept.
    func play(_ session: MediaSession = musicSession()) {
        controller.mediaSessionDidChange(session)
        controller.audioEvent(.outputStarted)
    }

    static func pictureInPicture() throws -> Rig { try Rig(mode: .pictureInPicture) }
}

// MARK: Picture in Picture

@MainActor
struct PauseKeptWindowTests {
    @Test func theEdgeHoldsTheGPUWritesBackAndWaitsForTheWindow() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        // The microphone closes, the sink keeps the session, iOS has the
        // process held until it shows the window (and the wait for the window
        // starts), the GPU is held, and the storage is written back inside the
        // edge's budget. Android's screen stays on.
        #expect(rig.calls == ["mic(closed)", "audio(media)", "task:picture-in-picture", "hold", "flush-wait"])
        #expect(rig.controller.phase == .pictureInPicture)
        #expect(rig.controller.keepsGuestRunning)
        #expect(rig.markerArmed)
        #expect(!rig.clock.isPaused)
        #expect(rig.media.display == true)
        #expect(rig.media.armed.isEmpty)
        let flush = try #require(rig.effects.flushDeadlines.first ?? nil)
        #expect(flush > DispatchTime.now())
    }

    @Test func theWindowsStartReleasesTheGPUAndThrottlesTheGuest() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.windowDidStart()
        // iOS keeps the GPU and the process while the window is up.
        #expect(rig.calls == ["task-end:picture-in-picture", "release", "trim(true)", "throttle(true)"])
        #expect(rig.controller.phase == .pictureInPicture)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .pictureInPicture)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func aWindowThatIsUpAtTheEdgeNeedsNoWait() throws {
        let rig = try Rig.pictureInPicture()
        rig.settings.window = .active
        rig.controller.didEnterBackground()
        #expect(rig.calls == [
            "mic(closed)", "audio(media)", "hold", "flush-wait", "release", "trim(true)", "throttle(true)",
        ])
        #expect(rig.timers.pending == 0)
    }

    @Test func aWindowThatDoesNotShowPausesTheGuestWhenItsTimeIsUp() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.timers.advance(by: BackgroundMediaMachine.windowStartBudget - 0.5)
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .pictureInPicture)
        rig.timers.advance(by: 1)
        // The GPU is still held from the edge: no hold, no window to close.
        #expect(rig.calls == ["task-end:picture-in-picture", "audio(paused)", "quiesce(picture in picture did not start,wait)"])
        #expect(rig.controller.phase == .paused)
        #expect(rig.clock.isPaused)
        #expect(rig.timers.pending == 0)
    }

    @Test func theWaitForTheWindowCountsFromTheLeaveNotFromTheEndOfTheWriteBack() throws {
        let rig = try Rig.pictureInPicture()
        // The write-back takes two seconds of the edge's own budget.
        rig.effects.onFlush = { [timers = rig.timers] in timers.advance(by: 2) }
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.timers.advance(by: BackgroundMediaMachine.windowStartBudget - 2 - 0.5)
        #expect(rig.controller.phase == .pictureInPicture)
        rig.timers.advance(by: 1)
        // Three seconds after the leave, and not five.
        #expect(rig.calls.contains("quiesce(picture in picture did not start,wait)"))
        #expect(rig.controller.phase == .paused)
    }

    @Test func aWindowThatIosRefusesPausesTheGuestAtOnce() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.windowDidFailToStart()
        #expect(rig.calls == ["task-end:picture-in-picture", "audio(paused)", "quiesce(picture in picture did not start,wait)"])
        #expect(rig.controller.phase == .paused)
        // A start that arrives late changes nothing.
        rig.clearCalls()
        rig.controller.windowDidStart()
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .paused)
    }

    @Test func closingTheWindowPausesTheGuestAndHoldsTheGPUAgain() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.windowDidStop()
        // What ran the guest goes first, then the GPU is held again; the
        // window that closed is not closed a second time.
        #expect(rig.calls == ["throttle(false)", "trim(false)", "hold", "audio(paused)", "quiesce(picture in picture closed,wait)"])
        #expect(rig.controller.phase == .paused)
        #expect(rig.clock.isPaused)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .paused)
    }

    @Test func closingTheWindowInTheForegroundChangesNothing() throws {
        let rig = try Rig.pictureInPicture()
        rig.clearCalls()
        rig.controller.windowDidStop()
        rig.controller.windowDidStart()
        rig.controller.windowDidFailToStart()
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .foreground)
    }

    @Test func theReturnWhileTheWindowIsUpBringsTheGuestBackWithoutAGPURelease() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        // The window released the GPU already.
        #expect(rig.calls.prefix(3) == ["throttle(false)", "trim(false)", "audio(front)"])
        #expect(!rig.calls.contains("release"))
        #expect(rig.calls.suffix(1) == ["mic(open)"])
        #expect(rig.controller.phase == .foreground)
    }

    @Test func theReturnWhileTheWindowWaitsReleasesTheGPUAndEndsTheWait() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls.prefix(3) == ["task-end:picture-in-picture", "audio(front)", "release"])
        #expect(rig.controller.phase == .foreground)
        #expect(rig.timers.pending == 0)
        rig.timers.advance(by: 30)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func aWindowThatIsStillUpWhenTheApplicationIsActiveIsClosed() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.willEnterForeground()
        rig.clearCalls()
        rig.settings.window = .active
        rig.controller.didBecomeActive()
        #expect(rig.calls == ["stop-window"])
        // Nothing to close once it is gone.
        rig.clearCalls()
        rig.settings.window = .possible
        rig.controller.didBecomeActive()
        #expect(rig.calls.isEmpty)
    }

    @Test func noGraceEndsAGuestKeptForTheWindow() throws {
        let rig = try Rig.pictureInPicture()
        // Nothing plays, now or later.
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.timers.advance(by: 600)
        #expect(rig.controller.phase == .pictureInPicture)
        // Media that plays and stops changes nothing either.
        rig.play()
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 600)
        #expect(rig.controller.phase == .pictureInPicture)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func mediaThatPlaysDoesNotChangeTheEdgeOfTheWindow() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        #expect(rig.calls.contains("task:picture-in-picture"))
        #expect(!rig.calls.contains("task:media-grace"))
        #expect(!rig.calls.contains("power-key"))
        #expect(rig.controller.phase == .pictureInPicture)
    }

    /// A game's silence in the window: the output stays in the media mode and
    /// is told nothing, so its silence is never a rest.
    @Test func aGameInTheWindowIsNeverToldThatAMediaSessionIsPaused() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.audioEvent(.outputStarted)
        rig.controller.audioEvent(.silence)
        rig.timers.advance(by: 120)
        #expect(rig.calls.contains("audio(media)"))
        #expect(rig.media.mediaPausedWords.isEmpty)
    }

    /// A Picture in Picture window passes the output through exactly as it
    /// did before the rest existed: the guest's own answer that it paused
    /// tells the output nothing there.
    @Test func aPausedSessionInTheWindowIsToldNothing() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.remoteCommand(.pause)
        #expect(rig.media.mediaPausedWords.isEmpty)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 30)
        #expect(rig.media.mediaPausedWords.isEmpty)
    }

    @Test func aCommandReachesAndroidWhileTheWindowIsKept() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.remoteCommand(.pause)
        #expect(rig.calls == ["dispatch(pause)"])
        #expect(rig.controller.phase == .pictureInPicture)
    }

    @Test func aCallPausesTheGuestKeptForTheWindow() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.calls.first == "dispatch(pause)")
        #expect(rig.calls.contains("hold"))
        #expect(rig.calls.contains("stop-window"))
        #expect(rig.calls.contains("quiesce(interruption,wait)"))
        #expect(rig.calls.contains("task:media-quiesce"))
        #expect(rig.controller.phase == .paused)
        #expect(rig.clock.isPaused)
    }

    @Test func aRouteLostPausesTheGuestKeptForTheWindow() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.audioEvent(.routeLost)
        #expect(rig.calls.first == "dispatch(pause)")
        // Android has its time to obey; then the host pauses the guest.
        #expect(rig.controller.phase == .pictureInPicture)
        rig.timers.advance(by: BackgroundMediaMachine.pauseDeadline + 0.5)
        #expect(rig.calls.contains("quiesce(pause not obeyed,wait)"))
        #expect(rig.calls.contains("stop-window"))
        #expect(rig.controller.phase == .paused)
    }

    @Test func aSpacePauseEndsTheKeepAndClosesTheWindow() async throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        #expect(rig.controller.beginSpacePause())
        #expect(rig.calls == ["throttle(false)", "trim(false)", "hold", "stop-window", "audio(paused)"])
        #expect(rig.controller.phase == .paused)
        #expect(rig.clock.isPaused)
        let outcome = await rig.controller.settleSpacePause()
        #expect(outcome == .held)
        rig.timers.advance(by: 120)
        #expect(!rig.calls.contains { $0.hasPrefix("quiesce") })
        // A window that comes after it changes nothing.
        rig.clearCalls()
        rig.controller.windowDidStart()
        #expect(rig.calls.isEmpty)
    }

    @Test func terminationWritesTheKeptGuestBackUnthrottledAndEndsTheWait() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.willTerminate()
        #expect(rig.calls == ["quiesce(terminating,wait)", "task-end:picture-in-picture"])
        #expect(rig.timers.pending == 0)

        let up = try Rig.pictureInPicture()
        up.controller.didEnterBackground()
        up.controller.windowDidStart()
        up.clearCalls()
        up.controller.willTerminate()
        #expect(up.calls == ["throttle(false)", "trim(false)", "quiesce(terminating,wait)"])
    }

    @Test func aModeThatAppliesWithoutAWindowPausesTheGuestAtTheEdge() throws {
        let rig = try Rig.pictureInPicture()
        rig.settings.window = .none
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(!rig.calls.contains("task:picture-in-picture"))
        #expect(rig.calls.contains("hold"))
        #expect(rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func aChangeOfModeAppliesAtTheNextEdgeAndNotBefore() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        // Chosen while the guest is kept: nothing happens now.
        rig.clearCalls()
        rig.settings.mode = .pause
        rig.timers.advance(by: 120)
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .pictureInPicture)
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.clearCalls()
        // The next edge reads it.
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(!rig.calls.contains("task:picture-in-picture"))
    }

    @Test func theMicrophoneStaysClosedWhileTheGuestIsKept() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        #expect(rig.calls.first == "mic(closed)")
        #expect(!rig.calls.contains("mic(open)"))
    }

    @Test func aRestartedGuestKeepsTheWindowsMeasures() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.guestDidRestart()
        #expect(rig.calls.contains("trim(true)"))
        #expect(rig.calls.contains("throttle(true)"))
        #expect(rig.calls.contains("mic(closed)"))
        #expect(rig.controller.phase == .pictureInPicture)
    }

    @Test func aWindowDoesNotCarryOverToAGuestThatEnded() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.guestDidEnd()
        rig.clearCalls()
        rig.controller.windowDidStop()
        rig.controller.windowDidFailToStart()
        #expect(rig.calls.isEmpty)
        #expect(!rig.controller.keepsGuestRunning)
    }
}

// MARK: The vCPUs' background priority follows the sound

/// A guest kept for its window is throttled while nothing is heard: the silent
/// window keeps the policy it always had, and a guest that plays in the window
/// runs at full speed, which the sound path's 20 ms of slack needs.
@MainActor
struct PauseKeptThrottleTests {
    @Test func aSilentWindowIsThrottledAsItAlwaysWas() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        #expect(rig.calls.suffix(2) == ["trim(true)", "throttle(true)"])
        #expect(rig.controller.isThrottled)
    }

    @Test func aWindowThatPlaysRunsAtFullSpeed() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.windowDidStart()
        #expect(rig.calls == ["task-end:picture-in-picture", "release", "trim(true)"])
        #expect(!rig.controller.isThrottled)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .pictureInPicture)
        #expect(!rig.calls.contains { $0.hasPrefix("throttle") })
    }

    @Test func aWindowThatIsUpAtTheEdgeAndPlaysNeedsNoThrottle() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.settings.window = .active
        rig.controller.didEnterBackground()
        #expect(rig.calls == ["mic(closed)", "audio(media)", "hold", "flush-wait", "release", "trim(true)"])
        #expect(!rig.controller.isThrottled)
    }

    @Test func aWindowThatIsUpAtTheEdgeReturnsTheThrottleWhenTheSoundWindowEndsWhateverTheWriteBackTook() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.audioEvent(.outputStopped)
        rig.timers.advance(by: 0.5)
        rig.settings.window = .active
        // The write-back at the edge waits two seconds for the guest's storage.
        let timers = rig.timers
        rig.effects.onFlush = { timers.advance(by: 2) }
        rig.controller.didEnterBackground()
        #expect(!rig.controller.isThrottled)
        rig.clearCalls()
        // The sound stopped 2.5 s ago: its window has 0.5 s to run, and the
        // throttle returns then, not 3 s after the edge's work was done.
        rig.timers.advance(by: 0.4)
        #expect(rig.calls.isEmpty)
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["throttle(true)"])
        #expect(rig.controller.isThrottled)
        #expect(rig.timers.pending == 0)
    }

    @Test func soundThatStartsInASilentWindowLiftsTheThrottleAndItsEndReturnsIt() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.audioEvent(.outputStarted)
        #expect(rig.calls == ["throttle(false)"])
        rig.controller.audioEvent(.outputStopped)
        // The sound window of the stream that stopped is the hold: the throttle
        // returns when it has run out, with no input to say so.
        rig.timers.advance(by: OutputState.stopWindow - 0.1)
        #expect(rig.calls == ["throttle(false)"])
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["throttle(false)", "throttle(true)"])
        #expect(rig.controller.isThrottled)
        #expect(rig.timers.pending == 0)
    }

    @Test func aGapThatTheWindowCoversFlapsNothingInAWindow() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        for _ in 0..<5 {
            rig.controller.audioEvent(.outputStopped)
            rig.timers.advance(by: OutputState.stopWindow - 0.5)
            rig.controller.audioEvent(.outputStarted)
            rig.timers.advance(by: 10)
        }
        #expect(rig.calls.isEmpty)
        #expect(!rig.controller.isThrottled)
    }

    @Test func silenceThrottlesAWindowAndSoundLiftsIt() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.audioEvent(.silence)
        #expect(rig.calls == ["throttle(true)"])
        rig.controller.audioEvent(.sound)
        #expect(rig.calls == ["throttle(true)", "throttle(false)"])
    }

    @Test func aWindowThatPlaysIsRestoredWithNothingToUndo() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls.prefix(2) == ["trim(false)", "audio(front)"])
        #expect(!rig.calls.contains("throttle(false)"))
        let closed = try Rig.pictureInPicture()
        closed.play()
        closed.controller.didEnterBackground()
        closed.controller.windowDidStart()
        closed.clearCalls()
        closed.controller.windowDidStop()
        #expect(closed.calls == ["trim(false)", "hold", "audio(paused)", "quiesce(picture in picture closed,wait)"])
    }

    @Test func theGuestsRecoveryFromAnUnderrunFlapsNothingInAWindow() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        for _ in 0..<4 {
            rig.controller.audioEvent(.outputStopped)
            rig.controller.audioEvent(.outputReleased)
            rig.timers.advance(by: 0.01)
            #expect(!rig.controller.isThrottled)
            rig.controller.audioEvent(.outputStarted)
            rig.timers.advance(by: 5)
        }
        #expect(rig.calls.isEmpty)
    }

    @Test func aStandbyThrottlesAWindowOneSoundWindowAfterItsRelease() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: OutputState.stopWindow - 0.1)
        #expect(rig.calls.isEmpty)
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    // MARK: A resume in the window

    /// A window that plays, then the person pauses: after the sound window
    /// the vCPUs are throttled and nothing plays.
    private func pausedWindow() throws -> Rig {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: OutputState.stopWindow + 0.2)
        #expect(rig.controller.isThrottled)
        rig.clearCalls()
        return rig
    }

    @Test func aSessionTheReaderReportsPlayingLiftsAWindowsThrottleBeforeTheOutputStarts() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["throttle(false)"])
        #expect(!rig.controller.isThrottled)
        // The output starts: its own sound window is the hold from here on.
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 60)
        #expect(rig.calls == ["throttle(false)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func theLiftEndsWithTheBoundWhenNoOutputStarts() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound - 0.1)
        #expect(rig.calls == ["throttle(false)"])
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["throttle(false)", "throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aSessionThatStopsPlayingBeforeTheOutputStartsEndsTheLift() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.calls == ["throttle(false)", "throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aSessionThatPlaysOnSilentlyLiftsNothingWhenItIsReadAgain() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.2)
        rig.clearCalls()
        // The reader tells the host's session every few seconds.
        for round in 0..<3 {
            rig.controller.mediaSessionDidChange(musicSession(title: "Tone \(round)"))
            rig.timers.advance(by: 10)
        }
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.isThrottled)
    }

    @Test func aSessionThatWaitsLiftsNothingUntilItPlays() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.buffering))
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.isThrottled)
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["throttle(false)"])
    }

    @Test func aSessionThatPlaysNoMediaLiftsNothing() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession(usage: 2))
        rig.controller.mediaSessionDidChange(musicSession(playbackType: 2))
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.isThrottled)
    }

    @Test func aSessionReportedBeforeTheWindowIsUpHoldsNothingBack() throws {
        // Until the window shows there is no throttle to lift, and the window
        // that then starts is throttled while its output has started nothing.
        let rig = try Rig.pictureInPicture()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .pictureInPicture)
        rig.clearCalls()
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(!rig.calls.contains { $0.hasPrefix("throttle") })
        rig.controller.windowDidStart()
        #expect(rig.controller.isThrottled)
    }

    /// A window whose guest's stream stopped and was released at the moment
    /// the clock stands at: its sound window runs for `stopWindow` more.
    private func stoppedWindow() throws -> Rig {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.clearCalls()
        return rig
    }

    @Test func aSoundAnnouncedInsideThePreviousStreamsStopWindowIsAwaitedPastIt() throws {
        // The reader says it plays while the stop window of the stream before
        // still stands, and the output starts after the window has ended: the
        // vCPUs are not throttled in between.
        let rig = try stoppedWindow()
        rig.timers.advance(by: OutputState.stopWindow - 0.1)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: 0.35)
        #expect(!rig.calls.contains("throttle(true)"))
        #expect(!rig.controller.isThrottled)
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 30)
        #expect(rig.calls.isEmpty)
        #expect(!rig.controller.isThrottled)
    }

    @Test func aSoundThatNeverStartsAfterItsStopWindowIsThrottledAtTheBound() throws {
        let rig = try stoppedWindow()
        rig.timers.advance(by: OutputState.stopWindow - 0.1)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.1)
        #expect(rig.calls == ["throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aPlayingEdgeOfAStreamThatRunsLiftsNothing() throws {
        // A running stream that played 60 s of digital silence: the output's
        // own word is that nothing sounds, and a reading that says the session
        // plays is no sound due that it has not started.
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.audioEvent(.silence)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(rig.controller.isThrottled)
        rig.clearCalls()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: 10)
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.isThrottled)
    }

    @Test func aSessionThatFlapsBetweenWaitingAndPlayingIsLiftedForTheBoundInAll() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["throttle(false)"])
        // A flap inside the bound goes on with the same lift.
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound - 0.5)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.buffering))
        rig.timers.advance(by: 0.3)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: 0.4)
        #expect(rig.controller.isThrottled)
        rig.clearCalls()
        // Past it, no flap lifts again, whatever the pace: one lift in all.
        for _ in 0..<10 {
            rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.buffering))
            rig.timers.advance(by: 1.5)
            rig.controller.mediaSessionDidChange(musicSession())
            rig.timers.advance(by: 1.5)
        }
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.isThrottled)
        #expect(rig.timers.pending == 0)
    }

    @Test func aLiftThatEndedAtItsBoundIsNotGivenAgainUntilAnOutputStarted() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.1)
        #expect(rig.calls == ["throttle(false)", "throttle(true)"])
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: 1)
        #expect(rig.calls == ["throttle(false)", "throttle(true)"])
        // An output that started is the next sound's own: its window runs out,
        // and the reader's next announcement lifts again.
        rig.controller.audioEvent(.outputStarted)
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: OutputState.stopWindow + 0.2)
        #expect(rig.controller.isThrottled)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        rig.clearCalls()
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["throttle(false)"])
    }

    // MARK: A Play of the person in a window

    @Test func aPlayInAWindowLiftsTheThrottleForTheBound() throws {
        let rig = try pausedWindow()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        #expect(!rig.controller.isThrottled)
        // No output starts: the lift ends at its bound and the throttle returns.
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound - 0.1)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        rig.timers.advance(by: 0.2)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aPlayLiftsAgainWhenTheReadersLiftWasSpent() throws {
        let rig = try pausedWindow()
        rig.controller.mediaSessionDidChange(musicSession())
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.1)
        #expect(rig.calls == ["throttle(false)", "throttle(true)"])
        // The person's Play always has a fresh bound.
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["throttle(false)", "throttle(true)", "dispatch(play)", "throttle(false)"])
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.1)
        #expect(rig.calls.suffix(2) == ["throttle(false)", "throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aRestartEndsAPlaysLift() throws {
        let rig = try pausedWindow()
        rig.controller.remoteCommand(.play)
        rig.timers.advance(by: 0.5)
        rig.clearCalls()
        rig.controller.guestDidRestart()
        // The new kernel has nothing of the old one's lift.
        #expect(rig.controller.isThrottled)
        #expect(rig.calls.contains("throttle(true)"))
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound)
        #expect(rig.controller.isThrottled)
    }

    @Test func anOutputThatStartsInAPlaysLiftFlapsNothing() throws {
        let rig = try pausedWindow()
        rig.controller.remoteCommand(.play)
        rig.timers.advance(by: 1)
        rig.controller.mediaSessionDidChange(musicSession())
        rig.controller.audioEvent(.outputStarted)
        rig.timers.advance(by: 60)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aReportInAPlaysLiftDoesNotEndItNorSpendTheReadersLift() throws {
        let rig = try pausedWindow()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        // The command settles: Android says buffering, then paused, inside the
        // lift, as a streaming resume does before it plays.
        rig.timers.advance(by: 0.2)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.buffering))
        rig.timers.advance(by: 0.8)
        rig.controller.mediaSessionDidChange(musicSession(state: AndroidPlayback.paused))
        #expect(!rig.controller.isThrottled)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)"])
        // The Play's own lift ends at its bound.
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound - 1.0 + 0.1)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "throttle(true)"])
        // Playing after it is the reader's report, and has the reader's one lift.
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "throttle(true)", "throttle(false)"])
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.1)
        #expect(rig.calls.suffix(2) == ["throttle(false)", "throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aPlayWithNoOutputStartDoesNotSpendTheReadersLift() throws {
        let rig = try pausedWindow()
        rig.controller.remoteCommand(.play)
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.1)
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "throttle(true)"])
        // A tap inside Android's own screen: the session plays, and the
        // reader's allowance is whole.
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.calls == ["dispatch(play)", "throttle(false)", "throttle(true)", "throttle(false)"])
        rig.timers.advance(by: BackgroundMediaMachine.soundExpectedBound + 0.1)
        #expect(rig.calls.suffix(2) == ["throttle(false)", "throttle(true)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aPlayOnAnOutputThatRunsAndSoundsArmsNothing() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        #expect(rig.calls == ["dispatch(play)"])
        #expect(rig.timers.pending == 0)
    }

    @Test func aPauseASkipAndAPlayTheSessionDoesNotOfferLiftNothingInAWindow() throws {
        let rig = try pausedWindow()
        rig.controller.remoteCommand(.pause)
        rig.controller.remoteCommand(.nextTrack)
        #expect(!rig.calls.contains("throttle(false)"))
        #expect(rig.controller.isThrottled)
        let refused = try Rig.pictureInPicture()
        refused.play()
        refused.controller.didEnterBackground()
        refused.controller.windowDidStart()
        refused.controller.mediaSessionDidChange(
            musicSession(state: AndroidPlayback.paused, actions: [.pause, .skipToNext]))
        refused.controller.audioEvent(.outputStopped)
        refused.controller.audioEvent(.outputReleased)
        refused.timers.advance(by: OutputState.stopWindow + 0.2)
        #expect(refused.controller.isThrottled)
        refused.clearCalls()
        refused.controller.remoteCommand(.play)
        #expect(refused.calls.isEmpty)
        #expect(refused.controller.isThrottled)
    }

    @Test func aWindowWhoseGuestRestartedIsAskedAgainWhateverTheOldKernelWas() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.audioEvent(.outputStarted)
        #expect(!rig.controller.isThrottled)
        rig.clearCalls()
        rig.controller.guestDidRestart()
        // Nothing plays in the new kernel yet.
        #expect(rig.calls.contains("throttle(true)"))
        #expect(rig.controller.isThrottled)
    }
}

// MARK: What stands across an edge

/// A call that has not ended, and a Pause that Android has not obeyed, stand
/// at the next edge: the guest is not kept for a window into them.
@MainActor
struct PauseKeptStandingTests {
    private func assertPausedAtTheEdge(_ rig: Rig, _ comment: Comment? = nil) {
        #expect(rig.controller.phase == .paused, comment)
        #expect(!rig.controller.keepsGuestRunning, comment)
        #expect(rig.calls.contains("hold"), comment)
        #expect(rig.calls.contains { $0.hasPrefix("quiesce") }, comment)
        #expect(!rig.calls.contains("task:picture-in-picture"), comment)
        #expect(!rig.calls.contains("power-key"), comment)
    }

    @Test func aCallThatBeganInFrontStandsAtTheNextEdgeWhetherOrNotAndroidObeyedThePause() throws {
        // Android obeys the Pause the host asks when the call begins.
        let obeyed = try Rig.pictureInPicture()
        obeyed.play()
        obeyed.settings.callActive = true
        obeyed.controller.audioEvent(.interruptionBegan)
        #expect(obeyed.calls.contains("dispatch(pause)"))
        obeyed.controller.mediaSessionDidChange(musicSession(state: 2))
        obeyed.controller.audioEvent(.outputStopped)
        obeyed.clearCalls()
        obeyed.controller.didEnterBackground()
        assertPausedAtTheEdge(obeyed, "after the Pause was obeyed")

        // Nothing plays: the call is all there is.
        let silent = try Rig.pictureInPicture()
        silent.settings.callActive = true
        silent.controller.audioEvent(.interruptionBegan)
        silent.clearCalls()
        silent.controller.didEnterBackground()
        assertPausedAtTheEdge(silent, "with nothing playing")
    }

    @Test func aCallThatEndedBeforeTheEdgeKeepsNothingFromIt() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.audioEvent(.interruptionEnded(shouldResume: false))
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning)
    }

    @Test func aCallThatBeganBeforeTheReturnIsNotHeldAgainstALaterLeave() throws {
        // iOS tells a suspended application nothing of the call's end: what
        // stood before the return does not stand after it.
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.audioEvent(.interruptionBegan)
        #expect(rig.controller.phase == .paused)
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning)
    }

    @Test func aCallThatIsStillConnectedAtTheReturnStandsAtTheNextLeaveWithNothingPlaying() throws {
        // The call began in front, the person left (blocked, as it must be) and
        // returned while it was still connected; nothing of Android's plays.
        // Another window is asked for, and the person leaves again.
        let rig = try Rig.pictureInPicture()
        rig.settings.callActive = true
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused, "at the first leave")
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.settings.window = .possible
        rig.clearCalls()
        rig.controller.didEnterBackground()
        assertPausedAtTheEdge(rig, "at the second leave, the call still connected")
        // The interruption's own end, and the system's answer with it, is what
        // ends it.
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: false))
        rig.settings.callActive = false
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning, "after the call ended")
    }

    // The system's answer is asked at every input and never remembered: no
    // order of return, change of mode or stream start keeps a guest running
    // while a call is connected, and a call that is over is not held against
    // a leave.

    @Test func aStreamThatStartsDuringACallIsNotKeptAtTheNextLeaveInTheMediaMode() throws {
        // The call begins in front and Android obeys the Pause; the first leave
        // pauses the guest, and the person returns while the call is connected.
        // A player starts a fresh stream (a muted one still reports a start),
        // and the person leaves again.
        let rig = try Rig(mode: .media)
        rig.play()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused, "at the first leave")
        rig.settings.callActive = true
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.play()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused, "at the second leave, the call still connected")
        #expect(!rig.controller.keepsGuestRunning)
        #expect(rig.calls.contains { $0.hasPrefix("quiesce") })
    }

    @Test func aCallAnsweredWhileAwayIsNotKeptForAWindowChosenOnTheReturn() throws {
        // Paused at the leave in the Pause mode with nothing playing, the guest
        // is away when a call is answered: no interruption is ever delivered,
        // so only the system knows. The person returns, chooses Picture in
        // Picture and leaves with a window available.
        let rig = try Rig(mode: .pause)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused, "at the first leave")
        rig.settings.callActive = true
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.settings.mode = .pictureInPicture
        rig.controller.backgroundModeChanged()
        rig.settings.window = .possible
        rig.clearCalls()
        rig.controller.didEnterBackground()
        assertPausedAtTheEdge(rig, "at the leave under Picture in Picture, the call connected")
        // The call ends away, which starts nothing; in front the next leave
        // is admitted as any other.
        rig.settings.callActive = false
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        #expect(rig.controller.phase == .paused, "a call that ended away starts nothing")
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning, "after the call ended")
    }

    @Test func aCallThatEndedInFrontIsNotHeldAgainstALaterLeave() throws {
        let rig = try Rig(mode: .pause)
        rig.controller.didEnterBackground()
        rig.settings.callActive = true
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.settings.mode = .pictureInPicture
        rig.controller.backgroundModeChanged()
        // It was over before the person left: the system says so now.
        rig.settings.callActive = false
        rig.settings.window = .possible
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning)
    }

    @Test func aCallThatConnectsWhileAGuestIsKeptPausesItAtTheNextInput() throws {
        // Kept for the window, and then for the media: a call that takes no
        // audio session says nothing to the application but the system's answer.
        for mode in [BackgroundMode.pictureInPicture, .media] {
            let rig = try Rig(mode: mode)
            rig.play()
            rig.controller.didEnterBackground()
            if mode == .pictureInPicture { rig.controller.windowDidStart() }
            #expect(rig.controller.keepsGuestRunning, "\(mode) before the call")
            rig.settings.callActive = true
            rig.clearCalls()
            rig.controller.mediaSessionDidChange(musicSession())
            #expect(rig.controller.phase == .paused, "\(mode) with the call connected")
            #expect(!rig.controller.keepsGuestRunning, "\(mode)")
            #expect(rig.calls.contains { $0.hasPrefix("quiesce") }, "\(mode)")
            // The call ends away: nothing starts.
            rig.settings.callActive = false
            rig.controller.mediaSessionDidChange(musicSession())
            #expect(rig.controller.phase == .paused, "\(mode) after the call ended away")
        }
    }

    @Test func aCallThatTakesNoAudioSessionPausesTheWindowTheMomentItBegins() throws {
        // A silent guest, its window up, and no media reader: nothing of the
        // call reaches the policy but the system's own list of calls.
        let rig = try Rig.pictureInPicture()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        #expect(rig.controller.phase == .pictureInPicture)
        rig.settings.callActive = true
        rig.clearCalls()
        rig.controller.callStateChanged()
        #expect(rig.controller.phase == .paused, "when the call begins")
        #expect(!rig.controller.keepsGuestRunning)
        #expect(rig.calls.contains("stop-window"))
        #expect(rig.calls.contains { $0.hasPrefix("quiesce") })
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .paused, "through the call")
        // The call ends away, and nothing starts.
        rig.settings.callActive = false
        rig.controller.callStateChanged()
        #expect(rig.controller.phase == .paused, "a call that ended away starts nothing")
    }

    @Test func aCallThatTakesNoAudioSessionPausesAStreamKeptForTheMediaTheMomentItBegins() throws {
        let rig = try Rig(mode: .media)
        rig.play()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning, "before the call")
        rig.settings.callActive = true
        rig.clearCalls()
        rig.controller.callStateChanged()
        #expect(rig.controller.phase == .paused, "when the call begins")
        #expect(rig.calls.contains { $0.hasPrefix("quiesce") })
        rig.settings.callActive = false
        rig.controller.callStateChanged()
        #expect(rig.controller.phase == .paused, "a call that ended away starts nothing")
    }

    @Test func aCallChangeWithNoCallToHoldAgainstChangesNothing() throws {
        // The list changes in front, or while the guest is kept and no call is
        // connected (one ended, another app's call was declined).
        let rig = try Rig.pictureInPicture()
        rig.controller.callStateChanged()
        #expect(rig.controller.phase == .foreground)
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        rig.controller.callStateChanged()
        #expect(rig.controller.phase == .pictureInPicture)
        #expect(rig.calls.isEmpty)
    }

    @Test func aStreamStartedAfterACallThatEndedInFrontIsKeptWhateverTheAudioSessionSaid() throws {
        // The call interrupts the application while nothing plays; the first
        // leave pauses the guest, and the person returns during the call. The
        // call ends in front, and the audio session never says so (iOS does
        // not promise the end). A fresh stream starts and the person leaves.
        let rig = try Rig(mode: .media)
        rig.settings.callActive = true
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused, "at the first leave")
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.settings.callActive = false
        rig.play()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning, "the system says no call is connected")
    }

    @Test func aStreamStartedAfterACallTheSystemCannotBeAskedAboutWaitsForTheInterruptionsEnd() throws {
        // Where the system cannot be asked (the Simulator, an iPad application
        // on a Mac) the interruption stands until its own end: a guest is not
        // kept while the audio session says a call may be going on.
        let rig = try Rig(mode: .media)
        rig.settings.callActive = nil
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.didEnterBackground()
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.play()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused, "the end was never delivered")
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.controller.audioEvent(.interruptionEnded(shouldResume: false))
        rig.play()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning, "after the interruption's own end")
    }

    @Test func aSystemThatCannotBeAskedAboutCallsChangesNothing() throws {
        let rig = try Rig.pictureInPicture()
        rig.settings.callActive = nil
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.mediaSessionDidChange(musicSession())
        #expect(rig.controller.keepsGuestRunning)
    }

    @Test func aCallTheSystemSaysIsOverAtTheReturnStandsNoLonger() throws {
        // iOS told a suspended application nothing of the call's end: the
        // system's own answer, where the application returns, ends it.
        let rig = try Rig.pictureInPicture()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.didEnterBackground()
        rig.settings.callActive = false
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning)
    }

    @Test func aCallTheSystemCannotBeAskedAboutIsNotEndedByTheReturn() throws {
        let rig = try Rig.pictureInPicture()
        rig.controller.audioEvent(.interruptionBegan)
        rig.controller.didEnterBackground()
        rig.settings.callActive = nil
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        assertPausedAtTheEdge(rig)
    }

    @Test func aPauseThatAndroidIgnoredStandsAcrossAReturnAndASecondLeaveWithinTheDeadline() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        // Headphones come out: the host asks, and Android has eight seconds.
        rig.controller.audioEvent(.routeLost)
        #expect(rig.calls.contains("dispatch(pause)"))
        #expect(rig.controller.keepsGuestRunning)
        rig.timers.advance(by: 2)
        // The person returns, and leaves again before they are up. The
        // session still plays: the keep is not admitted.
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.timers.advance(by: 1)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        assertPausedAtTheEdge(rig)
        rig.timers.advance(by: 600)
        #expect(rig.controller.phase == .paused)
    }

    @Test func aPauseThatAndroidObeyedIsNotHeldAgainstTheSecondLeave() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.controller.audioEvent(.routeLost)
        rig.controller.mediaSessionDidChange(musicSession(state: 2))
        rig.controller.audioEvent(.outputStopped)
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        rig.clearCalls()
        rig.controller.didEnterBackground()
        #expect(rig.controller.keepsGuestRunning)
    }

    @Test func aRouteLostThatNothingCouldEndStandsAtTheNextEdge() throws {
        // A session that offers neither a Pause nor a Stop: the loss is carried.
        let rig = try Rig.pictureInPicture()
        rig.play(musicSession(actions: []))
        rig.controller.audioEvent(.routeLost)
        rig.clearCalls()
        rig.controller.didEnterBackground()
        assertPausedAtTheEdge(rig)
    }
}

/// Only the media mode wakes a guest paused behind the edge for a Play from the
/// Lock Screen: Picture in Picture keeps a guest for a window of its own, and a
/// guest it did not keep stays paused.
@MainActor
struct PauseKeptRemotePlayTests {
    @Test func aLockScreenPlayDoesNotWakeAGuestPausedInPictureInPicture() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        // No window at the edge: the guest is paused, and the
        // card of the session that played is still kept.
        rig.settings.window = .none
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        #expect(rig.controller.mediaState.cardIsKept(at: rig.timers.now))
        rig.clearCalls()
        rig.controller.remoteCommand(.play)
        rig.controller.remoteCommand(.togglePlayPause)
        // Only the media mode wakes a paused guest for a Play: here nothing
        // is resumed, nothing is asked of Android, and the guest stays paused.
        #expect(rig.calls.isEmpty, "\(rig.calls)")
        #expect(rig.controller.phase == .paused)
        #expect(rig.effects.pendingResume == nil)
    }
}

// MARK: A bounded walk

/// A small generator with a fixed sequence for a seed.
private struct Walker {
    var state: UInt64
    init(seed: UInt64) { state = seed &+ 0x9E37_79B9_7F4A_7C15 }
    mutating func next() -> UInt64 {
        state = state &+ 0x9E37_79B9_7F4A_7C15
        var z = state
        z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
        z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
        return z ^ (z >> 31)
    }
    mutating func below(_ bound: Int) -> Int { Int(next() % UInt64(bound)) }
}

@MainActor
struct PauseKeptWalkTests {
    private enum Step: String, CaseIterable {
        case leave, back, resumeReturns, windowStart, windowFail, windowStop, becomeActive
        case wait1, wait4, wait15, play, stopPlaying, callBegins, callEnds, routeLost, restart
        case modePause, modeWindow, windowAppears, windowGoes
    }

    private static func apply(_ step: Step, _ rig: Rig) {
        let controller = rig.controller
        switch step {
        case .leave: controller.didEnterBackground()
        case .back: controller.willEnterForeground()
        case .resumeReturns:
            if let finished = rig.effects.pendingResume {
                rig.effects.pendingResume = nil
                finished()
            }
        case .windowStart: controller.windowDidStart()
        case .windowFail: controller.windowDidFailToStart()
        case .windowStop: controller.windowDidStop()
        case .becomeActive: controller.didBecomeActive()
        case .wait1: rig.timers.advance(by: 1)
        case .wait4: rig.timers.advance(by: 4)
        case .wait15: rig.timers.advance(by: 15)
        case .play: rig.play()
        case .stopPlaying: controller.audioEvent(.outputStopped)
        case .callBegins:
            rig.settings.callActive = true
            controller.audioEvent(.interruptionBegan)
        case .callEnds:
            rig.settings.callActive = false
            controller.audioEvent(.interruptionEnded(shouldResume: true))
        case .routeLost: controller.audioEvent(.routeLost)
        case .restart: controller.guestDidRestart()
        case .modePause: rig.settings.mode = .pause
        case .modeWindow: rig.settings.mode = .pictureInPicture
        case .windowAppears: rig.settings.window = .possible
        case .windowGoes: rig.settings.window = .none
        }
    }

    /// What the log says is held and is open after the calls so far.
    private static func ledger(_ calls: [String]) -> (held: Int, tasks: [String: Int]) {
        var held = 0
        var tasks: [String: Int] = [:]
        for call in calls {
            if call == "hold" { held += 1 }
            if call == "release" { held -= 1 }
            if call.hasPrefix("task:") { tasks[String(call.dropFirst(5)), default: 0] += 1 }
            if call.hasPrefix("task-end:") { tasks[String(call.dropFirst(9)), default: 0] -= 1 }
        }
        return (held, tasks)
    }

    private static func run(seed: UInt64, kept: inout Int) throws -> String? {
        var walker = Walker(seed: seed)
        let rig = try Rig.pictureInPicture()
        let steps = Step.allCases
        var trace: [Step] = []
        func fail(_ message: String) -> String { "seed \(seed): \(message) after \(trace.map(\.rawValue))" }
        for _ in 0..<(8 + walker.below(10)) {
            let step = steps[walker.below(steps.count)]
            trace.append(step)
            apply(step, rig)
            if rig.controller.keepsGuestRunning { kept += 1 }
            let (held, tasks) = ledger(rig.calls)
            if !(0...1).contains(held) { return fail("the GPU is held \(held) times") }
            for (name, open) in tasks where !(0...1).contains(open) { return fail("\(open) open tasks of \(name)") }
            if rig.controller.phase == .foreground, rig.effects.pendingResume == nil, held != 0 {
                return fail("the guest is in front with the GPU held")
            }
            if rig.controller.keepsGuestRunning, rig.effects.pendingResume == nil, rig.clock.isPaused { return fail("a kept guest with its clock stopped") }
            if rig.controller.phase == .paused, !rig.clock.isPaused, rig.effects.pendingResume == nil, !rig.controller.guestIsAwake {
                return fail("a paused guest with its clock running")
            }
        }
        // However it ended, the return brings the guest back clean.
        apply(.back, rig)
        apply(.resumeReturns, rig)
        rig.timers.advance(by: 60)
        let (held, tasks) = ledger(rig.calls)
        if held != 0 { return fail("the GPU is held \(held) times at the end") }
        for (name, open) in tasks where open != 0 { return fail("\(open) open tasks of \(name) at the end") }
        if rig.controller.phase != .foreground { return fail("the guest is not in front at the end") }
        if rig.timers.pending != 0 { return fail("\(rig.timers.pending) timers pending at the end") }
        return nil
    }

    @Test func theFixedSeedsHoldTheGPUTheTasksAndTheReturn() throws {
        var failures: [String] = []
        var kept = 0
        for seed in 0..<1_500 {
            if let message = try Self.run(seed: UInt64(seed), kept: &kept) { failures.append(message) }
            if failures.count >= 5 { break }
        }
        #expect(failures.isEmpty, "\(failures.joined(separator: "\n"))")
        // The walks reach the kept states often enough to mean something.
        #expect(kept > 1_000)
    }
}

// MARK: The rule that offers the modes

struct BackgroundKeptOfferTests {
    @Test func theMenuListsTheModesTheDeviceSupportsInOrder() {
        #expect(BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: true, availability: .on).modes
            == [.pause, .media, .pictureInPicture])
        #expect(BackgroundModeOffer(mediaPassthrough: false, pictureInPicture: true, availability: .on).modes
            == [.pause, .pictureInPicture])
        #expect(BackgroundModeOffer(mediaPassthrough: true, pictureInPicture: false, availability: .on).modes == [.pause, .media])
        #expect(BackgroundModeOffer(mediaPassthrough: true, availability: .on).modes == [.pause, .media])
        #expect(BackgroundModeOffer(mediaPassthrough: false, availability: .on).modes == [.pause])
    }
}

// MARK: A change of mode while the guest runs

/// The session's Settings has the row of Home: the person may choose another
/// mode while Android runs. The choice is the guest's own, so it is read at the
/// next leave, and what it touches at once is what stood on the old mode (a
/// window). A call and an outstanding Pause are not the mode's.
@MainActor
struct PauseKeptModeChangeTests {
    private static let all: [BackgroundMode] = [.pause, .media, .pictureInPicture]

    /// What Settings does: stores the choice and tells the controller.
    private func choose(_ mode: BackgroundMode, in rig: Rig) {
        rig.settings.mode = mode
        rig.controller.backgroundModeChanged()
    }

    private func phaseAtTheLeave(under mode: BackgroundMode) -> PauseController.Phase {
        mode == .pictureInPicture ? .pictureInPicture : .paused
    }

    @Test func aChangeInFrontTouchesNothingAndTheNextLeaveReadsTheNewMode() throws {
        for from in Self.all {
            for to in Self.all where to != from {
                let rig = try Rig(mode: from)
                rig.clearCalls()
                choose(to, in: rig)
                #expect(rig.calls.isEmpty, "\(from) to \(to)")
                #expect(rig.controller.phase == .foreground, "\(from) to \(to)")
                #expect(!rig.markerArmed, "\(from) to \(to)")
                rig.controller.didEnterBackground()
                #expect(rig.controller.phase == phaseAtTheLeave(under: to), "\(from) to \(to)")
            }
        }
    }

    @Test func aWindowThatIsUpInFrontIsClosedByAnyOtherModeAndOnlyByAnotherMode() throws {
        for to in Self.all {
            let rig = try Rig(mode: .pictureInPicture)
            rig.settings.window = .active
            rig.clearCalls()
            choose(to, in: rig)
            #expect(rig.calls == (to == .pictureInPicture ? [] : ["stop-window"]), "\(to)")
            #expect(rig.controller.phase == .foreground)
        }
        // No window up: nothing to close.
        let none = try Rig(mode: .pictureInPicture)
        none.clearCalls()
        choose(.pause, in: none)
        #expect(none.calls.isEmpty)
    }

    @Test func aGuestKeptForTheWindowWhileItWaitsOrIsUpIsPausedByAnotherMode() throws {
        for to in Self.all where to != .pictureInPicture {
            // Waiting for iOS to show the window: no window to close.
            let waiting = try Rig(mode: .pictureInPicture)
            waiting.controller.didEnterBackground()
            waiting.clearCalls()
            choose(to, in: waiting)
            #expect(waiting.controller.phase == .paused, "\(to) while the window waits")
            #expect(waiting.calls.contains { $0.hasPrefix("quiesce(background mode changed") }, "\(to)")
            #expect(!waiting.calls.contains("stop-window"), "\(to)")
            #expect(waiting.timers.pending == 0, "\(to)")

            // The window is up: the GPU is held again and the window closed.
            let up = try Rig(mode: .pictureInPicture)
            up.controller.didEnterBackground()
            up.controller.windowDidStart()
            up.clearCalls()
            choose(to, in: up)
            #expect(up.controller.phase == .paused, "\(to) while the window is up")
            #expect(up.calls.contains("hold"), "\(to)")
            #expect(up.calls.contains("stop-window"), "\(to)")
            #expect(up.calls.contains { $0.hasPrefix("quiesce(background mode changed") }, "\(to)")
        }
        // The same mode again changes nothing.
        let rig = try Rig(mode: .pictureInPicture)
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        rig.clearCalls()
        choose(.pictureInPicture, in: rig)
        #expect(rig.calls.isEmpty)
        #expect(rig.controller.phase == .pictureInPicture)
    }

    @Test func aCallThatStandsIsNotEndedByTheChangeAndTheNewModeIsReadOnceItHasEnded() throws {
        let from = BackgroundMode.pictureInPicture
        for to in [BackgroundMode.pause, .media] {
            let rig = try Rig(mode: from)
            rig.play()
            rig.settings.callActive = true
            rig.controller.audioEvent(.interruptionBegan)
            #expect(rig.calls.contains("dispatch(pause)"), "\(from) to \(to)")
            choose(to, in: rig)
            rig.controller.mediaSessionDidChange(musicSession(state: 2))
            rig.controller.audioEvent(.outputStopped)
            rig.clearCalls()
            // The call is still going: whatever the new mode, nothing is kept.
            rig.controller.didEnterBackground()
            #expect(rig.controller.phase == .paused, "\(from) to \(to) during the call")
            #expect(!rig.controller.keepsGuestRunning, "\(from) to \(to)")
            #expect(!rig.calls.contains("task:picture-in-picture"), "\(from) to \(to)")
            // Media's own pause turns Android's screen off; a window keeps it on.
            #expect(!rig.calls.contains("power-key") || to == .media, "\(from) to \(to)")

            // The call ended in front: the next leave reads the new mode.
            let ended = try Rig(mode: from)
            ended.settings.callActive = true
            ended.controller.audioEvent(.interruptionBegan)
            choose(to, in: ended)
            ended.settings.callActive = false
            ended.controller.audioEvent(.interruptionEnded(shouldResume: false))
            ended.controller.didEnterBackground()
            #expect(ended.controller.phase == phaseAtTheLeave(under: to), "\(from) to \(to) after the call")
        }
    }

    @Test func aPauseThatAndroidIgnoredStandsAcrossTheChangeAndTheNextLeave() throws {
        let from = BackgroundMode.pictureInPicture
        for to in [BackgroundMode.pause, .media] {
            let rig = try Rig(mode: from)
            rig.play()
            rig.controller.didEnterBackground()
            rig.controller.windowDidStart()
            rig.controller.audioEvent(.routeLost)
            #expect(rig.calls.contains("dispatch(pause)"), "\(from) to \(to)")
            rig.timers.advance(by: 2)
            rig.controller.willEnterForeground()
            rig.effects.pendingResume?()
            choose(to, in: rig)
            rig.timers.advance(by: 1)
            rig.clearCalls()
            // The session still plays: the new mode's keep is not admitted.
            rig.controller.didEnterBackground()
            #expect(rig.controller.phase == .paused, "\(from) to \(to)")
            #expect(!rig.controller.keepsGuestRunning, "\(from) to \(to)")
        }
    }

    @Test func aChangeBehindNoGuestOrTheTerminatedAppIsNothing() throws {
        let rig = try Rig(mode: .pictureInPicture)
        rig.controller.guestDidEnd()
        rig.clearCalls()
        choose(.pause, in: rig)
        #expect(rig.calls.isEmpty)
        rig.controller.willTerminate()
        rig.clearCalls()
        choose(.pause, in: rig)
        #expect(rig.calls.isEmpty)
    }
}

// MARK: The raise of the vCPUs' quality of service in a window

/// A guest kept for its window follows the same rule as a guest kept for its
/// media: raised exactly while its throttle is lifted for a sound.
@MainActor
struct PauseKeptBoostTests {
    @Test func soundInAWindowRaisesTheVcpusAndSilenceEndsTheRaiseBeforeTheThrottle() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        #expect(rig.controller.isBoosted && !rig.controller.isThrottled)
        rig.clearCalls()
        rig.controller.audioEvent(.silence)
        #expect(rig.lift == ["boost(false)", "throttle(true)"])
        rig.controller.audioEvent(.sound)
        #expect(rig.lift == ["boost(false)", "throttle(true)", "throttle(false)", "boost(true)"])
    }

    /// The trim stands with the measures of a window too, whatever the sound
    /// does to the throttle; the return asks it off.
    @Test func theTrimOfAWindowStandsWhateverTheSoundDoes() throws {
        let rig = try Rig.pictureInPicture()
        rig.play()
        rig.controller.didEnterBackground()
        rig.controller.windowDidStart()
        #expect(rig.calls.contains("trim(true)"))
        rig.clearCalls()
        rig.controller.audioEvent(.silence)
        rig.controller.audioEvent(.sound)
        #expect(!rig.calls.contains { $0.hasPrefix("trim") })
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls.filter { $0.hasPrefix("trim") } == ["trim(false)"])
    }

    @Test func aWindowWaitedForIsNeverRaisedAndTheEndOfAWindowEndsTheRaiseBeforeTheQuiesce() throws {
        let waiting = try Rig.pictureInPicture()
        waiting.play()
        waiting.controller.didEnterBackground()
        #expect(!waiting.controller.isBoosted)
        waiting.controller.windowDidStart()
        #expect(waiting.controller.isBoosted)
        waiting.clearCalls()
        waiting.controller.windowDidStop()
        let quiesce = try #require(waiting.lift.firstIndex(of: "quiesce"))
        #expect(waiting.lift[..<quiesce].contains("boost(false)"))
        #expect(!waiting.controller.isBoosted)
        let returned = try Rig.pictureInPicture()
        returned.play()
        returned.controller.didEnterBackground()
        returned.controller.windowDidStart()
        returned.clearCalls()
        returned.controller.willEnterForeground()
        #expect(returned.lift == ["boost(false)"])
    }
}

// MARK: The Pause mode, which a build without background modes always runs

/// A build without background modes (`NO_BACKGROUND_MODES`) observes neither
/// the guest's sound, nor the audio session, nor the system's list of calls,
/// and its media has no call to ask about. These tests are the reason that
/// changes nothing a person can tell: in the Pause mode every word of those
/// observers is lost in front, at the edge and at the return, so the leave and
/// the return of a guest whose sound is heard are what they are when it
/// hears nothing. What a leave does for the sound that stays (the microphone
/// closed, the output told it is paused, the output told it is in front at
/// the return) is checked beside them.
@MainActor
struct PauseOnlyHearsNothingTests {
    /// Every word the observers can say.
    private static let words: [(String, AudioEvent)] = [
        ("outputStarted", .outputStarted), ("outputStopped", .outputStopped), ("outputReleased", .outputReleased),
        ("silence", .silence), ("sound", .sound), ("interruptionBegan", .interruptionBegan),
        ("interruptionEnded(resume)", .interruptionEnded(shouldResume: true)),
        ("interruptionEnded(stay)", .interruptionEnded(shouldResume: false)), ("routeLost", .routeLost),
    ]

    /// What a rig shows at one moment.
    private struct Snapshot: Equatable {
        var calls: [String]
        var phase: PauseController.Phase
        var keepsGuestRunning: Bool
        var timers: Int
        var markerArmed: Bool
        var clockPaused: Bool
    }

    /// The moments of one visit: in front, after the leave, away, at the
    /// return and after it.
    private struct Visit: Equatable {
        var front: Snapshot
        var left: Snapshot
        var away: Snapshot
        var returned: Snapshot
        var after: Snapshot
    }

    private func snapshot(_ rig: Rig) -> Snapshot {
        Snapshot(
            calls: rig.calls, phase: rig.controller.phase, keepsGuestRunning: rig.controller.keepsGuestRunning,
            timers: rig.timers.pending, markerArmed: rig.markerArmed, clockPaused: rig.clock.isPaused)
    }

    /// One leave and return in the Pause mode, with `front`, `away` and
    /// `back` said to the policy at their moments, and the system's answer
    /// about calls as given (nil: it cannot be asked); `callChanges` tells the
    /// policy at each moment that the list of calls changed.
    private func visit(
        front: [AudioEvent] = [], away: [AudioEvent] = [], back: [AudioEvent] = [], call: Bool? = nil,
        callChanges: Bool = false
    ) throws -> Visit {
        let rig = try Rig(mode: .pause)
        rig.settings.callActive = call
        rig.clearCalls()
        func hear(_ words: [AudioEvent]) {
            for word in words { rig.controller.audioEvent(word) }
            if callChanges { rig.controller.callStateChanged() }
        }
        hear(front)
        let inFront = snapshot(rig)
        rig.controller.willResignActive()
        rig.controller.didEnterBackground()
        let left = snapshot(rig)
        hear(away)
        rig.timers.advance(by: 120)
        let awayNow = snapshot(rig)
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        hear(back)
        let returned = snapshot(rig)
        rig.timers.advance(by: 120)
        return Visit(front: inFront, left: left, away: awayNow, returned: returned, after: snapshot(rig))
    }

    @Test func noWordOfTheObserversDoesAnythingInFront() throws {
        for (name, word) in Self.words {
            let rig = try Rig(mode: .pause)
            rig.clearCalls()
            rig.controller.audioEvent(word)
            let state = snapshot(rig)
            #expect(state.calls.isEmpty, "\(name)")
            #expect(state.phase == .foreground, "\(name)")
            #expect(state.timers == 0 && !state.markerArmed && !state.clockPaused, "\(name)")
        }
        let rig = try Rig(mode: .pause)
        rig.settings.callActive = true
        rig.clearCalls()
        rig.controller.callStateChanged()
        #expect(snapshot(rig).calls.isEmpty, "a call that connects in front")
        #expect(rig.controller.phase == .foreground)
    }

    @Test func theLeaveAndTheReturnAreTheSameWhateverTheObserversSay() throws {
        let heard = try visit()
        // The scripts: sound that plays and stops, a call or another app's
        // sound that interrupts before the leave, away and at the return, and
        // a route that is lost.
        let scripts: [(String, [AudioEvent], [AudioEvent], [AudioEvent])] = [
            ("sound plays", [.outputStarted, .sound], [], []),
            ("sound plays through the leave and stops away", [.outputStarted, .sound], [.outputStopped, .outputReleased], []),
            ("sound goes silent", [.outputStarted, .silence], [], []),
            ("interrupted in front", [.outputStarted, .interruptionBegan], [], []),
            ("interrupted in front, over away", [.outputStarted, .interruptionBegan], [.interruptionEnded(shouldResume: true)], []),
            ("interrupted away", [], [.interruptionBegan], []),
            ("interrupted away, over away", [], [.interruptionBegan, .interruptionEnded(shouldResume: false)], []),
            ("interrupted away, over at the return", [], [.interruptionBegan], [.interruptionEnded(shouldResume: true)]),
            ("route lost in front", [.outputStarted, .routeLost], [], []),
            ("route lost away", [.outputStarted], [.routeLost], []),
            ("sound at the return", [], [], [.outputStarted, .sound]),
            ("everything", Self.words.map(\.1), Self.words.map(\.1), Self.words.map(\.1)),
        ]
        for call in [nil, false, true] as [Bool?] {
            for changes in [false, true] {
                #expect(try visit(call: call, callChanges: changes) == heard, "no words, call \(String(describing: call))")
                for (name, front, away, back) in scripts {
                    let said = try visit(front: front, away: away, back: back, call: call, callChanges: changes)
                    #expect(said == heard, "\(name), call \(String(describing: call)), changes \(changes)")
                }
            }
        }
    }

    @Test func theLeaveStillClosesTheMicrophoneAndPausesTheOutputAndTheReturnGivesThemBack() throws {
        let said = try visit(front: [.outputStarted, .sound])
        #expect(said.left.phase == .paused)
        #expect(!said.left.keepsGuestRunning)
        #expect(said.left.markerArmed)
        // What stays when the sound observers go: the microphone closes, the
        // output is told it is paused, the GPU is held and the guest is
        // quiesced at the leave, and the return opens the microphone and
        // tells the output it is in front.
        for call in ["mic(closed)", "audio(paused)", "hold"] {
            #expect(said.left.calls.contains(call), "at the leave: \(call)")
        }
        #expect(said.left.calls.contains { $0.hasPrefix("quiesce") })
        #expect(!said.left.calls.contains { $0.hasPrefix("audio(media") || $0.hasPrefix("dispatch") })
        for call in ["mic(open)", "audio(front)", "resume"] {
            #expect(said.returned.calls.contains(call), "at the return: \(call)")
        }
        #expect(said.returned.phase == .foreground)
        #expect(!said.returned.markerArmed)
        #expect(!said.returned.clockPaused)
    }

    @Test func aGuestIsNeverKeptRunningInThePauseModeWhateverTheMediaOrACallSays() throws {
        for call in [nil, false, true] as [Bool?] {
            let rig = try Rig(mode: .pause)
            rig.settings.callActive = call
            rig.play()
            rig.controller.didEnterBackground()
            #expect(rig.controller.phase == .paused, "call \(String(describing: call))")
            #expect(!rig.controller.keepsGuestRunning)
            rig.controller.mediaSessionDidChange(musicSession())
            rig.controller.audioEvent(.sound)
            rig.timers.advance(by: 600)
            #expect(rig.controller.phase == .paused)
            #expect(!rig.calls.contains("power-key"))
            #expect(!rig.calls.contains { $0.hasPrefix("dispatch") })
        }
    }
}

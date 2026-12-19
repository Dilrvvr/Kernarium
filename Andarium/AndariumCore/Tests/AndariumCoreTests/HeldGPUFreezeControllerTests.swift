// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

// MARK: Fakes

/// One record of every call the controller makes on the effects, in order.
@MainActor
private final class Log {
    var calls: [String] = []
}

@MainActor
private final class PauseFake: PauseEffects {
    let log: Log
    var pendingResume: (@MainActor () -> Void)?

    init(_ log: Log) { self.log = log }

    func holdGuestGPU() { log.calls.append("hold") }
    func releaseGuestGPU() { log.calls.append("release") }
    func flushGuest(until deadline: DispatchTime?) { log.calls.append("flush") }
    func quiesceGuest(reason: String, until deadline: DispatchTime?) { log.calls.append("quiesce") }
    func settleHostForTermination(until deadline: DispatchTime?) { log.calls.append("settle-host") }
    func resumeGuest(finished: @escaping @MainActor () -> Void) {
        log.calls.append("resume")
        pendingResume = finished
    }
    func suspendGuestResident(reason: String, finished: @escaping @MainActor () -> Void) { finished() }
    func guestProcessorTime() async -> UInt64? { 5 }
}

/// The media effects, with the freezing calls recorded in the same log.
@MainActor
private final class MediaFake: MediaBackgroundEffects {
    let log: Log
    var display: Bool? = true

    init(_ log: Log) { self.log = log }

    func armGuestGPUHold(after seconds: TimeInterval) {}
    func holdGuestGPUWhenIdle(quiet: TimeInterval) { log.calls.append("hold-when-idle") }
    var guestDisplayActive: Bool? { display }
    func pressPowerKey() {
        log.calls.append("power-key")
        display = !(display ?? true)
    }
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool { display == false }
    func setPageCacheTrimming(_ enabled: Bool) { log.calls.append("trim(\(enabled))") }
    func setBackgroundThrottle(_ enabled: Bool) { log.calls.append("throttle(\(enabled))") }
    func setBackgroundBoost(_ raised: Bool) { log.calls.append("boost(\(raised))") }
    func setMicrophoneClosed(_ closed: Bool) { log.calls.append("mic(closed: \(closed))") }
    func setAudioBackground(_ mode: AudioBackground) { log.calls.append("audio(\(mode))") }
    func setMediaSessionPaused(_ paused: Bool) {}
    func stopPictureInPicture() {}
    func dispatchMedia(_ op: AndroidMediaOp, package: String) {}
    /// What the session would say at a release: something is frozen.
    var waitersMayBeFrozen = true
    /// The thaws the controller asked for and that are not over: the test
    /// ends them, with how many processes Android left frozen.
    var pendingThaws: [@MainActor (Int) -> Void] = []

    func watchHeldGPUWaiters() { log.calls.append("watch") }
    func stopWatchingHeldGPUWaiters() { log.calls.append("stop-watching") }
    func releaseHeldGPUWaiters() -> Bool {
        log.calls.append("release-waiters")
        return waitersMayBeFrozen
    }
    func thawHeldGPUWaiters(done: @escaping @MainActor (Int) -> Void) {
        log.calls.append("thaw")
        pendingThaws.append(done)
    }
    func forgetHeldGPUWaiters() { log.calls.append("forget") }
}

/// The effects of a controller that was built before the freezing existed: it
/// takes the protocol's defaults for the three new calls.
@MainActor
private final class OldMediaFake: MediaBackgroundEffects {
    var calls = 0
    func armGuestGPUHold(after seconds: TimeInterval) { calls += 1 }
    func holdGuestGPUWhenIdle(quiet: TimeInterval) { calls += 1 }
    var guestDisplayActive: Bool? { true }
    func pressPowerKey() { calls += 1 }
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool { true }
    func setPageCacheTrimming(_ enabled: Bool) { calls += 1 }
    func setBackgroundThrottle(_ enabled: Bool) { calls += 1 }
    func setBackgroundBoost(_ raised: Bool) { calls += 1 }
    func setMicrophoneClosed(_ closed: Bool) { calls += 1 }
    func setAudioBackground(_ mode: AudioBackground) { calls += 1 }
    func setMediaSessionPaused(_ paused: Bool) { calls += 1 }
    func stopPictureInPicture() { calls += 1 }
    func dispatchMedia(_ op: AndroidMediaOp, package: String) { calls += 1 }
}

@MainActor
private final class ManualHandle: PauseTimerHandle {
    var cancelled = false
    func cancel() { cancelled = true }
}

/// Timers that run when the test moves time.
@MainActor
private final class ManualTimers: PauseTimers {
    private struct Entry {
        var due: Double
        var action: @MainActor () -> Void
        var handle: ManualHandle
    }
    var now = 1_000.0
    private var entries: [Entry] = []

    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle {
        let handle = ManualHandle()
        entries.append(Entry(due: now + seconds, action: action, handle: handle))
        return handle
    }

    func keepScheduled(named name: String) -> any PauseTimerHandle { ManualHandle() }

    /// The timers that wait to run.
    var pendingCount: Int { entries.filter { !$0.handle.cancelled }.count }

    func advance(by seconds: Double) {
        let target = now + seconds
        while let next = entries.filter({ !$0.handle.cancelled && $0.due <= target }).min(by: { $0.due < $1.due }) {
            now = max(now, next.due)
            entries.removeAll { $0.handle === next.handle }
            next.action()
        }
        now = target
    }
}

@MainActor
private final class Settings {
    var mode = BackgroundMode.media
    var window = BackgroundWindowState.none
}

// MARK: The rig

@MainActor
private struct Rig {
    let controller: PauseController
    let effects: PauseFake
    let media: MediaFake
    let timers: ManualTimers
    let log: Log
    let settings: Settings
    private let scratch: ScratchDirectory

    init(mode: BackgroundMode = .media) throws {
        log = Log()
        effects = PauseFake(log)
        media = MediaFake(log)
        timers = ManualTimers()
        settings = Settings()
        settings.mode = mode
        scratch = try ScratchDirectory("andarium-held-freeze-")
        let settings = settings
        let timers = timers
        controller = PauseController(
            effects: effects, marker: PauseMarker(url: scratch.url.appendingPathComponent("pause.json")),
            runClock: GuestRunClock(), spaceWait: { _ in },
            media: MediaBackground(
                effects: media, timers: timers, mode: { settings.mode }, run: { MediaRunConditions() },
                window: { settings.window }, now: { timers.now }))
        controller.guestDidStart()
    }

    var calls: [String] { log.calls }
    func clearCalls() { log.calls.removeAll() }

    /// Android plays and its sound reaches the output.
    func play() {
        controller.mediaSessionDidChange(musicSession())
        controller.audioEvent(.outputStarted)
    }

    func leaveWhilePlaying() {
        play()
        controller.didEnterBackground()
    }

    /// The calls that are the freezing's, in order.
    var freezingCalls: [String] {
        calls.filter { ["watch", "stop-watching", "release-waiters", "thaw", "forget"].contains($0) }
    }

    /// Android answers the oldest thaw the controller asked for.
    func finishThaw(stillFrozen: Int = 0) {
        guard !media.pendingThaws.isEmpty else { return }
        media.pendingThaws.removeFirst()(stillFrozen)
    }
    var touchedFreezing: Bool { !freezingCalls.isEmpty }

    func index(_ call: String) -> Int? { calls.firstIndex(of: call) }
}

// MARK: The rows

@MainActor
struct HeldGPUFreezeControllerTests {
    /// Red: no watch is asked for after the hold, or one before it.
    @Test func aHoldThatKeepsTheGuestRunningIsWatchedAfterItLands() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        #expect(rig.controller.phase == .media)
        #expect(rig.calls.filter { $0 == "watch" }.count == 1)
        let hold = try #require(rig.index("hold-when-idle"))
        #expect(try #require(rig.index("watch")) == hold + 1, "the watch did not follow the hold that waits for quiet")
        #expect(!rig.calls.contains("thaw"), "something was thawed before any release")
    }

    /// Red: the thaw is not started at the release, the wake key goes before
    /// the thaw of that release is over, or the main actor is held for it.
    @Test func theReleaseStartsTheThawAtOnceAndTheWakeKeyFollowsItsEnd() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        // The call returned: nothing waited for the guest. The hold ended at
        // the release and the thaw began right after it.
        let release = try #require(rig.index("release"))
        #expect(rig.index("release-waiters") == release + 1, "the hold did not end at the release: \(rig.calls)")
        #expect(rig.index("thaw") == release + 2, "the thaw did not follow at once: \(rig.calls)")
        #expect(!rig.calls.contains("power-key"), "the wake key went before the thaw was over: \(rig.calls)")
        rig.finishThaw()
        let key = try #require(rig.index("power-key"), "the wake key did not follow the end of the thaw")
        #expect(key > (rig.index("thaw") ?? Int.max))
        #expect(rig.calls.filter { $0 == "power-key" }.count == 1)

        // A screen that something woke meanwhile is not pressed.
        let awake = try Rig()
        awake.leaveWhilePlaying()
        awake.media.display = true
        awake.clearCalls()
        awake.controller.willEnterForeground()
        awake.finishThaw()
        #expect(!awake.calls.contains("power-key"))
        #expect(awake.index("thaw") == (awake.index("release") ?? -3) + 2, "\(awake.calls)")
    }

    /// Red: a thaw that Android does not answer holds the wake key for longer
    /// than its bound, or never lets it go; or the key goes twice.
    @Test func aThawThatDoesNotAnswerHoldsTheKeyForItsBoundOnly() throws {
        #expect(HeldGPUFreezePolicy.thawWait == .milliseconds(1500))
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        rig.timers.advance(by: 1.4)
        #expect(!rig.calls.contains("power-key"), "the key went before the bound")
        rig.timers.advance(by: 0.2)
        #expect(rig.calls.filter { $0 == "power-key" }.count == 1, "the key did not go at the bound: \(rig.calls)")
        // The thaw ends later: the key does not go again, and nothing is
        // left to try again.
        rig.finishThaw()
        #expect(rig.calls.filter { $0 == "power-key" }.count == 1)
        let asked = rig.calls.filter { $0 == "thaw" }.count
        rig.timers.advance(by: 5 * HeldGPUFreezePolicy.thawRetryInterval.timeInterval)
        #expect(rig.calls.filter { $0 == "thaw" }.count == asked, "a thaw that was confirmed was tried again")
    }

    /// Red: with nothing frozen the wake key waits, or the guest is asked.
    @Test func withNothingFrozenTheWakeKeyGoesAtOnceAsItDoesOnMain() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.media.waitersMayBeFrozen = false
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(!rig.calls.contains("thaw"), "the guest was asked with nothing frozen: \(rig.calls)")
        let release = try #require(rig.index("release"))
        let key = try #require(rig.index("power-key"), "the wake key did not go in the same step: \(rig.calls)")
        #expect(key > release)
        #expect(rig.timers.pendingCount == 0, "a timer waits for nothing: \(rig.calls)")
    }

    /// Red: the key that waits for a thaw is still waiting when the person
    /// leaves again, and the sleep key comes before the wake key.
    @Test func aKeyThatWaitsForTheThawGoesBeforeTheNextLeave() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        #expect(rig.calls.filter { $0 == "power-key" }.count == 1, "only the sleep key of the first leave so far")
        rig.clearCalls()
        rig.controller.didEnterBackground()
        let keys = rig.calls.enumerated().filter { $0.element == "power-key" }.map(\.offset)
        let watch = try #require(rig.index("watch"), "the second hold was not watched: \(rig.calls)")
        #expect(keys.count == 2 && keys[0] < keys[1], "the wake key did not go before the sleep key: \(rig.calls)")
        #expect(rig.media.display == false, "the screen was left on")
        _ = watch
    }

    /// Red: the end of an earlier release's thaw, coming during the next hold,
    /// ends that hold's watch; or the next release does not thaw again.
    @Test func twoHoldsInQuickSuccessionEachGetTheirThaw() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.controller.didBecomeActive()
        rig.controller.didEnterBackground()
        #expect(rig.calls.filter { $0 == "watch" }.count == 2)
        rig.clearCalls()
        // The first thaw ends in the middle of the second hold.
        rig.finishThaw()
        #expect(rig.freezingCalls.isEmpty, "the end of the first thaw touched the second hold: \(rig.calls)")
        rig.controller.willEnterForeground()
        #expect(rig.freezingCalls == ["release-waiters", "thaw"], "\(rig.calls)")
    }

    /// Red: a release that comes while a thaw runs starts a second thaw beside
    /// it, or is not thawed when the first ends.
    @Test func aReleaseThatComesWhileAThawRunsIsThawedWhenItEnds() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.controller.didBecomeActive()
        // The first thaw is still running when the person leaves and returns.
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.freezingCalls == ["release-waiters"], "a second thaw ran beside the first: \(rig.calls)")
        // The first thaw leaves a process frozen: the second thaw is the try
        // that follows, and no retry waits beside it.
        rig.finishThaw(stillFrozen: 1)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1, "the second release was not thawed when the first ended: \(rig.calls)")
        // The key of the second return follows the thaw of that release, not
        // the end of the first thaw.
        #expect(!rig.calls.contains("power-key"), "the wake key went at the end of the first thaw: \(rig.calls)")
        rig.finishThaw()
        #expect(rig.media.pendingThaws.isEmpty)
        let key = try #require(rig.index("power-key"), "the wake key did not follow the end of the second thaw")
        #expect(key > (rig.index("thaw") ?? Int.max))
        #expect(rig.calls.filter { $0 == "power-key" }.count == 1, "\(rig.calls)")
        rig.timers.advance(by: 5 * HeldGPUFreezePolicy.thawRetryInterval.timeInterval)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1, "a retry was armed beside the second thaw: \(rig.calls)")
    }

    /// Red: the second thaw of an overlap that Android does not answer holds
    /// the wake key past its bound, which is counted from the key's own ask
    /// (the first thaw's end does not start it again); or the key is lost, or
    /// goes twice.
    @Test func theBoundOfAKeyWaitingForTheSecondThawIsCountedFromItsAsk() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.controller.didBecomeActive()
        rig.controller.didEnterBackground()
        rig.clearCalls()
        rig.controller.willEnterForeground()
        // Part of the bound passes while the first thaw is still running.
        rig.timers.advance(by: 1.0)
        rig.finishThaw()
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1)
        #expect(!rig.calls.contains("power-key"), "the key went at the end of the first thaw: \(rig.calls)")
        // The second thaw does not answer: the key goes at the bound of its
        // own ask, 1.5 s after it, and not 1.5 s after the second thaw began.
        rig.timers.advance(by: 0.4)
        #expect(!rig.calls.contains("power-key"), "the key went before its bound: \(rig.calls)")
        rig.timers.advance(by: 0.2)
        #expect(rig.calls.filter { $0 == "power-key" }.count == 1, "the bound was restarted by the second thaw: \(rig.calls)")
        rig.finishThaw()
        #expect(rig.calls.filter { $0 == "power-key" }.count == 1, "the key went twice: \(rig.calls)")
    }

    /// Red: a process that Android left frozen at the return stays so while the
    /// application is in front, or is tried again without a pause.
    @Test func aThawThatFailsIsTriedAgainWhileTheApplicationStaysInFront() throws {
        #expect(HeldGPUFreezePolicy.thawRetryInterval == .seconds(10))
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.controller.didBecomeActive()
        rig.finishThaw(stillFrozen: 1)
        rig.clearCalls()
        // Not at once: the cadence is the interval.
        rig.timers.advance(by: HeldGPUFreezePolicy.thawRetryInterval.timeInterval - 0.5)
        #expect(!rig.calls.contains("thaw"), "the retry came before its interval")
        rig.timers.advance(by: 1)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1, "the process was not tried again in front: \(rig.calls)")
        // It fails again: another try an interval later, and not before.
        rig.finishThaw(stillFrozen: 1)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1, "a failed retry was tried again at once")
        rig.timers.advance(by: HeldGPUFreezePolicy.thawRetryInterval.timeInterval + 1)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 2)
        // Android confirms it: nothing is asked again.
        rig.finishThaw(stillFrozen: 0)
        rig.timers.advance(by: 10 * HeldGPUFreezePolicy.thawRetryInterval.timeInterval)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 2, "a thawed run was tried again")
        #expect(rig.controller.phase == .foreground)
    }

    /// Red: a retry that finds the guest asleep asks it anyway, or is lost
    /// when the guest wakes.
    @Test func aRetryThatFindsTheGuestAsleepWaitsForItsWake() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.controller.didBecomeActive()
        rig.finishThaw(stillFrozen: 1)
        // The person leaves again in the Pause mode: the guest sleeps.
        rig.settings.mode = .pause
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .paused)
        rig.clearCalls()
        rig.timers.advance(by: HeldGPUFreezePolicy.thawRetryInterval.timeInterval + 1)
        #expect(!rig.calls.contains("thaw"), "the guest was asked while it slept: \(rig.calls)")
        // The return wakes it: the thaw follows the wake, once.
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1, "\(rig.calls)")
    }

    /// Red: the thaw's bookkeeping (the key that waits, the retry) survives
    /// the end of the run.
    @Test func theEndOfTheRunDropsTheKeyAndTheRetry() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.controller.guestDidEnd()
        rig.clearCalls()
        rig.finishThaw(stillFrozen: 1)
        rig.timers.advance(by: 20)
        #expect(!rig.calls.contains("power-key"), "the wake key went into a run that ended: \(rig.calls)")
        #expect(!rig.calls.contains("thaw"), "a retry followed the end of the run: \(rig.calls)")

        let failed = try Rig()
        failed.leaveWhilePlaying()
        failed.controller.willEnterForeground()
        failed.finishThaw(stillFrozen: 1)
        failed.controller.guestDidRestart()
        failed.clearCalls()
        failed.timers.advance(by: 3 * HeldGPUFreezePolicy.thawRetryInterval.timeInterval)
        #expect(!failed.calls.contains("thaw"), "a retry followed the restart of the guest: \(failed.calls)")
    }

    /// Red: the answer of an earlier run's thaw, coming after the run ended,
    /// ends the next run's thaw and lets its wake key go; or a key that was
    /// waiting at the run's end goes with the next run's thaw.
    @Test func aLateAnswerOfAnEarlierRunTouchesNothingOfTheNext() throws {
        // The wake key of the next run waits for its own thaw.
        let waiting = try Rig()
        waiting.leaveWhilePlaying()
        waiting.controller.willEnterForeground()
        waiting.controller.guestDidEnd()
        waiting.controller.guestDidStart()
        waiting.media.display = true
        waiting.leaveWhilePlaying()
        waiting.clearCalls()
        waiting.controller.willEnterForeground()
        #expect(waiting.calls.filter { $0 == "thaw" }.count == 1 && !waiting.calls.contains("power-key"))
        waiting.finishThaw()  // the earlier run's thaw answers: the oldest
        #expect(!waiting.calls.contains("power-key"), "an earlier run's answer let the next run's key go: \(waiting.calls)")
        waiting.finishThaw()
        #expect(waiting.calls.filter { $0 == "power-key" }.count == 1, "\(waiting.calls)")

        // A key that waited at the run's end is not due in the next run.
        let stale = try Rig()
        stale.leaveWhilePlaying()
        stale.controller.willEnterForeground()
        stale.controller.guestDidEnd()
        stale.controller.guestDidStart()
        stale.media.display = true
        stale.leaveWhilePlaying()
        stale.media.display = true  // something woke the screen: no key is due
        stale.clearCalls()
        stale.controller.willEnterForeground()
        stale.finishThaw()
        stale.finishThaw()
        #expect(!stale.calls.contains("power-key"), "a key left from the earlier run went: \(stale.calls)")
    }

    /// Red: the freezer asks the guest's state through a hop that the main
    /// actor can hold, or reads a state that is not the machine's.
    @Test func theAskabilityTheFreezerReadsIsTheMachinesAtEveryStep() throws {
        let rig = try Rig()
        let askability = rig.controller.askability
        #expect(askability.canBeAsked == rig.controller.guestCanBeAsked && askability.canBeAsked)
        rig.leaveWhilePlaying()
        #expect(askability.canBeAsked == rig.controller.guestCanBeAsked && askability.canBeAsked, "a kept guest")
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .paused)
        #expect(askability.canBeAsked == rig.controller.guestCanBeAsked && !askability.canBeAsked, "a paused guest")
        rig.controller.willEnterForeground()
        #expect(askability.canBeAsked == rig.controller.guestCanBeAsked && !askability.canBeAsked, "a resume under way")
        rig.effects.pendingResume?()
        #expect(askability.canBeAsked == rig.controller.guestCanBeAsked && askability.canBeAsked, "back in front")
    }

    /// Red: a call to the freezing in a run that never held its GPU for a
    /// guest that keeps running: the pause mode, a guest that plays nothing, the
    /// modes that are off (the mode is Pause), a guest in front.
    @Test func nothingChangesWhenNoHoldKeepsTheGuestRunning() throws {
        // The Pause mode, with media playing: hold, audio, quiesce, and back.
        let pause = try Rig(mode: .pause)
        pause.leaveWhilePlaying()
        #expect(pause.controller.phase == .paused)
        pause.controller.willEnterForeground()
        pause.effects.pendingResume?()
        pause.controller.didBecomeActive()
        #expect(!pause.touchedFreezing, "the Pause mode touched the freezing: \(pause.calls)")
        #expect(pause.calls.contains("hold") && pause.calls.contains("release"))

        // The media mode with nothing playing keeps nothing.
        let quiet = try Rig()
        quiet.controller.didEnterBackground()
        quiet.controller.willEnterForeground()
        quiet.effects.pendingResume?()
        #expect(!quiet.touchedFreezing, "a guest that plays nothing touched the freezing: \(quiet.calls)")

        // In front: the guest is written back and nothing more, and nothing
        // is held, watched or thawed.
        let front = try Rig()
        front.play()
        front.controller.willResignActive()
        front.controller.didBecomeActive()
        #expect(!front.touchedFreezing && !front.calls.contains("hold") && !front.calls.contains("release"))

        // The end of a run that never held for media forgets nothing.
        let ended = try Rig(mode: .pause)
        ended.leaveWhilePlaying()
        ended.controller.guestDidEnd()
        #expect(!ended.touchedFreezing)
    }

    /// Red: the loop reads on after the media ended and the stay became a
    /// paused one behind the held GPU, or ends while the media is kept, or the
    /// book is dropped with it.
    @Test func theLoopEndsWhenTheMediaEndsAndTheStayIsPausedBehindTheHeldGPU() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        rig.clearCalls()
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .paused, "the guest was not paused")
        #expect(rig.freezingCalls == ["stop-watching"], "the loop did not end once, and nothing else: \(rig.calls)")
        // The book is kept: the release thaws what was frozen, and the loop
        // is not ended twice.
        rig.clearCalls()
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        #expect(rig.freezingCalls == ["release-waiters", "thaw"], "\(rig.calls)")
        // A stay that never lost its media does not end the loop before the
        // release.
        let playing = try Rig()
        playing.leaveWhilePlaying()
        playing.controller.willEnterForeground()
        #expect(!playing.calls.contains("stop-watching"), "the loop ended with the media still kept: \(playing.calls)")
    }

    /// The controllers of the application's tests that never heard of the
    /// freezing take the defaults of its calls.
    @Test func aMediaEffectsThatFreezesNothingStillWorks() throws {
        let fake = OldMediaFake()
        let scratch = try ScratchDirectory("andarium-held-freeze-old-")
        let timers = ManualTimers()
        let controller = PauseController(
            effects: PauseFake(Log()), marker: PauseMarker(url: scratch.url.appendingPathComponent("pause.json")),
            runClock: GuestRunClock(), spaceWait: { _ in },
            media: MediaBackground(
                effects: fake, timers: timers, mode: { .media }, run: { MediaRunConditions() }, now: { timers.now }))
        controller.guestDidStart()
        controller.mediaSessionDidChange(musicSession())
        controller.audioEvent(.outputStarted)
        controller.didEnterBackground()
        controller.willEnterForeground()
        controller.guestDidEnd()
        #expect(controller.phase == .foreground)
    }

    /// Red: a guest whose kernel sleeps is asked for the thaw before it is
    /// resumed, or the thaw is dropped.
    @Test func aThawWaitsForAGuestThatSleptToBeAwake() throws {
        let rig = try Rig()
        rig.leaveWhilePlaying()
        // The media stops and the guest is paused behind the screen.
        rig.controller.audioEvent(.outputStopped)
        rig.controller.audioEvent(.outputReleased)
        rig.timers.advance(by: 120)
        #expect(rig.controller.phase == .paused, "the guest was not paused")
        rig.clearCalls()
        rig.controller.willEnterForeground()
        #expect(rig.calls.contains("release") && rig.calls.contains("resume"))
        #expect(rig.calls.contains("release-waiters"), "the hold did not end at the release")
        #expect(!rig.calls.contains("thaw"), "the guest was asked while it was waking")
        let finish = try #require(rig.effects.pendingResume)
        finish()
        let thaw = try #require(rig.index("thaw"), "the thaw never came after the resume")
        #expect(!rig.calls.contains("power-key"), "the wake key went before the thaw was over")
        rig.finishThaw()
        let key = try #require(rig.index("power-key"), "the wake key never followed the thaw")
        #expect(thaw < key)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1)
    }

    /// Red: the second release does not try again what the first could not
    /// thaw, or a watch is not begun again by the second hold.
    @Test func everyReleaseOfTheRunAsksForTheThawAgain() throws {
        let rig = try Rig()
        for _ in 0..<3 {
            rig.leaveWhilePlaying()
            rig.controller.willEnterForeground()
            rig.controller.didBecomeActive()
            rig.finishThaw()
        }
        #expect(rig.calls.filter { $0 == "watch" }.count == 3)
        #expect(rig.calls.filter { $0 == "release-waiters" }.count == 3)
        #expect(rig.calls.filter { $0 == "thaw" }.count == 3)
        // A return that follows a hold of a paused guest is a release too: it
        // asks again for what an earlier release could not thaw.
        rig.settings.mode = .pause
        rig.clearCalls()
        rig.leaveWhilePlaying()
        rig.controller.willEnterForeground()
        rig.effects.pendingResume?()
        #expect(!rig.calls.contains("watch"), "a hold of a paused guest was watched")
        #expect(rig.calls.filter { $0 == "thaw" }.count == 1)
    }

    /// Red: the set kept at the end of a run, or a thaw sent to a guest that
    /// ended.
    @Test func theEndOfTheRunAndARestartForget() throws {
        let ended = try Rig()
        ended.leaveWhilePlaying()
        ended.clearCalls()
        ended.controller.guestDidEnd()
        #expect(ended.freezingCalls == ["forget"])
        ended.controller.willEnterForeground()
        #expect(!ended.calls.contains("thaw"), "a thaw followed the end of the run")

        let restarted = try Rig()
        restarted.leaveWhilePlaying()
        restarted.clearCalls()
        restarted.controller.guestDidRestart()
        #expect(restarted.freezingCalls == ["forget"])
        restarted.clearCalls()
        restarted.controller.willEnterForeground()
        #expect(!restarted.calls.contains("thaw"), "a thaw followed the restart of the guest")
        // Forgotten once.
        restarted.controller.guestDidEnd()
        #expect(!restarted.calls.contains("forget"))
    }

    /// Red: the hold before Picture in Picture's window is not watched, or its
    /// release (the window's start) does not thaw.
    @Test func theHoldBeforeThePictureInPictureWindowIsWatchedAndReleasedAtItsStart() throws {
        let rig = try Rig(mode: .pictureInPicture)
        rig.settings.window = .possible
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .pictureInPicture)
        let hold = try #require(rig.index("hold"))
        #expect(rig.index("watch") == hold + 1)
        rig.clearCalls()
        rig.controller.windowDidStart()
        let release = try #require(rig.index("release"))
        #expect(rig.index("release-waiters") == release + 1)
        #expect(rig.index("thaw") == release + 2)
    }
}

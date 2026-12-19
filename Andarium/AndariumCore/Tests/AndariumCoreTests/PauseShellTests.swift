// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore
import Testing
@testable import AndariumCore

// The controller's shell, judged with doubles of its own. The state machine
// is exhaustively checked over its inputs (`MediaModelTests`); what is left to
// the shell is what the machine cannot see: the runtime operations that run
// without it (the space pauser's retry), the timers and assertions that
// outlive an input, and the object's own life. The doubles keep what the
// shell did apart from what the machine said, so a test judges the physical
// world: how many resumes the runtime holds, which timers are live, which
// assertions are held.

@MainActor
private final class ShellEffects: PauseEffects {
    /// The completions of the resumes the runtime holds, in the order asked.
    var pending: [@MainActor () -> Void] = []
    var resumesAsked = 0
    var suspends = 0
    var quiesces: [String] = []
    var hostSettles = 0
    var gpuHolds = 0
    var gpuReleases = 0
    /// What the guest's processor time reads; nil is a reading that cannot be
    /// taken, which confirms nothing.
    var processorTime: UInt64?

    func holdGuestGPU() { gpuHolds += 1 }
    func releaseGuestGPU() { gpuReleases += 1 }
    func flushGuest(until deadline: DispatchTime?) {}
    func quiesceGuest(reason: String, until deadline: DispatchTime?) { quiesces.append(reason) }
    func settleHostForTermination(until deadline: DispatchTime?) { hostSettles += 1 }
    func resumeGuest(finished: @escaping @MainActor () -> Void) {
        resumesAsked += 1
        pending.append(finished)
    }
    func suspendGuestResident(reason: String, finished: @escaping @MainActor () -> Void) {
        suspends += 1
        finished()
    }
    func guestProcessorTime() async -> UInt64? { processorTime }

    /// The runtime returns the resume asked first.
    func completeOldestResume() {
        guard !pending.isEmpty else { return }
        pending.removeFirst()()
    }
}

@MainActor
private final class ShellMedia: MediaBackgroundEffects {
    var ops: [AndroidMediaOp] = []
    func armGuestGPUHold(after seconds: TimeInterval) {}
    func holdGuestGPUWhenIdle(quiet: TimeInterval) {}
    var guestDisplayActive: Bool? { true }
    func pressPowerKey() {}
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool { true }
    func setPageCacheTrimming(_ enabled: Bool) {}
    func setBackgroundThrottle(_ enabled: Bool) {}
    func setBackgroundBoost(_ raised: Bool) {}
    func setMicrophoneClosed(_ closed: Bool) {}
    func setAudioBackground(_ mode: AudioBackground) {}
    func setMediaSessionPaused(_ paused: Bool) {}
    func stopPictureInPicture() {}
    func dispatchMedia(_ op: AndroidMediaOp, package: String) { ops.append(op) }
}

@MainActor
private final class ShellHandle: PauseTimerHandle {
    let due: Double
    let action: (@MainActor () -> Void)?
    var cancelled = false
    var delivered = false
    init(due: Double, action: (@MainActor () -> Void)?) {
        self.due = due
        self.action = action
    }
    func cancel() { cancelled = true }
}

/// Timers and assertions that run when the test moves time, and that can
/// deliver a callback after it was withdrawn: a main-actor hop that was
/// already on its way when the handle was cancelled.
@MainActor
private final class ShellTimers: PauseTimers {
    var now = 1_000.0
    private(set) var timers: [ShellHandle] = []
    private(set) var assertions: [ShellHandle] = []

    var liveTimers: Int { timers.filter { !$0.cancelled && !$0.delivered }.count }
    var liveAssertions: Int { assertions.filter { !$0.cancelled }.count }

    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle {
        let handle = ShellHandle(due: now + seconds, action: action)
        timers.append(handle)
        return handle
    }

    func keepScheduled(named name: String) -> any PauseTimerHandle {
        let handle = ShellHandle(due: .infinity, action: nil)
        assertions.append(handle)
        return handle
    }

    /// The timers armed since `count` timers existed that are still live.
    func live(since count: Int) -> [ShellHandle] {
        timers.dropFirst(count).filter { !$0.cancelled && !$0.delivered }
    }

    func deliver(_ handle: ShellHandle) {
        handle.delivered = true
        handle.action?()
    }

    func advance(by seconds: Double) {
        let target = now + seconds
        while let next = timers.filter({ !$0.cancelled && !$0.delivered && $0.due <= target }).min(by: { $0.due < $1.due }) {
            now = max(now, next.due)
            deliver(next)
        }
        now = target
    }
}

@MainActor
private final class ShellRig {
    let effects = ShellEffects()
    let media = ShellMedia()
    let timers = ShellTimers()
    var controller: PauseController?
    var guest: PauseController { controller! }
    /// The marker's directory, removed when the rig goes.
    private let scratch: ScratchDirectory

    init() throws {
        scratch = try ScratchDirectory("andarium-pause-shell-")
        let timers = timers
        controller = PauseController(
            effects: effects, marker: PauseMarker(url: scratch.url.appendingPathComponent("pause.json")),
            runClock: GuestRunClock(), spaceWait: { _ in },
            media: MediaBackground(
                effects: media, timers: timers, mode: { .media }, run: { MediaRunConditions() },
                now: { timers.now }))
        guest.guestDidStart()
    }

    /// Android plays and its sound reaches the output.
    func play() {
        guest.mediaSessionDidChange(musicSession(), uptimeMs: nil, guestRun: guest.guestRun)
        guest.audioEvent(.outputStarted)
    }

    /// Lets the tasks that wait on the main actor run until `condition` holds.
    func until(_ condition: () -> Bool) async {
        for _ in 0..<500 where !condition() { await Task.yield() }
    }

    /// Begins a space pause and starts settling it, as the runtime does.
    func settle() -> Task<SpaceSuspension?, Never> {
        let controller = guest
        return Task { @MainActor in await controller.settleSpacePause() }
    }

    /// What a join read of its task: set on the main actor by a task of its
    /// own, so the join never waits on the task it judges.
    @MainActor
    private final class Outcome<T: Sendable> {
        var finished = false
        var result: T?
    }

    /// Waits for `task` for at most `turns` polls of 5 ms and returns nil at
    /// the bound, whether or not the task ever finishes: a structured join (a
    /// task group with a timer child) cannot end before a child that waits on
    /// a callback that never comes, because cancelling does not end a
    /// suspended continuation. The task is watched from a task of its own and
    /// polled, so the join returns at the bound with an issue for the caller
    /// to record; a task still suspended then is left behind. The bound counts
    /// the join's own turns, not host time, which the package's other tests
    /// can hold for longer than any bound here.
    func join<T: Sendable>(_ task: Task<T, Never>, within turns: Int = 2000) async -> T? {
        let outcome = Outcome<T>()
        Task { @MainActor in
            outcome.result = await task.value
            outcome.finished = true
        }
        for _ in 0..<turns where !outcome.finished {
            try? await Task.sleep(for: .milliseconds(5))
        }
        guard outcome.finished else {
            task.cancel()
            return nil
        }
        return outcome.result
    }
}

@MainActor
struct PauseShellTests {
    // MARK: R3: the space pauser's retry belongs to its run

    @Test func theRetryOfAnEndedRunNeitherSuspendsNorUnpausesTheNextRun() async throws {
        let rig = try ShellRig()
        let began = rig.guest.beginSpacePause()
        #expect(began)
        let old = rig.settle()
        // The suspension is unconfirmed: the retry wakes the guest first.
        await rig.until { rig.effects.pending.count == 1 }
        #expect(rig.effects.pending.count == 1)

        rig.guest.guestDidEnd()
        rig.guest.guestDidStart()
        let beganAgain = rig.guest.beginSpacePause()
        #expect(beganAgain)
        let suspends = rig.effects.suspends
        rig.effects.completeOldestResume()
        // The result of a retry that is not its pause's is nil (a nil of the
        // task's own type); the join's nil is a timeout, told apart by the
        // task having finished.
        guard let result = await rig.join(old) else {
            Issue.record("the old retry never returned")
            return
        }
        #expect(result == nil, "the old retry reported on a pause that was not its own")
        #expect(rig.guest.isPausedForSpace, "the old retry cleared the next run's pause")
        #expect(rig.effects.suspends == suspends, "the old retry suspended the next run's guest")
    }

    /// The run ends while the retry waits for its wake, and the runtime never
    /// returns that resume: the retry returns anyway, with nothing done to
    /// the guest, because its pause ended with the run.
    @Test func theRetryOfARunThatEndedReturnsWithoutItsWakeBeingAnswered() async throws {
        let rig = try ShellRig()
        #expect(rig.guest.beginSpacePause())
        let retry = rig.settle()
        await rig.until { rig.effects.pending.count == 1 }
        #expect(rig.effects.pending.count == 1, "the retry did not ask for its wake")

        rig.guest.guestDidEnd()
        let suspends = rig.effects.suspends
        guard let result = await rig.join(retry, within: 400) else {
            Issue.record("the retry stayed suspended behind the wake of a run that ended")
            return
        }
        #expect(result == nil, "the retry of an ended run reported on its pause")
        #expect(rig.effects.suspends == suspends, "the retry of an ended run suspended a guest")
    }

    /// The person resumes the guest while the retry waits for its wake: the
    /// pause is over, and the retry does not wait for a callback that may not
    /// come.
    @Test func thePersonsResumeEndsTheRetryThatWaitsForItsWake() async throws {
        let rig = try ShellRig()
        #expect(rig.guest.beginSpacePause())
        let retry = rig.settle()
        await rig.until { rig.effects.pending.count == 1 }
        #expect(rig.effects.pending.count == 1, "the retry did not ask for its wake")

        let resumed = rig.guest.resumeFromSpacePause(finished: {})
        #expect(resumed)
        guard let result = await rig.join(retry, within: 400) else {
            Issue.record("the retry stayed suspended behind a wake after the person's resume")
            return
        }
        #expect(result == nil, "the retry reported on a pause the person had ended")
    }

    // MARK: D8: the retry and the person's resume count

    /// Two resumes are physically pending (the lifecycle's and the retry's
    /// wake), and the person asks for a third: the runtime is never asked for
    /// it. The limit is the design's, two, written here as a literal.
    @Test func theRetryWakeAndThePersonsResumeNeverMakeThreeResumesPending() async throws {
        let rig = try ShellRig()
        rig.guest.didEnterBackground()
        rig.guest.willEnterForeground()
        #expect(rig.effects.pending.count == 1, "the return to the front did not ask for its resume")
        let began = rig.guest.beginSpacePause()
        #expect(began)
        let settling = rig.settle()
        // The retry's wake is the second pending resume: established first.
        await rig.until { rig.effects.pending.count == 2 }
        #expect(rig.effects.pending.count == 2, "the retry did not ask for its wake: \(rig.effects.pending.count) pending")

        // The person's resume would be the third: refused, not asked.
        let resumed = rig.guest.resumeFromSpacePause(finished: {})
        #expect(!resumed, "the person's resume was admitted over two pending resumes")
        #expect(rig.effects.pending.count == 2, "the person's resume made \(rig.effects.pending.count) pending")

        // A new pause is not admitted over two pending resumes either.
        #expect(!rig.guest.beginSpacePause(), "a pause began over two pending resumes")
        #expect(rig.effects.pending.count == 2)

        // Whatever comes back, nothing stays pending, and the retry returns.
        for _ in 0..<4 { rig.effects.completeOldestResume() }
        #expect(rig.effects.pending.isEmpty)
        #expect(await rig.join(settling) != nil, "the retry never returned")
    }

    // MARK: I12: what is held ends with its controller

    @Test func droppingTheControllerEndsItsTimersAndAssertions() throws {
        let rig = try ShellRig()
        rig.play()
        rig.guest.didEnterBackground()
        #expect(rig.guest.phase == .media)
        rig.guest.audioEvent(.silence)
        #expect(rig.timers.liveTimers >= 1)
        #expect(rig.timers.liveAssertions == 1)

        rig.controller = nil

        #expect(rig.timers.liveTimers == 0, "a timer outlived the controller")
        #expect(rig.timers.liveAssertions == 0, "an assertion outlived the controller")
    }

    // MARK: A timer's callback delivered late

    @Test func aTimerCallbackDeliveredLateDoesNotUnregisterTheNextRunsTimer() throws {
        let rig = try ShellRig()
        rig.play()
        rig.guest.didEnterBackground()
        let armed = rig.timers.timers.count
        rig.guest.audioEvent(.silence)
        let graceOfFirstRun = rig.timers.live(since: armed)
        #expect(graceOfFirstRun.count == 1)

        // The first run ends with that callback already on its way.
        rig.guest.guestDidEnd()
        rig.guest.willEnterForeground()
        rig.guest.guestDidStart()
        rig.play()
        rig.guest.didEnterBackground()
        let armedBySecond = rig.timers.timers.count
        rig.guest.audioEvent(.silence)
        let graceOfSecondRun = rig.timers.live(since: armedBySecond)
        #expect(graceOfSecondRun.count == 1)

        rig.timers.deliver(graceOfFirstRun[0])
        #expect(rig.guest.phase == .media, "the first run's grace ended the second run's media")
        rig.guest.willEnterForeground()

        #expect(rig.timers.liveTimers == 0, "the second run's timer was left running after the return")
        #expect(rig.guest.phase == .foreground)
    }

    // MARK: R1: a frame read of an earlier run

    @Test func aFrameOfTheRunThatEndedIsNotTheNewRunsMedia() throws {
        let rig = try ShellRig()
        let first = rig.guest.guestRun
        rig.guest.mediaSessionDidChange(musicSession(), uptimeMs: nil, guestRun: first)
        rig.guest.guestDidRestart()
        // The new kernel's own sound, of no session the host knows.
        rig.guest.audioEvent(.outputStarted)
        // The frame the reader had read before the restart arrives.
        rig.guest.mediaSessionDidChange(musicSession(), uptimeMs: nil, guestRun: first)
        #expect(rig.guest.mediaState.session == nil, "a frame of the earlier run was taken for the new one's")

        rig.guest.didEnterBackground()
        rig.timers.advance(by: 700)
        #expect(rig.guest.phase == .paused)
    }
}

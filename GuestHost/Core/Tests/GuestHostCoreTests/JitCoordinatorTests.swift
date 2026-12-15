// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCoreTestSupport
import Testing

@testable import GuestHostCore

private let shape = JitShape(memoryMiB: 4096, processorCount: 6)

/// The application that owns the coordinator, as a test plays it.
@MainActor
private final class FakeHost: JitCoordinatorHost {
    var driver: FakeDriver?
    var guest: JitShape? = shape
    var home = true
    var active = true
    private(set) var timeouts = 0
    private(set) var quietEnds = 0

    var jitDriver: (any JitDriver)? { driver }
    var jitGuestShape: JitShape? { guest }
    var jitHomeShowing: Bool { home }
    var jitHomeShowingWithGuest: Bool { home && guest != nil }
    var jitApplicationActive: Bool { active }
    func jitAnnounceTimeout() { timeouts += 1 }
    func jitWaitEndedQuietly() { quietEnds += 1 }
}

/// A sleep that lasts until the test says so.
@MainActor
private final class SleepGate {
    private var waiting: CheckedContinuation<Void, Never>?
    var isWaiting: Bool { waiting != nil }

    func wait() async {
        await withCheckedContinuation { waiting = $0 }
    }

    func release() {
        waiting?.resume()
        waiting = nil
    }
}

/// The sleeps of the wait's deadline, as a test plays them: each lasts until
/// `release`, or until its task is cancelled (as `Task.sleep` does), which is
/// counted.
@MainActor
private final class DeadlineSleeps {
    private(set) var started: [Duration] = []
    private(set) var cancelled = 0
    private var sleepers: [Int: CheckedContinuation<Void, Never>] = [:]
    var isSleeping: Bool { !sleepers.isEmpty }

    func sleep(_ duration: Duration) async {
        let number = started.count
        started.append(duration)
        await withTaskCancellationHandler {
            await withCheckedContinuation { sleepers[number] = $0 }
        } onCancel: {
            Task { @MainActor in
                self.cancelled += 1
                self.sleepers.removeValue(forKey: number)?.resume()
            }
        }
    }

    /// Every sleep that lasts ends now.
    func release() {
        let ending = sleepers
        sleepers = [:]
        for sleeper in ending.values { sleeper.resume() }
    }
}

/// Turns of the main actor, for as long as `condition` is false (and at most a
/// few thousand): a wait that never reaches it ends the test with the failed
/// expectation rather than waiting for ever.
@MainActor
private func turns(until condition: () -> Bool) async {
    for _ in 0..<5000 where !condition() { await Task.yield() }
}

@MainActor
private struct Rig {
    let coordinator: JitCoordinator
    let host: FakeHost
    let driver: FakeDriver
    let clock: StepClock
    let lines: RecordedLines
    let link: FakeLink
    /// The sleeps of the watch for a late attach, which last until released.
    let watch = DeadlineSleeps()

    init(
        available: Bool = true, policy: JitLaunchPolicy = .automatic, withDriver: Bool = true,
        step: TimeInterval = 1
    ) {
        let lines = RecordedLines()
        coordinator = JitCoordinator(
            status: JitStatus(available: available, policy: policy), logPrefix: "App", engineName: "interpreter",
            fallbackLine: { $0.fallbackWhenNotUsed.map { "Started without JIT: \($0)" } })
        host = FakeHost()
        driver = FakeDriver()
        clock = StepClock()
        clock.step = step
        link = FakeLink(bundleIdentifier: "com.example.app")
        self.lines = lines
        host.driver = withDriver ? driver : nil
        coordinator.host = host
        coordinator.stikDebug = link.link
        coordinator.log = { lines.all.append($0) }
        coordinator.console = { lines.console.append($0) }
        let clock = clock
        coordinator.waitClock = { clock.now }
        coordinator.waitSleep = { _ in
            clock.now += clock.step
            await Task.yield()
        }
        let watch = watch
        coordinator.watchSleep = { await watch.sleep($0) }
    }
}

/// Why a wait of Home's call to StikDebug may not go on.
enum WaitStops: CaseIterable {
    case jitNotOffered, launchKeepsTheEngine, homeLeft, memoryPreparedElsewhere
}

/// What ends the watch for a debugger that attaches after a timeout.
enum WatchEnds: CaseIterable {
    case theApplicationLeaves, homeLeaves, itsLimitPasses, theCallIsMadeAgain, aStartEndsTheCall
}

/// How a wait ends before its deadline, which has to stop the deadline.
enum EarlyEnds: CaseIterable {
    case theDebuggerIsSeenByThePoll, thePollTimesOut, theWaitMayNotGoOn, theCallIsNotOpened
    case theActivationPreparesTheMemory, aStartOrHomeGoingAwayEndsIt
}

/// The preparation, the wait and the start, as an application drives them.
@MainActor
@Suite(.serialized)
struct JitCoordinatorTests {
    // MARK: The preparation

    @Test func launchAndPreparingEachWaitForTheirOwnFrame() async {
        let rig = Rig()
        rig.driver.attached = true
        let firstFrame = AsyncStream<Void>.makeStream()
        let preparingFrame = AsyncStream<Void>.makeStream()
        var frames: [JitRegion] = []
        rig.coordinator.deferLaunchPreparation { [weak coordinator = rig.coordinator] in
            guard let region = coordinator?.status.region else { return }
            frames.append(region)
            switch region {
            case .unprepared: for await _ in firstFrame.stream {}
            case .preparing: for await _ in preparingFrame.stream {}
            default: Issue.record("Unexpected region state at the frame wait")
            }
        } prepare: { [weak coordinator = rig.coordinator] in
            coordinator?.prepareIfAttached(standard: shape)
        }

        // Activation and Home can ask before the first screen has rendered.
        rig.coordinator.prepareIfAttached(standard: shape)
        #expect(!rig.coordinator.requestInFlight)
        let appeared = Task { await rig.coordinator.firstScreenAppeared() }
        for _ in 0..<100 where frames.isEmpty { await Task.yield() }
        #expect(frames == [.unprepared])
        #expect(rig.coordinator.status.region == .unprepared)
        #expect(rig.driver.asked.isEmpty)
        firstFrame.continuation.finish()
        await appeared.value

        for _ in 0..<100 where frames.count < 2 { await Task.yield() }
        #expect(frames == [.unprepared, .preparing(shape)])
        #expect(rig.coordinator.status.region == .preparing(shape))
        #expect(rig.coordinator.requestInFlight)
        #expect(rig.driver.asked.isEmpty)
        preparingFrame.continuation.finish()
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.count == 1)
        #expect(rig.coordinator.currentStatus.state == .active)
    }

    @Test(arguments: [true, false])
    func aDebuggerLostBeforeTheFirstFrameLeavesAStartQuestion(attachedAtLaunch: Bool) async {
        let rig = Rig()
        rig.driver.attached = attachedAtLaunch
        let firstFrame = AsyncStream<Void>.makeStream()
        var waiting = false
        rig.coordinator.deferLaunchPreparation(standard: shape) {
            waiting = true
            for await _ in firstFrame.stream {}
        } prepare: { [weak coordinator = rig.coordinator] in
            coordinator?.prepareIfAttached()
        }
        #expect(rig.coordinator.status.debuggerAttached == attachedAtLaunch)
        if !attachedAtLaunch {
            rig.driver.attached = true
            rig.coordinator.prepareIfAttached()
        }
        #expect(rig.coordinator.status.hasJitIntent)
        let appeared = Task { await rig.coordinator.firstScreenAppeared() }
        for _ in 0..<100 where !waiting { await Task.yield() }
        #expect(waiting)
        rig.driver.attached = false
        var reason: JitQuestion.Reason?
        let result = await rig.coordinator.decideStartAsking(shape) { question in
            reason = question.reason
            question.answer(.stop)
        }
        #expect(reason == .noDebugger)
        #expect(result == .stopped)
        #expect(rig.driver.asked.isEmpty)
        firstFrame.continuation.finish()
        await appeared.value

        // Even if a start claimed the launch, Home still has the launch shape
        // to use when the guest is erased.
        rig.host.guest = nil
        rig.driver.attached = true
        rig.coordinator.prepareIfAttached()
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.count == 1 && rig.driver.asked.first?.shape == shape)
    }

    @Test func aDebuggerLostDuringThePreparingFrameIsNeverAsked() async {
        let rig = Rig()
        rig.driver.attached = true
        rig.driver.answer = .noDebugger
        var waits = 0
        rig.coordinator.deferLaunchPreparation(standard: shape) { [driver = rig.driver] in
            await JitFrameWait.wait { _ in
                waits += 1
                // Neither wait receives a tick. Disconnect only after the
                // first deadline, once preparation has subscribed.
                if waits == 2 { driver.attached = false }
                return nil
            }
        } prepare: { [weak coordinator = rig.coordinator] in
            coordinator?.prepareIfAttached()
        }
        await rig.coordinator.firstScreenAppeared()
        #expect(rig.coordinator.status.region == .preparing(shape))

        var reason: JitQuestion.Reason?
        let result = await rig.coordinator.decideStartAsking(shape) { question in
            reason = question.reason
            question.answer(.stop)
        }
        #expect(waits == 2)
        #expect(reason == .noDebugger)
        #expect(result == .stopped)
        #expect(rig.driver.asked.isEmpty)
        #expect(rig.coordinator.lastPrepareAnswer == .noDebugger)
        #expect(!rig.coordinator.requestInFlight)
    }

    @Test func stopCancelsAnEarlyStartsFrameWait() async {
        let rig = Rig()
        rig.driver.attached = true
        var waiting = false
        var unsubscribed = false
        rig.coordinator.deferLaunchPreparation {
            await JitFrameWait.wait { _ in
                waiting = true
                return { unsubscribed = true }
            }
        } prepare: {
            Issue.record("A cancelled start consumed the launch preparation")
        }
        let start = Task {
            await rig.coordinator.decideStartAsking(shape) { _ in
                Issue.record("A stopped start showed a question")
            }
        }
        for _ in 0..<100 where !waiting { await Task.yield() }
        #expect(waiting)
        rig.coordinator.stopAskingStart()
        for _ in 0..<100 where !unsubscribed { await Task.yield() }
        #expect(unsubscribed)
        #expect(await start.value == .stopped)
        #expect(rig.driver.asked.isEmpty)
    }

    @Test func aStartPastItsBoundDoesNotPrepareWhenTheLaunchFrameArrives() async {
        let rig = Rig()
        rig.driver.attached = true
        let firstFrame = AsyncStream<Void>.makeStream()
        var waiting = false
        rig.coordinator.deferLaunchPreparation {
            waiting = true
            for await _ in firstFrame.stream {}
        } prepare: {
            Issue.record("An expired start consumed the launch preparation")
        }
        var questionShown = false
        let start = Task {
            await rig.coordinator.decideStartAsking(shape, boundSeconds: 1) { question in
                questionShown = true
                question.answer(.stop)
            }
        }
        for _ in 0..<100 where !waiting { await Task.yield() }
        #expect(waiting)
        rig.clock.now += 2
        firstFrame.continuation.finish()
        #expect(await start.value == .stopped)
        #expect(questionShown)
        #expect(rig.driver.asked.isEmpty)
    }

    @Test func nothingIsAskedOfADebuggerThatIsNotAttached() async {
        let rig = Rig()
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.isEmpty)
        #expect(rig.coordinator.currentStatus.state == .off)
    }

    @Test func anAttachedDebuggerIsAskedForTheGuestOnceAndThePreparationStands() async {
        let rig = Rig()
        rig.driver.attached = true
        rig.coordinator.prepareIfAttached(standard: shape)
        #expect(rig.coordinator.currentStatus.state == .preparing)
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.count == 1)
        #expect(rig.driver.asked.first?.wanted == true && rig.driver.asked.first?.shape == shape)
        #expect(rig.coordinator.currentStatus.state == .active)
        #expect(rig.coordinator.lastPrepareAnswer == .ready)
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.count == 1, "memory that is prepared is not asked for again")
    }

    @Test func aRequestIsInFlightFromItsBeginningToItsAnswer() async {
        let rig = Rig()
        #expect(!rig.coordinator.requestInFlight)
        rig.driver.attached = true
        rig.coordinator.prepareIfAttached(standard: shape)
        #expect(rig.coordinator.requestInFlight, "the request went out and has not answered")
        await rig.coordinator.waitForJit()
        #expect(!rig.coordinator.requestInFlight)
    }

    @Test func aDebuggerThatLeftBeforeItServedLeavesNothingBehindAndIsAskedAgain() async {
        let rig = Rig()
        rig.driver.attached = true
        rig.driver.answer = .noDebugger
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        #expect(rig.coordinator.currentStatus.state == .off)
        rig.driver.attached = true
        rig.driver.answer = .ready
        rig.coordinator.prepareIfAttached()
        await rig.coordinator.waitForJit()
        #expect(rig.coordinator.currentStatus.state == .active)
        #expect(rig.driver.asked.count == 2)
    }

    @Test func aFailureStandsForTheProcess() async {
        let rig = Rig()
        rig.driver.attached = true
        rig.driver.answer = .failed
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        rig.coordinator.prepareIfAttached()
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.count == 1)
        #expect(rig.coordinator.currentStatus.state == .failed)
    }

    @Test func aGuestTheMemoryDoesNotHoldIsTheCardThatNeedsANewProcess() async {
        let rig = Rig()
        rig.driver.attached = true
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        rig.driver.fits = false
        #expect(rig.coordinator.currentStatus.state == .needsReopen)
        rig.driver.fits = true
        #expect(rig.coordinator.currentStatus.state == .active)
    }

    @Test func aLaunchThatKeepsTheEngineTellsAnAttachedDebuggerToLeave() async {
        let rig = Rig(policy: .forceGadgets)
        rig.driver.attached = true
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.count == 1)
        #expect(rig.driver.asked.first?.wanted == false)
    }

    @Test func whereTheJitIsNotAvailableNothingIsRead() async {
        let rig = Rig(available: false)
        rig.driver.attached = true
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.isEmpty)
        #expect(!rig.coordinator.currentStatus.debuggerAttached)
    }

    // MARK: A start

    @Test func aStartWithoutADebuggerRunsWithoutTheJitAndSaysWhy() async {
        let rig = Rig()
        let usesJit = await rig.coordinator.startOnJit(shape)
        #expect(!usesJit)
        #expect(rig.lines.all == ["Started without JIT: noDebugger"])
        #expect(rig.coordinator.lastStartFallback == .noDebugger)
    }

    @Test func aStartThatFindsTheMemoryPreparedUsesTheJitAndSaysNothingOfAFallBack() async {
        let rig = Rig()
        rig.driver.attached = true
        rig.coordinator.prepareIfAttached(standard: shape)
        await rig.coordinator.waitForJit()
        let usesJit = await rig.coordinator.startOnJit(shape)
        #expect(usesJit)
        #expect(rig.lines.all.isEmpty)
        #expect(rig.coordinator.lastStartFallback == nil)
    }

    @Test func aStartAsksADebuggerThatAttachedWithoutASignAndWaitsForTheAnswer() async {
        let rig = Rig(step: 0)
        rig.driver.attached = true
        rig.driver.holds = true
        let start = Task { await rig.coordinator.startOnJit(shape) }
        for _ in 0..<100 where !rig.coordinator.preparingJit { await Task.yield() }
        #expect(rig.coordinator.preparingJit)
        rig.driver.letGo()
        #expect(await start.value)
        #expect(!rig.coordinator.preparingJit)
    }

    /// The unbounded start is the one Andarium makes: it has no deadline, so a
    /// preparation that ends long after any bound still is the start's answer,
    /// and the start says the same lines as it always did.
    @Test(arguments: [(JitAnswer.ready, true), (.noDebugger, false)])
    func anUnboundedStartDecidesHoweverLateItsPreparationEnds(answer: JitAnswer, usesJit: Bool) async {
        let rig = Rig(step: 0)
        rig.driver.attached = true
        rig.driver.holds = true
        rig.driver.answer = answer
        let start = Task { await rig.coordinator.startOnJit(shape) }
        for _ in 0..<100 where !rig.coordinator.preparingJit { await Task.yield() }
        #expect(rig.coordinator.preparingJit)
        rig.clock.now += 1_000_000
        rig.driver.letGo()
        #expect(await start.value == usesJit)
        #expect(!rig.coordinator.preparingJit)
        if usesJit {
            #expect(rig.lines.console == ["App: JIT prepared for 4096 MiB, 6 vCPUs", "App: JIT ready"])
            #expect(rig.lines.all.isEmpty)
            #expect(rig.coordinator.lastStartFallback == nil)
        } else {
            #expect(rig.lines.console == ["App: JIT was not prepared (noDebugger)"])
            #expect(rig.lines.all == ["Started without JIT: noDebugger"])
            #expect(rig.coordinator.lastStartFallback == .noDebugger)
        }
    }

    @Test func aStartWhereTheJitIsNotAvailableRunsWithoutItAndAsksNothing() async {
        let rig = Rig(available: false)
        rig.driver.attached = true
        let usesJit = await rig.coordinator.startOnJit(shape)
        #expect(!usesJit)
        #expect(rig.driver.asked.isEmpty)
        #expect(rig.lines.all == ["Started without JIT: unsupported"])
    }

    @Test func aStartThatKeepsTheEngineSaysWhy() async {
        let rig = Rig(policy: .forceGadgets)
        let usesJit = await rig.coordinator.startOnJit(shape)
        #expect(!usesJit)
        #expect(rig.lines.all == ["Started without JIT: disabled"])
    }

    // MARK: The bounded start

    @Test func aBoundedStartThatFindsNoDebuggerGoesOnWithTheReason() async {
        let rig = Rig()
        let result = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(result == .withoutJit(.noDebugger))
    }

    @Test func aBoundedStartThatFindsTheJitReadyUsesIt() async {
        let rig = Rig()
        rig.driver.attached = true
        let result = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(result == .jit)
    }

    @Test func aBoundedStartNeverWaitsLongerThanItsBound() async {
        let rig = Rig(step: 10)
        rig.driver.attached = true
        rig.driver.holds = true
        let before = rig.clock.now
        let result = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(result == .timedOut)
        let waited = rig.clock.now - before
        #expect(waited >= 60 && waited < 70, "the wait's own clock says it ended at the bound, \(waited) s")
        #expect(!rig.coordinator.preparingJit)
        // The preparation goes on and a later start finds its result.
        rig.driver.letGo()
        await rig.coordinator.waitForJit()
        let later = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(later == .jit)
    }

    // MARK: A start that timed out is over

    /// A bounded start that timed out while the preparation was held, then
    /// the preparation ending with `answer`: what the rig says afterwards.
    private func timedOutThenEnded(
        _ answer: JitAnswer, stillAttached: Bool = false
    ) async -> Rig {
        let rig = Rig(step: 10)
        rig.driver.attached = true
        rig.driver.holds = true
        rig.driver.detaches = !stillAttached
        rig.driver.answer = answer
        let result = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(result == .timedOut)
        rig.driver.letGo()
        await rig.coordinator.waitForJit()
        for _ in 0..<50 { await Task.yield() }
        return rig
    }

    @Test func aTimedOutStartThatItsPreparationEndsFailedAfterSaysNothingAndWritesNothing() async {
        let rig = await timedOutThenEnded(.failed)
        #expect(rig.lines.all.isEmpty, "the start's own sentence is the application's to say once")
        #expect(!rig.lines.console.contains { $0.contains("JIT ready") })
        #expect(rig.coordinator.lastStartFallback == nil)
        #expect(!rig.coordinator.preparingJit)
        #expect(rig.driver.asked.count == 1)
        // The preparation is what survived: its answer stands for the process.
        #expect(rig.coordinator.lastPrepareAnswer == .failed)
    }

    @Test func aTimedOutStartThatItsPreparationEndsWithNoDebuggerAfterDoesNotAskAgain() async {
        let rig = await timedOutThenEnded(.noDebugger, stillAttached: true)
        #expect(rig.driver.attached, "a debugger is attached at the re-read, which a stale start would ask")
        #expect(rig.driver.asked.count == 1, "an expired start never retries")
        #expect(rig.lines.all.isEmpty)
        #expect(!rig.lines.console.contains { $0.contains("JIT ready") })
        #expect(rig.coordinator.lastStartFallback == nil)
        #expect(!rig.coordinator.preparingJit, "an expired start does not set the boot screen's line again")
    }

    @Test func aTimedOutStartThatItsPreparationEndsReadyAfterDoesNotSayTheJitIsReady() async {
        let rig = await timedOutThenEnded(.ready)
        #expect(!rig.lines.console.contains { $0.contains("JIT ready") }, "\(rig.lines.console)")
        #expect(rig.lines.all.isEmpty)
        #expect(rig.coordinator.lastStartFallback == nil)
        // A later start finds the preparation and is the one that says it.
        let later = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(later == .jit)
        #expect(rig.lines.console.filter { $0 == "App: JIT ready" }.count == 1)
    }

    /// The answer comes while the start's watcher sleeps, as it does between
    /// two of its looks: the start has to be over at its deadline by itself,
    /// not by the watcher's next look.
    @Test(arguments: [(-0.001, true), (0.0, false), (0.001, false)])
    func anAnswerAtTheDeadlineIsTheStartsOnlyBeforeIt(offset: Double, usesJit: Bool) async {
        let rig = Rig(step: 0)
        let gate = SleepGate()
        rig.coordinator.waitSleep = { _ in await gate.wait() }
        rig.driver.attached = true
        rig.driver.holds = true
        let deadline = rig.clock.now + 60
        let start = Task { await rig.coordinator.startOnJit(shape, boundSeconds: 60) }
        for _ in 0..<100 where rig.driver.asked.isEmpty || !gate.isWaiting { await Task.yield() }
        #expect(rig.driver.asked.count == 1 && gate.isWaiting)
        rig.clock.now = deadline + offset
        rig.driver.letGo()
        // The start's own task ends with the answer; then the watcher looks.
        for _ in 0..<50 { await Task.yield() }
        gate.release()
        let result = await start.value
        #expect(result == (usesJit ? .jit : .timedOut), "answer at the deadline \(offset)")
        #expect(rig.lines.console.contains { $0.contains("JIT ready") } == usesJit)
        #expect(rig.coordinator.lastStartFallback == nil)
        #expect(!rig.coordinator.preparingJit)
    }

    @Test func aSecondStartWhileTheExpiredPreparationEndsIsTheOneThatSaysWhatItDid() async {
        let rig = Rig(step: 0)
        rig.driver.attached = true
        rig.driver.holds = true
        rig.driver.answer = .failed
        let first = Task { await rig.coordinator.startOnJit(shape, boundSeconds: 60) }
        for _ in 0..<100 where rig.driver.asked.isEmpty { await Task.yield() }
        rig.clock.now += 60
        #expect(await first.value == .timedOut)
        // The next start waits for the same preparation.
        let second = Task { await rig.coordinator.startOnJit(shape, boundSeconds: 60) }
        for _ in 0..<100 where !rig.coordinator.preparingJit { await Task.yield() }
        #expect(rig.coordinator.preparingJit, "the boot screen of the second start says Preparing JIT")
        for _ in 0..<20 { await Task.yield() }
        #expect(rig.coordinator.preparingJit, "the first start does not end it")
        rig.driver.letGo()
        #expect(await second.value == .withoutJit(.failed))
        #expect(rig.lines.all == ["Started without JIT: failed"], "one line, the second start's")
        #expect(rig.coordinator.lastStartFallback == .failed)
        #expect(rig.driver.asked.count == 1)
        for _ in 0..<50 { await Task.yield() }
        #expect(rig.lines.all.count == 1)
    }

    /// The process is held between the start and its first decision (Start
    /// tapped, the application suspended for the whole bound): the deadline
    /// has passed before the decision runs, so it does nothing at all, not
    /// even ask the debugger or put up the boot screen's line.
    @Test(arguments: [JitAnswer.ready, .failed, .noDebugger])
    func aStartWhoseTimeIsUpBeforeItsDecisionBeginsDoesNothingAtAll(answer: JitAnswer) async {
        let rig = Rig(step: 0)
        rig.driver.attached = true
        rig.driver.answer = answer
        let clock = rig.clock
        // The first read sets the deadline; the next one is a minute past it.
        var reads = 0
        rig.coordinator.waitClock = {
            reads += 1
            if reads > 1 { clock.now += 1000 }
            return clock.now
        }
        let result = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(result == .timedOut)
        // The decision queued with the start runs now.
        for _ in 0..<50 { await Task.yield() }
        await rig.coordinator.waitForJit()
        #expect(rig.driver.asked.isEmpty, "an expired start never asks the debugger")
        #expect(!rig.coordinator.preparingJit)
        #expect(rig.lines.all.isEmpty)
        #expect(rig.lines.console.isEmpty)
        #expect(rig.coordinator.lastStartFallback == nil)
        #expect(rig.coordinator.status.region == .unprepared)
        // Nothing of it is left: the next start is the one that asks, and decides.
        rig.coordinator.waitClock = { clock.now }
        let later = await rig.coordinator.startOnJit(shape, boundSeconds: 60)
        #expect(later == (answer == .ready ? .jit : .withoutJit(answer)))
        #expect(rig.driver.asked.count == 1)
    }

    // MARK: Home's call to StikDebug

    @Test func turnOnOpensStikDebugWithThisProcessAndTheDebuggerEndsTheWait() async {
        let rig = Rig()
        rig.coordinator.refresh()
        #expect(rig.coordinator.stikDebugOpenable && rig.coordinator.turnOnOffered)
        rig.coordinator.turnOn()
        #expect(rig.coordinator.currentStatus.state == .waiting)
        await turns { !rig.link.opened.isEmpty }
        #expect(
            rig.link.opened.map(\.absoluteString)
                == ["stikdebug://enable-jit?bundle-id=com.example.app&pid=4242&script-name=universal.js"])
        rig.driver.attached = true
        await rig.coordinator.waitForStikDebugCall()
        await rig.coordinator.waitForJit()
        #expect(rig.coordinator.currentStatus.state == .active)
        #expect(rig.host.timeouts == 0)
        #expect(rig.host.quietEnds == 0, "an attached debugger is not a quiet end")
    }

    @Test func aWaitThatGetsNoDebuggerTimesOutOnceAndTheCallCanBeMadeAgain() async {
        let rig = Rig(step: 5)
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await rig.coordinator.waitForStikDebugCall()
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 1)
        #expect(rig.host.quietEnds == 0, "a timeout is announced, not quiet")
        #expect(rig.coordinator.turnOnOffered)
        rig.coordinator.turnOn()
        #expect(rig.coordinator.currentStatus.state == .waiting)
        rig.coordinator.endStikDebugWait()
    }

    /// A wait that may not go on ends with nothing said, and the host is told
    /// once: what waited for it (a held request) is settled as at a timeout.
    @Test(arguments: WaitStops.allCases)
    func aWaitThatMayNotGoOnEndsQuietlyAndTheHostIsToldOnce(_ stop: WaitStops) async {
        let rig = Rig()
        rig.coordinator.refresh()
        rig.coordinator.waitSleep = { _ in
            switch stop {
            case .jitNotOffered: rig.coordinator.status.available = false
            case .launchKeepsTheEngine: rig.coordinator.status.policy = .forceGadgets
            case .homeLeft: rig.host.home = false
            case .memoryPreparedElsewhere: rig.coordinator.status.region = .prepared
            }
        }
        rig.coordinator.turnOn()
        #expect(rig.coordinator.status.state == .waiting)
        await rig.coordinator.waitForStikDebugCall()
        #expect(rig.coordinator.status.call == .none, "\(stop): the call stayed")
        #expect(rig.host.quietEnds == 1, "\(stop): told \(rig.host.quietEnds) times")
        #expect(rig.host.timeouts == 0)
    }

    @Test func aCallThatTheSystemDoesNotOpenTimesOutAtOnce() async {
        let rig = Rig()
        rig.link.opens = false
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        for _ in 0..<50 where rig.coordinator.currentStatus.state == .waiting { await Task.yield() }
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 1)
    }

    @Test func aStartEndsTheWaitAndNothingIsOfferedWhereStikDebugCannotBeOpened() async {
        let rig = Rig()
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        rig.coordinator.endStikDebugWait()
        #expect(rig.coordinator.currentStatus.state == .off)
        rig.link.installed = false
        rig.coordinator.refresh()
        #expect(!rig.coordinator.stikDebugOpenable && !rig.coordinator.turnOnOffered)
        rig.coordinator.turnOn()
        #expect(rig.coordinator.currentStatus.state == .off)
    }

    @Test(arguments: [
        (debugBuild: true, setting: String?.none, offered: false), (true, "1", true),
        (false, nil, true), (false, "0", false),
    ])
    func theCallIsOfferedOnlyWhereTheBuildsGateCountsAnAttachedDebugger(
        debugBuild: Bool, setting: String?, offered: Bool
    ) {
        let rig = Rig()
        let environment = setting.map { ["APP_JIT_DEBUGGER": $0] } ?? [:]
        rig.coordinator.stikDebug = JitDebuggerGate(setting: "APP_JIT_DEBUGGER")
            .offering(rig.link.link, in: environment, debugBuild: debugBuild)
        rig.coordinator.refresh()
        #expect(rig.coordinator.stikDebugOpenable == offered)
        #expect(rig.coordinator.turnOnOffered == offered)
        rig.coordinator.turnOn()
        #expect(rig.coordinator.currentStatus.state == (offered ? .waiting : .off))
        rig.coordinator.endStikDebugWait()
        if !offered { #expect(rig.link.opened.isEmpty) }
    }

    @Test func theWaitPausesWhileTheApplicationIsNotTheActiveOne() async {
        let rig = Rig()
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await Task.yield()
        let before = rig.clock.now
        rig.coordinator.settleStikDebugWait()
        await Task.yield()
        #expect(rig.clock.now == before, "nothing is read while the application is away")
        #expect(rig.coordinator.currentStatus.state == .waiting)
        rig.coordinator.endStikDebugWait()
    }

    /// The poll that sleeps when the application resigns is cancelled, and
    /// the return begins one again.
    @Test func thePollsSleepIsCancelledAsTheApplicationResignsAndTheReturnBeginsAnother() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.waitSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }
        #expect(sleeps.started.count == 1, "the poll did not sleep")

        rig.host.active = false
        rig.coordinator.refresh()
        rig.coordinator.settleStikDebugWait()
        await turns { sleeps.cancelled == 1 }
        #expect(sleeps.cancelled == 1, "the sleep of the poll was not cancelled")
        let reads = rig.driver.reads
        for _ in 0..<50 { await Task.yield() }
        #expect(sleeps.started.count == 1 && !sleeps.isSleeping, "the poll went on while the application was away")
        #expect(rig.driver.reads == reads)

        rig.host.active = true
        rig.coordinator.settleStikDebugWait()
        await turns { sleeps.started.count == 2 }
        #expect(sleeps.started.count == 2, "the return did not begin the poll again")
        rig.coordinator.endStikDebugWait()
    }

    // MARK: The wait's deadline

    /// The poll pauses while the application is not the active one (an iPad
    /// window beside StikDebug, a system alert, Control Center), and the wait
    /// still ends at its deadline: as a timeout, announced once, with nothing
    /// read from the debugger.
    @Test func aWaitStandingAtItsDeadlineWhileTheApplicationIsAwayEndsAsATimeout() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }
        #expect(sleeps.started == [.seconds(StikDebugRequest.waitLimit)])
        #expect(rig.coordinator.currentStatus.state == .waiting)
        let readsAtTheTap = rig.driver.reads

        rig.clock.now += StikDebugRequest.waitLimit
        sleeps.release()
        await turns { rig.coordinator.currentStatus.state != .waiting }
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 1)
        #expect(rig.host.quietEnds == 0, "a timeout is announced, not quiet")
        #expect(rig.driver.reads == readsAtTheTap, "the debugger was read after the tap")
        #expect(rig.driver.asked.isEmpty)
        #expect(rig.coordinator.turnOnOffered, "the call can be made again")
        #expect(!rig.coordinator.startWaitsForStikDebug, "a start held for the wait is let go")

        // The return says nothing more and starts no poll.
        rig.host.active = true
        rig.coordinator.settleStikDebugWait()
        await rig.coordinator.waitForStikDebugCall()
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 1)
        #expect(rig.driver.reads == readsAtTheTap)
        rig.coordinator.endStikDebugWait()
    }

    /// Both applications refresh the attachment as they resign, before the
    /// poll is paused, so a debugger that connects between two reads of the
    /// poll is seen first by that refresh. What the refresh left is no
    /// observation of the deadline: the wait still ends as a timeout, said
    /// once, with nothing read and nothing prepared while the application is
    /// away, and the return reads the debugger itself, serving it only if it
    /// is there.
    @Test(arguments: [false, true])
    func aDebuggerSeenAsTheApplicationResignedIsNoObservationAtTheDeadline(staysAttached: Bool) async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        let pollSleep = SleepGate()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.waitSleep = { _ in await pollSleep.wait() }
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping && pollSleep.isWaiting }

        // The debugger connects between two reads; the resign's refresh sees it.
        rig.driver.attached = true
        rig.host.active = false
        rig.coordinator.refresh()
        rig.coordinator.settleStikDebugWait()
        #expect(rig.coordinator.status.debuggerAttached, "the refresh did not see the debugger")
        rig.driver.attached = staysAttached
        let reads = rig.driver.reads

        rig.clock.now += StikDebugRequest.waitLimit
        sleeps.release()
        await turns { rig.coordinator.status.call == .timedOut || rig.coordinator.status.call == .none }
        #expect(rig.coordinator.status.call == .timedOut, "the wait did not end as a timeout")
        #expect(rig.host.timeouts == 1)
        #expect(rig.host.quietEnds == 0)
        #expect(rig.driver.reads == reads, "the debugger was read while the application was away")
        #expect(rig.driver.asked.isEmpty, "the memory was prepared while the application was away")
        #expect(!rig.coordinator.requestInFlight)
        // What Home shows while the application is still away is the timeout, not the attachment
        // the resign's refresh left, which nothing has read since.
        #expect(rig.coordinator.currentStatus.state == .timedOut, "the row does not show the timeout")
        #expect(rig.coordinator.turnOnOffered, "the call is not offered again")
        #expect(!rig.coordinator.startWaitsForStikDebug)

        // The return, as the applications make it: ask the debugger that is there, then settle the wait.
        rig.host.active = true
        rig.coordinator.prepareIfAttached()
        rig.coordinator.settleStikDebugWait()
        await rig.coordinator.waitForJit()
        #expect(rig.host.timeouts == 1, "the return announces no second timeout")
        if staysAttached {
            #expect(rig.coordinator.currentStatus.state == .active)
            #expect(rig.driver.asked.count == 1)
        } else {
            #expect(rig.coordinator.currentStatus.state == .timedOut)
            #expect(rig.driver.asked.isEmpty)
            #expect(rig.coordinator.turnOnOffered)
        }
        pollSleep.release()
    }

    // MARK: A debugger that attaches after the timeout

    /// The person confirms in StikDebug after the wait ended, and the attach
    /// lands while Home stays visible and the application the active one,
    /// whether the timeout came while the application was away (and it came
    /// back before the attach) or while it was in front: Home notices, and
    /// prepares the memory, with no other turn of the application.
    @Test(arguments: [true, false])
    func aDebuggerThatAttachesAfterTheTimeoutWhileHomeStaysActiveIsServed(awayAtTheTimeout: Bool) async {
        let rig = Rig(step: awayAtTheTimeout ? 1 : StikDebugRequest.waitLimit)
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        if awayAtTheTimeout {
            rig.host.active = false
            rig.coordinator.turnOn()
            await turns { sleeps.isSleeping }
            rig.clock.now += StikDebugRequest.waitLimit
            sleeps.release()
            await turns { rig.coordinator.status.call == .timedOut }
            for _ in 0..<50 { await Task.yield() }
            #expect(rig.watch.started.isEmpty, "a watch began while the application was away")
            // The return: the activation reads once (nothing is there yet), then settles the call.
            rig.host.active = true
            rig.coordinator.prepareIfAttached()
            rig.coordinator.settleStikDebugWait()
        } else {
            rig.coordinator.turnOn()
            await rig.coordinator.waitForStikDebugCall()
        }
        #expect(rig.coordinator.status.call == .timedOut)
        #expect(rig.host.timeouts == 1)
        await turns { rig.watch.isSleeping }
        #expect(rig.watch.started == [StikDebugRequest.pollInterval])
        #expect(rig.coordinator.turnOnOffered, "the call can be made again")
        #expect(!rig.coordinator.startWaitsForStikDebug, "Start is not held")

        // A look finds nothing and the watch goes on.
        let reads = rig.driver.reads
        rig.watch.release()
        await turns { rig.watch.started.count == 2 }
        #expect(rig.driver.reads == reads + 1)
        #expect(rig.coordinator.currentStatus.state == .timedOut)

        // The debugger attaches: the next look prepares the memory.
        rig.driver.attached = true
        rig.watch.release()
        await turns { rig.coordinator.requestInFlight || rig.coordinator.status.region != .unprepared }
        await rig.coordinator.waitForJit()
        #expect(rig.coordinator.currentStatus.state == .active)
        #expect(rig.driver.asked.count == 1)
        #expect(rig.host.timeouts == 1, "the attach after a timeout announces no second timeout")
        #expect(rig.watch.started.count == 2, "the watch went on after the memory was prepared")
        #expect(!rig.watch.isSleeping)
    }

    /// A debugger that attached before the return is served by the return, as
    /// without a watch, and begins none.
    @Test func aDebuggerThatAttachedBeforeTheReturnIsServedAtTheReturnAndNoWatchBegins() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }
        rig.clock.now += StikDebugRequest.waitLimit
        sleeps.release()
        await turns { rig.coordinator.status.call == .timedOut }

        rig.driver.attached = true
        rig.host.active = true
        rig.coordinator.prepareIfAttached()
        rig.coordinator.settleStikDebugWait()
        await rig.coordinator.waitForJit()
        #expect(rig.coordinator.currentStatus.state == .active)
        #expect(rig.driver.asked.count == 1)
        for _ in 0..<50 { await Task.yield() }
        #expect(rig.watch.started.isEmpty, "a watch began for a call that is no longer timed out")
        #expect(rig.host.timeouts == 1)
    }

    /// The watch reads only while it can serve what it finds: it ends as the
    /// application leaves the front (and begins again at the return), as
    /// Home goes away, after one wait limit, when the call is made again and
    /// when a start ends the call, and nothing is read or slept after.
    @Test(arguments: WatchEnds.allCases)
    func theWatchForALateAttachEndsWhereItCannotServeAndNothingIsReadAfter(_ end: WatchEnds) async {
        let rig = Rig(step: StikDebugRequest.waitLimit)
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await rig.coordinator.waitForStikDebugCall()
        await turns { rig.watch.isSleeping }
        #expect(rig.watch.started.count == 1, "\(end): the watch did not begin")
        var reads = rig.driver.reads
        let pollSleep = SleepGate()

        switch end {
        case .theApplicationLeaves:
            rig.host.active = false
            rig.coordinator.settleStikDebugWait()
            await turns { rig.watch.cancelled == 1 }
            #expect(rig.watch.cancelled == 1, "\(end): the sleep of the watch was not cancelled")
        case .homeLeaves:
            rig.host.home = false
            rig.watch.release()
        case .itsLimitPasses:
            rig.clock.now += StikDebugRequest.waitLimit
            rig.watch.release()
        case .theCallIsMadeAgain:
            // The new call's poll looks once at the tap and then sleeps.
            rig.coordinator.waitSleep = { _ in await pollSleep.wait() }
            rig.coordinator.turnOn()
            await turns { rig.watch.cancelled == 1 && pollSleep.isWaiting }
            #expect(rig.watch.cancelled == 1, "\(end): the sleep of the watch was not cancelled")
            #expect(rig.coordinator.currentStatus.state == .waiting)
            reads = rig.driver.reads
        case .aStartEndsTheCall:
            rig.coordinator.endStikDebugWait()
            await turns { rig.watch.cancelled == 1 }
            #expect(rig.watch.cancelled == 1, "\(end): the sleep of the watch was not cancelled")
        }
        for _ in 0..<50 { await Task.yield() }
        #expect(rig.watch.started.count == 1, "\(end): the watch slept again")
        #expect(!rig.watch.isSleeping, "\(end): the watch still sleeps")
        #expect(rig.driver.reads == reads, "\(end): the debugger was read after the watch ended")
        #expect(rig.host.timeouts == 1)

        if end == .theApplicationLeaves {
            // The return begins it again, with a limit of its own.
            rig.host.active = true
            rig.coordinator.settleStikDebugWait()
            await turns { rig.watch.isSleeping }
            #expect(rig.watch.started.count == 2, "\(end): the return did not begin the watch again")
            rig.coordinator.endStikDebugWait()
        }
        rig.coordinator.endStikDebugWait()
        pollSleep.release()
    }

    /// StikDebug goes away while the timed-out Home is in front (a device
    /// management tool can remove it), and the application resigns: the
    /// refresh as it resigns clears the timeout before the settle looks at
    /// the call, which then stands at none. The watch's pending sleep is
    /// cancelled all the same, so that none outlives the active state.
    @Test func theWatchIsCancelledAsTheApplicationResignsAfterTheRefreshClearedTheTimeout() async {
        let rig = Rig(step: StikDebugRequest.waitLimit)
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await rig.coordinator.waitForStikDebugCall()
        await turns { rig.watch.isSleeping }
        #expect(rig.watch.started.count == 1, "the watch did not begin")

        // The resign, in the order the applications make it: refresh, then settle.
        rig.link.installed = false
        rig.host.active = false
        rig.coordinator.refresh()
        let reads = rig.driver.reads
        #expect(rig.coordinator.status.call == .none, "the refresh did not clear the timeout")
        rig.coordinator.settleStikDebugWait()
        await turns { rig.watch.cancelled == 1 }
        #expect(rig.watch.cancelled == 1, "the sleep of the watch was not cancelled")
        for _ in 0..<50 { await Task.yield() }
        #expect(!rig.watch.isSleeping, "the watch still sleeps")
        #expect(rig.watch.started.count == 1, "the watch slept again")
        #expect(rig.driver.reads == reads, "the debugger was read after the application resigned")
        #expect(rig.host.timeouts == 1)
    }

    /// The refresh that clears the timeout ends the watch with it, whether or
    /// not the application leaves: the sleep ends at once and nothing is read
    /// after.
    @Test func theWatchEndsWithTheTimeoutWhenARefreshClearsItWhileTheApplicationStaysInFront() async {
        let rig = Rig(step: StikDebugRequest.waitLimit)
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await rig.coordinator.waitForStikDebugCall()
        await turns { rig.watch.isSleeping }
        #expect(rig.watch.started.count == 1, "the watch did not begin")

        rig.link.installed = false
        rig.coordinator.refresh()
        let reads = rig.driver.reads
        #expect(rig.coordinator.status.call == .none, "the refresh did not clear the timeout")
        await turns { rig.watch.cancelled == 1 }
        #expect(rig.watch.cancelled == 1, "the sleep of the watch was not cancelled")
        for _ in 0..<50 { await Task.yield() }
        #expect(!rig.watch.isSleeping, "the watch still sleeps")
        #expect(rig.watch.started.count == 1, "the watch slept again")
        #expect(rig.driver.reads == reads, "the debugger was read after the timeout was cleared")
        #expect(rig.host.timeouts == 1)
    }

    /// A coordinator that goes away takes its watch with it.
    @Test func aWatchForALateAttachDoesNotOutliveItsCoordinator() async {
        let watch = DeadlineSleeps()
        do {
            let rig = Rig(step: StikDebugRequest.waitLimit)
            rig.coordinator.watchSleep = { await watch.sleep($0) }
            rig.coordinator.refresh()
            rig.coordinator.turnOn()
            await rig.coordinator.waitForStikDebugCall()
            await turns { watch.isSleeping }
            #expect(watch.cancelled == 0)
        }
        await turns { watch.cancelled == 1 }
        #expect(watch.cancelled == 1)
    }

    /// The deadline is a timeout like any other: a debugger that attaches
    /// after it is served when the application becomes the active one.
    @Test func aDebuggerThatAttachesAfterTheDeadlineIsServedAtTheNextActivation() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }
        rig.clock.now += StikDebugRequest.waitLimit
        sleeps.release()
        await turns { rig.coordinator.currentStatus.state != .waiting }
        #expect(rig.coordinator.currentStatus.state == .timedOut)

        rig.driver.attached = true
        rig.host.active = true
        rig.coordinator.prepareIfAttached()
        rig.coordinator.settleStikDebugWait()
        await rig.coordinator.waitForJit()
        #expect(rig.coordinator.currentStatus.state == .active)
        #expect(rig.driver.asked.count == 1)
        #expect(rig.host.timeouts == 1, "the activation announces no second timeout")
    }

    /// The deadline sleeps on the continuous clock and the wait counts by the
    /// suspending one, which the device's own sleep does not move: a sleep that
    /// wakes before the wait's clock reaches the deadline sleeps for the rest.
    @Test func aDeadlineSleepThatWakesEarlySleepsAgainForWhatIsLeft() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }

        rig.clock.now += 30
        sleeps.release()
        await turns { sleeps.started.count == 2 }
        #expect(sleeps.started == [.seconds(90), .seconds(60)])
        #expect(rig.coordinator.currentStatus.state == .waiting)
        #expect(rig.host.timeouts == 0)

        rig.clock.now += 60
        sleeps.release()
        await turns { rig.coordinator.currentStatus.state != .waiting }
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 1)
        #expect(sleeps.started.count == 2)
    }

    /// While the application is the active one the deadline looks as the
    /// poll's own look at it does: a debugger that attached serves, and none
    /// is a timeout, said once.
    @Test(arguments: [true, false])
    func aWaitReachingItsDeadlineWhileTheApplicationIsActiveLooksAsThePollDoes(attached: Bool) async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        let pollSleep = SleepGate()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.waitSleep = { _ in await pollSleep.wait() }
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping && pollSleep.isWaiting }
        let readsByThePoll = rig.driver.reads
        #expect(readsByThePoll >= 2, "the poll looked")

        rig.driver.attached = attached
        rig.clock.now += StikDebugRequest.waitLimit
        sleeps.release()
        await turns { rig.coordinator.status.call == .none || rig.coordinator.status.call == .timedOut }
        #expect(rig.driver.reads > readsByThePoll, "the attachment was read where the poll would read it")
        if attached {
            await rig.coordinator.waitForJit()
            #expect(rig.coordinator.currentStatus.state == .active)
            #expect(rig.host.timeouts == 0)
        } else {
            #expect(rig.coordinator.currentStatus.state == .timedOut)
            #expect(rig.host.timeouts == 1)
        }
        // The poll that slept through it does not look again.
        let readsAfter = rig.driver.reads
        pollSleep.release()
        for _ in 0..<50 { await Task.yield() }
        #expect(rig.driver.reads == readsAfter)
        #expect(rig.host.timeouts == (attached ? 0 : 1))
    }

    /// A wait that may not go on ends quietly at its deadline too, as at a
    /// look of the poll's: what waited for it is settled, nothing is said.
    @Test func aWaitThatMayNotGoOnEndsQuietlyAtItsDeadlineWhileTheApplicationIsAway() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }
        rig.host.home = false
        rig.clock.now += StikDebugRequest.waitLimit
        sleeps.release()
        await turns { rig.coordinator.status.call == .none }
        #expect(rig.coordinator.status.call == .none)
        #expect(rig.host.quietEnds == 1)
        #expect(rig.host.timeouts == 0)
    }

    /// A wait that ends before its deadline stops the deadline, whichever way
    /// it ends, so that none is left to end a later call's wait or to keep
    /// the sleep. Each end comes once the deadline is asleep: the poll, the
    /// open and the activation wait for the test, so that the order of the
    /// tasks the tap made decides nothing.
    @Test(arguments: EarlyEnds.allCases)
    func aWaitThatEndsEarlyCancelsItsDeadline(_ end: EarlyEnds) async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        let pollSleep = SleepGate()
        let openGate = SleepGate()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.waitSleep = { _ in await pollSleep.wait() }
        if end == .theCallIsNotOpened {
            rig.coordinator.stikDebug = StikDebugLink(
                canOpen: { true },
                open: { _ in
                    await openGate.wait()
                    return false
                },
                bundleIdentifier: { "com.example.app" }, processIdentifier: { 4242 })
        }
        rig.coordinator.refresh()
        // The activation case waits away from the front: no poll.
        rig.host.active = end != .theActivationPreparesTheMemory
        rig.coordinator.turnOn()
        let polls = rig.host.active
        let opens = end == .theCallIsNotOpened
        await turns { sleeps.isSleeping && (!polls || pollSleep.isWaiting) && (!opens || openGate.isWaiting) }
        #expect(sleeps.started == [.seconds(StikDebugRequest.waitLimit)], "\(end): the deadline's sleep did not start")

        switch end {
        case .theDebuggerIsSeenByThePoll:
            rig.driver.attached = true
            pollSleep.release()
            await rig.coordinator.waitForStikDebugCall()
            await rig.coordinator.waitForJit()
        case .thePollTimesOut:
            rig.clock.now += StikDebugRequest.waitLimit
            pollSleep.release()
            await rig.coordinator.waitForStikDebugCall()
        case .theWaitMayNotGoOn:
            rig.host.home = false
            pollSleep.release()
            await rig.coordinator.waitForStikDebugCall()
        case .theCallIsNotOpened:
            openGate.release()
            await turns { rig.coordinator.currentStatus.state != .waiting }
        case .theActivationPreparesTheMemory:
            rig.driver.attached = true
            rig.coordinator.prepareIfAttached()
            await rig.coordinator.waitForJit()
        case .aStartOrHomeGoingAwayEndsIt:
            rig.coordinator.endStikDebugWait()
        }
        await turns { sleeps.cancelled == 1 }
        #expect(sleeps.cancelled == 1, "\(end): the deadline was not stopped")
        #expect(sleeps.started.count == 1, "\(end)")
        #expect(!sleeps.isSleeping, "\(end): the deadline still sleeps")
        let timeouts = end == .thePollTimesOut || end == .theCallIsNotOpened ? 1 : 0
        #expect(rig.host.timeouts == timeouts, "\(end)")
        #expect(rig.host.quietEnds == (end == .theWaitMayNotGoOn ? 1 : 0), "\(end)")
        pollSleep.release()
    }

    /// A wait that ends before the task of its deadline has had its first turn
    /// leaves that task nothing to sleep for: no sleep starts at all.
    @Test func aWaitThatEndsBeforeItsDeadlineHasStartedSleepsNoDeadline() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        rig.coordinator.endStikDebugWait()
        for _ in 0..<50 { await Task.yield() }
        #expect(sleeps.started.isEmpty, "a deadline that was stopped before it began slept")
        #expect(!sleeps.isSleeping)
        #expect(rig.coordinator.currentStatus.state == .off)
        #expect(rig.host.timeouts == 0)
    }

    /// A coordinator that goes away takes its deadline with it.
    @Test func aDeadlineDoesNotOutliveItsCoordinator() async {
        let sleeps = DeadlineSleeps()
        do {
            let rig = Rig()
            rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
            rig.coordinator.refresh()
            rig.host.active = false
            rig.coordinator.turnOn()
            await turns { sleeps.isSleeping }
            #expect(sleeps.cancelled == 0)
        }
        await turns { sleeps.cancelled == 1 }
        #expect(sleeps.cancelled == 1)
    }

    /// A tap while the wait stands does nothing and leaves its deadline; a tap
    /// after the timeout makes a new call with a deadline of its own, which
    /// the first one's end does not shorten.
    @Test func aSecondTapStartsTheDeadlineAnewAndOnlyAfterTheFirstEnded() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }
        let firstDeadline = rig.coordinator.status.call
        rig.clock.now += 40
        rig.coordinator.turnOn()
        for _ in 0..<20 { await Task.yield() }
        #expect(rig.coordinator.status.call == firstDeadline, "a tap while waiting moved the deadline")
        #expect(sleeps.started == [.seconds(90)], "a tap while waiting started another deadline")

        rig.clock.now += 50
        sleeps.release()
        await turns { rig.coordinator.currentStatus.state == .timedOut }
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 1)

        rig.coordinator.turnOn()
        #expect(rig.coordinator.currentStatus.state == .waiting)
        await turns { sleeps.isSleeping }
        #expect(sleeps.started == [.seconds(90), .seconds(90)], "the second call has a deadline of its own")
        #expect(sleeps.cancelled == 0)
        rig.clock.now += 89
        sleeps.release()
        await turns { sleeps.started.count == 3 }
        #expect(rig.coordinator.currentStatus.state == .waiting, "the first call's deadline cut the second short")
        #expect(sleeps.started.last == .seconds(1))
        rig.clock.now += 1
        sleeps.release()
        await turns { rig.coordinator.currentStatus.state == .timedOut }
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 2)
    }

    /// A call that ended by some other turn, and is made again while its old
    /// deadline is being stopped, leaves the new call alone.
    @Test func aCallMadeAgainAfterAnEarlyEndKeepsItsOwnDeadline() async {
        let rig = Rig()
        let sleeps = DeadlineSleeps()
        rig.coordinator.deadlineSleep = { await sleeps.sleep($0) }
        rig.coordinator.refresh()
        rig.host.active = false
        rig.coordinator.turnOn()
        await turns { sleeps.isSleeping }
        rig.coordinator.endStikDebugWait()
        rig.coordinator.turnOn()
        #expect(rig.coordinator.currentStatus.state == .waiting)
        await turns { sleeps.cancelled == 1 && sleeps.isSleeping }
        #expect(sleeps.cancelled == 1)
        #expect(sleeps.started == [.seconds(90), .seconds(90)])
        for _ in 0..<50 { await Task.yield() }
        #expect(rig.coordinator.currentStatus.state == .waiting, "the stopped deadline ended the new call")
        #expect(rig.host.timeouts == 0)
        rig.clock.now += StikDebugRequest.waitLimit
        sleeps.release()
        await turns { rig.coordinator.currentStatus.state == .timedOut }
        #expect(rig.coordinator.currentStatus.state == .timedOut)
        #expect(rig.host.timeouts == 1)
    }

    // MARK: The console

    @Test func aSentenceIsThePrefixAColonAndTheSentenceOnOneLine() {
        #expect(
            JitCoordinator.consoleLine(prefix: "Deckarium", "Started without JIT: x") == "Deckarium: Started without JIT: x")
        let rig = Rig()
        #expect(rig.coordinator.logPrefix == "App")
    }
}

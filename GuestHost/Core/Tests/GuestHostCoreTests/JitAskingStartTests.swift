// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCoreTestSupport
import Testing

@testable import GuestHostCore

@MainActor
private final class AskingHost: JitCoordinatorHost {
    let driver = FakeDriver()
    var jitHomeShowing = true
    var jitApplicationActive = true
    var jitGuestShape: JitShape? = .init(memoryMiB: 4096, processorCount: 4)
    var jitHomeShowingWithGuest: Bool { jitHomeShowing && jitGuestShape != nil }
    var jitDriver: (any JitDriver)? { driver }

    private(set) var timeouts = 0
    private(set) var waitEnds = 0
    func jitAnnounceTimeout() { timeouts += 1 }
    func jitAnnounceWaitEnded() { waitEnds += 1 }
}

@MainActor
private struct AskingRig {
    let coordinator: JitCoordinator
    let host = AskingHost()
    let clock = StepClock()
    let lines = RecordedLines()
    let link = FakeLink(bundleIdentifier: "com.example.app")
    // Deliberately different from Home's shape.
    let shape = JitShape(memoryMiB: 6144, processorCount: 6)
    var driver: FakeDriver { host.driver }

    init(available: Bool = true, policy: JitLaunchPolicy = .automatic, clearsChoice: Bool? = nil) {
        let status = JitStatus(available: available, policy: policy)
        let fallbackLine: @MainActor (JitStatus) -> String? = {
            $0.fallbackWhenNotUsed?.fallbackLog(application: "App", engine: "interpreter")
        }
        if let clearsChoice {
            coordinator = JitCoordinator(
                status: status, logPrefix: "App", engineName: "interpreter",
                turningOnAgainClearsChoice: clearsChoice, fallbackLine: fallbackLine)
        } else {
            coordinator = JitCoordinator(
                status: status, logPrefix: "App", engineName: "interpreter", fallbackLine: fallbackLine)
        }
        coordinator.host = host
        coordinator.stikDebug = link.link
        coordinator.log = { [lines] in lines.all.append($0) }
        coordinator.console = { [lines] in lines.console.append($0) }
        coordinator.waitClock = { [clock] in clock.now }
        coordinator.waitSleep = { [clock] _ in
            clock.now += clock.step
            await Task.yield()
        }
    }

    func startWithoutQuestion(boundSeconds: TimeInterval? = nil) async -> JitCoordinator.AskingStartResult {
        await coordinator.decideStartAsking(shape, boundSeconds: boundSeconds) { question in
            Issue.record("Unexpected question: \(question.reason)")
            question.answer(.stop)
        }
    }

    func leaveBeforeServing() async {
        driver.attached = true
        driver.answer = .noDebugger
        coordinator.askDebugger(for: shape)
        await coordinator.waitForJit()
    }
}

/// The result of `task`, or nil after `seconds` with an issue recorded. A start
/// that a regression leaves waiting fails its test in seconds, not at the
/// CTest timeout; the task is cancelled so that the test can end.
@MainActor
private func finished(
    _ task: Task<JitCoordinator.AskingStartResult, Never>, within seconds: Double = 5,
    sourceLocation: SourceLocation = #_sourceLocation
) async -> JitCoordinator.AskingStartResult? {
    final class Settled { var done = false }
    let settled = Settled()
    let result: JitCoordinator.AskingStartResult? = await withCheckedContinuation { continuation in
        Task { @MainActor in
            let value = await task.value
            if !settled.done {
                settled.done = true
                continuation.resume(returning: value)
            }
        }
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(seconds))
            if !settled.done {
                settled.done = true
                continuation.resume(returning: nil)
            }
        }
    }
    if result == nil {
        Issue.record("The start did not finish within \(seconds) s", sourceLocation: sourceLocation)
        task.cancel()
    }
    return result
}

@MainActor
@Suite(.serialized)
struct JitAskingStartTests {
    @Test(arguments: [false, true])
    func noIntentStartsWithoutAskingAndLogsOnce(tapped: Bool) async {
        let rig = AskingRig()
        if tapped {
            rig.clock.step = StikDebugRequest.waitLimit
            rig.coordinator.refresh()
            rig.coordinator.turnOn()
            await rig.coordinator.waitForStikDebugCall()
            #expect(rig.host.timeouts == 1)
        }

        let decision = await rig.startWithoutQuestion()
        guard case .withoutJit(let fallback, .none) = decision else {
            Issue.record("Expected an unprompted start, got \(decision)")
            return
        }
        #expect(fallback.reason == (tapped ? .timedOut : .unavailable(.noDebugger)))
        #expect(!rig.coordinator.status.hasJitIntent)
        #expect(rig.lines.all.isEmpty)

        rig.coordinator.logStartDecision(decision)
        #expect(rig.lines.all == ["Started without JIT: StikDebug is not connected."])
    }

    @Test func startWaitBlockEndsWithPreparationOrTimeout() async {
        let preparing = AskingRig()
        preparing.coordinator.refresh()
        preparing.coordinator.turnOn()
        #expect(preparing.coordinator.startWaitsForStikDebug)
        #expect(!preparing.coordinator.status.hasJitIntent)
        preparing.driver.holds = true
        preparing.driver.attached = true
        await preparing.coordinator.waitForStikDebugCall()
        #expect(!preparing.coordinator.startWaitsForStikDebug)
        #expect(preparing.coordinator.status.region == .preparing(preparing.host.jitGuestShape!))
        #expect(preparing.coordinator.status.hasJitIntent)
        preparing.driver.letGo()
        await preparing.coordinator.waitForJit()

        let timedOut = AskingRig()
        timedOut.clock.step = StikDebugRequest.waitLimit
        timedOut.coordinator.refresh()
        timedOut.coordinator.turnOn()
        #expect(timedOut.coordinator.startWaitsForStikDebug)
        await timedOut.coordinator.waitForStikDebugCall()
        #expect(timedOut.coordinator.status.call == .timedOut)
        #expect(!timedOut.coordinator.startWaitsForStikDebug)
    }

    @Test func noDebuggerRetriesOnceAndNewAttachCanAnswerJit() async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.answer = .noDebugger
        rig.driver.detaches = false
        let decision = await rig.coordinator.decideStartAsking(rig.shape) { question in
            #expect(rig.driver.asked.count == 2)
            #expect(question.reason == .noDebugger)
            #expect(!question.preparing)
            #expect(question.shape == rig.shape)

            rig.driver.attached = false
            rig.coordinator.refresh()
            rig.driver.attached = true
            rig.driver.holds = true
            rig.driver.answer = .ready
            let work = rig.coordinator.askDebugger(for: question.shape)
            #expect(question.reason == .stillPreparing)
            #expect(question.preparing)
            #expect(!question.preparationExceededBound)
            Task {
                rig.driver.letGo()
                await work?.value
                question.answer(.stop) // A late tap cannot replace the automatic answer.
            }
        }
        #expect(decision == .jit)
        #expect(rig.driver.asked.count == 3)
        #expect(rig.driver.asked.last?.shape == rig.shape)
    }

    @Test(arguments: [JitAnswer.failed, .unsupported])
    func failedPreparationAsksWithRefinedReason(answer: JitAnswer) async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.answer = answer
        let decision = await rig.coordinator.decideStartAsking(rig.shape) { question in
            #expect(question.reason == (answer == .unsupported ? .unsupported : .failed))
            #expect(rig.coordinator.preparationUnsupported == (answer == .unsupported))
            question.answer(.stop)
        }
        #expect(decision == .stopped)
    }

    @Test func otherSettingsAsksAndChangingBackUsesJitEvenWithRememberedChoice() async {
        let rig = AskingRig()
        rig.driver.attached = true
        #expect(await rig.startWithoutQuestion() == .jit)
        rig.driver.attached = false
        #expect(await rig.startWithoutQuestion() == .jit)
        #expect(rig.driver.asked.count == 1)

        rig.driver.fits = false
        let chosen = await rig.coordinator.decideStartAsking(rig.shape) { question in
            #expect(question.reason == .otherSettings)
            question.answer(.withoutJit)
        }
        guard case .withoutJit(let first, .asked) = chosen else {
            Issue.record("Expected a choice for other settings")
            return
        }
        #expect(first.reason == .unavailable(.otherSettings))
        rig.driver.fits = true
        #expect(await rig.startWithoutQuestion() == .jit)
        rig.driver.fits = false
        let later = await rig.startWithoutQuestion()
        guard case .withoutJit(let fallback, .remembered) = later else {
            Issue.record("Expected the choice to survive the intervening JIT start")
            return
        }
        #expect(fallback.reason == .unavailable(.otherSettings))
    }

    @Test(arguments: [JitAnswer.ready, .failed, .unsupported])
    func boundAsksWhilePreparingAndFollowsTheAnswer(answer: JitAnswer) async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.holds = true
        rig.driver.answer = answer
        rig.clock.step = 60
        let decision = await rig.coordinator.decideStartAsking(rig.shape, boundSeconds: 60) { question in
            #expect(question.reason == .stillPreparing)
            #expect(question.preparing)
            #expect(question.preparationExceededBound)
            Task {
                rig.driver.letGo()
                await rig.coordinator.waitForJit()
                if answer != .ready {
                    #expect(question.reason == (answer == .unsupported ? .unsupported : .failed))
                    #expect(!question.preparing)
                    #expect(!question.preparationExceededBound)
                }
                question.answer(.stop)
            }
        }
        #expect(decision == (answer == .ready ? .jit : .stopped))
        #expect(rig.lines.all.isEmpty)
    }

    @Test(arguments: JitQuestion.Answer.allCases)
    func firstAnswerWins(answer: JitQuestion.Answer) async {
        let question = JitQuestion(
            shape: JitShape(memoryMiB: 4096, processorCount: 4), reason: .noDebugger, preparationExceededBound: false)
        question.answer(answer)
        question.update(reason: .failed)
        for later in JitQuestion.Answer.allCases where later != answer { question.answer(later) }
        let resolution = await question.waitForAnswer()
        #expect(resolution.answer == answer)
        #expect(resolution.reason == .noDebugger)
    }

    @Test(arguments: [false, true])
    func choiceHoldsAcrossReasonsAndLogsTheReasonAtAnswer(clearsChoice: Bool) async {
        let rig = AskingRig(clearsChoice: clearsChoice)
        rig.driver.attached = true
        rig.driver.holds = true
        rig.driver.answer = .failed
        rig.clock.step = 60
        let first = await rig.coordinator.decideStartAsking(rig.shape, boundSeconds: 60) { question in
            #expect(question.reason == .stillPreparing)
            question.answer(.withoutJit)
            rig.driver.letGo()
        }
        await rig.coordinator.waitForJit()
        guard case .withoutJit(let answered, .asked) = first else {
            Issue.record("Expected an asked choice while preparing")
            return
        }
        #expect(answered.reason == .unavailable(.stillPreparing))
        rig.coordinator.logStartDecision(first)

        let later = await rig.coordinator.decideStartAsking(rig.shape) { question in
            Issue.record("Asked again after the same preparation changed the reason")
            question.answer(.stop)
        }
        guard case .withoutJit(let fallback, .remembered) = later else {
            Issue.record("Expected the remembered choice across reasons")
            return
        }
        #expect(fallback.reason == .unavailable(.failed))
        rig.coordinator.logStartDecision(later)
        #expect(rig.lines.all == [
            "Started without JIT: StikDebug had not finished preparing it. (asked)",
            "Started without JIT: StikDebug could not prepare it. (remembered)",
        ])
    }

    @Test(arguments: [Optional<Bool>.none, false, true], [false, true])
    func turningOnOrBeginningPreparationClearsOnlyWithSwitch(clearsChoice: Bool?, tap: Bool) async {
        let rig = AskingRig(clearsChoice: clearsChoice)
        await rig.leaveBeforeServing()
        _ = await rig.coordinator.decideStartAsking(rig.shape) { $0.answer(.withoutJit) }
        if tap {
            rig.clock.step = StikDebugRequest.waitLimit
            rig.coordinator.turnOn()
            #expect(rig.coordinator.startWaitsForStikDebug)
            await rig.coordinator.waitForStikDebugCall()
            #expect(rig.coordinator.status.call == .timedOut)
        } else {
            rig.driver.attached = true
            rig.driver.answer = .failed
            rig.coordinator.askDebugger(for: rig.shape)
            await rig.coordinator.waitForJit()
        }
        let later = await rig.coordinator.decideStartAsking(rig.shape) { $0.answer(.withoutJit) }
        guard case .withoutJit(_, let choice) = later else {
            Issue.record("Expected fallback after turning on or preparing")
            return
        }
        #expect(choice == (clearsChoice == false ? .remembered : .asked))
    }

    @Test func noStartLineUntilHandoffOrAfterStop() async {
        let rig = AskingRig()
        await rig.leaveBeforeServing()
        let stopped = await rig.coordinator.decideStartAsking(rig.shape) { question in
            #expect(rig.lines.all.isEmpty)
            question.answer(.stop)
        }
        rig.coordinator.logStartDecision(stopped)
        #expect(stopped == .stopped)
        #expect(rig.lines.all.isEmpty)
        #expect(rig.coordinator.lastStartFallback == nil)

        let chosen = await rig.coordinator.decideStartAsking(rig.shape) { question in
            #expect(rig.lines.all.isEmpty)
            question.answer(.withoutJit)
        }
        #expect(rig.lines.all.isEmpty)
        rig.coordinator.logStartDecision(chosen)
        #expect(rig.lines.all == ["Started without JIT: StikDebug is not connected. (asked)"])
    }

    @Test(arguments: [false, true])
    func stoppedStartCannotPresentOrRecordChoice(immediateStop: Bool) async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.answer = .failed
        rig.driver.holds = true
        var isCurrent = true
        if immediateStop {
            rig.coordinator.waitSleep = { _ in
                rig.driver.letGo()
                await rig.coordinator.waitForJit()
            }
        } else {
            rig.coordinator.askDebugger(for: rig.shape)
            Task {
                #expect(rig.coordinator.preparingJit)
                isCurrent = false
                rig.driver.letGo()
            }
        }
        var presentations = 0
        let stopped = await rig.coordinator.decideStartAsking(
            rig.shape, boundSeconds: immediateStop ? 60 : nil, isCurrent: { isCurrent }
        ) { question in
            presentations += 1
            isCurrent = false
            question.answer(.stop)
        }
        #expect(presentations == (immediateStop ? 1 : 0))
        #expect(stopped == .stopped)
        #expect(!rig.coordinator.preparingJit)
        rig.coordinator.logStartDecision(stopped)
        #expect(rig.lines.all.isEmpty)

        let next = await rig.coordinator.decideStartAsking(rig.shape) { question in
            #expect(question.reason == .failed)
            question.answer(.withoutJit)
        }
        guard case .withoutJit(_, .asked) = next else {
            Issue.record("The next start should ask")
            return
        }
    }

    @Test func waitEndAnnouncementIsOnlyForAnAttach() async {
        let rig = AskingRig()
        rig.clock.step = StikDebugRequest.waitLimit
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        await rig.coordinator.waitForStikDebugCall()
        #expect(rig.host.timeouts == 1)
        #expect(rig.host.waitEnds == 0)

        rig.host.jitApplicationActive = false
        rig.coordinator.turnOn()
        rig.coordinator.endStikDebugWait()
        #expect(rig.host.waitEnds == 0)

        rig.host.jitApplicationActive = true
        rig.coordinator.turnOn()
        rig.driver.attached = true
        await rig.coordinator.waitForStikDebugCall()
        await rig.coordinator.waitForJit()
        rig.coordinator.settleStikDebugWait()
        #expect(rig.host.waitEnds == 1)
        #expect(rig.host.timeouts == 1)
    }

    @Test(arguments: [false, true])
    func foregroundPreparationAnnouncesTheWaitEndOnce(pollFirst: Bool) async {
        let rig = AskingRig()
        rig.coordinator.refresh()
        rig.coordinator.turnOn()
        #expect(rig.coordinator.startWaitsForStikDebug)
        rig.host.jitApplicationActive = false
        rig.coordinator.settleStikDebugWait()
        rig.driver.attached = true
        rig.driver.holds = true
        rig.host.jitApplicationActive = true

        if pollFirst {
            rig.coordinator.settleStikDebugWait()
            await rig.coordinator.waitForStikDebugCall()
        }
        rig.coordinator.prepareIfAttached()
        rig.coordinator.settleStikDebugWait()
        await rig.coordinator.waitForStikDebugCall()

        #expect(rig.host.waitEnds == 1)
        #expect(rig.host.timeouts == 0)
        #expect(!rig.coordinator.startWaitsForStikDebug)
        #expect(rig.coordinator.status.region == .preparing(rig.host.jitGuestShape!))
        rig.driver.letGo()
        await rig.coordinator.waitForJit()
        #expect(rig.host.waitEnds == 1)
    }

    @Test func stoppingAnUnboundedDecisionReleasesItWithTheDriverStillHeld() async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.holds = true
        var current = true
        rig.driver.didHold = { [weak coordinator = rig.coordinator] in
            #expect(coordinator?.preparingJit == true)
            current = false
            coordinator?.stopAskingStart()
        }
        let result = await rig.coordinator.decideStartAsking(rig.shape, isCurrent: { current }) {
            Issue.record("A stopped start presented a question")
            $0.answer(.stop)
        }
        #expect(result == .stopped)
        #expect(!rig.coordinator.preparingJit)
        #expect(rig.driver.holds)
        #expect(rig.driver.asked.count == 1)
        #expect(rig.coordinator.status.region == .preparing(rig.shape))
        #expect(rig.coordinator.lastPrepareAnswer == nil)
        rig.driver.letGo()
        await rig.coordinator.waitForJit()
        #expect(await rig.startWithoutQuestion() == .jit)
    }

    @Test func supersedingAStartReleasesItsDecisionBeforeTheSharedPreparationEnds() async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.holds = true
        let (held, signal) = AsyncStream<Void>.makeStream()
        rig.driver.didHold = {
            signal.yield(())
            signal.finish()
        }
        let old = Task { await rig.startWithoutQuestion() }
        var events = held.makeAsyncIterator()
        _ = await events.next()
        let replacement = Task { await rig.startWithoutQuestion() }
        #expect(await finished(old) == .stopped)
        #expect(rig.coordinator.preparingJit)
        #expect(rig.driver.holds)
        #expect(rig.driver.asked.count == 1)
        rig.driver.letGo()
        #expect(await finished(replacement) == .jit)
        #expect(!rig.coordinator.preparingJit)
    }

    @Test func invalidatedBoundedStartStopsPollingBeforeTheBound() async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.holds = true
        var current = true
        var polls = 0
        rig.coordinator.waitSleep = { _ in
            polls += 1
            current = false
            if polls > 1 { rig.clock.now += 60 }
        }
        let result = await rig.coordinator.decideStartAsking(rig.shape, boundSeconds: 60, isCurrent: { current }) {
            Issue.record("A stopped start presented a question")
            $0.answer(.stop)
        }
        #expect(result == .stopped)
        #expect(polls == 1)
        #expect(!rig.coordinator.preparingJit)
        #expect(rig.coordinator.status.region == .preparing(rig.shape))
        rig.driver.letGo()
        await rig.coordinator.waitForJit()
    }

    @Test func alreadyStoppedAtEntryDoesNotAskTheDebugger() async {
        let rig = AskingRig()
        rig.driver.attached = true
        let result = await rig.coordinator.decideStartAsking(rig.shape, isCurrent: { false }) {
            Issue.record("A stopped start presented a question")
            $0.answer(.stop)
        }
        await rig.coordinator.waitForJit()
        #expect(result == .stopped)
        #expect(rig.driver.asked.isEmpty)
        #expect(rig.coordinator.status.region == .unprepared)
    }

    @Test func answerAfterInvalidationIsDiscarded() async {
        let rig = AskingRig()
        await rig.leaveBeforeServing()
        var current = true
        let result = await rig.coordinator.decideStartAsking(rig.shape, isCurrent: { current }) { question in
            current = false
            question.answer(.withoutJit)
        }
        #expect(result == .stopped)
        let next = await rig.coordinator.decideStartAsking(rig.shape) { $0.answer(.stop) }
        #expect(next == .stopped)
    }

    @Test(arguments: [false, true])
    func preparationBetweenAnswerAndResumeClearsTheChoice(clearsChoice: Bool) async {
        let rig = AskingRig(clearsChoice: clearsChoice)
        await rig.leaveBeforeServing()
        let decision = await rig.coordinator.decideStartAsking(rig.shape) { question in
            question.answer(.withoutJit)
            rig.driver.attached = true
            rig.driver.answer = .failed
            rig.coordinator.askDebugger(for: question.shape)
        }
        guard case .withoutJit(let fallback, .asked) = decision else {
            Issue.record("Expected the first answer to go ahead without JIT")
            return
        }
        #expect(fallback.reason == .unavailable(.noDebugger))
        await rig.coordinator.waitForJit()
        let next = await rig.coordinator.decideStartAsking(rig.shape) { $0.answer(.stop) }
        if clearsChoice {
            #expect(next == .stopped)
        } else if case .withoutJit(let remembered, .remembered) = next {
            #expect(remembered.reason == .unavailable(.failed))
        } else {
            Issue.record("Expected the choice to hold with the clearing switch off")
        }
    }

    @Test func cancellingAfterPresentationAnswersStopWithoutATap() async {
        let rig = AskingRig()
        await rig.leaveBeforeServing()
        var presented: JitQuestion?
        var start: Task<JitCoordinator.AskingStartResult, Never>?
        start = Task {
            await rig.coordinator.decideStartAsking(rig.shape) { question in
                presented = question
                Task { start?.cancel() }
            }
        }
        #expect(await finished(start!) == .stopped)
        presented?.answer(.withoutJit)
        #expect(presented?.resolution?.answer == .stop)
        #expect(rig.lines.all.isEmpty)
        #expect(await rig.coordinator.decideStartAsking(rig.shape) { $0.answer(.stop) } == .stopped)
    }

    @Test(arguments: [JitQuestion.Answer.jit, .withoutJit, .stop], [false, true])
    func anAnswerRacingACancellationStartsNothingAndIsNotRemembered(
        answer: JitQuestion.Answer, answersFirst: Bool
    ) async {
        let rig = AskingRig()
        await rig.leaveBeforeServing()
        var start: Task<JitCoordinator.AskingStartResult, Never>?
        start = Task {
            await rig.coordinator.decideStartAsking(rig.shape) { question in
                // Both land in this one turn, before the start resumes.
                if answersFirst {
                    question.answer(answer)
                    start?.cancel()
                } else {
                    start?.cancel()
                    question.answer(answer)
                }
            }
        }
        #expect(await finished(start!) == .stopped)
        #expect(rig.lines.all.isEmpty)
        // The answer was not remembered: the next start asks again.
        var asked = false
        let next = await rig.coordinator.decideStartAsking(rig.shape) { question in
            asked = true
            question.answer(.stop)
        }
        #expect(asked)
        #expect(next == .stopped)
    }

    @Test(arguments: [JitQuestion.Reason.noDebugger, .failed, .otherSettings, .stillPreparing, .unsupported], [false, true])
    func theQuestionsBoundNoticeBelongsToAPreparationThatExceededIt(
        reason: JitQuestion.Reason, exceeded: Bool
    ) {
        let shape = JitShape(memoryMiB: 6144, processorCount: 6)
        let question = JitQuestion(shape: shape, reason: reason, preparationExceededBound: exceeded)
        #expect(question.preparing == (reason == .stillPreparing))
        // Another reason cannot carry the notice, however it is asked for.
        #expect(question.preparationExceededBound == (reason == .stillPreparing && exceeded))

        question.update(reason: .noDebugger)
        #expect(question.reason == .noDebugger)
        #expect(!question.preparationExceededBound)

        question.answer(.withoutJit)
        question.update(reason: .failed)
        #expect(question.reason == .noDebugger)
        #expect(question.resolution?.reason == .noDebugger)
        question.answer(.jit)
        #expect(question.resolution?.answer == .withoutJit)
    }

    @Test func cancellingDuringPreparationReleasesTheDecisionBeforeTheDriver() async {
        let rig = AskingRig()
        rig.driver.attached = true
        rig.driver.holds = true
        let (held, signal) = AsyncStream<Void>.makeStream()
        rig.driver.didHold = {
            signal.yield(())
            signal.finish()
        }
        let start = Task { await rig.startWithoutQuestion() }
        var events = held.makeAsyncIterator()
        _ = await events.next()
        start.cancel()
        #expect(await finished(start) == .stopped)
        #expect(!rig.coordinator.preparingJit)
        #expect(rig.driver.holds)
        #expect(rig.coordinator.status.region == .preparing(rig.shape))
        rig.driver.letGo()
        await rig.coordinator.waitForJit()
        #expect(await rig.startWithoutQuestion() == .jit)
    }

    @Test(arguments: [JitLaunchPolicy.requireJit, .forceGadgets])
    func aStatedStartThatReachesTheBoundLogsTheTimeout(policy: JitLaunchPolicy) async {
        let rig = AskingRig(policy: policy)
        rig.driver.attached = true
        rig.driver.holds = true
        rig.clock.step = 60
        let result = await rig.startWithoutQuestion(boundSeconds: 60)
        guard case .withoutJit(_, .stated) = result else {
            Issue.record("Expected a stated fallback at the bound")
            rig.driver.letGo()
            await rig.coordinator.waitForJit()
            return
        }
        rig.coordinator.logStartDecision(result)
        #expect(rig.lines.all == ["Started without JIT: StikDebug had not finished preparing it."])
        rig.driver.letGo()
        await rig.coordinator.waitForJit()
    }

    @Test(arguments: [JitLaunchPolicy.forceGadgets, .requireJit, .requireJitBeatenByGadgets])
    func statedPolicyNeverBlocksAsksOrSetsIntent(policy: JitLaunchPolicy) async {
        let rig = AskingRig(policy: policy)
        rig.coordinator.status.call = .waiting(until: 190)
        #expect(!rig.coordinator.startWaitsForStikDebug)
        rig.driver.attached = true
        rig.driver.answer = .failed
        let decision = await rig.startWithoutQuestion()
        guard case .withoutJit(_, .stated) = decision else {
            Issue.record("Expected the stated policy path")
            return
        }
        #expect(!rig.coordinator.status.hasJitIntent)
        #expect(rig.driver.asked.first?.wanted == !policy.keepsGadgets)

        let expected = (policy.keepsGadgets ? JitAnswer.disabled : .failed)
            .fallbackLog(application: "App", engine: "interpreter")
        rig.coordinator.logStartDecision(decision)
        #expect(rig.lines.all == expected.map { [$0] } ?? [])
    }

    @Test(arguments: [false, true])
    func unavailableOrNonServingDebuggerNeverSetsIntent(available: Bool) async {
        let rig = AskingRig(available: available)
        let gate = JitDebuggerGate(setting: "APP_JIT_DEBUGGER")
        // The driver exposes a serving attach, the same contract as the live driver.
        rig.driver.attached = !available || gate.serves(in: ["APP_JIT_DEBUGGER": "0"], debugBuild: false)
        let decision = await rig.startWithoutQuestion()
        guard case .withoutJit(let fallback, .none) = decision else {
            Issue.record("Expected no intent")
            return
        }
        #expect(fallback.reason == .unavailable(available ? .noDebugger : .unsupported))
        #expect(!rig.coordinator.status.hasJitIntent)
        #expect(rig.driver.asked.isEmpty)
        #expect(!rig.coordinator.startWaitsForStikDebug)
    }
}

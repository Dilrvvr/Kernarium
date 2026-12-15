// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import GuestHostCore

private let shape = JitShape(memoryMiB: 4096, processorCount: 6)

/// What the runtime answers, as the answers an application acts on.
struct JitAnswerTests {
    @Test(arguments: [
        (Int32(0), JitAnswer.ready), (1, .unsupported), (2, .noDebugger), (3, .failed),
        (4, .otherSettings), (5, .disabled), (6, .failed), (-1, .failed), (Int32.max, .failed),
    ])
    func eachRuntimeValueIsOneAnswerAndAnUnknownOneIsAFailure(value: Int32, answer: JitAnswer) {
        #expect(JitAnswer(runtimeValue: value) == answer)
    }

    @Test func aRequestWantsTheJitUnlessItTellsTheDebuggerToLeave() {
        #expect(JitRequest.prepare(shape).wantsJit)
        #expect(!JitRequest.detach.wantsJit)
    }
}

/// The one call StikDebug takes.
struct StikDebugRequestTests {
    @Test func theCallNamesTheProcessAndTheScript() {
        let url = StikDebugRequest.url(bundleIdentifier: "com.example.app", processIdentifier: 4242)
        #expect(url?.absoluteString == "stikdebug://enable-jit?bundle-id=com.example.app&pid=4242&script-name=universal.js")
    }

    @Test func aSideloadedCopyKeepsItsOwnIdentifierAndReservedCharactersAreEncoded() {
        let signed = StikDebugRequest.url(bundleIdentifier: "com.example.app.XYZ12ABC34", processIdentifier: 77)
        #expect(signed?.absoluteString == "stikdebug://enable-jit?bundle-id=com.example.app.XYZ12ABC34&pid=77&script-name=universal.js")
        let odd = StikDebugRequest.url(bundleIdentifier: "a b&c=d", processIdentifier: 1)
        #expect(odd?.absoluteString == "stikdebug://enable-jit?bundle-id=a%20b%26c%3Dd&pid=1&script-name=universal.js")
    }

    @Test func noIdentifierIsNoCall() {
        #expect(StikDebugRequest.url(bundleIdentifier: "", processIdentifier: 1) == nil)
    }

    @Test func theSchemeTheProbeAndTheBoundsAreTheRequests() {
        #expect(StikDebugRequest.scheme == "stikdebug")
        #expect(StikDebugRequest.probe.absoluteString == "stikdebug://")
        #expect(StikDebugRequest.script == "universal.js")
        #expect(StikDebugRequest.waitLimit == 90)
        #expect(StikDebugRequest.pollInterval == .milliseconds(500))
    }
}

/// Whether an attached debugger is one that serves the request.
struct JitDebuggerGateTests {
    private let gate = JitDebuggerGate(setting: "APP_JIT_DEBUGGER")

    @Test func aReleaseBuildAsksUnlessTheLaunchSaysZero() {
        #expect(gate.serves(in: [:], debugBuild: false))
        #expect(gate.serves(in: ["APP_JIT_DEBUGGER": "1"], debugBuild: false))
        #expect(!gate.serves(in: ["APP_JIT_DEBUGGER": "0"], debugBuild: false))
        #expect(gate.serves(in: ["APP_JIT_DEBUGGER": "anything"], debugBuild: false))
    }

    @Test func aDebugBuildAsksOnlyWhenTheLaunchSaysOne() {
        #expect(!gate.serves(in: [:], debugBuild: true))
        #expect(gate.serves(in: ["APP_JIT_DEBUGGER": "1"], debugBuild: true))
        #expect(!gate.serves(in: ["APP_JIT_DEBUGGER": "0"], debugBuild: true))
        #expect(!gate.serves(in: ["APP_JIT_DEBUGGER": "2"], debugBuild: true))
    }

    @Test func anotherSettingsValueIsNotThisOnes() {
        #expect(!gate.serves(in: ["OTHER": "1"], debugBuild: true))
        #expect(gate.serves(in: ["OTHER": "0"], debugBuild: false))
    }

    @MainActor
    private func offered(in environment: [String: String], debugBuild: Bool) -> String? {
        let link = StikDebugLink(
            canOpen: { true }, open: { _ in true }, bundleIdentifier: { "com.example.app" },
            processIdentifier: { 1 })
        return gate.offering(link, in: environment, debugBuild: debugBuild)?.bundleIdentifier()
    }

    @Test @MainActor func aBuildWhoseGateCountsNoAttachedDebuggerIsOfferedNoCallToMake() {
        // A Debug build the launch does not say serves.
        #expect(offered(in: [:], debugBuild: true) == nil)
        #expect(offered(in: ["APP_JIT_DEBUGGER": "0"], debugBuild: true) == nil)
        #expect(offered(in: ["APP_JIT_DEBUGGER": "2"], debugBuild: true) == nil)
        // A Release build the launch says does not (run under Xcode).
        #expect(offered(in: ["APP_JIT_DEBUGGER": "0"], debugBuild: false) == nil)
    }

    @Test @MainActor func aBuildWhoseGateCountsAnAttachedDebuggerKeepsTheCall() {
        #expect(offered(in: ["APP_JIT_DEBUGGER": "1"], debugBuild: true) == "com.example.app")
        #expect(offered(in: [:], debugBuild: false) == "com.example.app")
        #expect(offered(in: ["APP_JIT_DEBUGGER": "1"], debugBuild: false) == "com.example.app")
    }
}

/// The status as a pure function of what is read and what the runtime says.
struct JitStatusTests {
    private func status(
        available: Bool = true, policy: JitLaunchPolicy = .automatic, attached: Bool = false,
        fits: Bool = true
    ) -> JitStatus {
        var made = JitStatus(available: available, policy: policy)
        made.read(debuggerAttached: attached, guest: shape, memoryFitsGuest: fits)
        return made
    }

    @Test func aFreshStatusIsOffAndAnAttachedDebuggerIsAboutToPrepare() {
        #expect(status().state == .off)
        #expect(status(attached: true).state == .preparing)
        #expect(status(available: false, attached: true).state == .off)
        #expect(status(policy: .forceGadgets, attached: true).state == .off)
    }

    @Test func aDebuggerThatIsNotAttachedIsAskedNothing() {
        #expect(status().request(for: shape) == nil)
        #expect(status(attached: true).request(for: shape) == .prepare(shape))
        #expect(status(available: false, attached: true).request(for: shape) == nil)
        #expect(status(policy: .forceGadgets, attached: true).request(for: shape) == .detach)
    }

    @Test(arguments: [
        (JitAnswer.ready, JitRegion.prepared), (.otherSettings, .prepared), (.noDebugger, .unprepared),
        (.disabled, .unprepared), (.failed, .failed), (.unsupported, .failed),
    ])
    func eachAnswerLeavesTheMemoryInOneRegion(answer: JitAnswer, region: JitRegion) {
        var made = status(attached: true)
        let request = made.request(for: shape)!
        made.began(request)
        #expect(made.region == .preparing(shape))
        made.ended(request, with: answer)
        #expect(made.region == region)
    }

    @Test func aPreparedMemoryThatHoldsTheGuestIsActiveAndOneThatDoesNotNeedsANewProcess() {
        var made = status(attached: true)
        made.began(.prepare(shape))
        made.ended(.prepare(shape), with: .ready)
        made.read(debuggerAttached: false, guest: shape, memoryFitsGuest: true)
        #expect(made.state == .active && made.nextStartUsesJit)
        made.read(debuggerAttached: false, guest: shape, memoryFitsGuest: false)
        #expect(made.state == .needsReopen && !made.nextStartUsesJit)
        #expect(made.fallbackWhenNotUsed == .otherSettings)
    }

    @Test func aFailureStandsAndNothingIsAskedAgain() {
        var made = status(attached: true)
        made.began(.prepare(shape))
        made.ended(.prepare(shape), with: .failed)
        #expect(made.state == .failed)
        #expect(made.request(for: shape) == nil)
        #expect(made.fallbackWhenNotUsed == .failed)
    }

    @Test func theReasonAStartRanWithoutTheJitIsOneAnswer() {
        #expect(status().fallbackWhenNotUsed == .noDebugger)
        #expect(status(available: false).fallbackWhenNotUsed == .unsupported)
        #expect(status(policy: .forceGadgets).fallbackWhenNotUsed == .disabled)
        var ready = status(attached: true)
        ready.began(.prepare(shape))
        ready.ended(.prepare(shape), with: .ready)
        ready.read(debuggerAttached: true, guest: shape, memoryFitsGuest: true)
        #expect(ready.fallbackWhenNotUsed == nil)
    }

    @Test func aDebuggerToldToLeaveIsAskedAgainOnceAndThenNotUntilItIsSeenGone() {
        var made = status(policy: .forceGadgets, attached: true)
        #expect(made.request(for: shape) == .detach)
        made.began(.detach)
        #expect(made.request(for: shape) == nil, "the request is under way")
        // The debugger has left when the answer comes, so the next one that is
        // attached is another attachment, even if no read saw this one go.
        made.ended(.detach, with: .disabled)
        #expect(made.request(for: shape) == .detach)
        made.began(.detach)
        made.ended(.detach, with: .disabled)
        // One that stays beyond that answer is not asked again.
        #expect(made.request(for: shape) == nil)
        made.read(debuggerAttached: false, guest: shape, memoryFitsGuest: false)
        made.read(debuggerAttached: true, guest: shape, memoryFitsGuest: false)
        #expect(made.request(for: shape) == .detach)
    }

    // MARK: Home's call to StikDebug

    @Test func theCallIsOfferedOnlyWhereItCanMendTheState() {
        #expect(status().offersTurnOn(stikDebugOpenable: true, homeShowing: true))
        #expect(!status().offersTurnOn(stikDebugOpenable: false, homeShowing: true))
        #expect(!status().offersTurnOn(stikDebugOpenable: true, homeShowing: false))
        #expect(!status(attached: true).offersTurnOn(stikDebugOpenable: true, homeShowing: true))
        #expect(!status(available: false).offersTurnOn(stikDebugOpenable: true, homeShowing: true))
        #expect(!status(policy: .forceGadgets).offersTurnOn(stikDebugOpenable: true, homeShowing: true))
        var failed = status(attached: true)
        failed.began(.prepare(shape))
        failed.ended(.prepare(shape), with: .failed)
        #expect(!failed.offersTurnOn(stikDebugOpenable: true, homeShowing: true))
    }

    @Test func theWaitEndsWithTheDebuggerTheDeadlineOrHomeGoingAway() {
        var made = status()
        let asked = made.askStikDebug(at: 100, stikDebugOpenable: true, homeShowing: true)
        #expect(asked)
        #expect(made.state == .waiting)
        #expect(made.call == .waiting(until: 190))
        var look = made.waited(at: 150, homeShowing: true)
        #expect(look == .keepWaiting)
        look = made.waited(at: 190, homeShowing: true)
        #expect(look == .over)
        #expect(made.state == .timedOut)
        // A timed out call may be made again.
        let again = made.askStikDebug(at: 200, stikDebugOpenable: true, homeShowing: true)
        #expect(again)
        made.read(debuggerAttached: true, guest: shape, memoryFitsGuest: false)
        look = made.waited(at: 201, homeShowing: true)
        #expect(look == .debuggerAttached)
        #expect(made.call == .none)
        var leaving = status()
        leaving.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        look = leaving.waited(at: 1, homeShowing: false)
        #expect(look == .over)
        #expect(leaving.call == .none, "Home going away ends it quietly")
    }

    /// A look that read nothing (the application is away at the deadline) does
    /// not take a debugger that an earlier read saw for one that is there now:
    /// the deadline ends the wait as a timeout, and what may not go on still
    /// ends it quietly.
    @Test func aLookThatReadNothingDoesNotCountTheAttachmentAnEarlierReadLeft() {
        var made = status()
        made.askStikDebug(at: 100, stikDebugOpenable: true, homeShowing: true)
        made.read(debuggerAttached: true, guest: shape, memoryFitsGuest: false)
        #expect(made.waited(at: 150, homeShowing: true, attachmentRead: false) == .keepWaiting)
        #expect(made.call == .waiting(until: 190))
        #expect(made.waited(at: 190, homeShowing: true, attachmentRead: false) == .over)
        #expect(made.call == .timedOut)
        #expect(made.state == .timedOut, "the earlier read's attachment hides the timeout")
        #expect(made.offersTurnOn(stikDebugOpenable: true, homeShowing: true), "the call is not offered again")
        #expect(!made.debuggerAttached, "the timeout leaves an attachment that nothing read")

        var read = status()
        read.askStikDebug(at: 100, stikDebugOpenable: true, homeShowing: true)
        read.read(debuggerAttached: true, guest: shape, memoryFitsGuest: false)
        #expect(read.waited(at: 190, homeShowing: true) == .debuggerAttached, "a look that read it counts it")

        var leaving = status()
        leaving.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        #expect(leaving.waited(at: 90, homeShowing: false, attachmentRead: false) == .over)
        #expect(leaving.call == .none, "Home going away still ends it quietly")
    }

    @Test func aCallThatCannotBeMadeEndsAsATimeoutAndAStartEndsTheWait() {
        var made = status()
        made.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        made.stikDebugDidNotOpen()
        #expect(made.state == .timedOut)
        made.endedWait()
        #expect(made.state == .off)
        var idle = status()
        idle.stikDebugDidNotOpen()
        #expect(idle.state == .off, "nothing was waiting")
    }

    @Test func aCallIsNotMadeWhereItIsNotOffered() {
        var made = status(attached: true)
        let asked = made.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        #expect(!asked)
        #expect(made.call == .none)
    }
}

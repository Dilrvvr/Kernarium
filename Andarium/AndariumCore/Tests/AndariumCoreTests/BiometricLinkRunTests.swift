// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The connection of a run, which lets the test see what the host sent and hands it to a scripted sensor.
/// The run calls it on the main thread only.
private final class FakeLink: BiometricSensorLink, @unchecked Sendable {
    private(set) var opens = 0
    private(set) var closes = 0
    private(set) var pauses: [Bool] = []
    private(set) var sent: [BiometricFrame] = []
    var onOpen: (@MainActor (Int) -> Void)?
    var onSend: (@MainActor (BiometricFrame) -> Void)?
    /// What the run gave `makeLink` to report events to.
    var handler: (@Sendable (BiometricStream.Event) -> Void)?

    func open() {
        opens += 1
        let count = opens
        MainActor.assumeIsolated { onOpen?(count) }
    }
    func close() { closes += 1 }
    func send(_ frame: BiometricFrame) {
        sent.append(frame)
        MainActor.assumeIsolated { onSend?(frame) }
    }
    func setPaused(_ paused: Bool) { pauses.append(paused) }
}

@MainActor
private final class FakeDomain: BiometricDomainReading {
    var state = BiometricDomain.hash([1, 2, 3, 4])
    func read() -> BiometricDomain { state }
}

/// The device's own check, which answers what a test says and tells when it was asked.
@MainActor
private final class FakeAsker: BiometricDeviceAsking {
    private(set) var asked = 0
    private(set) var abandoned = 0
    var answers: [BiometricDeviceResult] = []
    /// A check that does not answer until the test says.
    var held = false
    private var waiting: CheckedContinuation<BiometricDeviceResult, Never>?

    func ask(reason: String) async -> BiometricDeviceResult {
        asked += 1
        if held { return await withCheckedContinuation { waiting = $0 } }
        return answers.isEmpty ? .matched : answers.removeFirst()
    }

    func answer(_ result: BiometricDeviceResult) {
        waiting?.resume(returning: result)
        waiting = nil
    }

    func abandon() {
        abandoned += 1
        answer(.cancelled)
    }
}

/// What a person would see: the control, as the model keeps it.
@MainActor
private final class FakeScreen: BiometricScreen {
    var presentationHolds = true
    var presentationCovered = false
    let placeInWords = ""
    var presentation: BiometricPresentation? = BiometricPresentation()
    private(set) var request: BiometricFrame.Kind?
    private(set) var arrivals: [BiometricFrame.Kind] = []
    /// The showing the control carries now: what a person's act names.
    private(set) var shown = 0
    private(set) var facesChangedCount = 0
    private(set) var linkLostCount = 0

    var hasRequest: Bool { request != nil }
    func requestArrived(_ kind: BiometricFrame.Kind, shown: Int) {
        arrivals.append(kind)
        request = kind
        self.shown = shown
    }
    func requestContinued(shown: Int) { self.shown = shown }
    func requestEnded() { request = nil }
    func facesChanged() {
        facesChangedCount += 1
        request = nil
    }
    func linkLost() {
        linkLostCount += 1
        request = nil
    }
}

/// A clock a test moves by hand.
private final class ManualClock: @unchecked Sendable {
    var now: Int64 = 1_000
}

@MainActor
private final class Rig {
    let screen = FakeScreen()
    let link = FakeLink()
    let domain = FakeDomain()
    let asker = FakeAsker()
    let secrets = FakeSecrets()
    let folder = FileManager.default.temporaryDirectory.appendingPathComponent("faceid-\(UUID().uuidString)")
    var sensor = ScriptedSensor()
    private(set) var run: BiometricLinkRun!
    private(set) var traces: [String] = []

    /// Uses a frozen manual clock by default so host scheduling delays cannot expire `BiometricHost`'s
    /// real-time deadlines; tests of the run's real timers pass `BiometricLinkRun.systemClock`.
    init(
        front: Bool = true, clock: (() -> Int64)? = nil,
        startTimer: @escaping BiometricLinkRun.TimerStart = BiometricLinkRun.mainQueueTimer
    ) {
        let manual = ManualClock()
        let clock = clock ?? { manual.now }
        screen.presentationHolds = front
        let link = link
        let screen = screen
        run = BiometricLinkRun(
            machine: "test", screen: screen, generations: PairingGenerations(root: folder), secrets: secrets,
            domain: domain, asker: asker, clock: clock, trace: { [weak self] in self?.traces.append($0) },
            startTimer: startTimer,
            makeLink: { handler in
                link.handler = handler
                return link
            })
        link.onSend = { [weak self] in self?.sensor.take($0) }
    }

    deinit { try? FileManager.default.removeItem(at: folder) }

    /// Android has booted and the sensor has said hello.
    func bringUp() {
        run.guestWillStart()
        run.guestDidBoot()
        run.didBecomeActive()
        run.linkEvent(.opened)
        run.linkEvent(.frame(sensor.hello))
    }

    func enrol() {
        run.linkEvent(.frame(sensor.enrol()))
    }

    func auth(tag: [UInt8]) {
        run.linkEvent(.frame(sensor.auth(tag: tag)))
    }

    /// The person taps the control and iOS answers.
    @discardableResult
    func tap() async -> BiometricCheckEnd {
        await run.check(reason: "to unlock", shown: screen.shown)
    }

    /// The tag the last setup was answered with.
    func issuedTag() throws -> [UInt8] {
        guard let tag = sensor.answers.last(where: { $0.tag != nil })?.tag else { throw Unpaired() }
        return tag
    }

    struct Unpaired: Error {}

    /// Polls `condition`. The bound counts its own polls, not host time, which the
    /// package's other tests can hold for longer than any bound here.
    func eventually(_ condition: () -> Bool) async -> Bool {
        for _ in 0..<1_000 {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    func clean() { #expect(sensor.violations.isEmpty, "\(sensor.violations)") }
}

/// The run of the fingerprint sensor in the application: the machine, its connection, the device's check and
/// the screen, over a scripted guest. What a person sees and what Android is told.
@MainActor
struct BiometricLinkRunTests {
    @Test func theLinkOpensWhenAndroidHasBootedAndNoControlShowsBeforeARequest() {
        let rig = Rig()
        rig.run.guestWillStart()
        #expect(rig.link.opens == 0, "nothing connects before Android has booted")
        rig.run.guestDidBoot()
        #expect(rig.link.opens == 1)
        rig.run.didBecomeActive()
        rig.run.linkEvent(.opened)
        rig.run.linkEvent(.frame(rig.sensor.hello))
        #expect(rig.link.sent.map(\.kind) == [.ready])
        #expect(rig.screen.request == nil)
        rig.clean()
    }

    @Test func theConnectionsEventsReachTheMachineThroughTheMainThread() async {
        let rig = Rig()
        rig.run.guestWillStart()
        rig.run.guestDidBoot()
        let handler = rig.link.handler
        #expect(handler != nil)
        handler?(.opened)
        handler?(.frame(rig.sensor.hello))
        #expect(await rig.eventually { rig.link.sent.map(\.kind) == [.ready] })
        handler?(.frame(rig.sensor.enrol()))
        #expect(await rig.eventually { rig.screen.request == .enrol })
        rig.clean()
    }

    @Test func noTapNoScan() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        #expect(rig.screen.request == .enrol)
        // Android is waiting, the control is up, and nothing has asked iOS or told Android anything.
        try await Task.sleep(for: .milliseconds(300))
        #expect(rig.asker.asked == 0)
        #expect(rig.sensor.answers.isEmpty)
        #expect(rig.link.sent.map(\.kind) == [.ready])
        // A request that no person acts on is left to Android's own minute: nothing says it matched.
        rig.run.linkEvent(.frame(rig.sensor.cancel()))
        #expect(rig.screen.request == nil)
        #expect(rig.asker.asked == 0)
        #expect(rig.sensor.answers.isEmpty)
        rig.clean()
    }

    @Test func aSetupAndAScanMatchOnlyAfterATapAndIOSsYes() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        #expect(await rig.tap() == .matched)
        #expect(rig.asker.asked == 1)
        let tag = try rig.issuedTag()
        #expect(tag.count == BiometricProtocol.secretSize)
        #expect(rig.sensor.answers.map(\.outcome) == [.match])

        rig.auth(tag: tag)
        #expect(rig.screen.request == .auth)
        #expect(rig.asker.asked == 1, "a scan asks nothing before the person's tap")
        #expect(rig.sensor.answers.count == 1)
        #expect(await rig.tap() == .matched)
        #expect(rig.asker.asked == 2)
        #expect(rig.sensor.answers.map(\.outcome) == [.match, .match])
        #expect(rig.sensor.answers.last?.tag == nil)
        rig.clean()
    }

    @Test func aScanThatIOSDoesNotRecogniseIsAMissAndTheNextTryTakesATap() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        let tag = try rig.issuedTag()

        rig.asker.answers = [.notRecognized, .matched]
        rig.auth(tag: tag)
        #expect(await rig.tap() == .notRecognized)
        #expect(rig.sensor.answers.last?.outcome == .miss)
        // Android asks again at once; the control that said so stays, and nothing asks iOS before the next tap.
        rig.auth(tag: tag)
        #expect(rig.screen.arrivals == [.enrol, .auth], "a next try is not a new control")
        #expect(rig.screen.request == .auth)
        #expect(rig.asker.asked == 2)
        #expect(await rig.tap() == .matched)
        #expect(rig.sensor.answers.map(\.outcome) == [.match, .miss, .match])
        rig.clean()
    }

    @Test(.aheadOfTheBurst) func aMissThatNoNextTryFollowsEndsTheControlAfterTheGrace() async throws {
        let rig = Rig(clock: BiometricLinkRun.systemClock)
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        let tag = try rig.issuedTag()

        rig.asker.answers = [.notRecognized]
        rig.auth(tag: tag)
        #expect(await rig.tap() == .notRecognized)
        #expect(rig.screen.request == .auth)
        // The machine's own timer ends the control when Android does not ask again.
        #expect(await rig.eventually { rig.screen.request == nil })
        rig.clean()
    }

    @Test func theCloseOfTheControlAnswersCancelAndAsksNothing() {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        rig.run.personCancelled(shown: rig.screen.shown)
        #expect(rig.sensor.answers.map(\.outcome) == [.cancel])
        #expect(rig.asker.asked == 0)
        rig.clean()
    }

    @Test func aCheckThatIOSCancelsIsACancelAndAWithdrawnRequestClosesTheSheet() async {
        let rig = Rig()
        rig.bringUp()
        rig.asker.answers = [.cancelled]
        rig.enrol()
        #expect(await rig.tap() == .cancelled)
        #expect(rig.sensor.answers.map(\.outcome) == [.cancel])

        rig.asker.held = true
        rig.enrol()
        let check = Task { await rig.tap() }
        #expect(await rig.eventually { rig.asker.asked == 2 })
        // Android's own minute ends the request while iOS's sheet is up: the sheet is closed, nothing matches.
        rig.run.linkEvent(.frame(rig.sensor.cancel()))
        #expect(await check.value == .withdrawn)
        #expect(rig.asker.abandoned == 1)
        #expect(rig.screen.request == nil)
        #expect(rig.sensor.answers.allSatisfy { $0.outcome != .match })
        rig.clean()
    }

    @Test func iOSsYesForAnotherRequestIsNeverAMatch() async {
        let rig = Rig()
        rig.bringUp()
        rig.asker.held = true
        rig.enrol()
        let first = Task { await rig.tap() }
        #expect(await rig.eventually { rig.asker.asked == 1 })
        // The request ends and another comes before iOS answers: its yes was for the first.
        rig.run.linkEvent(.frame(rig.sensor.cancel()))
        rig.enrol()
        #expect(await first.value == .withdrawn)
        rig.asker.answer(.matched)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(rig.sensor.answers.allSatisfy { $0.outcome != .match })
        #expect(rig.screen.request == .enrol, "the second request waits for its own tap")
        rig.clean()
    }

    @Test func changedFacesMakeTheOldTagWorthlessAndSayTheFingerprintIsToBeAddedAgain() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        let tag = try rig.issuedTag()

        rig.domain.state = .hash([9, 9, 9, 9])
        rig.auth(tag: tag)
        #expect(await rig.tap() == .facesChanged)
        #expect(rig.sensor.answers.last?.outcome == .unavailable)
        #expect(rig.screen.facesChangedCount == 1)
        #expect(rig.screen.request == nil)
        rig.clean()
    }

    @Test func aRequestWhileTheApplicationIsNotInFrontIsAnsweredUnavailableAtOnce() {
        let rig = Rig(front: false)
        rig.bringUp()
        rig.enrol()
        #expect(rig.screen.request == nil)
        #expect(rig.sensor.answers.map(\.outcome) == [.unavailable])
        #expect(rig.asker.asked == 0)
        rig.clean()
    }

    @Test func leavingTheFrontWhileTheControlWaitsCancelsTheRequest() {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        rig.screen.presentationHolds = false
        rig.run.willResignActive()
        #expect(rig.screen.request == nil)
        #expect(rig.sensor.answers.map(\.outcome) == [.cancel])
        #expect(rig.asker.asked == 0)
        rig.clean()
    }

    @Test func aLostLinkIsSaidAndNeverAWait() {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        rig.run.linkEvent(.lost)
        #expect(rig.screen.request == nil)
        #expect(rig.screen.linkLostCount == 1)
        // The sensor accepts the host once per boot: no second connection until Android restarts.
        #expect(rig.link.opens == 1)
        rig.run.linkEvent(.frame(rig.sensor.enrol()))
        #expect(rig.screen.request == nil)
    }

    @Test func aLinkThatEndsBeforeItWasUsedIsReportedOnceAsLost() {
        let rig = Rig()
        rig.run.guestWillStart()
        rig.run.guestDidBoot()
        rig.run.linkEvent(.opened)
        rig.run.linkEvent(.lost)
        #expect(rig.screen.linkLostCount == 1)
        rig.run.linkEvent(.lost)
        #expect(rig.screen.linkLostCount == 1)
    }

    @Test func aSensorThatIsNeverReachedIsReportedOnceWhenTheCampaignEnds() {
        let time = ManualClock()
        let rig = Rig(clock: { time.now })
        rig.run.guestWillStart()
        rig.run.guestDidBoot()
        rig.run.linkEvent(.attemptFailed)
        #expect(rig.screen.linkLostCount == 0, "the campaign goes on until its five seconds are over")
        time.now += BiometricHost.connectMilliseconds
        rig.run.linkEvent(.attemptFailed)
        #expect(rig.screen.linkLostCount == 1)
        rig.run.linkEvent(.attemptFailed)
        #expect(rig.screen.linkLostCount == 1)
    }

    @Test func aFrameTheWireDoesNotAllowEndsTheLink() {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        rig.run.linkEvent(.malformed(.shape))
        #expect(rig.screen.request == nil)
        #expect(rig.screen.linkLostCount == 1)
        #expect(rig.sensor.answers.allSatisfy { $0.outcome != .match })
    }

    @Test func theEndOfTheRunClosesTheLinkTheControlAndAWaitingCheck() async {
        let rig = Rig()
        rig.bringUp()
        rig.asker.held = true
        rig.enrol()
        let check = Task { await rig.tap() }
        #expect(await rig.eventually { rig.asker.asked == 1 })
        rig.run.stop()
        #expect(await check.value == .withdrawn)
        #expect(rig.link.closes >= 1)
        #expect(rig.screen.request == nil)
        // Nothing a stopped run hears reaches the screen or the connection, and iOS's late yes is no match.
        let closes = rig.link.closes
        rig.run.linkEvent(.opened)
        #expect(rig.link.closes == closes)
        rig.run.linkEvent(.frame(rig.sensor.enrol()))
        #expect(rig.screen.request == nil)
        rig.asker.answer(.matched)
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.sensor.answers.allSatisfy { $0.outcome != .match })
    }

    @Test func theEndOfTheRunTakesDownAControlTheMachineHasNoRecordOf() {
        let rig = Rig()
        rig.bringUp()
        rig.screen.requestArrived(.auth, shown: 99)
        rig.run.stop()
        #expect(rig.screen.request == nil)
    }

    @Test func aGuestThatRestartsHasItsLinkOpenedAgainAndOldRequestsGone() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        let tag = try rig.issuedTag()
        rig.auth(tag: tag)
        rig.run.guestDidStop()
        #expect(rig.screen.request == nil)
        // Another boot, another sensor and nonce: the same tag still opens a scan.
        rig.sensor = ScriptedSensor(nonce: (0..<16).map { UInt8(0xf0 - $0) })
        rig.run.guestWillStart()
        rig.run.guestDidBoot()
        #expect(rig.link.opens == 2)
        rig.run.linkEvent(.opened)
        rig.run.linkEvent(.frame(rig.sensor.hello))
        rig.auth(tag: tag)
        #expect(rig.screen.request == .auth)
        #expect(await rig.tap() == .matched)
        #expect(rig.sensor.answers.last?.outcome == .match)
        rig.clean()
    }

    @Test(.aheadOfTheBurst) func aSensorThatDoesNotAnswerIsAskedAgainAfterHalfASecond() async {
        let clock = ManualClock()
        // The waits the run starts and gives up: real Dispatch timers, counted.
        var started: [Int] = []
        var givenUp = 0
        let rig = Rig(
            clock: { clock.now },
            startTimer: { milliseconds, fire in
                started.append(milliseconds)
                let giveUp = BiometricLinkRun.mainQueueTimer(milliseconds, fire)
                return {
                    givenUp += 1
                    giveUp()
                }
            })
        rig.run.guestWillStart()
        rig.run.guestDidBoot()
        let booted = clock.now
        #expect(rig.link.opens == 1)
        #expect(started == [Int(BiometricHost.connectMilliseconds)])

        var scheduledAt: Int64 = 0
        var retryOpenedAt: Int64?
        let reopened = await withCheckedContinuation { (continuation: CheckedContinuation<Bool, Never>) in
            var settled = false
            var hangGuard: Task<Void, Never>?
            func finish(_ value: Bool) {
                guard !settled else { return }
                settled = true
                hangGuard?.cancel()
                rig.link.onOpen = nil
                continuation.resume(returning: value)
            }
            rig.link.onOpen = { opens in
                guard opens >= 2 else { return }
                if retryOpenedAt == nil { retryOpenedAt = BiometricLinkRun.systemClock() }
                finish(true)
            }
            scheduledAt = BiometricLinkRun.systemClock()
            rig.run.linkEvent(.attemptFailed)
            let retryWake = booted + BiometricHost.retryMilliseconds
            guard rig.run.host.nextWake == retryWake else {
                Issue.record(
                    "retry timer was not armed for \(retryWake), got \(String(describing: rig.run.host.nextWake))")
                finish(false)
                return
            }
            // The retry has its own wait, and the connect deadline's is given up.
            #expect(started == [Int(BiometricHost.connectMilliseconds), Int(BiometricHost.retryMilliseconds)])
            #expect(givenUp == 1)
            // Move the machine's clock to the retry deadline while keeping it inside the
            // 5-second connect window. `rearm()` already armed a real 500 ms timer against
            // the system clock, so a stall on `.main` cannot expire `connectMilliseconds`
            // before that timer fires.
            clock.now = retryWake
            hangGuard = Task { @MainActor in
                // A cooperative bound against a hang such as a broken timer: a main actor that does not
                // progress is ended by the runner's process deadline.
                do {
                    try await Task.sleep(for: .seconds(120))
                } catch {
                    return
                }
                finish(false)
            }
        }
        guard reopened else {
            Issue.record("real retry timer never opened the link a second time")
            return
        }
        // Catch a retry that was not cleared or was armed more than once.
        #expect(rig.run.host.nextWake == booted + BiometricHost.connectMilliseconds)
        // Once the retry fired, only the rest of the connect window is waited for.
        #expect(
            started == [
                Int(BiometricHost.connectMilliseconds), Int(BiometricHost.retryMilliseconds),
                Int(BiometricHost.connectMilliseconds - BiometricHost.retryMilliseconds),
            ])
        #expect(givenUp == 2)
        // Give a duplicate timer scheduled for the same deadline a turn on the main queue.
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.link.opens == 2)
        if let retryOpenedAt {
            #expect(retryOpenedAt - scheduledAt >= BiometricHost.retryMilliseconds - 50)
        }
    }

    @Test func pausingTheGuestPausesTheConnectionAndTheMachine() {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        #expect(rig.screen.request == .enrol)
        rig.run.setGuestPaused(true)
        // What a person was looking at is gone with the pause, and Android is told so.
        #expect(rig.screen.request == nil)
        #expect(rig.sensor.answers.map(\.outcome) == [.cancel])
        rig.run.setGuestPaused(false)
        #expect(rig.link.pauses == [true, false])
    }

    // MARK: An act answers the request it was made for

    @Test func aTapQueuedBehindACancelAndANewRequestNeverBeginsTheNewOne() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        let tag = try rig.issuedTag()
        rig.auth(tag: tag)
        // The tap is made on the first scan: it names that showing and waits behind what is already queued.
        let act = rig.screen.shown
        rig.run.linkEvent(.frame(rig.sensor.cancel()))
        rig.auth(tag: tag)
        let answers = rig.sensor.answers.count
        let asked = rig.asker.asked
        #expect(await rig.run.check(reason: "to unlock", shown: act) == .withdrawn)
        #expect(rig.asker.asked == asked, "iOS is not asked for a request nobody acted on")
        #expect(rig.sensor.answers.count == answers, "the second scan is not answered")
        #expect(rig.screen.request == .auth, "its control is still waiting for its own tap")
        // Its own tap works, and only then.
        #expect(await rig.tap() == .matched)
        #expect(rig.sensor.answers.last?.outcome == .match)
        rig.clean()
    }

    @Test func aTapQueuedBehindARequestThatEndedAsksNothingOfIOS() async {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        // The tap begins its check and queues its question to iOS; Android's withdrawal is queued right
        // behind the tap, so it runs before the question does. Both are jobs of the main actor, in this
        // order, whatever else the process is running.
        let check = Task { await rig.tap() }
        Task { rig.run.linkEvent(.frame(rig.sensor.cancel())) }
        #expect(await check.value == .withdrawn)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(rig.asker.asked == 0, "no sheet is raised for a request that is gone")
        #expect(rig.sensor.answers.allSatisfy { $0.outcome != .match })
        rig.clean()
    }

    @Test func aTapQueuedBehindARebootAsksNothingOfIOS() async {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        // The reboot is queued right behind the tap, as the withdrawal above is.
        let check = Task { await rig.tap() }
        Task { rig.run.guestDidStop() }
        #expect(await check.value == .withdrawn)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(rig.asker.asked == 0)
    }

    @Test func goingToTheBackgroundWhileIOSAsksIsACancelEvenWhereTheGuestKeepsRunning() async {
        let rig = Rig()
        rig.bringUp()
        rig.asker.held = true
        rig.enrol()
        let check = Task { await rig.tap() }
        #expect(await rig.eventually { rig.asker.asked == 1 })
        // The application goes to the background with media playing: the guest is not paused.
        rig.screen.presentationHolds = false
        rig.run.willResignActive()
        rig.run.presentationLost()
        #expect(await check.value == .withdrawn)
        #expect(rig.asker.abandoned == 1)
        #expect(rig.link.pauses.isEmpty, "nothing paused the guest")
        rig.asker.answer(.matched)
        try? await Task.sleep(for: .milliseconds(50))
        #expect(rig.sensor.answers.map(\.outcome) == [.cancel])
        rig.clean()
    }

    @Test func aCoverOverTheGuestEndsAControlThatIsUp() {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        rig.screen.presentationHolds = false
        rig.run.presentationLost()
        #expect(rig.screen.request == nil)
        #expect(rig.sensor.answers.map(\.outcome) == [.cancel])
        rig.clean()
    }

    @Test func aTapAfterTheViewMovedToAnotherWindowIsACancel() async {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        rig.screen.presentation = BiometricPresentation()
        #expect(await rig.tap() == .withdrawn)
        #expect(rig.asker.asked == 0)
        #expect(rig.sensor.answers.map(\.outcome) == [.cancel])
        rig.clean()
    }

    private static func oldCancel(_ number: UInt64, _ rig: Rig) -> BiometricStream.Event {
        .frame(BiometricFrame(kind: .cancel, nonce: rig.sensor.nonce, number: number))
    }

    @Test func aFloodOfEventsEndsTheLinkLikeAnyBrokenWire() async {
        let rig = Rig()
        rig.run.guestWillStart()
        rig.run.guestDidBoot()
        rig.run.didBecomeActive()
        let handler = rig.link.handler
        let closed = rig.link.closes
        handler?(.opened)
        handler?(.frame(rig.sensor.hello))
        handler?(.frame(rig.sensor.enrol()))
        // The main thread does not run between these: a sensor that talks faster than the app listens.
        for index in 0..<5_000 { handler?(Self.oldCancel(UInt64(index % 2), rig)) }
        #expect(await rig.eventually { rig.screen.linkLostCount == 1 }, "the sensor is told lost once")
        #expect(rig.link.closes > closed, "and the connection is closed")
        #expect(rig.screen.request == nil)
        try? await Task.sleep(for: .milliseconds(100))
        #expect(rig.screen.linkLostCount == 1)
        rig.clean()
    }

    @Test func aSensorThatCancelsTheSameRequestAgainAndAgainIsNoFlood() async {
        let rig = Rig()
        rig.run.guestWillStart()
        rig.run.guestDidBoot()
        rig.run.didBecomeActive()
        let handler = rig.link.handler
        let closed = rig.link.closes
        handler?(.opened)
        handler?(.frame(rig.sensor.hello))
        handler?(.frame(rig.sensor.enrol()))
        for _ in 0..<5_000 { handler?(Self.oldCancel(1, rig)) }
        handler?(.frame(rig.sensor.enrol()))
        #expect(await rig.eventually { rig.screen.arrivals.count == 2 }, "the next request still arrives")
        #expect(rig.screen.linkLostCount == 0)
        #expect(rig.link.closes == closed)
        rig.clean()
    }

    @Test func aChurnOfRequestsLeavesALimitedTrace() {
        let clock = ManualClock()
        let rig = Rig(clock: { clock.now })
        rig.bringUp()
        for _ in 0..<100 {
            rig.enrol()
            rig.run.linkEvent(.frame(rig.sensor.cancel()))
        }
        #expect(rig.traces.count <= BiometricLinkRun.traceLinesPerSecond + 1, "\(rig.traces.count) lines in a second")
        #expect(rig.traces.filter { $0.contains("left out") }.count == 1, "and one line says the rest were left out")
        clock.now += 1_000
        rig.enrol()
        #expect(rig.traces.last?.contains("setup shown") == true, "the next second's lines are kept")
        #expect(rig.screen.arrivals.count == 101, "the limit hides lines and nothing else")
    }

    @Test func theTraceHoldsNamesAndNumbersOnly() async throws {
        let rig = Rig()
        rig.bringUp()
        rig.enrol()
        await rig.tap()
        let tag = try rig.issuedTag()
        rig.domain.state = .hash([9, 9, 9, 9])
        rig.auth(tag: tag)
        await rig.tap()
        let secret = try #require(
            { () -> [UInt8]? in
                if case .present(let bytes) = rig.secrets.read() { return bytes }
                return nil
            }())
        for line in rig.traces {
            #expect(!line.contains(tag.map { String(format: "%02x", $0) }.joined()))
            #expect(!line.contains(secret.map { String(format: "%02x", $0) }.joined()))
            #expect(!line.contains("[9, 9, 9, 9]") && !line.contains("09090909"))
        }
        #expect(!rig.traces.isEmpty)
    }
}

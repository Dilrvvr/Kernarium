// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The host machine of the fingerprint sensor against a scripted guest: every frame the sensor may send, the
/// ones it may not, and the rules of when it is answered.
@MainActor
struct BiometricHostTests {
    private let h = BiometricHarness()

    private var env: FakeBiometricEnvironment { h.environment }
    private var host: BiometricHost { h.host }

    /// The check of the request that is shown, begun as the person's tap does: its serial.
    private func tap() throws -> Int {
        guard case .proceed(let serial) = h.begin() else { throw Refused() }
        return serial
    }

    private struct Refused: Error {}

    /// The person's close of the control that is up now.
    private func close() { host.personCancelled(shown: env.shown.last?.serial ?? -1) }

    /// The request's number and kind as the sensor was answered last.
    private var lastAnswer: (number: UInt64, outcome: BiometricFrame.Outcome, tag: [UInt8]?)? { h.sensor.answers.last }

    private func clean() { #expect(h.sensor.violations.isEmpty, "\(h.sensor.violations)") }

    // MARK: Opening the link

    @Test func nothingConnectsBeforeAndroidHasBootedAndOnlyOncePerBoot() {
        host.guestWillStart()
        #expect(host.linkState == .waitingForBoot)
        #expect(env.opens == 0)
        host.guestDidBoot()
        #expect(env.opens == 1)
        #expect(host.linkState == .connecting)
        // A second boot signal of the same boot does not connect again.
        host.guestDidBoot()
        #expect(env.opens == 1)
    }

    @Test func aHelloIsAnsweredWithOneReadyOfItsNonce() {
        h.bringUp()
        #expect(host.linkState == .ready)
        #expect(env.sent == [.ready(nonce: BiometricFixture.nonce)])
        clean()
    }

    @Test func aSensorThatIsNotThereIsAskedTwiceASecondForFiveSecondsThenLeftAloneAndTheLossIsTold() {
        #expect(BiometricHost.connectMilliseconds == 5_000, "spec: the host's connect is bound to five seconds")
        host.guestWillStart()
        host.guestDidBoot()
        let started = env.now
        host.linkAttemptFailed()
        while host.linkState == .connecting, env.now - started <= 2 * BiometricHost.connectMilliseconds {
            #expect(host.nextWake == env.now + BiometricHost.retryMilliseconds)
            env.advance(BiometricHost.retryMilliseconds)
            host.advance()
            host.linkAttemptFailed()
        }
        #expect(host.linkState == .over)
        #expect(env.now - started == BiometricHost.connectMilliseconds, "the campaign is over after five seconds")
        // The sixth second's first moment is no moment to open: the last open is half a second before the bound.
        let opens = Int(BiometricHost.connectMilliseconds / BiometricHost.retryMilliseconds)
        #expect(env.opens == opens)
        #expect(host.nextWake == nil)
        #expect(env.lost == 1, "a sensor that could not be reached is told once, as a link that is not there")
        // It stays over for this boot, and says nothing more.
        host.guestDidBoot()
        host.linkAttemptFailed()
        host.linkEnded()
        #expect(env.opens == opens && env.lost == 1)
    }

    /// Android stops, powers off or restarts: its sensor goes with it.
    @Test(arguments: [false, true]) func aSensorThatGoesWithAnAndroidThatIsGoingDownIsNotToldAsALoss(asked: Bool) {
        h.bringUp()
        if asked { host.received(h.sensor.enrol()) }
        host.guestIsGoingDown()
        #expect(env.ended == 0, "what Android still asks is Android's to end")
        host.linkEnded()
        #expect(host.linkState == .over)
        #expect(env.lost == 0)
        #expect(env.ended == (asked ? 1 : 0), "a control does not outlive its sensor")
        // The boot that follows is another one: its own loss is told.
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        host.linkEnded()
        #expect(env.lost == 1)
    }

    @Test func aSensorThatNeverAnswersAnAndroidThatIsGoingDownIsNotToldEither() {
        host.guestWillStart()
        host.guestDidBoot()
        host.guestIsGoingDown()
        env.advance(BiometricHost.connectMilliseconds)
        host.advance()
        #expect(host.linkState == .over)
        #expect(env.lost == 0)
    }

    @Test func anAndroidThatStaysUpAfterAllIsToldItsLossOnce() {
        h.bringUp()
        host.guestIsGoingDown()
        host.linkEnded()
        #expect(env.lost == 0)
        host.guestDidBoot()
        host.guestDidBoot()
        #expect(env.lost == 1)
        #expect(host.linkState == .over && env.opens == 1, "the sensor takes one host in a boot")
    }

    @Test func aLossBeforeAndroidGoesDownIsToldOnce() {
        h.bringUp()
        host.linkEnded()
        host.guestIsGoingDown()
        host.guestDidBoot()
        #expect(env.lost == 1)
    }

    @Test func aRetryThatFallsDueAfterTheFiveSecondsIsNoOpen() {
        host.guestWillStart()
        host.guestDidBoot()
        let started = env.now
        var lastOpen = started
        // Each attempt fails after 12 ms, and the next waits half a second: the ninth open is at 4,608 ms and the next
        // retry would fall due at 5,120 ms, past the bound.
        while host.linkState == .connecting, env.now - started < 2 * BiometricHost.connectMilliseconds {
            env.advance(12)
            host.linkAttemptFailed()
            guard let wake = host.nextWake else { break }
            env.advance(max(0, wake - env.now))
            let before = env.opens
            host.advance()
            if env.opens != before { lastOpen = env.now }
        }
        #expect(host.linkState == .over)
        #expect(lastOpen - started < BiometricHost.connectMilliseconds, "no open starts at or after the bound")
        #expect(env.now - started == BiometricHost.connectMilliseconds, "the machine woke at the bound itself")
        #expect(env.lost == 1)
    }

    @Test func aConnectStillUnderWayWhenTheFiveSecondsEndIsStoppedAtTheirEnd() {
        host.guestWillStart()
        host.guestDidBoot()
        let started = env.now
        #expect(host.nextWake == started + BiometricHost.connectMilliseconds, "the bound wakes the machine at its end")
        env.advance(BiometricHost.connectMilliseconds - 1)
        host.advance()
        #expect(host.linkState == .connecting)
        env.advance(1)
        host.advance()
        #expect(host.linkState == .over)
        #expect(env.closes >= 1, "the attempt that is under way is stopped")
        #expect(env.lost == 1)
        #expect(host.nextWake == nil)
        // An open that reports itself after that is refused: nothing is said to a sensor that was given up on.
        host.linkOpened()
        host.received(h.sensor.hello)
        #expect(host.linkState == .over)
        #expect(env.sent.isEmpty)
        #expect(env.lost == 1)
    }

    @Test func anOpenThatReportsAtTheBoundBeforeTheTimerRanIsRefused() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkAttemptFailed()
        env.advance(BiometricHost.connectMilliseconds - 1)
        host.advance()
        // The attempt made at the last millisecond is open when the bound has just passed, and no timer has run.
        env.advance(1)
        host.linkOpened()
        #expect(host.linkState == .over)
        #expect(env.lost == 1)
        host.received(h.sensor.hello)
        #expect(env.sent.isEmpty)
    }

    @Test func aSensorThatSendsNoHelloInFiveSecondsIsDropped() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        env.advance(BiometricHost.helloMilliseconds - 1)
        host.advance()
        #expect(host.linkState == .awaitingHello)
        env.advance(1)
        host.advance()
        #expect(host.linkState == .over)
        #expect(env.closes >= 1)
        #expect(env.lost == 1, "a sensor that sent no HELLO is a sensor the person cannot use in this boot")
        #expect(env.sent.isEmpty)
    }

    @Test func aSensorThatEndsTheLinkBeforeItsHelloIsToldOnce() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        host.linkEnded()
        #expect(host.linkState == .over)
        #expect(env.lost == 1)
        host.linkEnded()
        host.protocolError()
        env.advance(BiometricHost.helloMilliseconds)
        host.advance()
        #expect(env.lost == 1, "once per boot, whatever else the dead link does")
    }

    @Test func aLossIsToldAgainForTheNextBootAndOnlyOncePerBoot() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        env.advance(BiometricHost.helloMilliseconds)
        host.advance()
        #expect(env.lost == 1)
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        host.protocolError()
        #expect(env.lost == 2)
        host.guestWillStart()
        h.bringUp()
        host.linkEnded()
        host.linkEnded()
        #expect(env.lost == 3)
    }

    @Test func anythingButAHelloFirstEndsTheLinkWithoutAnAnswer() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        host.received(h.sensor.enrol())
        #expect(host.linkState == .over)
        #expect(env.sent.isEmpty)
        #expect(env.shown.isEmpty)
    }

    @Test func aConnectionThatArrivesWhenNoneIsWantedIsClosed() {
        host.linkOpened()
        #expect(env.closes == 1)
        #expect(host.linkState == .idle)
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        let closes = env.closes
        host.linkOpened()
        #expect(env.closes == closes + 1, "a second connection is no part of the boot")
    }

    @Test func aBootThatCouldNotBeRecordedOpensNoLinkAndTheLossIsReportedOnce() {
        host.guestWillStart()
        host.bootNotRecorded()
        #expect(host.linkState == .over)
        #expect(env.opens == 0, "the sensor is not connected to on tentative data")
        #expect(env.lost == 1)
        // Neither a later signal of the same boot nor the same news again opens or says anything more.
        host.guestDidBoot()
        host.bootNotRecorded()
        #expect(env.opens == 0 && env.lost == 1)
        // The next boot is another one.
        host.guestWillStart()
        host.guestDidBoot()
        #expect(env.opens == 1 && host.linkState == .connecting)
    }

    @Test func aBootThatWasNeverAnnouncedHasNoRecordToFail() {
        host.bootNotRecorded()
        #expect(host.linkState == .idle && env.lost == 0)
    }

    // MARK: The link ends

    @Test func aLinkThatIsLostAfterItWasUsedIsReportedOnceAndStaysOver() {
        h.bringUp()
        host.linkEnded()
        #expect(host.linkState == .over)
        #expect(env.lost == 1)
        host.linkEnded()
        host.protocolError()
        #expect(env.lost == 1)
        // Nothing a person does sends anything now.
        let sent = env.sent.count
        close()
        host.applicationWillResignActive()
        #expect(env.sent.count == sent)
        host.guestDidBoot()
        #expect(env.opens == 1, "no reconnect until a fresh boot")
    }

    @Test func aLinkLostBeforeItWasReadyIsReportedOnce() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        host.linkEnded()
        #expect(host.linkState == .over)
        #expect(env.lost == 1)
    }

    @Test func aLinkLostWithARequestOpenEndsTheControlWithoutAnAnswer() {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.linkEnded()
        #expect(env.ended == 1)
        #expect(env.lost == 1)
        #expect(h.sensor.answers.isEmpty)
        clean()
    }

    @Test func aLinkLostDuringACheckWithdrawsTheCheck() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        host.linkEnded()
        #expect(env.abandoned == 1)
        #expect(env.resolved.map(\.end) == [.withdrawn])
        let sent = env.sent.count
        host.finishCheck(serial: serial, result: .matched)
        #expect(env.sent.count == sent, "iOS's yes for a request that is gone is not delivered")
    }

    @Test func aRebootEndsTheRequestAndTheNextBootStartsClean() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.guestWillStart()
        #expect(env.ended == 1)
        #expect(host.linkState == .waitingForBoot)
        // A frame of the old boot's link is nothing now.
        host.received(h.sensor.enrol())
        #expect(env.shown.count == 1)
        h.reboot()
        host.guestDidBoot()
        host.linkOpened()
        host.received(h.sensor.hello)
        #expect(host.linkState == .ready)
        #expect(env.sent.last == .ready(nonce: h.sensor.nonce))
        // Request numbers begin again with the sensor, and only its own nonce counts.
        host.received(h.sensor.enrol())
        #expect(env.shown.count == 2)
        let serial = try tap()
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer?.outcome == .match)
        clean()
    }

    @Test func theLinkThatEndedIsOpenedAgainOnlyByTheNextBoot() {
        h.bringUp()
        host.linkEnded()
        #expect(env.opens == 1)
        host.guestWillStart()
        host.guestDidBoot()
        #expect(env.opens == 2)
    }

    @Test func aStoppedGuestIsNoRunAnyMore() {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.guestDidStop()
        #expect(host.linkState == .idle)
        #expect(env.ended == 1)
        host.linkEnded()
        #expect(env.lost == 0)
        #expect(h.sensor.answers.isEmpty)
    }

    // MARK: Frames the sensor must not send

    private func broken(_ name: String, _ frames: (BiometricHarness) -> [BiometricFrame]) {
        let run = BiometricHarness()
        run.bringUp()
        for frame in frames(run) { run.host.received(frame) }
        #expect(run.host.linkState == .over, "\(name)")
        #expect(run.environment.lost == 1, "\(name)")
        #expect(run.environment.closes >= 1, "\(name)")
        #expect(run.sensor.violations.isEmpty, "\(name): \(run.sensor.violations)")
        #expect(run.sensor.answers.isEmpty, "\(name): a broken link is answered with nothing")
    }

    @Test func everyFrameTheSensorMustNotSendEndsTheLink() {
        let sensorNonce = BiometricFixture.nonce
        broken("a second HELLO") { [$0.sensor.hello] }
        broken("another nonce") { _ in
            [BiometricFrame(kind: .cancel, nonce: [UInt8](repeating: 1, count: 16), number: 1)]
        }
        broken("a READY from the sensor") { _ in [.ready(nonce: sensorNonce)] }
        broken("a RESULT from the sensor") { _ in [.result(nonce: sensorNonce, number: 1, outcome: .match)] }
        broken("a CANCEL for a request not yet made") { _ in
            [BiometricFrame(kind: .cancel, nonce: sensorNonce, number: 5)]
        }
        broken("a request of the wrong size") { _ in
            [BiometricFrame(kind: .enrol, nonce: sensorNonce, number: 1, payload: [1, 2, 3])]
        }
        broken("two requests at once") { s in [s.sensor.enrol(), s.sensor.enrol()] }
        broken("a scan over a setup") { s in [s.sensor.enrol(), s.sensor.auth(tag: BiometricFixture.tag)] }
        broken("a request that does not rise") { s in
            let first = s.sensor.enrol()
            return [first, s.sensor.cancel(), first]
        }
        broken("a request numbered zero") { s in
            [BiometricFrame(kind: .enrol, nonce: sensorNonce, number: 0, payload: s.sensor.enrol().payload)]
        }
    }

    @Test func aCancelOfARequestAlreadyAnsweredIsIgnored() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        host.finishCheck(serial: serial, result: .matched)
        host.received(BiometricFrame(kind: .cancel, nonce: h.sensor.nonce, number: 1))
        #expect(host.linkState == .ready, "an answer and a cancel can cross on the wire")
        #expect(env.lost == 0)
    }

    @Test func aCancelOfAnEarlierRequestDoesNotEndALaterOne() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        host.received(BiometricFrame(kind: .cancel, nonce: h.sensor.nonce, number: 1))
        #expect(env.ended == 0)
        #expect(host.linkState == .ready)
        #expect(h.sensor.outstanding == 2)
    }

    // MARK: A request is shown, and nothing else happens

    @Test func aRequestIsOnlyShownAndNothingIsAskedOfIOSOrAnsweredUntilAPersonActs() {
        h.bringUp()
        host.received(h.sensor.enrol())
        #expect(env.shown.count == 1)
        #expect(env.shown.first?.kind == .enrol)
        #expect(env.shown.first?.continuing == false)
        #expect(env.domainReads == 0, "the device's faces are not read, let alone checked")
        #expect(env.sent == [.ready(nonce: h.sensor.nonce)], "nothing is answered")
        env.advance(30_000)
        host.advance()
        #expect(env.sent.count == 1)
        #expect(env.resolved.isEmpty)
        #expect(h.sensor.outstanding == 1)
    }

    @Test func aRequestThatCannotBeShownIsAnsweredUnavailableAtOnce() {
        env.presentationHolds = false
        h.bringUp()
        host.received(h.sensor.enrol())
        #expect(env.shown.isEmpty)
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(h.begin() == .refused(.withdrawn))
        #expect(env.domainReads == 0)
        clean()
    }

    @Test func aTapWithNothingToTapIsRefusedWithoutReadingAnything() {
        h.bringUp()
        #expect(h.begin() == .refused(.withdrawn))
        #expect(env.domainReads == 0)
    }

    @Test func aTapAfterTheViewWentIsACancel() {
        h.bringUp()
        host.received(h.sensor.enrol())
        env.presentationHolds = false
        #expect(h.begin() == .refused(.withdrawn))
        #expect(lastAnswer?.outcome == .cancel)
        #expect(env.domainReads == 0)
        clean()
    }

    @Test func aSecondTapDuringACheckDoesNotAskIOSTwice() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        let reads = env.domainReads
        #expect(h.begin() == .refused(.withdrawn))
        #expect(env.domainReads == reads)
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer?.outcome == .match)
        clean()
    }

    // MARK: Setup

    @Test func aSetupThatIOSApprovesReturnsATagOfThisDeviceThisMachineAndThisState() throws {
        h.bringUp()
        host.received(h.sensor.enrol(user: 11, template: 77))
        let serial = try tap()
        host.finishCheck(serial: serial, result: .matched)
        let answer = try #require(lastAnswer)
        #expect(answer.outcome == .match)
        #expect(answer.number == 1)
        #expect(answer.tag == h.expectedTag(user: 11, template: 77))
        #expect(answer.tag?.count == 32)
        #expect(env.resolved.map(\.end) == [.matched])
        #expect(h.secrets.creations == 1)
        clean()
    }

    @Test func theSecretIsMadeOnceAndAnotherSetupReusesIt() throws {
        let first = try h.pairedTag()
        host.received(h.sensor.enrol(enrolmentNonce: (0..<32).map { UInt8($0) }))
        let serial = try tap()
        host.finishCheck(serial: serial, result: .matched)
        #expect(h.secrets.creations == 1)
        let second = try #require(lastAnswer?.tag)
        #expect(second != first, "another setup nonce, another tag")
        #expect(second == h.expectedTag(nonce: (0..<32).map { UInt8($0) }))
    }

    @Test func aSetupThatCannotReadItsPairingNowIsOfferedARetryAndAnsweredNothing() throws {
        h.bringUp()
        h.secrets.set(.unreadable)
        host.received(h.sensor.enrol())
        #expect(h.begin() == .refused(.retry))
        #expect(lastAnswer == nil, "a temporary failure answers nothing: the person may try again")
        #expect(env.resolved.isEmpty && env.ended == 0 && h.sensor.outstanding == 1)
        #expect(h.secrets.creations == 0, "a secret that cannot be read is never replaced")
        // Readable again: the next try of the same request goes on.
        h.secrets.set(.absent)
        host.finishCheck(serial: try tap(), result: .matched)
        #expect(lastAnswer?.outcome == .match && lastAnswer?.tag != nil)
        clean()
    }

    @Test func aSetupWithAGenerationFileThatCannotBeUsedNowIsOfferedARetry() throws {
        let file = h.folder.appendingPathComponent("ordinary.generation")
        try FileManager.default.createDirectory(at: h.folder, withIntermediateDirectories: true)
        try Data("not a generation".utf8).write(to: file)
        h.bringUp()
        host.received(h.sensor.enrol())
        #expect(h.begin() == .refused(.retry))
        #expect(lastAnswer == nil && h.sensor.outstanding == 1)
        #expect(try Data(contentsOf: file) == Data("not a generation".utf8), "an unreadable file is not replaced")
        clean()
    }

    @Test func aSetupWhoseTagCannotBeReadBackIsNeverAnsweredAMatch() throws {
        h.bringUp()
        h.secrets.set(.present((0..<32).map { UInt8(0x30 + $0) }))
        host.received(h.sensor.enrol())
        let serial = try tap()
        // The secret was there for the pairing and is unreadable for the tag.
        h.secrets.failReads(with: .unreadable)
        host.finishCheck(serial: serial, result: .matched)
        #expect(
            h.sensor.answers.allSatisfy { $0.outcome != .match }, "no setup succeeds without the tag it would carry")
        #expect(lastAnswer == nil, "a temporary failure is a retry: nothing is answered")
        #expect(env.resolved.map(\.end) == [.retry])
        #expect(h.sensor.outstanding == 1 && env.ended == 0)
        // The next try, with the secret readable, completes the setup with its tag.
        h.secrets.failReads(with: nil)
        host.finishCheck(serial: try tap(), result: .matched)
        #expect(lastAnswer?.outcome == .match)
        #expect(lastAnswer?.tag != nil)
        clean()
    }

    @Test func aSetupWhoseSecretVanishedBeforeItsTagIsAnsweredUnavailable() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        h.secrets.failReads(with: .absent)
        host.finishCheck(serial: serial, result: .matched)
        #expect(h.sensor.answers.allSatisfy { $0.outcome != .match })
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(env.resolved.map(\.end) == [.notReady])
        clean()
    }

    @Test func aSetupThatMissesEndsAsAFailedSetupAndOnlyAScanGetsANewNumber() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let first = try tap()
        host.finishCheck(serial: first, result: .notRecognized)
        // Spec: a setup that misses fails (unavailable, once), and the control that asked for it goes.
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(h.sensor.answers.count == 1)
        #expect(env.resolved.map(\.end) == [.cancelled])
        #expect(h.sensor.outstanding == 0)
        #expect(h.begin() == .refused(.withdrawn), "a late tap has no request")
        clean()
    }

    // MARK: Scan

    @Test func aScanThatIOSApprovesIsAMatchWithNoTag() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.last?.kind == .auth)
        let serial = try tap()
        host.finishCheck(serial: serial, result: .matched)
        let answer = try #require(lastAnswer)
        #expect(answer.number == 2)
        #expect(answer.outcome == .match)
        #expect(answer.tag == nil)
        clean()
    }

    @Test func aScanThatMissesIsAMissAndTheSensorsNextRequestContinuesTheControl() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        host.finishCheck(serial: serial, result: .notRecognized)
        #expect(lastAnswer?.outcome == .miss)
        #expect(lastAnswer?.number == 2)
        #expect(env.resolved.last?.end == .notRecognized)
        #expect(env.ended == 0, "the control waits for the sensor's next request")
        // The sensor asks again with a new number.
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.last?.kind == .auth)
        #expect(env.shown.last?.continuing == true)
        #expect(env.ended == 0)
        let again = try tap()
        host.finishCheck(serial: again, result: .matched)
        #expect(lastAnswer?.number == 3)
        #expect(lastAnswer?.outcome == .match)
        clean()
    }

    /// The sensor asks for the next try at once, while iOS's own sheet of the missed check is still leaving: the
    /// control keeps what it says, and takes the person's next tap once they can act, whatever tells of it.
    @Test(arguments: [SheetStep.saysActive, .saysChanged, .look])
    func theNextTryOfAMissWaitsForIOSsSheetToGo(edge: SheetStep) throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        host.applicationWillResignActive()
        env.presentationHolds = false
        host.finishCheck(serial: serial, result: .notRecognized)
        host.presentationMayHaveChanged()
        host.received(h.sensor.auth(tag: tag))
        let shown = env.shown.count
        for _ in 0..<4 {
            env.advance(BiometricHost.lookMilliseconds)
            host.advance()
            host.presentationMayHaveChanged()
            host.applicationDidBecomeActive()
        }
        #expect(lastAnswer?.outcome == .miss && env.shown.count == shown && env.ended == 0, "nothing more is said")
        #expect(h.begin() == .refused(.withdrawn), "and nothing can be begun")
        env.presentationHolds = true
        switch edge {
        case .saysActive: host.applicationDidBecomeActive()
        case .saysChanged: host.presentationMayHaveChanged()
        default:
            #expect(try #require(host.nextWake) <= env.now + BiometricHost.lookMilliseconds)
            env.advance(BiometricHost.lookMilliseconds)
            host.advance()
        }
        #expect(env.shown.count == shown + 1 && env.shown.last?.continuing == true && env.ended == 0)
        host.finishCheck(serial: try tap(), result: .matched)
        #expect(lastAnswer?.number == 3 && lastAnswer?.outcome == .match)
        clean()
    }

    enum Leaving: CaseIterable { case background, pause, cover, place, minute, sensor, link }

    /// A next try that waits is over with everything that ends a request on the screen.
    @Test(arguments: Leaving.allCases)
    func aNextTryThatWaitsEndsWithItsPlaceItsMinuteAndAndroid(leaving: Leaving) throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        env.presentationHolds = false
        host.finishCheck(serial: serial, result: .notRecognized)
        host.received(h.sensor.auth(tag: tag))
        let shown = env.shown.count
        switch leaving {
        case .background: host.presentationLost()
        case .pause: host.setPaused(true)
        case .cover:
            env.presentationCovered = true
            host.presentationMayHaveChanged()
        case .place:
            env.presentation = BiometricPresentation()
            host.applicationDidBecomeActive()
        case .minute:
            env.advance(BiometricHost.requestMilliseconds)
            host.advance()
        case .sensor: host.received(h.sensor.cancel())
        case .link: host.linkEnded()
        }
        let last: BiometricFrame.Outcome =
            switch leaving {
            case .background, .pause, .cover, .place: .cancel
            case .minute: .timeout
            case .sensor, .link: .miss
            }
        #expect(lastAnswer?.outcome == last && env.ended == 1)
        host.setPaused(false)
        env.presentationCovered = false
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        host.advance()
        #expect(env.shown.count == shown && lastAnswer?.outcome == last, "nothing comes back")
        clean()
    }

    /// iOS's sheet was closed, and Android's lock screen asks again by itself before the sheet has gone.
    @Test func aScanAskedWhileAClosedSheetLeavesIsKeptAsOneAskedAfterIt() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        host.applicationWillResignActive()
        env.presentationHolds = false
        host.finishCheck(serial: serial, result: .cancelled)
        env.advance(500)
        host.received(h.sensor.auth(tag: tag))
        host.presentationMayHaveChanged()
        let shown = env.shown.count
        env.advance(500)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(lastAnswer?.outcome == .cancel && h.sensor.outstanding == 3 && env.shown.count == shown)
        host.personAsksAgain()
        #expect(env.shown.count == shown + 1)
        host.finishCheck(serial: try tap(), result: .matched)
        #expect(lastAnswer?.number == 3 && lastAnswer?.outcome == .match)
        clean()
    }

    @Test func aMissWithNoNextRequestEndsTheControlAfterTwoSeconds() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        host.finishCheck(serial: serial, result: .notRecognized)
        env.advance(BiometricHost.missMilliseconds - 1)
        host.advance()
        #expect(env.ended == 0)
        env.advance(1)
        host.advance()
        #expect(env.ended == 1)
        #expect(h.sensor.answers.count == 2, "the setup's match and the miss: nothing more is sent")
        clean()
    }

    @Test func nothingIsSentForAScanThatWasAlreadyAnsweredWithItsMiss() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        host.finishCheck(serial: serial, result: .notRecognized)
        let sent = env.sent.count
        close()
        #expect(env.ended == 1)
        #expect(env.sent.count == sent, "a second answer for the missed number would end the link")
        clean()
    }

    @Test func aPersonsCancelAfterAMissOfTheNextTryAnswersThatTry() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        host.finishCheck(serial: try tap(), result: .notRecognized)
        host.received(h.sensor.auth(tag: tag))
        close()
        #expect(lastAnswer?.number == 3)
        #expect(lastAnswer?.outcome == .cancel)
        clean()
    }

    @Test func aScanWithAnotherTagIsRefusedBeforeIOSIsAsked() throws {
        _ = try h.pairedTag()
        host.received(h.sensor.auth(tag: BiometricFixture.tag))
        #expect(h.begin() == .refused(.facesChanged))
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(lastAnswer?.number == 2)
        #expect(env.resolved.count == 1, "only the setup's check")
        clean()
    }

    @Test func aScanAfterTheFacesChangedIsRefusedAndNeverAMatch() throws {
        let tag = try h.pairedTag()
        env.domains = [.hash([8, 8, 8, 8])]
        host.received(h.sensor.auth(tag: tag))
        #expect(h.begin() == .refused(.facesChanged))
        #expect(lastAnswer?.outcome == .unavailable)
        clean()
    }

    @Test func facesThatChangeDuringTheCheckAreNoMatchEvenWhereIOSSaidYes() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        env.domains = [.hash([9, 9, 9, 9]), .hash([7, 7, 7, 7])]
        let serial = try tap()
        host.finishCheck(serial: serial, result: .matched)
        #expect(env.domainReads >= 2)
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(env.resolved.last?.end == .facesChanged)
        clean()
    }

    @Test func aSetupWhoseFacesChangeDuringTheCheckReturnsNoTag() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        env.domains = [.hash([9, 9, 9, 9]), .hash([7, 7, 7, 7])]
        host.finishCheck(serial: try tap(), result: .matched)
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(lastAnswer?.tag == nil)
        clean()
    }

    @Test func facesThatCannotBeReadAreNotReady() throws {
        let tag = try h.pairedTag()
        for domain in [BiometricDomain.unavailable, .hash([])] {
            let run = BiometricHarness(sharing: h)
            run.environment.domains = [domain]
            run.bringUp()
            run.host.received(run.sensor.auth(tag: tag))
            #expect(run.begin() == .refused(.notReady))
            #expect(run.sensor.answers.last?.outcome == .unavailable)
            #expect(run.sensor.violations.isEmpty)
        }
    }

    @Test func aFaceThatIsNotThereAtTheEndOfTheCheckIsNoMatch() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        env.domains = [.hash([9, 9, 9, 9]), .unavailable]
        host.finishCheck(serial: try tap(), result: .matched)
        #expect(lastAnswer?.outcome == .unavailable)
        clean()
    }

    // MARK: Whose tag it is

    /// Another run that holds the guest's tag but not what the tag was made from.
    private func scan(_ tag: [UInt8], on other: BiometricHarness) -> BiometricCheckStart {
        other.bringUp()
        other.host.received(other.sensor.auth(tag: tag))
        return other.begin()
    }

    @Test func aCopyOfAnAndroidUnderAnotherMachineDoesNotAnswerWithTheOriginalsTag() throws {
        let tag = try h.pairedTag()
        let copy = BiometricHarness(machine: "11111111-2222-3333-4444-555555555555", sharing: h)
        #expect(scan(tag, on: copy) == .refused(.facesChanged))
        #expect(copy.sensor.answers.last?.outcome == .unavailable)
        #expect(copy.sensor.violations.isEmpty)
        // The copy's own setup is its own life: its tag is not the original's.
        let other = BiometricHarness(machine: copy.machine, sharing: h)
        other.bringUp()
        other.host.received(other.sensor.enrol())
        other.host.finishCheck(serial: try #require(startSerial(other.begin())), result: .matched)
        #expect(other.sensor.answers.last?.tag != tag)
    }

    private func startSerial(_ start: BiometricCheckStart) -> Int? {
        if case .proceed(let serial) = start { serial } else { nil }
    }

    @Test func aRestoredBackupOnAnotherDeviceDoesNotAnswerWithTheOriginalsTag() throws {
        let tag = try h.pairedTag()
        // Another device: its own secret and its own generation file.
        let device = BiometricHarness()
        #expect(scan(tag, on: device) == .refused(.facesChanged), "no secret, no generation")
        let second = BiometricHarness()
        second.bringUp()
        second.host.received(second.sensor.enrol())
        second.host.finishCheck(serial: try #require(startSerial(second.begin())), result: .matched)
        let another = BiometricHarness(sharing: second)
        #expect(scan(tag, on: another) == .refused(.facesChanged), "its own secret and generation: its own tags")
    }

    @Test func theSameGenerationUnderAnotherSecretIsNotTheSameTag() throws {
        let tag = try h.pairedTag()
        h.secrets.set(.present([UInt8](repeating: 0x55, count: 32)))
        let run = BiometricHarness(sharing: h)
        #expect(scan(tag, on: run) == .refused(.facesChanged))
    }

    @Test func aMissingSecretIsAChangedPairingAnswerUnavailable() throws {
        let tag = try h.pairedTag()
        h.secrets.set(.absent)
        let run = BiometricHarness(sharing: h)
        #expect(scan(tag, on: run) == .refused(.facesChanged))
        #expect(run.sensor.answers.last?.outcome == .unavailable)
    }

    @Test func aSecretThatCannotBeReadNowIsARetryAndNeverAChangedPairing() throws {
        let tag = try h.pairedTag()
        let secret = h.secrets.read()
        h.secrets.set(.unreadable)
        let run = BiometricHarness(sharing: h)
        #expect(scan(tag, on: run) == .refused(.retry), "nothing the person did is wrong")
        #expect(run.sensor.answers.isEmpty && run.sensor.outstanding == 1)
        #expect(run.environment.resolved.isEmpty && run.environment.ended == 0)
        // Readable again: the same request goes on, and matches.
        h.secrets.set(secret)
        let serial = try #require(startSerial(run.begin()))
        run.host.finishCheck(serial: serial, result: .matched)
        #expect(run.sensor.answers.last?.outcome == .match)
        #expect(run.sensor.violations.isEmpty)
    }

    @Test func aGenerationThatCannotBeReadNowIsARetryAndNeverAChangedPairing() throws {
        let tag = try h.pairedTag()
        let file = h.folder.appendingPathComponent("ordinary.generation")
        let generation = try Data(contentsOf: file)
        try Data("not a generation".utf8).write(to: file)
        let run = BiometricHarness(sharing: h)
        #expect(scan(tag, on: run) == .refused(.retry))
        #expect(run.sensor.answers.isEmpty && run.sensor.outstanding == 1)
        try generation.write(to: file)
        let serial = try #require(startSerial(run.begin()))
        run.host.finishCheck(serial: serial, result: .matched)
        #expect(run.sensor.answers.last?.outcome == .match)
    }

    @Test func aSecretThatBecomesUnreadableDuringAScanIsARetryAndAnswersNothing() throws {
        let tag = try h.pairedTag()
        let run = BiometricHarness(sharing: h)
        run.bringUp()
        run.host.received(run.sensor.auth(tag: tag))
        let serial = try #require(startSerial(run.begin()))
        h.secrets.failReads(with: .unreadable)
        run.host.finishCheck(serial: serial, result: .matched)
        #expect(run.sensor.answers.isEmpty, "iOS's yes is not carried over a read that failed")
        #expect(run.environment.resolved.map(\.end) == [.retry])
        h.secrets.failReads(with: nil)
        run.host.finishCheck(serial: try #require(startSerial(run.begin())), result: .matched)
        #expect(run.sensor.answers.last?.outcome == .match)
        #expect(run.sensor.violations.isEmpty)
    }

    @Test func anEraseRetiresTheGenerationAndEveryTagMadeUnderItIsWorthless() throws {
        let tag = try h.pairedTag()
        #expect(h.generations.retire(h.machine))
        let after = BiometricHarness(sharing: h)
        #expect(scan(tag, on: after) == .refused(.facesChanged))
        // A new setup after the erase has a generation of its own.
        let fresh = BiometricHarness(sharing: h)
        fresh.bringUp()
        fresh.host.received(fresh.sensor.enrol())
        fresh.host.finishCheck(serial: try #require(startSerial(fresh.begin())), result: .matched)
        let renewed = try #require(fresh.sensor.answers.last?.tag)
        #expect(renewed != tag, "the same setup nonce and facts, another life")
    }

    @Test func theTagOfOneRequestIsNotTheTagOfAnotherUserOrTemplateOrNonce() throws {
        let tag = try h.pairedTag()
        let others: [(UInt32, UInt32, [UInt8])] = [
            (11, 0x0102_0304, BiometricFixture.enrolmentNonce), (10, 0x0102_0305, BiometricFixture.enrolmentNonce),
            (10, 0x0102_0304, (0..<32).map { UInt8($0) }),
        ]
        for (user, template, nonce) in others {
            let run = BiometricHarness(sharing: h)
            run.bringUp()
            run.host.received(run.sensor.auth(user: user, template: template, enrolmentNonce: nonce, tag: tag))
            #expect(run.begin() == .refused(.facesChanged), "user \(user) template \(template)")
        }
    }

    // MARK: Cancel, the minute, and iOS's other answers

    @Test func theSensorsCancelEndsTheControlWithoutAnAnswer() {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.received(h.sensor.cancel())
        #expect(env.ended == 1)
        #expect(h.sensor.answers.isEmpty)
        #expect(env.sent.count == 1)
        #expect(host.linkState == .ready)
        clean()
    }

    @Test func theSensorsCancelDuringACheckClosesTheSheetAndIgnoresTheLateYes() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        host.received(h.sensor.cancel())
        #expect(env.abandoned == 1)
        #expect(env.resolved.map(\.end) == [.withdrawn])
        #expect(env.ended == 1)
        let sent = env.sent.count
        host.finishCheck(serial: serial, result: .matched)
        #expect(env.sent.count == sent)
        #expect(env.resolved.count == 1)
        clean()
    }

    @Test func aPersonsCloseIsACancelOnce() {
        h.bringUp()
        host.received(h.sensor.enrol())
        close()
        close()
        #expect(env.sent.count == 2)
        #expect(env.ended == 1)
        clean()
    }

    @Test func iOSsOwnCancelIsACancel() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.finishCheck(serial: try tap(), result: .cancelled)
        #expect(h.sensor.outstanding == 0)
        #expect(h.sensor.violations.isEmpty)
        #expect(env.resolved.map(\.end) == [.cancelled])
        // The control is gone: a late tap has no request.
        #expect(h.begin() == .refused(.withdrawn))
    }

    @Test(arguments: [
        (BiometricDeviceResult.lockedOut, BiometricCheckEnd.lockedOut),
        (.denied, .denied),
        (.notReady, .notReady),
    ])
    func whereIOSCannotCheckTheSensorIsToldUnavailable(result: BiometricDeviceResult, end: BiometricCheckEnd) throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.finishCheck(serial: try tap(), result: result)
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(env.resolved.map(\.end) == [end])
        clean()
    }

    @Test func theMinuteEndsARequestNoPersonActedOn() {
        h.bringUp()
        host.received(h.sensor.enrol())
        #expect(host.nextWake == env.now + BiometricHost.requestMilliseconds)
        env.advance(BiometricHost.requestMilliseconds - 1)
        host.advance()
        #expect(env.ended == 0)
        #expect(h.sensor.outstanding == 1)
        env.advance(1)
        host.advance()
        #expect(lastAnswer?.outcome == .timeout)
        #expect(env.ended == 1)
        #expect(host.nextWake == nil)
        clean()
    }

    @Test func aYesAfterTheMinuteIsNoMatch() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.advance(BiometricHost.requestMilliseconds)
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer?.outcome == .timeout)
        #expect(lastAnswer?.tag == nil)
        #expect(env.abandoned == 1)
        clean()
    }

    @Test func theMinuteCutsACheckThatIsStillAsking() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.advance(BiometricHost.requestMilliseconds)
        host.advance()
        #expect(lastAnswer?.outcome == .timeout)
        #expect(env.abandoned == 1)
        host.finishCheck(serial: serial, result: .matched)
        #expect(h.sensor.answers.count == 1)
        clean()
    }

    @Test func aPausedGuestDoesNotCountTowardTheLimits() throws {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        env.advance(2_000)
        host.setPaused(true)
        #expect(host.nextWake == nil)
        env.advance(100_000)
        host.setPaused(false)
        host.advance()
        #expect(host.linkState == .awaitingHello)
        env.advance(2_999)
        host.advance()
        #expect(host.linkState == .awaitingHello)
        env.advance(1)
        host.advance()
        #expect(host.linkState == .over)
    }

    @Test func aRequestShownWhenTheGuestIsPausedIsGoneWithIt() {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.setPaused(true)
        #expect(lastAnswer?.outcome == .cancel)
        #expect(env.ended == 1)
        #expect(h.sensor.outstanding == 0)
        // A request that arrives in a pause is not shown.
        host.received(h.sensor.enrol())
        #expect(env.shown.count == 1)
        #expect(lastAnswer?.outcome == .unavailable)
        clean()
    }

    // MARK: Android asking again after a close

    /// A paired scan the person closed, and the tag Android asks with again.
    private func closedScan() throws -> [UInt8] {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        close()
        return tag
    }

    @Test func aScanAndroidAsksAgainRightAfterTheCloseIsKeptNotShownAndNotAnswered() throws {
        let tag = try closedScan()
        let shown = env.shown.count
        let answers = h.sensor.answers.count
        let ended = env.ended
        env.advance(450)
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown)
        #expect(h.sensor.answers.count == answers)
        #expect(h.sensor.outstanding != 0)
        // There is no control: an act for the closed one begins nothing.
        #expect(h.begin() == .refused(.withdrawn))
        #expect(env.ended == ended)
        clean()
    }

    @Test func aScanAskedOnceTheQuietIsOverIsShown() throws {
        let tag = try closedScan()
        let shown = env.shown.count
        env.advance(BiometricHost.quietMilliseconds)
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown + 1)
        clean()
    }

    @Test func aPersonWhoActsInAndroidIsShownWhatItAsksNext() throws {
        let tag = try closedScan()
        let shown = env.shown.count
        host.personActed()
        env.advance(450)
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown + 1)
        clean()
    }

    @Test func thePersonsAskShowsTheKeptScanAndItIsAnsweredAsAnyOther() throws {
        let tag = try closedScan()
        env.advance(450)
        host.received(h.sensor.auth(tag: tag))
        let shown = env.shown.count
        host.personAsksAgain()
        #expect(env.shown.count == shown + 1)
        #expect(env.shown.last?.kind == .auth)
        #expect(env.shown.last?.continuing == false)
        host.finishCheck(serial: try tap(), result: .matched)
        #expect(lastAnswer?.outcome == .match)
        clean()
    }

    @Test func aPersonsAskWithNothingKeptShowsNothingAndEndsTheQuiet() throws {
        let tag = try closedScan()
        let shown = env.shown.count
        host.personAsksAgain()
        #expect(env.shown.count == shown)
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown + 1)
        clean()
    }

    @Test func aKeptScanAsksNothingOfTheControlWhenItEndsAndItsMinuteKeepsTheNextOne() throws {
        let tag = try closedScan()
        host.received(h.sensor.auth(tag: tag))
        let ended = env.ended
        let shown = env.shown.count
        #expect(host.nextWake == env.now + BiometricHost.requestMilliseconds)
        env.advance(BiometricHost.requestMilliseconds)
        host.advance()
        #expect(lastAnswer?.outcome == .timeout)
        #expect(env.ended == ended)
        // Android asks again by itself at once, as it did after the close.
        env.advance(450)
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown)
        clean()
    }

    /// The kept scan's minute ends with the person having touched Android since it was kept: what Android asks next
    /// is shown.
    @Test func touchingAndroidWhileAScanIsKeptLetsItsNextAskBeShown() throws {
        let tag = try closedScan()
        env.advance(450)
        host.received(h.sensor.auth(tag: tag))
        let shown = env.shown.count
        for _ in 1...3 {
            for _ in 1...10 {
                env.advance(5_000)
                host.personActed()
            }
            env.advance(BiometricHost.requestMilliseconds)
            host.advance()
            #expect(lastAnswer?.outcome == .timeout)
            env.advance(450)
            host.received(h.sensor.auth(tag: tag))
        }
        #expect(env.shown.count > shown, "no scan was shown in three minutes of touches")
    }

    @Test func aKeptScanTheSensorWithdrawsLeavesTheNextOneToBeShown() throws {
        let tag = try closedScan()
        host.received(h.sensor.auth(tag: tag))
        let ended = env.ended
        let shown = env.shown.count
        host.received(h.sensor.cancel())
        #expect(env.ended == ended)
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown + 1)
        clean()
    }

    @Test func aScanIOSCancelledKeepsTheNextOneAsACloseDoes() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        host.finishCheck(serial: try tap(), result: .cancelled)
        let shown = env.shown.count
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown)
        clean()
    }

    @Test func aSetupAfterACloseIsShownAndAClosedSetupKeepsNoScan() throws {
        let tag = try closedScan()
        var shown = env.shown.count
        host.received(h.sensor.enrol())
        #expect(env.shown.count == shown + 1)
        clean()
        // The quiet of an earlier close is over; a setup's close starts none.
        env.advance(BiometricHost.quietMilliseconds)
        close()
        shown = env.shown.count
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown + 1)
        clean()
    }

    @Test func theCloseAfterAMissKeepsNothing() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        host.finishCheck(serial: try tap(), result: .notRecognized)
        close()
        let shown = env.shown.count
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown + 1)
        clean()
    }

    @Test func aPauseEndsTheQuiet() throws {
        let tag = try closedScan()
        host.setPaused(true)
        host.setPaused(false)
        let shown = env.shown.count
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.count == shown + 1)
        clean()
    }

    // MARK: The application's edges

    @Test func theApplicationLeavingWhileAControlIsUpIsACancel() {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.applicationWillResignActive()
        #expect(env.ended == 1)
        #expect(h.sensor.outstanding == 0)
        clean()
    }

    @Test func iOSsOwnSheetResignsTheApplicationAndTheCheckGoesOn() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        #expect(env.abandoned == 0)
        #expect(h.sensor.outstanding == 1)
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer == nil, "iOS's yes waits for the application to be in front again")
        #expect(host.nextWake == env.now + BiometricHost.lookMilliseconds, "the place is looked at again")
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(lastAnswer?.outcome == .match)
        #expect(env.resolved.map(\.end) == [.matched])
        clean()
    }

    /// iOS says yes while its sheet is still on the screen; how long the sheet then takes to leave is iOS's.
    @Test(arguments: [Int64(0), 400, 1_000, 1_250, 5_000, 30_000])
    func aYesWaitsForTheApplicationHoweverLongTheSheetTakesToLeave(sheet: Int64) throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        env.advance(1_500)
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        env.advance(900)
        host.finishCheck(serial: serial, result: .matched)
        // Whatever wakes the machine meanwhile, nothing is answered and nothing is taken from the screen.
        for _ in 0..<4 {
            env.advance(sheet / 4)
            host.advance()
        }
        #expect(lastAnswer == nil && env.resolved.isEmpty && env.ended == 0 && env.abandoned == 0)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.map(\.outcome) == [.match])
        #expect(lastAnswer?.tag != nil, "a setup's match carries its tag")
        #expect(env.resolved.map(\.end) == [.matched])
        clean()
    }

    /// The application and the scene say active one after the other, and the window may be the key one again last.
    @Test func aYesIsDeliveredAtTheEdgeAtWhichThePersonCanActAgain() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.advance(1_200)
        host.applicationDidBecomeActive()
        host.applicationDidBecomeActive()
        host.presentationMayHaveChanged()
        #expect(lastAnswer == nil, "the window is not the key one yet")
        env.presentationHolds = true
        host.presentationMayHaveChanged()
        #expect(h.sensor.answers.map(\.outcome) == [.match])
        clean()
    }

    @Test func aYesWhoseApplicationLeavesForGoodIsACancelAndNoMatchLater() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.advance(700)
        host.presentationLost()
        #expect(lastAnswer?.outcome == .cancel)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.count == 1)
        #expect(env.resolved.map(\.end) == [.withdrawn])
        clean()
    }

    @Test func aRequestThatAndroidEndsWhileItsYesWaitsEndsWithoutAnAnswer() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        host.received(h.sensor.cancel())
        #expect(env.resolved.map(\.end) == [.withdrawn])
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.isEmpty && host.nextWake == nil && env.lost == 0)
        clean()
    }

    @Test func aYesThatWaitedIsNoMatchInAnotherPresentation() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.presentation = BiometricPresentation()
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.map(\.outcome) == [.cancel])
        clean()
    }

    /// What iOS does to the application around its sheet, step by step, with its yes among it.
    enum SheetStep: CaseIterable {
        case yes
        /// The application or its scene says that it will not be active, and is not.
        case resigns
        /// The person cannot act here any more, and nothing said so: the window lost its keys, or the state came first.
        case lost
        /// A person can act here again.
        case back
        case saysActive, saysChanged
        /// Nothing says anything: the machine's own look at the place.
        case look
    }

    /// Whatever order iOS takes the place away and gives it back in, and whether or not it says so, its yes is
    /// Android's match once a person can act there again, and never before.
    @Test(arguments: [
        [SheetStep.resigns, .yes, .back, .saysActive],
        [.lost, .resigns, .yes, .back, .saysActive],
        [.resigns, .yes, .saysActive, .back, .saysChanged],
        // The window's keys alone go, and no edge of the application or the scene comes.
        [.lost, .yes, .back, .saysChanged],
        [.lost, .saysChanged, .yes, .back, .saysChanged],
        // The yes is there before the resignation is told.
        [.lost, .yes, .resigns, .back, .saysActive],
        [.resigns, .saysActive, .yes, .back, .saysChanged],
        // No edge tells of the return.
        [.lost, .yes, .back, .look],
        [.resigns, .yes, .back, .look],
        [.resigns, .yes, .saysActive, .look, .saysChanged, .back, .look],
        // The sheet has gone, or never took anything, before the yes.
        [.yes],
        [.resigns, .back, .saysActive, .yes],
        [.lost, .back, .yes],
    ])
    func aYesIsAMatchInEveryOrderOfTheSheetsEdges(steps: [SheetStep]) throws {
        let tag = try h.pairedTag()
        for setup in [true, false] {
            let answered = h.sensor.answers.count
            host.received(setup ? h.sensor.enrol() : h.sensor.auth(tag: tag))
            let serial = try tap()
            for step in steps {
                #expect(h.sensor.answers.count == answered, "answered before \(step) of \(steps)")
                env.advance(300)
                switch step {
                case .yes: host.finishCheck(serial: serial, result: .matched)
                case .resigns:
                    host.applicationWillResignActive()
                    env.presentationHolds = false
                case .lost: env.presentationHolds = false
                case .back: env.presentationHolds = true
                case .saysActive: host.applicationDidBecomeActive()
                case .saysChanged: host.presentationMayHaveChanged()
                case .look:
                    #expect(try #require(host.nextWake) <= env.now + BiometricHost.lookMilliseconds)
                    host.advance()
                }
            }
            #expect(h.sensor.answers.count == answered + 1 && lastAnswer?.outcome == .match, "\(steps)")
            #expect((lastAnswer?.tag != nil) == setup)
            #expect(env.resolved.last?.end == .matched)
        }
        clean()
    }

    /// A yes that waits does not come through under something the person opened, whatever tells of it.
    @Test(arguments: [SheetStep.saysActive, .saysChanged, .look])
    func aYesThatWaitsEndsUnderSomethingThePersonOpened(edge: SheetStep) throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        env.presentationHolds = false
        host.finishCheck(serial: serial, result: .matched)
        env.presentationCovered = true
        switch edge {
        case .saysActive: host.applicationDidBecomeActive()
        case .saysChanged: host.presentationMayHaveChanged()
        default: host.advance()
        }
        #expect(lastAnswer?.outcome == .cancel && env.resolved.last?.end == .withdrawn)
        env.presentationCovered = false
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.count == 2, "the setup's and this one's")
        clean()
    }

    @Test func aYesUnderSomethingThePersonOpenedIsNoMatch() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        env.presentationCovered = true
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer?.outcome == .cancel)
        #expect(lastAnswer?.number == 2)
        #expect(h.sensor.outstanding == 0)
        #expect(env.resolved.last?.end == .withdrawn)
        clean()
    }

    @Test func theViewBeingLostDuringACheckClosesTheSheetAndIsACancel() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        host.presentationLost()
        #expect(env.abandoned == 1)
        #expect(h.sensor.outstanding == 0)
        host.finishCheck(serial: serial, result: .matched)
        #expect(h.sensor.answers.map(\.outcome) == [.cancel])
        clean()
    }

    @Test func aCloseOfTheControlOfARequestThatEndedNeverClosesTheNextOne() {
        h.bringUp()
        host.received(h.sensor.enrol())
        // The person pressed the control that is shown; the press waits its turn on the main queue.
        let pressed = shownNow
        // Before it runs Android withdraws the request and asks another.
        host.received(h.sensor.cancel())
        let second = h.sensor.enrol()
        host.received(second)
        let answers = h.sensor.answers.count
        host.personCancelled(shown: pressed)
        #expect(h.sensor.outstanding == second.number, "the next request is still asked")
        #expect(h.sensor.answers.count == answers)
        #expect(env.ended == 1, "only the withdrawn request ended")
        // The control of the request that is up now closes it.
        host.personCancelled(shown: shownNow)
        #expect(lastAnswer?.outcome == .cancel)
        #expect(h.sensor.outstanding == 0)
        clean()
    }

    @Test func aStaleChecksAnswerNeverReachesALaterRequest() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let old = try tap()
        close()
        host.received(h.sensor.enrol())
        let new = try tap()
        #expect(new != old)
        host.finishCheck(serial: old, result: .matched)
        #expect(h.sensor.outstanding == 2)
        #expect(h.sensor.answers.map(\.outcome) == [.cancel])
        host.finishCheck(serial: new, result: .matched)
        #expect(lastAnswer?.number == 2)
        clean()
    }

    // MARK: An act answers the request it was made for

    /// The showing a person's act names, as the control carried it when the act was made.
    private var shownNow: Int { env.shown.last?.serial ?? -1 }

    @Test func anActMadeForARequestThatEndedNeverBeginsTheNextOne() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        // A person's act on the scan that is shown; a Home press or a queued tap names it and waits its turn.
        let act = shownNow
        // Before it runs Android withdraws that scan and asks another.
        host.received(h.sensor.cancel())
        let second = h.sensor.auth(tag: tag)
        host.received(second)
        let reads = env.domainReads
        let answers = h.sensor.answers.count
        let resolved = env.resolved.count
        #expect(host.beginCheck(shown: act) == .refused(.withdrawn))
        #expect(env.domainReads == reads, "the second request's person has not acted: nothing is read")
        #expect(env.resolved.count == resolved)
        #expect(env.abandoned == 0)
        #expect(h.sensor.answers.count == answers)
        #expect(h.sensor.outstanding == second.number, "the second request is still open and untouched")
        // Its own control's act begins it.
        let serial = try #require(startSerial(host.beginCheck(shown: shownNow)))
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer?.number == second.number)
        #expect(lastAnswer?.outcome == .match)
        clean()
    }

    @Test func everyShowingOfARequestHasItsOwnIdentity() throws {
        let tag = try h.pairedTag()
        let first = h.sensor.auth(tag: tag)
        host.received(first)
        let tries = [shownNow]
        let missed = try tap()
        host.finishCheck(serial: missed, result: .notRecognized)
        // The sensor asks again at once, and the control that said so stays: it is another try.
        host.received(h.sensor.auth(tag: tag))
        #expect(env.shown.last?.continuing == true)
        #expect(shownNow != tries[0], "a try is not the request it follows")
        let resolved = env.resolved.count
        #expect(host.beginCheck(shown: tries[0]) == .refused(.withdrawn), "an act for the earlier try")
        #expect(env.resolved.count == resolved)
        let serial = try #require(startSerial(host.beginCheck(shown: shownNow)))
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer?.outcome == .match)
        clean()
    }

    @Test func anActForAnEarlierBootNeverReachesALaterOne() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let act = shownNow
        // Android restarts in place: the old boot's request is gone, and the new one has the same number.
        host.guestDidStop()
        h.reboot()
        h.bringUp()
        host.received(h.sensor.auth(tag: tag))
        #expect(host.beginCheck(shown: act) == .refused(.withdrawn))
        #expect(h.sensor.answers.isEmpty)
        #expect(h.sensor.outstanding == 1)
        clean()
    }

    @Test func aTapWhileTheNextTryIsNotThereYetIsNotKept() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let missed = try tap()
        host.finishCheck(serial: missed, result: .notRecognized)
        // The control that says "not recognized" is tapped before the sensor's next request comes.
        let early = shownNow
        #expect(host.beginCheck(shown: early) == .refused(.withdrawn))
        let resolved = env.resolved.count
        host.received(h.sensor.auth(tag: tag))
        #expect(env.resolved.count == resolved, "the tap did not wait for the next try")
        #expect(h.sensor.outstanding == 3)
        clean()
    }

    // MARK: The minute is met where the answer is sent

    @Test func aTapAtTheEndOfTheMinuteIsRefusedBeforeAnythingIsRead() {
        h.bringUp()
        host.received(h.sensor.enrol())
        env.advance(BiometricHost.requestMilliseconds)
        // The timer has not run: the tap meets the deadline itself.
        #expect(h.begin() == .refused(.withdrawn))
        #expect(env.domainReads == 0)
        #expect(lastAnswer?.outcome == .timeout)
        #expect(env.ended == 1)
        clean()
    }

    @Test func aMinuteThatEndsWhileTheDeviceIsReadIsNoMatch() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.advance(BiometricHost.requestMilliseconds - 1)
        // The reads after iOS's yes are slow, and the minute is over when they are done.
        env.onReadDomain = { [env] in env.advance(2) }
        host.finishCheck(serial: serial, result: .matched)
        #expect(lastAnswer?.outcome == .timeout)
        #expect(lastAnswer?.tag == nil)
        #expect(h.sensor.answers.count == 1)
        clean()
    }

    @Test func aYesThatWaitedIsDeliveredOnce() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        // A busy main thread: no timer has run, and the application is active again late.
        env.advance(1_248)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(lastAnswer?.outcome == .match)
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.count == 1)
        clean()
    }

    @Test func aMinuteThatEndsWhileTheDeviceIsReadOnReturnIsNoMatch() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.advance(BiometricHost.requestMilliseconds - 1)
        env.presentationHolds = true
        env.onReadDomain = { [env] in env.advance(2) }
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.map(\.outcome) == [.timeout])
        clean()
    }

    @Test(arguments: [false, true]) func aYesIsStillAMatchWhereTheReadsAreSlow(away: Bool) throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.onReadDomain = { [env] in env.advance(1_500) }
        if away {
            env.presentationHolds = false
            host.applicationWillResignActive()
        }
        host.finishCheck(serial: serial, result: .matched)
        if away {
            env.presentationHolds = true
            host.applicationDidBecomeActive()
        }
        #expect(h.sensor.answers.map(\.outcome) == [.match])
        clean()
    }

    @Test func theMinuteEndingOnReturnIsATimeoutNotAMatch() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.advance(BiometricHost.requestMilliseconds - 100)
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.advance(200)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.map(\.outcome) == [.timeout])
        clean()
    }

    @Test func theMinuteEndsAYesWhoseApplicationNeverComesBack() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        let end = env.now + BiometricHost.requestMilliseconds
        while env.now < end {
            #expect(h.sensor.answers.isEmpty)
            env.advance(try #require(host.nextWake) - env.now)
            host.advance()
        }
        #expect(env.now == end, "the last look is no later than the minute")
        #expect(h.sensor.answers.map(\.outcome) == [.timeout])
        #expect(env.resolved.map(\.end) == [.withdrawn])
        clean()
    }

    /// What a bug report says of a setup: the steps, how long the yes waited, and nothing of the tag or the device.
    @Test func theTraceTellsHowLongAYesWaited() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.advance(1_234)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        host.guestIsGoingDown()
        host.linkEnded()
        #expect(
            env.traces == [
                "the sensor is ready", "request 1: setup shown", "request 1: the person acted, iOS is asked",
                "request 1: iOS takes the front; not in front", "request 1: iOS answered matched; not in front",
                "request 1: iOS gives the front back; in front", "request 1: matched, 1234 ms after iOS's yes",
                "the link ended with Android",
            ])
        clean()
    }

    @Test func theReportKeepsTheLastLinesWithTheirTimes() throws {
        var report = BiometricReport()
        #expect(report.entry() == nil, "a sensor that was never used says nothing")
        for line in 0..<(BiometricReport.capacity + 5) {
            report.add("line \(line)", at: Date(timeIntervalSince1970: 1_798_170_000.25 + Double(line)))
            report.add("line \(line)", at: Date(timeIntervalSince1970: 1_798_170_000.75 + Double(line)))
        }
        let entry = try #require(report.entry(timeZone: .gmt))
        #expect(entry.name == "andarium/face-id.txt")
        let lines = String(decoding: entry.data, as: UTF8.self).split(separator: "\n")
        #expect(lines.count == BiometricReport.capacity)
        #expect(lines.first == "12-25 03:40:05.250 line 5" && lines.last?.hasSuffix(" line 44") == true)
    }

    /// Settings' first page of a setup asks for one and withdraws it at once, and its next page asks again.
    @Test func aSetupThatIsWithdrawnAtOnceLeavesTheNextOneItsOwnActAndAnswer() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let first = shownNow
        env.advance(31)
        host.received(h.sensor.cancel())
        #expect(env.ended == 1)
        env.advance(93)
        host.received(h.sensor.enrol())
        #expect(env.shown.map(\.continuing) == [false, false], "the second is a control of its own")
        // A tap that was made for the control of the first begins nothing.
        #expect(host.beginCheck(shown: first) == .refused(.withdrawn))
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.advance(1_100)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(h.sensor.answers.map(\.number) == [2])
        #expect(h.sensor.answers.map(\.outcome) == [.match])
        clean()
    }

    // MARK: The same visible presentation

    @Test func aTapInAnotherPresentationThanTheRequestWasShownInIsACancel() {
        h.bringUp()
        host.received(h.sensor.enrol())
        // Another window, scene or view shows Android's screen now: the control was not seen there.
        env.presentation = BiometricPresentation()
        #expect(h.begin() == .refused(.withdrawn))
        #expect(lastAnswer?.outcome == .cancel)
        #expect(env.domainReads == 0)
        clean()
    }

    @Test func aYesIsNoMatchWhereThePresentationChangedDuringTheCheck() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentation = BiometricPresentation()
        host.finishCheck(serial: serial, result: .matched)
        #expect(h.sensor.answers.map(\.outcome) == [.cancel])
        #expect(env.resolved.map(\.end) == [.withdrawn])
        clean()
    }

    @Test func aPresentationThatIsGoneIsNoPlaceToShowARequest() {
        env.presentation = nil
        h.bringUp()
        host.received(h.sensor.enrol())
        #expect(env.shown.isEmpty)
        #expect(lastAnswer?.outcome == .unavailable)
        clean()
    }

    @Test func aLayoutThatMovesTheViewEndsTheRequestAndOneThatDoesNotLeavesIt() {
        h.bringUp()
        host.received(h.sensor.enrol())
        host.presentationMayHaveChanged()
        #expect(h.sensor.outstanding == 1)
        #expect(env.ended == 0)
        env.presentation = BiometricPresentation()
        host.presentationMayHaveChanged()
        #expect(lastAnswer?.outcome == .cancel)
        #expect(env.ended == 1)
        clean()
    }

    @Test func aWindowThatIsNoLongerTheKeyOneEndsTheRequestWhereThePresentationIsTheSame() {
        h.bringUp()
        host.received(h.sensor.enrol())
        // The same window, scene and view, which a person can no longer act in (not the key window, or the scene
        // not active): the one predicate that refuses an act and a delivery withdraws the request as well.
        env.presentationHolds = false
        host.presentationMayHaveChanged()
        #expect(lastAnswer?.outcome == .cancel)
        #expect(env.ended == 1)
        clean()
    }

    @Test func aWindowEventWhileIOSsSheetChecksLeavesTheCheckToItsAnswer() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.presentationMayHaveChanged()
        #expect(h.sensor.outstanding == 1)
        #expect(env.abandoned == 0)
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(lastAnswer?.outcome == .match)
        clean()
    }

    @Test func aCoverOverTheGuestWhileAControlIsUpEndsItEvenThoughTheApplicationIsActive() {
        h.bringUp()
        host.received(h.sensor.enrol())
        // Session Settings (or any sheet) comes over the guest: nothing of the control can be seen or acted on.
        env.presentationHolds = false
        host.presentationLost()
        #expect(lastAnswer?.outcome == .cancel)
        #expect(env.ended == 1)
        clean()
    }

    // MARK: Privacy

    @Test func noTraceNamesAFaceATagASecretOrANonce() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        host.finishCheck(serial: try tap(), result: .notRecognized)
        host.received(h.sensor.auth(tag: tag))
        close()
        host.received(h.sensor.auth(tag: BiometricFixture.tag))
        _ = h.begin()
        host.linkEnded()
        let text = env.traces.joined(separator: "\n")
        #expect(!env.traces.isEmpty)
        func renderings(_ bytes: [UInt8]) -> [String] {
            [bytes.map { String(format: "%02x", $0) }.joined(), bytes.map { String($0) }.joined(separator: ", ")]
        }
        guard case .present(let secret) = h.secrets.read(),
            case .present(let generation) = h.generations.read(h.machine)
        else { throw BiometricHarness.Unpaired() }
        for (name, bytes) in [
            ("tag", tag), ("secret", secret), ("generation", generation), ("domain", [9, 9, 9, 9]),
            ("setup nonce", BiometricFixture.enrolmentNonce), ("boot nonce", BiometricFixture.nonce),
        ] {
            for rendering in renderings(bytes) { #expect(!text.contains(rendering), "\(name)") }
        }
        #expect(text.range(of: "[0-9a-fA-F]{12,}", options: .regularExpression) == nil)
    }
}

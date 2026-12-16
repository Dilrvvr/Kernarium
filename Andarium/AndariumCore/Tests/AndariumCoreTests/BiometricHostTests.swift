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
        guard case .proceed(let serial) = host.beginCheck() else { throw Refused() }
        return serial
    }

    private struct Refused: Error {}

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

    @Test func aSensorThatIsNotThereIsAskedEverySecondForAMinuteThenLeftAlone() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkAttemptFailed()
        #expect(host.nextWake == env.now + BiometricHost.retryMilliseconds)
        for _ in 1..<60 {
            env.advance(BiometricHost.retryMilliseconds)
            host.advance()
            host.linkAttemptFailed()
        }
        #expect(env.opens == 60)
        #expect(host.linkState == .connecting)
        env.advance(BiometricHost.retryMilliseconds)
        host.advance()
        #expect(env.opens == 61)
        host.linkAttemptFailed()
        #expect(host.linkState == .over)
        #expect(host.nextWake == nil)
        #expect(env.lost == 0, "a sensor that was never reached is not a link that was lost")
        // It stays over for this boot.
        host.guestDidBoot()
        #expect(env.opens == 61)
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
        #expect(env.lost == 0)
        #expect(env.sent.isEmpty)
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
        host.personCancelled()
        host.applicationWillResignActive()
        #expect(env.sent.count == sent)
        host.guestDidBoot()
        #expect(env.opens == 1, "no reconnect until a fresh boot")
    }

    @Test func aLinkLostBeforeItWasReadyIsNotReported() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        host.linkEnded()
        #expect(host.linkState == .over)
        #expect(env.lost == 0)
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
        #expect(host.beginCheck() == .refused(.withdrawn))
        #expect(env.domainReads == 0)
        clean()
    }

    @Test func aTapWithNothingToTapIsRefusedWithoutReadingAnything() {
        h.bringUp()
        #expect(host.beginCheck() == .refused(.withdrawn))
        #expect(env.domainReads == 0)
    }

    @Test func aTapAfterTheViewWentIsACancel() {
        h.bringUp()
        host.received(h.sensor.enrol())
        env.presentationHolds = false
        #expect(host.beginCheck() == .refused(.withdrawn))
        #expect(lastAnswer?.outcome == .cancel)
        #expect(env.domainReads == 0)
        clean()
    }

    @Test func aSecondTapDuringACheckDoesNotAskIOSTwice() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        let reads = env.domainReads
        #expect(host.beginCheck() == .refused(.withdrawn))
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

    @Test func aSetupThatCannotMakeItsPairingIsRefusedBeforeIOSIsAsked() throws {
        h.bringUp()
        h.secrets.set(.unreadable)
        host.received(h.sensor.enrol())
        #expect(host.beginCheck() == .refused(.notReady))
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(env.resolved.isEmpty)
        #expect(h.secrets.creations == 0, "a secret that cannot be read is never replaced")
        clean()
    }

    @Test func aSetupWithAGenerationFileThatCannotBeUsedIsRefused() throws {
        try FileManager.default.createDirectory(at: h.folder, withIntermediateDirectories: true)
        try Data("not a generation".utf8).write(to: h.folder.appendingPathComponent("ordinary.generation"))
        h.bringUp()
        host.received(h.sensor.enrol())
        #expect(host.beginCheck() == .refused(.notReady))
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(
            try Data(contentsOf: h.folder.appendingPathComponent("ordinary.generation"))
                == Data("not a generation".utf8),
            "an unreadable file is not replaced")
        clean()
    }

    @Test func aSetupThatMissesStaysOpenForAnotherTry() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let first = try tap()
        host.finishCheck(serial: first, result: .notRecognized)
        #expect(env.resolved.map(\.end) == [.notRecognized])
        #expect(lastAnswer == nil)
        #expect(h.sensor.outstanding == 1)
        let second = try tap()
        #expect(second != first)
        host.finishCheck(serial: second, result: .matched)
        #expect(lastAnswer?.outcome == .match)
        #expect(lastAnswer?.tag != nil)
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
        host.personCancelled()
        #expect(env.ended == 1)
        #expect(env.sent.count == sent, "a second answer for the missed number would end the link")
        clean()
    }

    @Test func aPersonsCancelAfterAMissOfTheNextTryAnswersThatTry() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        host.finishCheck(serial: try tap(), result: .notRecognized)
        host.received(h.sensor.auth(tag: tag))
        host.personCancelled()
        #expect(lastAnswer?.number == 3)
        #expect(lastAnswer?.outcome == .cancel)
        clean()
    }

    @Test func aScanWithAnotherTagIsRefusedBeforeIOSIsAsked() throws {
        _ = try h.pairedTag()
        host.received(h.sensor.auth(tag: BiometricFixture.tag))
        #expect(host.beginCheck() == .refused(.facesChanged))
        #expect(lastAnswer?.outcome == .unavailable)
        #expect(lastAnswer?.number == 2)
        #expect(env.resolved.count == 1, "only the setup's check")
        clean()
    }

    @Test func aScanAfterTheFacesChangedIsRefusedAndNeverAMatch() throws {
        let tag = try h.pairedTag()
        env.domains = [.hash([8, 8, 8, 8])]
        host.received(h.sensor.auth(tag: tag))
        #expect(host.beginCheck() == .refused(.facesChanged))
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
            #expect(run.host.beginCheck() == .refused(.notReady))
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
        return other.host.beginCheck()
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
        other.host.finishCheck(serial: try #require(startSerial(other.host.beginCheck())), result: .matched)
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
        second.host.finishCheck(serial: try #require(startSerial(second.host.beginCheck())), result: .matched)
        let another = BiometricHarness(sharing: second)
        #expect(scan(tag, on: another) == .refused(.facesChanged), "its own secret and generation: its own tags")
    }

    @Test func theSameGenerationUnderAnotherSecretIsNotTheSameTag() throws {
        let tag = try h.pairedTag()
        h.secrets.set(.present([UInt8](repeating: 0x55, count: 32)))
        let run = BiometricHarness(sharing: h)
        #expect(scan(tag, on: run) == .refused(.facesChanged))
    }

    @Test func aMissingOrUnreadableSecretAnswersNothingButUnavailable() throws {
        let tag = try h.pairedTag()
        for state in [PairingSecretRead.absent, .unreadable] {
            h.secrets.set(state)
            let run = BiometricHarness(sharing: h)
            #expect(scan(tag, on: run) == .refused(.facesChanged))
            #expect(run.sensor.answers.last?.outcome == .unavailable)
        }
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
        fresh.host.finishCheck(serial: try #require(startSerial(fresh.host.beginCheck())), result: .matched)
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
            #expect(run.host.beginCheck() == .refused(.facesChanged), "user \(user) template \(template)")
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
        host.personCancelled()
        host.personCancelled()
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
        #expect(host.beginCheck() == .refused(.withdrawn))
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
        #expect(host.nextWake == env.now + BiometricHost.returnMilliseconds)
        env.presentationHolds = true
        host.applicationDidBecomeActive()
        #expect(lastAnswer?.outcome == .match)
        #expect(env.resolved.map(\.end) == [.matched])
        clean()
    }

    @Test func anApplicationThatIsNotBackInASecondIsACancelNotAMatch() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let serial = try tap()
        env.presentationHolds = false
        host.applicationWillResignActive()
        host.finishCheck(serial: serial, result: .matched)
        env.advance(BiometricHost.returnMilliseconds)
        host.advance()
        #expect(lastAnswer?.outcome == .cancel)
        #expect(h.sensor.outstanding == 0)
        #expect(env.resolved.map(\.end) == [.withdrawn])
        clean()
    }

    @Test func aYesWhereNobodyCanSeeTheControlAnyMoreIsNoMatch() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        let serial = try tap()
        env.presentationHolds = false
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

    @Test func aStaleChecksAnswerNeverReachesALaterRequest() throws {
        h.bringUp()
        host.received(h.sensor.enrol())
        let old = try tap()
        host.personCancelled()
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

    // MARK: Privacy

    @Test func noTraceNamesAFaceATagASecretOrANonce() throws {
        let tag = try h.pairedTag()
        host.received(h.sensor.auth(tag: tag))
        host.finishCheck(serial: try tap(), result: .notRecognized)
        host.received(h.sensor.auth(tag: tag))
        host.personCancelled()
        host.received(h.sensor.auth(tag: BiometricFixture.tag))
        _ = host.beginCheck()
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

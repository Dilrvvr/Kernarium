// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The keyboard rows K1 to K9 and the gestures they start: H12a, H12b, H13,
/// H13n, H15g and H15q, P-flush, send and P-overflow.
@MainActor
struct ClipboardHostKeysTests {
    /// The chord's text is waited for no longer than a paste may take: a pasteboard that does not answer fails it.
    @Test func aChordReadThatNeverAnswersFailsThePasteInTime() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("words")
        kit.env.holds = true
        kit.pressCmdV()
        _ = kit.keyUp(ClipboardKit.v)
        _ = kit.keyUp(ClipboardKit.command)
        kit.rig.wait(10_000)
        #expect(kit.env.failures == 1 && kit.host.queue.isEmpty)
        let keys = kit.env.keys.count
        kit.env.holds = false
        kit.env.answer()
        kit.rig.pump()
        kit.rig.wait(10_000)
        #expect(kit.env.failures == 1 && kit.env.keys.count == keys && kit.guest.appliedSets.isEmpty)
    }

    private typealias Key = FakeClipboardEnvironment.Key
    private static let command = ClipboardKit.command
    private static let c = ClipboardKit.c
    private static let a = ClipboardKit.a
    private static let v = ClipboardKit.v

    private func down(_ usage: UInt32) -> Key { Key(usage: usage, pressed: true) }
    private func up(_ usage: UInt32) -> Key { Key(usage: usage, pressed: false) }

    // MARK: K1, K1', K2, K3, K4

    @Test func aLoneCommandTapIsMetaDownAndUp() {
        // K1, K4.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        #expect(kit.keys.isEmpty, "K1: nothing is sent")
        _ = kit.keyUp(Self.command)
        #expect(kit.keys == [down(Self.command), up(Self.command)])
    }

    @Test func commandWithAnotherKeySendsMetaBeforeIt() {
        // K1, K2, K3, K4.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.c)
        #expect(kit.keys == [down(Self.command), down(Self.c)])
        _ = kit.keyUp(Self.c)
        _ = kit.keyUp(Self.command)
        #expect(kit.keys == [down(Self.command), down(Self.c), up(Self.c), up(Self.command)])
    }

    @Test func aSecondCommandKeyIsPartOfTheSamePress() {
        // K1, K4: the press ends with the last Command key.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(ClipboardKit.rightCommand)
        _ = kit.keyDown(Self.c)
        _ = kit.keyUp(Self.command)
        #expect(kit.keys == [down(Self.command), down(Self.c)])
        _ = kit.keyUp(ClipboardKit.rightCommand)
        #expect(kit.keys == [down(Self.command), down(Self.c), up(Self.command)])
    }

    @Test func commandIsMetaAtOnceWhenTheBridgeDoesNotClaim() {
        // K1': not claimed: today's behaviour.
        let kit = ClipboardKit()
        kit.host.responderChanged(false)
        _ = kit.keyDown(Self.command)
        #expect(kit.keys == [down(Self.command)])
        _ = kit.keyDown(Self.c)
        _ = kit.keyUp(Self.c)
        _ = kit.keyUp(Self.command)
        #expect(kit.keys == [down(Self.command), down(Self.c), up(Self.c), up(Self.command)])
    }

    @Test func aCapabilityOffRunNeverClaimsAKey() {
        // K1' with S = Off: a V under Command is Android's.
        let kit = ClipboardKit(capability: false, up: false)
        kit.rig.activate()
        _ = kit.keyDown(Self.command)
        let passed = kit.keyDown(Self.v)
        #expect(!passed)
        #expect(kit.keys == [down(Self.command), down(Self.v)])
    }

    @Test func aKeyUpForADownThatWasNeverDeliveredIsDropped() {
        // K3.
        let kit = ClipboardKit()
        _ = kit.keyUp(Self.a)
        #expect(kit.keys.isEmpty)
        // And for one dropped by an invalidation while it was queued.
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        _ = kit.keyDown(Self.a)
        kit.guest.setEligibility(.locked)
        for frame in kit.guest.drain() where frame.kind == .state { kit.host.received(frame) }
        _ = kit.keyUp(Self.a)
        #expect(kit.keys.isEmpty)
    }

    // MARK: K5p, K5r, K5, K5x

    @Test func cmdVWhenAndroidsCopyIsNewerInjectsControlVAtOnce() {
        // K1, K5p, K5, K6 (not D1), K7, K5r, K4: I7, no Meta.
        let kit = ClipboardKit()
        kit.androidCopies("android")
        kit.env.resetRecords()
        _ = kit.keyDown(Self.command)
        let passedDown = kit.keyDown(Self.v)
        #expect(passedDown, "K5p: V goes up the responder chain")
        #expect(kit.keys.isEmpty)
        kit.paste()
        #expect(kit.keys == ClipboardKit.controlV)
        let passedUp = kit.keyUp(Self.v)
        #expect(passedUp, "K5r")
        _ = kit.keyUp(Self.command)
        #expect(kit.keys == ClipboardKit.controlV, "Android saw no Meta and no V")
        #expect(kit.env.failures == 0)
        #expect(kit.host.androidDown.isEmpty)
        #expect(kit.guest.setIDs.isEmpty)
    }

    @Test func cmdVWhenThePhoneIsNewerSendsItsTextAndInjectsAfterTheAnswer() {
        // K5, K6 (D1), P-sendSet (based), H12a, H12b, K7.
        let kit = ClipboardKit()
        kit.androidCopies("android")
        kit.env.copyElsewhere("phone")
        kit.env.resetRecords()
        kit.pressCmdV(pump: false)
        #expect(kit.keys.isEmpty, "nothing is pasted before Android has the text")
        #expect(kit.host.set?.gesture != nil)
        kit.rig.pump()
        kit.releaseCmdV()
        #expect(kit.keys == ClipboardKit.controlV)
        #expect(kit.guest.appliedSets.map(\.plain) == ["phone"])
        #expect(kit.guest.setBases == [1], "the SET is based on androidSeq")
        #expect(kit.host.androidSeq == 2)
        #expect(kit.host.androidState == .text)
        #expect(kit.host.iosMark == kit.env.changeCount)
        #expect(kit.env.failures == 0)
        #expect(kit.env.writes.isEmpty, "a bridge set causes no pasteboard write")
        // A second paste with nothing copied since goes straight through.
        kit.env.resetRecords()
        kit.cmdV()
        #expect(kit.keys == ClipboardKit.controlV)
        #expect(kit.guest.setIDs.count == 1)
    }

    @Test func theFirstPasteOfAnUnconnectedSessionSendsThePhonesText() {
        // D1: androidState ∈ {unknown, empty}.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV()
        #expect(kit.guest.appliedSets.map(\.plain) == ["phone"])
        #expect(kit.keys == ClipboardKit.controlV)
    }

    @Test func aPasteWithNoTextOnThePhoneInjectsAndSendsNothing() {
        // D1: snap.text = none: not D1.
        let kit = ClipboardKit()
        kit.env.copyNonText()
        kit.cmdV()
        #expect(kit.keys == ClipboardKit.controlV)
        #expect(kit.guest.setIDs.isEmpty)
    }

    @Test func aTextAboveTheCapOnThePhoneIsAFailureNotAPaste() {
        // K6 step 3.
        let kit = ClipboardKit()
        kit.env.copyElsewhere(String(repeating: "x", count: ClipboardProtocol.maximumUTF16 + 1))
        kit.cmdV()
        #expect(kit.env.failures == 1)
        #expect(kit.keys.isEmpty)
        #expect(kit.guest.setIDs.isEmpty)
    }

    @Test func aSetAboveTheCapAtTheLimitIsStillSent() {
        // K6 step 4 at exactly the cap.
        let kit = ClipboardKit()
        kit.env.copyElsewhere(String(repeating: "x", count: ClipboardProtocol.maximumUTF16))
        kit.cmdV()
        #expect(kit.guest.appliedSets.count == 1)
        #expect(kit.keys == ClipboardKit.controlV)
    }

    @Test func androidsNewerCopyIsPastedWhenItBeatsTheBasedSet() {
        // G9n, H13n, H12b: Android's copy m came after the host's last report; the chord pastes m.
        let kit = ClipboardKit()
        kit.androidCopies("old")
        kit.env.copyElsewhere("phone")
        kit.env.resetRecords()
        kit.pressCmdV(pump: false)
        kit.guest.copy("newer")
        kit.rig.pump()
        kit.releaseCmdV()
        #expect(kit.guest.refusals == [.newer])
        #expect(kit.guest.appliedSets.isEmpty)
        #expect(kit.keys == ClipboardKit.controlV)
        #expect(kit.env.failures == 0)
        #expect(kit.host.androidSeq == 2, "Android's report was held and then applied")
        kit.rig.wait(1_000)
        #expect(kit.env.text == "newer")
    }

    @Test func aSetThatAndroidRefusesBecauseItIsLockedIsOneFailure() {
        // H8 and H13: exactly one outcome per press (I3).
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.pressCmdV(pump: false)
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        kit.releaseCmdV()
        #expect(kit.env.failures == 1)
        #expect(kit.keys.isEmpty)
        #expect(kit.host.set == nil)
    }

    @Test func theAnswerComesTooLateAndNothingIsPasted() {
        // H15g, then H12a with no gesture (E8): the text is on Android and the press had its K8.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.pressCmdV(pump: false)
        kit.env.tick(999)
        kit.host.advance()
        #expect(kit.env.failures == 0)
        kit.env.tick(1)
        kit.host.advance()
        #expect(kit.env.failures == 1)
        #expect(kit.host.set != nil, "the SET stays open")
        #expect(kit.host.set?.gesture == nil)
        kit.rig.pump()
        kit.releaseCmdV()
        #expect(kit.keys.isEmpty)
        #expect(kit.env.failures == 1)
        #expect(kit.guest.appliedSets.map(\.plain) == ["phone"])
        #expect(kit.host.set == nil)
    }

    @Test func aHeldCmdVRepeatsPasteAndOnlyTheFirstCounts() {
        // K5x: vArmed is false for the repeats.
        let kit = ClipboardKit()
        kit.androidCopies("android")
        kit.env.resetRecords()
        let reads = kit.env.contentReads
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        kit.paste()
        kit.paste()
        kit.paste()
        #expect(kit.keys == ClipboardKit.controlV)
        #expect(kit.env.contentReads == reads + 1)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        #expect(kit.env.failures == 0)
    }

    @Test func aPasteFromAMenuDoesNothingAndReadsNothing() {
        // K5x.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        let reads = kit.env.contentReads
        kit.paste()
        #expect(kit.env.contentReads == reads)
        #expect(kit.env.failures == 0)
        #expect(kit.keys.isEmpty)
    }

    @Test func aVThatGetsNoPasteIsAFailureAtItsRelease() {
        // K5r.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        #expect(kit.host.vArmed)
        let passed = kit.keyUp(Self.v)
        #expect(passed)
        #expect(!kit.host.vArmed)
        #expect(kit.env.failures == 1)
        _ = kit.keyUp(Self.command)
        #expect(kit.keys.isEmpty, "keyUnder: the release of Command is not a lone tap")
    }

    @Test func aLatePasteAfterCommandIsUpStillWorksAndSendsNoMeta() {
        // K5p sets keyUnder; K5: cmd may be up before a late `paste(_:)`.
        let kit = ClipboardKit()
        kit.androidCopies("android")
        kit.env.resetRecords()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        _ = kit.keyUp(Self.command)
        #expect(kit.keys.isEmpty)
        kit.paste()
        #expect(kit.keys == ClipboardKit.controlV)
    }

    @Test func aVUnderCommandWithAnotherModifierIsAndroidsAsToday() {
        // K5p guard: no other modifier.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(ClipboardKit.shift)
        let passed = kit.keyDown(Self.v)
        #expect(!passed)
        #expect(kit.keys == [down(Self.command), down(ClipboardKit.shift), down(Self.v)])
    }

    @Test func aVWithoutCommandIsAnOrdinaryKey() {
        // K5p guard: Command physically down.
        let kit = ClipboardKit()
        #expect(!kit.keyDown(Self.v))
        #expect(!kit.keyUp(Self.v))
        #expect(kit.keys == [down(Self.v), up(Self.v)])
    }

    @Test func cmdVHeldBeforeTheBridgeClaimsSendsMetaUpFirst() {
        // K1' then K5: if metaDown: send(Meta up).
        let kit = ClipboardKit()
        kit.androidCopies("android")
        kit.host.responderChanged(false)
        kit.env.resetRecords()
        _ = kit.keyDown(Self.command)
        kit.host.responderChanged(true)
        let passed = kit.keyDown(Self.v)
        #expect(passed)
        kit.paste()
        #expect(kit.keys == [down(Self.command), up(Self.command)] + ClipboardKit.controlV)
        #expect(!kit.host.metaDown)
    }

    @Test func aVTakenByTheBridgeIsForgottenWhenThePressesAreCancelled() {
        // K9 by GuestDisplay's release: the V that went up the chain will have no release to pass up, so the
        // next V that Android is given is released to Android.
        let kit = ClipboardKit()
        kit.androidCopies("android")
        _ = kit.keyDown(Self.command)
        #expect(kit.keyDown(Self.v))
        kit.host.hardwareKeysReleased()
        kit.env.resetRecords()
        #expect(!kit.keyDown(Self.v), "no Command is down: Android has the V")
        #expect(!kit.keyUp(Self.v))
        #expect(kit.keys == [down(Self.v), up(Self.v)])
        #expect(kit.host.androidDown.isEmpty)
    }

    // MARK: The queue

    @Test func aKeyTypedBehindAPasteStaysBehindIt() {
        // send, P-flush: I6(b), each gesture's Ctrl+V at its press's position.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.type(Self.a)
        kit.pressCmdV(pump: false)
        kit.releaseCmdV(pump: false)
        kit.type(ClipboardKit.c)
        #expect(kit.keys == [down(Self.a), up(Self.a)])
        kit.rig.pump()
        #expect(kit.keys == [down(Self.a), up(Self.a)] + ClipboardKit.controlV + [down(Self.c), up(Self.c)])
        #expect(kit.host.queue.isEmpty)
        #expect(kit.host.staleDeliveries == 0)
    }

    @Test func aChordTypedBehindAPasteKeepsItsMetaBehindIt() {
        // send, P-flush: the Command that is still held goes down behind the
        // paste, with the key typed with it, and goes up at its release.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.type(Self.a)
        kit.pressCmdV(pump: false)
        kit.type(ClipboardKit.c)
        #expect(kit.keys == [down(Self.a), up(Self.a)])
        kit.rig.pump()
        kit.releaseCmdV()
        #expect(
            kit.keys == [down(Self.a), up(Self.a)] + ClipboardKit.controlV
                + [down(Self.command), down(Self.c), up(Self.c), up(Self.command)])
        #expect(kit.host.queue.isEmpty)
        #expect(kit.host.staleDeliveries == 0)
    }

    @Test func aSecondPasteWaitsForTheFirstSetAndRunsAfterIt() {
        // K5: queueActive: a gesture entry; P-flush: K6 when the head is a gesture and set = none.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("one")
        kit.pressCmdV(pump: false)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        kit.env.copyElsewhere("two")
        kit.pressCmdV(pump: false)
        #expect(kit.host.queue.count == 1)
        kit.rig.pump()
        kit.releaseCmdV()
        #expect(kit.guest.appliedSets.map(\.plain) == ["one", "two"])
        #expect(kit.keys == ClipboardKit.controlV + ClipboardKit.controlV)
        #expect(kit.env.failures == 0)
    }

    @Test func aQueuedPasteThatWaitsMoreThanASecondFails() {
        // H15q.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("one")
        kit.pressCmdV(pump: false)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        kit.env.tick(400)
        kit.env.copyElsewhere("two")
        kit.pressCmdV(pump: false)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        kit.env.tick(600)
        kit.host.advance()
        #expect(kit.env.failures == 1, "the first press: H15g")
        #expect(kit.host.queue.count == 1)
        kit.env.tick(400)
        kit.host.advance()
        #expect(kit.env.failures == 2, "the second press: H15q")
        #expect(kit.host.queue.isEmpty)
        kit.rig.pump()
        #expect(kit.keys.isEmpty)
    }

    @Test func aPressInTheMomentsAfterReturnWaitsForTheEchoAndThenRuns() {
        // K5: phase ≠ Live: queued; P-flush after H14.
        let kit = ClipboardKit()
        kit.androidCopies("android")
        kit.host.willResignActive()
        kit.guest.holdEchoes = true
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.env.resetRecords()
        kit.pressCmdV(pump: false)
        #expect(kit.host.queue.count == 1)
        kit.env.tick(500)
        kit.rig.releaseEchoes()
        #expect(kit.keys == ClipboardKit.controlV)
        #expect(kit.env.failures == 0)
    }

    @Test func aPressThatTheEchoDoesNotReachInTimeFails() {
        // H15q while Syncing.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.guest.holdEchoes = true
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.pressCmdV(pump: false)
        kit.rig.wait(1_000)
        #expect(kit.env.failures == 1)
        #expect(kit.host.queue.isEmpty)
    }

    @Test func aFullQueueDeliversWhatItHoldsAndFailsTheGesture() {
        // P-overflow.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.pressCmdV(pump: false)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        for _ in 0..<32 { kit.type(Self.a) }
        #expect(kit.host.queue.count == 64)
        #expect(kit.keys.isEmpty)
        _ = kit.keyDown(ClipboardKit.c)
        #expect(kit.env.failures == 1)
        #expect(kit.host.queue.isEmpty)
        #expect(kit.host.set != nil)
        #expect(kit.host.set?.gesture == nil)
        #expect(kit.keys.count == 65)
        #expect(kit.keys.last == down(ClipboardKit.c))
        #expect(kit.keys.first == down(Self.a))
    }

    @Test func aPasteThatFindsTheQueueFullFails() {
        // K5: the queue holds 64 entries: K8.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.pressCmdV(pump: false)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        for _ in 0..<32 { kit.type(Self.a) }
        kit.pressCmdV(pump: false)
        #expect(kit.env.failures == 1)
        #expect(kit.host.queue.count == 64)
    }

    // MARK: K9

    @Test func leavingLiftsEveryKeyAndroidHolds() {
        // H16, K9: GuestDisplay's release lifts every key in androidDown, Meta included.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.c)
        #expect(kit.held == [Self.command, Self.c])
        kit.host.willResignActive()
        #expect(kit.held.isEmpty)
        #expect(kit.host.androidDown.isEmpty)
        #expect(!kit.host.metaDown)
        #expect(kit.host.cmd == .up)
        // The physical releases that follow reach nothing.
        let before = kit.keys.count
        _ = kit.keyUp(Self.c)
        _ = kit.keyUp(Self.command)
        #expect(kit.keys.count == before)
    }

    @Test func leavingWhileACmdVWaitsForItsPasteIsAFailure() {
        // K9: if vArmed: vArmed := false and K8.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        kit.host.willResignActive()
        #expect(kit.env.failures == 1)
        #expect(!kit.host.vArmed)
        kit.paste()
        #expect(kit.env.failures == 1)
    }

    @Test func aLockLeavesAKeyDownUntilItsPhysicalRelease() {
        // K9: on H8 nothing more; K3 and K4 end it.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.c)
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        #expect(kit.held == [Self.command, Self.c])
        _ = kit.keyUp(Self.c)
        _ = kit.keyUp(Self.command)
        #expect(kit.held.isEmpty)
    }

    @Test func aCancelledPressLiftsTheKeys() {
        // GuestDisplay's release of every key (pressesCancelled).
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.a)
        kit.host.hardwareKeysReleased()
        #expect(kit.held.isEmpty)
        #expect(kit.keys.last == up(Self.a))
    }

    @Test func aQueuedReleaseOfAKeyAndroidHoldsIsDeliveredWhenTheQueueIsInvalidated() {
        // P-invalidate, step 3: a key-up of a key in androidDown is delivered now.
        let kit = ClipboardKit()
        _ = kit.keyDown(Self.a)
        kit.env.copyElsewhere("phone")
        kit.pressCmdV(pump: false)
        _ = kit.keyUp(Self.a)
        #expect(kit.host.queue.count == 1)
        kit.guest.setEligibility(.locked)
        for frame in kit.guest.drain() where frame.kind == .state { kit.host.received(frame) }
        #expect(kit.keys == [down(Self.a), up(Self.a)])
        #expect(kit.host.queue.isEmpty)
        #expect(kit.env.failures == 1)
    }

    // MARK: Identity of what is queued

    @Test func nothingQueuedIsDeliveredUnderAnotherIdentity() {
        // I6(a): the tags of a queued key.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.pressCmdV(pump: false)
        kit.type(Self.a)
        guard case .key(_, let tag) = kit.host.queue[0] else {
            Issue.record("no queued key")
            return
        }
        #expect(tag.epoch == kit.guest.epoch)
        #expect(tag.session == kit.guest.session)
        #expect(tag.focusGen == kit.host.focusGen)
        kit.host.linkLost()
        kit.guest.disconnect()
        kit.rig.connect()
        kit.rig.pump()
        #expect(kit.host.staleDeliveries == 0)
        #expect(!kit.keys.contains(down(Self.a)) || kit.keys.contains(up(Self.a)))
    }
}

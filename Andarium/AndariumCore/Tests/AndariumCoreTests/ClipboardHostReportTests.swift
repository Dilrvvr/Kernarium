// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// Android's reports on their way to the pasteboard: P-apply, P-release,
/// P-clear, H9a to H9r, H11a to H11w, H14, H15s, and the app's leaving and
/// return (H16, H17, H18).
@MainActor
struct ClipboardHostReportTests {
    // MARK: Wire identifiers in the trace

    /// A sequence is any 64-bit number the guest sends, and the trace shows it as the unsigned number it is: a
    /// signed conversion of one with its top bit set would trap the host.
    @Test func aSequenceWithTheTopBitSetIsTracedUnsignedAtEveryRowThatNamesIt() {
        let kit = ClipboardKit()
        let epoch = kit.guest.epoch
        let session = kit.guest.session
        let seq: UInt64 = 1 << 63
        // H9c, then H11w when the write comes due.
        kit.host.received(.clip(epoch: epoch, session: session, seq: seq, body: .init(plain: "far ahead"), flags: []))
        kit.settle()
        #expect(kit.env.text == "far ahead")
        #expect(kit.host.androidSeq == seq)
        // H9a: the same sequence again is not newer.
        kit.host.received(.clip(epoch: epoch, session: session, seq: seq, body: .init(plain: "again"), flags: []))
        // H9b: the next one arrives while a SET is open.
        kit.env.copyElsewhere("typed on the phone")
        _ = kit.keyDown(ClipboardKit.command)
        _ = kit.keyDown(ClipboardKit.v)
        kit.paste()
        #expect(kit.host.set != nil)
        kit.host.received(
            .clip(epoch: epoch, session: session, seq: UInt64.max, body: .init(plain: "last"), flags: []))
        let expected = ["H9c \(seq)", "H11w \(seq)", "H9a \(seq)", "H9b \(UInt64.max)"]
        for line in expected {
            #expect(kit.env.traces.contains(line), "\(line) is in the trace")
        }
        #expect(!kit.env.traces.contains { $0.contains(" -") }, "no row shows a negative number")
    }

    // MARK: H9c, H11a and H11w

    @Test func anAndroidCopyIsWrittenToThePasteboardAsOneItem() {
        // H9c, P-apply, H11a, H11w.
        let kit = ClipboardKit()
        kit.androidCopies("hello")
        #expect(kit.env.text == "hello")
        #expect(kit.env.writes == [.init(body: .init(plain: "hello"), options: .none)])
        #expect(kit.host.androidSeq == 1)
        #expect(kit.host.ownWriteCount == kit.env.changeCount)
        #expect(kit.host.iosMark == kit.env.changeCount)
        #expect(!kit.host.lastWriteSensitive)
        #expect(kit.guest.setIDs.isEmpty, "a bridge write causes no SET")
    }

    @Test func theHtmlTravelsWithTheText() {
        // H11w: the plain text plus HTML if present.
        let kit = ClipboardKit()
        kit.guest.copy("a", html: "<b>a</b>")
        kit.rig.pump()
        #expect(kit.env.writes.first?.body == .init(plain: "a", html: "<b>a</b>"))
    }

    @Test func aSensitiveCopyStaysOnThisDeviceAndExpiresInTwoMinutes() {
        // H11w: options localOnly and an expiry of 120 s.
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        #expect(kit.env.writes.first?.options == .sensitive)
        #expect(kit.env.writes.first?.options.localOnly == true)
        #expect(kit.env.writes.first?.options.expiresAfterMilliseconds == 120_000)
        #expect(kit.host.lastWriteSensitive)
        kit.rig.wait(119_999)
        #expect(kit.env.text == "pw")
        kit.rig.wait(1)
        #expect(kit.env.text == nil)
    }

    @Test func writesAreCoalescedToOneEveryHalfSecondWithTheNewestWinning() {
        // H11a: now ≥ lastWriteTime + 500 ms.
        let kit = ClipboardKit()
        kit.androidCopies("a")
        kit.androidCopies("b")
        kit.androidCopies("c")
        #expect(kit.env.writes.count == 1)
        kit.rig.wait(499)
        #expect(kit.env.writes.count == 1)
        kit.rig.wait(1)
        #expect(kit.env.writes.map(\.body.plain) == ["a", "c"])
    }

    @Test func aWriteIsDroppedWhenThePhoneCopiedWhileItWaited() {
        // H11b: the pasteboard changed since the report was staged.
        let kit = ClipboardKit()
        kit.androidCopies("a")
        kit.androidCopies("b")
        kit.env.copyElsewhere("mine")
        kit.rig.wait(600)
        #expect(kit.env.text == "mine")
        #expect(kit.env.writes.count == 1)
    }

    @Test func aWriteGoesAheadWhenTheStagedPasteboardHasNoItemsAnyMore() {
        // H11a: or the pasteboard has no items (an expired sensitive item).
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        kit.rig.wait(119_000)
        kit.androidCopies("next")
        kit.rig.wait(1_000)
        #expect(kit.env.text == "next")
    }

    /// The device's pasteboard is asked one thing at a time and takes Android's copies in their order, however long
    /// it keeps each waiting.
    @Test func twoQuickCopiesReachThePasteboardInOrder() {
        let kit = ClipboardKit()
        kit.env.holds = true
        kit.androidCopies("first")
        kit.rig.wait(600)
        kit.androidCopies("second")
        kit.rig.wait(600)
        #expect(kit.env.writes.isEmpty)
        kit.env.holds = false
        kit.env.answer()
        kit.rig.pump()
        kit.rig.wait(600)
        #expect(kit.env.writes.map(\.body.plain) == ["first", "second"])
        #expect(kit.env.text == "second")
    }

    /// A write that has not begun when the front is lost is not made then, and is made on the return.
    @Test func aWriteThatWaitedAsTheApplicationLeftIsMadeOnReturn() {
        let kit = ClipboardKit()
        kit.env.holds = true
        kit.androidCopies("a")
        kit.rig.wait(600)
        kit.env.dropWaiting()
        kit.host.willResignActive()
        kit.env.holds = false
        kit.env.answer()
        #expect(kit.env.writes.isEmpty)
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.rig.wait(1_000)
        #expect(kit.env.text == "a" && kit.env.writes.count == 1)
    }

    /// A write under way as the application leaves is not made a second time, whichever ends first: the write or the
    /// return.
    @Test func aWriteUnderWayAsTheApplicationLeftIsMadeOnce() {
        for answerFirst in [true, false] {
            let kit = ClipboardKit()
            kit.env.holds = true
            kit.androidCopies("a")
            kit.settle()
            kit.host.willResignActive()
            if answerFirst {
                kit.env.holds = false
                kit.env.answer()
            }
            kit.host.didBecomeActive()
            kit.rig.pump()
            kit.settle(1_000)
            kit.env.holds = false
            kit.env.answer()
            kit.settle(1_000)
            #expect(kit.env.writes.count == 1 && kit.env.text == "a", "\(answerFirst)")
        }
    }

    @Test func oneWriteOrClearIsUnderWayAtATime() {
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        kit.settle()
        kit.env.holds = true
        kit.androidCopies("next")
        kit.settle()
        kit.guest.clearClip()
        kit.rig.pump()
        #expect(kit.env.mostChangesWaiting == 1)
    }

    /// A clear under way as the application leaves moves the count the next echo compares with, as a write does.
    @Test func aClearUnderWayAsTheApplicationLeftMovesTheCountKept() {
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        kit.settle()
        kit.env.holds = true
        kit.guest.clearClip()
        kit.rig.pump()
        kit.host.willResignActive()
        #expect(kit.host.baseCount == .count(kit.env.changeCount))
        kit.env.holds = false
        kit.env.answer()
        #expect(kit.env.clears == 1)
        #expect(kit.host.baseCount == .count(kit.env.changeCount))
    }

    /// A clear still due as Android stops is dropped with the rest of what was known of its clipboard.
    @Test func aRestartOfAndroidKeepsNoClearDue() {
        let kit = ClipboardKit()
        kit.env.holds = true
        kit.androidCopies("pw", sensitive: true)
        kit.settle()
        kit.guest.clearClip()
        kit.rig.pump()
        kit.host.guestDidStop()
        kit.env.holds = false
        kit.env.answer()
        kit.settle()
        #expect(kit.env.text == "pw" && kit.env.clears == 0)
    }

    /// A count that has not been seen since the return keeps no clear back: the clear itself finds out.
    @Test func aClearIsMadeWhereNoCountHasBeenSeen() {
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        kit.settle()
        kit.env.noCount = true
        kit.guest.clearClip()
        kit.rig.pump()
        #expect(kit.env.text == nil && kit.env.clears == 1)
    }

    @Test func noWriteIsMadeInTheBackground() {
        // I1: the pasteboard is written only in phase Live with the link open.
        let kit = ClipboardKit()
        var violations = 0
        kit.env.onWriteAsked = {
            if kit.host.phase != .live || kit.host.link != .open { violations += 1 }
        }
        kit.androidCopies("a")
        kit.host.willResignActive()
        kit.guest.copy("b")
        kit.rig.pump()
        kit.rig.wait(5_000)
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.rig.wait(1_000)
        #expect(violations == 0)
        #expect(kit.env.text == "b")
    }

    // MARK: H9a, H9b

    @Test func aReportThatIsNotNewerIsIgnored() {
        // H9a.
        let kit = ClipboardKit()
        kit.androidCopies("a")
        let report = ClipboardFrame.clip(
            epoch: kit.guest.epoch, session: kit.guest.session, seq: 1, body: .init(plain: "old"))
        kit.host.received(report)
        kit.rig.wait(600)
        #expect(kit.env.writes.count == 1)
        #expect(kit.host.androidSeq == 1)
    }

    @Test func reportsThatCrossASetAreHeldAndTheNewestIsKept() {
        // H9b: held until the SET is answered; a later one replaces it, an older one does not.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        let (epoch, session) = (kit.guest.epoch, kit.guest.session)
        kit.host.received(.clip(epoch: epoch, session: session, seq: 3, body: .init(plain: "three")))
        kit.host.received(.clip(epoch: epoch, session: session, seq: 2, body: .init(plain: "two")))
        #expect(kit.host.held?.seq == 3)
        kit.host.received(.clip(epoch: epoch, session: session, seq: 4, body: .init(plain: "four")))
        #expect(kit.host.held?.seq == 4)
        #expect(kit.host.androidSeq == 0)
    }

    // MARK: P-apply, notices

    @Test func aCopyThatIsNotTextMovesTheMarkAndWritesNothing() {
        // P-apply, step 4: not-text: iosMark := count().
        let kit = ClipboardKit()
        kit.guest.copyOther()
        kit.rig.pump()
        #expect(kit.host.androidState == .other)
        #expect(kit.host.iosMark == kit.env.changeCount)
        #expect(kit.env.writes.isEmpty)
    }

    @Test func clearingAndroidClearsTheSensitiveItemThatThisHostWrote() {
        // P-apply, step 4: the clear, and P-clear.
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        kit.guest.clearClip()
        kit.rig.pump()
        #expect(kit.env.text == nil)
        #expect(kit.env.clears == 1)
        #expect(!kit.host.lastWriteSensitive)
        #expect(kit.host.ownWriteCount == kit.env.changeCount)
        #expect(kit.host.iosMark == kit.env.changeCount)
        #expect(kit.host.androidState == .empty)
    }

    @Test func clearingAndroidLeavesAnOrdinaryCopyAlone() {
        // P-apply: only a sensitive write is cleared.
        let kit = ClipboardKit()
        kit.androidCopies("hello")
        kit.guest.clearClip()
        kit.rig.pump()
        #expect(kit.env.text == "hello")
        #expect(kit.env.clears == 0)
    }

    @Test func clearingAndroidLeavesWhatThePhoneCopiedSince() {
        // P-apply: ... and only if the count is still the one the write left.
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        kit.env.copyElsewhere("mine")
        kit.guest.clearClip()
        kit.rig.pump()
        #expect(kit.env.text == "mine")
        #expect(kit.env.clears == 0)
    }

    @Test func aClearWhileAwayIsDoneAtTheEcho() {
        // H14: androidState = empty ∧ lastWriteSensitive ∧ c = ownWriteCount: P-clear.
        let kit = ClipboardKit()
        kit.androidCopies("pw", sensitive: true)
        kit.host.willResignActive()
        kit.guest.clearClip()
        kit.rig.pump()
        #expect(kit.env.text == "pw", "nothing is written or cleared in the background")
        #expect(kit.host.changedAway)
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(kit.env.text == nil)
        #expect(kit.env.clears == 1)
    }

    @Test func aBridgeNoticeLeavesTheMarkUnknown() {
        // P-apply, step 3: NOTICE(bridge). The SET reached Android and its answer was lost with the link.
        let kit = ClipboardKit()
        kit.androidCopies("a")
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        for frame in kit.env.drainSent() { kit.guest.receive(frame) }
        _ = kit.guest.drain()
        #expect(kit.guest.appliedSets.count == 1)
        kit.host.linkLost()
        kit.guest.disconnect()
        kit.rig.connect()
        #expect(kit.host.androidSeq == 2)
        #expect(kit.host.androidState == .text)
        #expect(kit.host.iosMark == nil)
        #expect(kit.host.pending == nil)
        #expect(kit.env.text == "phone", "Android holds text the phone already had: nothing is written")
    }

    // MARK: The app away

    @Test func aCopyMadeWhileAwayIsWrittenOnReturn() {
        // P-apply, step 2 (not L), H17, H14.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.guest.copy("away")
        kit.rig.pump()
        #expect(kit.env.writes.isEmpty)
        #expect(kit.host.pending != nil)
        #expect(kit.host.changedAway)
        kit.host.didBecomeActive()
        #expect(kit.host.phase == .syncing(2))
        kit.rig.pump()
        #expect(kit.host.phase == .live)
        #expect(kit.env.text == "away")
        #expect(kit.host.pending == nil)
        #expect(!kit.host.changedAway)
        #expect(kit.host.baseCount == .none)
    }

    @Test func theNewestOfSeveralCopiesMadeWhileAwayIsTheOneWritten() {
        // P-apply: pending is replaced.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.guest.copy("one")
        kit.rig.pump()
        kit.guest.copy("two")
        kit.rig.pump()
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(kit.env.writes.map(\.body.plain) == ["two"])
    }

    @Test func aPhoneCopyMadeWhileAwayWinsOverAnAndroidCopyOfTheSameTime() {
        // H14: the count changed since baseCount: nothing is written (E2: the iPhone wins).
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.guest.copy("android")
        kit.rig.pump()
        kit.env.copyElsewhere("phone")
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.rig.wait(1_000)
        #expect(kit.env.text == "phone")
        #expect(kit.env.writes.isEmpty)
        #expect(kit.host.pending == nil)
        #expect(kit.host.phase == .live)
    }

    @Test func aSensitiveCopyThatWaitedTwoMinutesAwayIsNotWritten() {
        // H15s, and H14's age test: pending is dropped, changedAway stays true.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.guest.copy("pw", sensitive: true)
        kit.rig.pump()
        kit.rig.wait(119_999)
        #expect(kit.host.pending != nil)
        kit.rig.wait(1)
        #expect(kit.host.pending == nil)
        #expect(kit.host.changedAway)
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.rig.wait(1_000)
        #expect(kit.env.writes.isEmpty)
        #expect(kit.host.iosMark == kit.env.changeCount)
    }

    @Test func aStaleEchoIsIgnored() {
        // H14x: the phase is not Syncing(n).
        let kit = ClipboardKit()
        let base = kit.host.baseCount
        kit.host.received(.markEcho(epoch: kit.guest.epoch, session: kit.guest.session, seq: 0, n: 1))
        #expect(kit.host.phase == .live)
        #expect(kit.host.baseCount == base)
        #expect(kit.host.link == .open)
    }

    @Test func aMarkThatWasAbandonedByLeavingIsNotAnswered() {
        // H16: a MARK n is abandoned; H14x ignores its echo and H15m no longer matches.
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.activate()
        kit.guest.holdEchoes = true
        kit.rig.connect()
        #expect(kit.host.phase == .syncing(1))
        kit.host.willResignActive()
        #expect(kit.host.phase == .away)
        kit.rig.releaseEchoes()
        #expect(kit.host.phase == .away)
        kit.rig.wait(5_000)
        #expect(kit.host.link == .open)
    }

    @Test func leavingTakesTheBaseCountOnceAndTheKeysUp() {
        // H16.
        let kit = ClipboardKit()
        #expect(kit.host.baseCount == .none)
        _ = kit.keyDown(ClipboardKit.a)
        let focus = kit.host.focusGen
        kit.host.willResignActive()
        #expect(kit.host.baseCount == .count(kit.env.changeCount))
        #expect(kit.host.focusGen == focus + 1)
        #expect(kit.host.phase == .away)
        #expect(kit.held.isEmpty)
        kit.env.copyElsewhere("later")
        kit.host.willResignActive()
        #expect(kit.host.baseCount != .count(kit.env.changeCount), "a second resign does nothing")
        #expect(kit.host.focusGen == focus + 1)
    }

    @Test func returningWithTheLinkDownLeavesTheBaseCountForTheNextConnection() {
        // H17'.
        let kit = ClipboardKit()
        kit.host.linkLost()
        kit.host.willResignActive()
        let base = kit.host.baseCount
        kit.host.didBecomeActive()
        #expect(kit.host.phase == .live)
        #expect(kit.host.baseCount == base)
        #expect(kit.guest.markNs == [1])
    }

    @Test func returningWithTheLinkUpAsksForAnEcho() {
        // H17.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.host.didBecomeActive()
        #expect(kit.host.phase == .syncing(2))
        kit.rig.pump()
        #expect(kit.guest.markNs == [1, 2])
        #expect(kit.host.phase == .live)
    }

    @Test func losingTheFirstResponderLiftsTheKeysAndFailsThePress() {
        // H18: P-invalidate and K9, then P-flush.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        let focus = kit.host.focusGen
        kit.host.responderChanged(false)
        #expect(kit.env.failures == 1)
        #expect(kit.host.focusGen == focus + 1)
        #expect(!kit.host.claimed)
        kit.host.responderChanged(true)
        #expect(kit.host.focusGen == focus + 2)
        #expect(kit.host.claimed)
        kit.rig.pump()
        #expect(kit.keys.isEmpty, "the late answer pastes nothing")
    }

    // MARK: Lock, deferred copies and the release

    @Test func aCopyThatALockCaughtIsWrittenWhenAndroidIsEligibleAgain() {
        // H9r, P-release (L), H11a.
        let kit = ClipboardKit()
        kit.guest.copy("secret")
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        #expect(kit.host.deferred == 1)
        #expect(kit.host.androidSeq == 1)
        #expect(kit.env.writes.isEmpty)
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        #expect(kit.env.text == "secret")
        #expect(kit.host.deferred == nil)
        #expect(kit.host.androidSeq == 1)
    }

    @Test func theReleaseIsTakenOnceAndNotWrittenOverANewerPhoneCopy() {
        // H9r: once. P-release: only if the pasteboard has not changed since the evidence.
        let kit = ClipboardKit()
        kit.guest.copy("secret")
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        kit.env.copyElsewhere("mine")
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        kit.rig.wait(1_000)
        #expect(kit.env.text == "mine")
        #expect(kit.env.writes.isEmpty)

        let twice = ClipboardKit()
        twice.guest.copy("secret")
        twice.guest.setEligibility(.locked)
        twice.rig.pump()
        twice.guest.setEligibility(.eligible)
        twice.rig.pump()
        #expect(twice.env.writes.count == 1)
        twice.host.received(
            .clip(
                epoch: twice.guest.epoch, session: twice.guest.session, seq: 1, body: .init(plain: "secret"),
                flags: [.release]))
        twice.rig.wait(1_000)
        #expect(twice.env.writes.count == 1, "the second release is a report that is not newer")
    }

    @Test func aReleaseWhileAwayIsDecidedByTheEchoAsAnyReport() {
        // P-release (not L), H14.
        let kit = ClipboardKit()
        kit.guest.copy("secret")
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        kit.host.willResignActive()
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        #expect(kit.host.pending != nil)
        #expect(kit.env.writes.isEmpty)
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(kit.env.text == "secret")
    }

    @Test func aReleaseWhileAwayIsDroppedWhenThePhoneChangedAfterTheEvidence() {
        // P-release, step 3: wipe.
        let kit = ClipboardKit()
        kit.guest.copy("secret")
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        kit.env.copyElsewhere("mine")
        kit.host.willResignActive()
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        #expect(kit.host.pending == nil)
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(kit.env.text == "mine")
    }

    @Test func aCopyMadeWhileLockedIsNeverCarried() {
        // I9: no CLIP for a mutation made while Android was not eligible.
        let kit = ClipboardKit()
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        kit.guest.copy("while locked")
        kit.rig.pump()
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        kit.rig.wait(1_000)
        #expect(kit.env.writes.isEmpty)
        #expect(kit.host.androidSeq == 1)
        #expect(kit.host.deferred == nil)
    }

    /// The run's start has no count where no look has been told yet. The first look that lands gives the one that
    /// Android's copy from before the connection is written over, unless the application left before it.
    @Test(arguments: [false, true]) func theStartsCountComesWithTheFirstLook(leftBeforeIt: Bool) {
        let rig = ClipboardRig()
        rig.env.noCount = true
        rig.host.guestWillStart()
        rig.env.noCount = false
        // The runtime says that the application is in front right after the start.
        rig.host.didBecomeActive()
        if leftBeforeIt {
            rig.host.willResignActive()
            rig.host.didBecomeActive()
        }
        rig.host.lookedAtPasteboard(count: rig.env.pasteboardCount)
        rig.host.guestDidBoot()
        rig.guest.copy("before the link")
        rig.activate()
        rig.connect()
        rig.wait(600)
        #expect(rig.env.writes.map(\.body.plain) == (leftBeforeIt ? [] : ["before the link"]))
    }

    /// A look that lands after the connection's echo gives the start nothing: a count kept from it would hold back
    /// a later copy of Android's.
    @Test func aLookAfterTheConnectionGivesTheStartNoCount() {
        let rig = ClipboardRig()
        rig.env.noCount = true
        rig.host.guestWillStart()
        rig.host.guestDidBoot()
        rig.activate()
        rig.connect()
        rig.env.noCount = false
        rig.host.lookedAtPasteboard(count: rig.env.pasteboardCount)
        rig.env.copyElsewhere("on the device")
        rig.host.willResignActive()
        rig.guest.copy("while away")
        rig.pump()
        rig.comeBack()
        rig.wait(600)
        #expect(rig.env.writes.map(\.body.plain) == ["while away"])
    }
}

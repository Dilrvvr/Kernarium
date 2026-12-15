// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The session rows of the host table: H0a, H1 to H6, H8 and H15e, H15m and
/// H15r, against a fake guest and a fake pasteboard.
@MainActor
struct ClipboardHostSessionTests {
    // MARK: H0a, H1 and H2

    @Test func theBaseCountIsTakenWhenTheGuestStartsAndOnlyIfItIsNotACount() {
        // H0a.
        let kit = ClipboardKit(up: false)
        kit.env.copyElsewhere("before")
        kit.host.guestWillStart()
        #expect(kit.host.baseCount == .count(kit.env.changeCount))
        kit.env.copyElsewhere("after")
        kit.host.guestWillStart()
        #expect(kit.host.baseCount != .count(kit.env.changeCount), "a restart inside the run keeps the count that was taken")
    }

    @Test func aRunWithTheCapabilityOffTakesNoCountAndNeverConnects() {
        // H0a, H1 and H2 with S = Off.
        let kit = ClipboardKit(capability: false, up: false)
        kit.rig.boot()
        #expect(kit.host.baseCount == .unknown)
        #expect(kit.host.link == .off)
        kit.rig.wait(120_000)
        #expect(kit.env.openLinkCalls == 0)
        #expect(kit.host.nextWake == nil)
    }

    @Test func connectionAttemptsBackOffFromOneSecondToThirtyAndNeverGiveUp() {
        // H1 and H2.
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        #expect(kit.host.link == .backoff)
        for delay: Int64 in [1_000, 2_000, 4_000, 8_000, 16_000, 30_000, 30_000, 30_000, 30_000] {
            let before = kit.env.openLinkCalls
            kit.rig.wait(delay - 1)
            #expect(kit.env.openLinkCalls == before)
            kit.rig.wait(1)
            #expect(kit.env.openLinkCalls == before + 1)
            kit.host.linkAttemptFailed()
        }
    }

    @Test func theBackoffTimerRunsOnlyWhileTheGuestRunsAndTheRetryComesAtOnceAtTheResume() {
        // H2: the guest is not paused. The retry that waited is made when the guest runs again, not a delay later.
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.host.setGuestPaused(true)
        kit.rig.wait(20_000)
        #expect(kit.env.openLinkCalls == 0)
        kit.host.setGuestPaused(false)
        #expect(kit.env.openLinkCalls == 1)
        kit.rig.wait(20_000)
        #expect(kit.env.openLinkCalls == 1, "one attempt is in flight")
    }

    @Test func aConnectionThatCompletesAfterAStopIsClosed() {
        // H2's result after H5.
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.wait(1_000)
        let closes = kit.env.closeLinkCalls
        kit.host.guestDidStop()
        kit.host.linkOpened()
        #expect(kit.host.link == .off)
        #expect(kit.env.closeLinkCalls > closes)
    }

    // MARK: H3a and H3b

    @Test func aReconnectInTheSameSessionKeepsTheOrderingStateAndWritesNothingTwice() {
        // H3a.
        let kit = ClipboardKit()
        kit.androidCopies("one")
        #expect(kit.host.androidSeq == 1)
        #expect(kit.env.writes.count == 1)
        kit.host.linkLost()
        kit.guest.disconnect()
        kit.rig.connect()
        #expect(kit.host.link == .open)
        #expect(kit.host.session == kit.guest.session)
        #expect(kit.host.androidSeq == 1)
        #expect(kit.env.writes.count == 1)
        #expect(kit.host.phase == .live)
    }

    @Test func aNewSessionStartsTheOrderingOverAndKeepsTheBaseCount() {
        // H3b.
        let kit = ClipboardKit.unconnected()
        kit.rig.wait(1_000)
        kit.host.linkOpened()
        let base = kit.host.baseCount
        #expect(base.count != nil)
        kit.host.received(.helloG(epoch: 5, session: 9, seq: 0, eligGen: 1, elig: .eligible, clip: .text))
        #expect(kit.host.session == 9)
        #expect(kit.host.androidSeq == 0)
        #expect(kit.host.androidState == .text)
        #expect(kit.host.iosMark == nil)
        #expect(kit.host.baseCount == base, "the count of before the session stays for the echo")
        #expect(kit.env.sent.first == .helloH(epoch: 5, session: 9))
    }

    @Test func aNewSessionDropsWhatTheOldOneHeld() {
        // H3b.
        let kit = ClipboardKit()
        kit.androidCopies("one")
        kit.host.willResignActive()
        kit.guest.copy("two")
        kit.rig.pump()
        #expect(kit.host.pending != nil)
        kit.host.linkLost()
        kit.guest.restartMonitor()
        kit.rig.connect()
        #expect(kit.host.session == kit.guest.session)
        #expect(kit.host.androidSeq == 0)
        #expect(kit.host.pending == nil)
        #expect(!kit.host.changedAway)
    }

    @Test func theHostAsksForAnEchoOnlyWhenTheAppIsInFront() {
        // H3a and H3b: if phase is not Away: P-mark.
        let away = ClipboardKit(up: false)
        away.rig.boot()
        away.rig.connect()
        #expect(away.host.phase == .away)
        #expect(away.guest.markNs.isEmpty)
        let front = ClipboardKit()
        #expect(front.guest.markNs == [1])
        #expect(front.host.phase == .live)
    }

    // MARK: H4

    @Test func aGuestThatSaysNothingIsDroppedAfterTwoSeconds() {
        // H4: D-helloG passes.
        let kit = ClipboardKit.unconnected()
        kit.rig.wait(1_000)
        kit.host.linkOpened()
        #expect(kit.host.link == .awaitHelloG)
        kit.rig.wait(1_999)
        #expect(kit.host.link == .awaitHelloG)
        kit.rig.wait(1)
        #expect(kit.host.link == .backoff)
        #expect(kit.env.closeLinkCalls >= 1)
    }

    @Test func anyFrameButHelloGBeforeItIsAResetOfTheLink() {
        // H4: any other frame.
        let kit = ClipboardKit.unconnected()
        kit.rig.wait(1_000)
        kit.host.linkOpened()
        kit.host.received(.state(epoch: 5, session: 9, seq: 0, eligGen: 1, elig: .eligible, clip: .empty))
        #expect(kit.host.link == .backoff)
    }

    // MARK: H5

    @Test func stoppingTheGuestEndsTheLinkAndForgetsTheSession() {
        // H5.
        let kit = ClipboardKit()
        kit.androidCopies("one")
        let closes = kit.env.closeLinkCalls
        kit.host.guestDidStop()
        #expect(kit.host.link == .off)
        #expect(kit.env.closeLinkCalls > closes)
        #expect(kit.host.session == nil)
        #expect(kit.host.guestElig == .unknown)
        #expect(kit.host.baseCount == .unknown)
        #expect(kit.host.iosMark == nil)
        #expect(kit.host.deferred == nil)
        #expect(kit.host.nextWake == nil)
        // The restart inside the run: H0a takes the count again, H1 starts the attempts.
        kit.host.guestWillStart()
        #expect(kit.host.baseCount == .count(kit.env.changeCount))
        kit.host.guestDidBoot()
        #expect(kit.host.link == .backoff)
    }

    @Test func stoppingTheGuestSettlesWhatWasInFlight() {
        // H5: control set, waitingTap and loading end with K8, loading cancels its load, held and pending go.
        let kit = ClipboardKit()
        kit.guest.holdEchoes = true
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "t"))
        #expect(kit.host.set != nil)
        _ = kit.host.pasteControlActivated()
        #expect(kit.host.loading != nil)
        kit.host.guestDidStop()
        #expect(kit.env.failures == 2)
        #expect(kit.env.cancelledLoads == 1)
        #expect(kit.host.set == nil)
        #expect(kit.host.loading == nil)
        #expect(kit.host.waitingTap == nil)
    }

    @Test func stoppingTheGuestInSyncingEndsTheWaitForTheEcho() {
        // H5: if phase = Syncing(n): phase := Live.
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.activate()
        kit.guest.holdEchoes = true
        kit.rig.connect()
        #expect(kit.host.phase == .syncing(1))
        kit.host.guestDidStop()
        #expect(kit.host.phase == .live)
    }

    // MARK: H6

    @Test func aResetTakesTheBaseCountWhenTheHostIsNotAway() {
        // H6: if phase ≠ Away and baseCount = none: baseCount := count().
        let kit = ClipboardKit()
        #expect(kit.host.baseCount == .none)
        kit.env.copyElsewhere("x")
        kit.host.linkLost()
        #expect(kit.host.baseCount == .count(kit.env.changeCount))
        #expect(kit.host.link == .backoff)
        #expect(kit.host.guestElig == .unknown)
    }

    @Test func aResetWhileAwayLeavesTheBaseCountAlone() {
        // H6: not taken when phase = Away; H16 took it.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        let base = kit.host.baseCount
        kit.env.copyElsewhere("x")
        kit.host.linkLost()
        #expect(kit.host.baseCount == base)
    }

    @Test func aResetAnswersTheOpenControlSetWithK8() {
        // H6: set with origin control: K8 (C3, reset).
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "t"))
        #expect(kit.host.set?.origin == .control(tapNo: 1))
        kit.host.linkLost()
        #expect(kit.env.failures == 1)
        #expect(kit.env.confirmations == 0)
        #expect(kit.host.set == nil)
    }

    @Test func aResetEndsTheLoadOfThePasteControl() {
        // H6: loading ≠ none: K8, cancel its load.
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.linkLost()
        #expect(kit.env.failures == 1)
        #expect(kit.env.cancelledLoads == 1)
        #expect(kit.host.loading == nil)
        // The providers finishing afterwards have no outcome.
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "late"))
        #expect(kit.env.failures == 1)
    }

    @Test func aResetGivesTheKeyPressItsK8() {
        // H6: P-invalidate, step 1: a gesture of the open SET.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        #expect(kit.host.set?.gesture != nil)
        kit.host.linkLost()
        #expect(kit.env.failures == 1)
        #expect(kit.host.set == nil)
        #expect(kit.keys.isEmpty)
    }

    @Test func aResetKeepsAStagedWriteForTheEchoWhenThePasteboardIsUnchanged() {
        // H6: pendingWrite becomes pending when count() = c0.
        let kit = ClipboardKit()
        kit.androidCopies("one")
        kit.androidCopies("two")
        #expect(kit.env.writes.count == 1, "the second is staged for the coalescer")
        #expect(kit.host.pendingWrite != nil)
        kit.host.linkLost()
        #expect(kit.host.pendingWrite == nil)
        #expect(kit.host.pending?.report.body?.plain == "two")
        #expect(kit.host.changedAway)
        kit.guest.disconnect()
        kit.rig.connect()
        kit.settle()
        #expect(kit.env.text == "two")
        #expect(kit.env.writes.count == 2)
    }

    @Test func aResetDropsAStagedWriteWhenThePasteboardChanged() {
        // H6: not when the iPhone copied since.
        let kit = ClipboardKit()
        kit.androidCopies("one")
        kit.androidCopies("two")
        kit.env.copyElsewhere("mine")
        kit.host.linkLost()
        #expect(kit.host.pendingWrite == nil)
        #expect(kit.host.pending == nil)
        kit.guest.disconnect()
        kit.rig.connect()
        kit.settle()
        #expect(kit.env.text == "mine")
    }

    @Test func aResetAppliesTheReportThatWasHeldBehindTheSet() {
        // H6: held with held.seq > androidSeq: P-apply(held, false).
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        #expect(kit.host.set != nil)
        kit.guest.copy("android")
        // The host receives the report, not the answer of the guest to the SET.
        for frame in kit.guest.drain() { kit.host.received(frame) }
        #expect(kit.host.held?.body?.plain == "android")
        kit.host.linkLost()
        #expect(kit.host.held == nil)
        #expect(kit.host.androidSeq == 1)
        #expect(kit.host.pending?.report.body?.plain == "android")
        #expect(kit.host.phase == .live)
    }

    @Test func aProtocolErrorOrAnEOFIsAReset() {
        // H6: EOF, a read or write error, D-frame, D-write or a protocol error.
        let kit = ClipboardKit()
        kit.host.protocolError()
        #expect(kit.host.link == .backoff)
        kit.rig.guest.disconnect()
        kit.rig.connect()
        #expect(kit.host.link == .open)
        kit.host.linkLost()
        #expect(kit.host.link == .backoff)
        kit.host.linkLost()
        #expect(kit.host.link == .backoff, "a link that is not open has nothing to lose")
    }

    @Test func aFrameOfAnotherConnectionOrSessionIsAProtocolError() {
        // H6, and 3.3's stateful rules: an epoch that is not the connection's, a session that is not the host's.
        let kit = ClipboardKit()
        kit.host.received(.state(epoch: kit.guest.epoch + 1, session: kit.guest.session, seq: 0, eligGen: 9, elig: .eligible, clip: .empty))
        #expect(kit.host.link == .backoff)
        let again = ClipboardKit()
        again.host.received(.state(epoch: again.guest.epoch, session: again.guest.session + 1, seq: 0, eligGen: 9, elig: .eligible, clip: .empty))
        #expect(again.host.link == .backoff)
        let second = ClipboardKit()
        second.host.received(.helloG(epoch: second.guest.epoch, session: second.guest.session, seq: 0, eligGen: 1, elig: .eligible, clip: .empty))
        #expect(second.host.link == .backoff, "HELLO_G after the handshake")
    }

    @Test func anAckOrAnEchoThatTheHostCouldNotHaveAskedForIsAProtocolError() {
        // H6, 3.3: an ACK whose ref is 0 or above the last SET id; a MARK_ECHO whose ref is 0 or above the last MARK.
        for ref: UInt64 in [0, 1] {
            let kit = ClipboardKit()
            kit.host.received(.ack(epoch: kit.guest.epoch, session: kit.guest.session, seq: 1, answering: ref, reason: nil, clip: .text))
            #expect(kit.host.link == .backoff)
        }
        for n: UInt64 in [0, 2] {
            let kit = ClipboardKit()
            kit.host.received(.markEcho(epoch: kit.guest.epoch, session: kit.guest.session, seq: 0, n: n))
            #expect(kit.host.link == .backoff)
        }
    }

    // MARK: H8 and H8x

    @Test func aStateWithAnOlderOrEqualEligGenIsIgnored() {
        // H8x.
        let kit = ClipboardKit()
        kit.host.received(.state(epoch: kit.guest.epoch, session: kit.guest.session, seq: 0, eligGen: 1, elig: .locked, clip: .empty))
        #expect(kit.host.guestElig == .eligible)
        #expect(kit.host.link == .open)
    }

    @Test func aLockStopsTheClaimAndTheNextStateRestoresIt() {
        // H8.
        let kit = ClipboardKit()
        #expect(kit.host.claimed)
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        #expect(kit.host.guestElig == .locked)
        #expect(!kit.host.claimed)
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        #expect(kit.host.guestElig == .eligible)
        #expect(kit.host.claimed)
    }

    @Test func aLockEndsTheLoadOfThePasteControl() {
        // H8: if t.elig ≠ eligible: loading ≠ none gets K8 and its load is cancelled.
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        #expect(kit.env.failures == 1)
        #expect(kit.env.cancelledLoads == 1)
        #expect(kit.host.loading == nil)
    }

    @Test func aLockEndsTheWaitOfATapBehindTheSet() {
        // H8: waitingTap ≠ none gets K8.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "tap"))
        #expect(kit.host.waitingTap != nil)
        kit.guest.setEligibility(.locked)
        // The guest answers the SET with a refusal, then the STATE; deliver only the STATE.
        for frame in kit.guest.drain() where frame.kind == .state { kit.host.received(frame) }
        #expect(kit.host.waitingTap == nil)
        #expect(kit.env.failures >= 2, "the key press and the tap each got their K8")
    }

    // MARK: H15e, H15m and H15r

    @Test func aGuestThatSendsNoStateIsDroppedAfterTwoSeconds() {
        // H15e: link = Open ∧ guestElig = unknown ∧ now ≥ stateDeadline. The app is away, so no echo is awaited.
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.wait(1_000)
        kit.host.linkOpened()
        kit.host.received(.helloG(epoch: 5, session: 9, seq: 0, eligGen: 1, elig: .eligible, clip: .empty))
        #expect(kit.host.link == .open)
        kit.rig.wait(1_999)
        #expect(kit.host.link == .open)
        kit.rig.wait(1)
        #expect(kit.host.link == .backoff)
    }

    @Test func aGuestThatNeverEchoesTheMarkIsDroppedAfterTwoSeconds() {
        // H15m.
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.activate()
        kit.guest.holdEchoes = true
        kit.rig.connect()
        #expect(kit.host.phase == .syncing(1))
        kit.rig.wait(1_999)
        #expect(kit.host.link == .open)
        kit.rig.wait(1)
        #expect(kit.host.link == .backoff)
        #expect(kit.host.phase == .live)
    }

    @Test func aSetThatIsNotAnsweredInTenSecondsResetsTheLink() {
        // H15r.
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "t"))
        #expect(kit.host.set != nil)
        kit.rig.env.tick(9_999)
        kit.host.advance()
        #expect(kit.host.link == .open)
        kit.rig.env.tick(1)
        kit.host.advance()
        #expect(kit.host.link == .backoff)
        #expect(kit.env.failures == 1, "the control's tap got K8")
    }

    @Test func theRecoveryDeadlineCountsOnlyTheTimeTheGuestRuns() {
        // H15r with a paused guest.
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "t"))
        kit.host.setGuestPaused(true)
        kit.env.tick(60_000)
        kit.host.advance()
        #expect(kit.host.link == .open)
        kit.host.setGuestPaused(false)
        kit.env.tick(9_999)
        kit.host.advance()
        #expect(kit.host.link == .open)
        kit.env.tick(1)
        kit.host.advance()
        #expect(kit.host.link == .backoff)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The link's timers across the guest's suspend (H2, H4, H15e, H15m, H15r). A suspended guest keeps its
/// connection and the device holds the stream's data for the resume, so no deadline may end the connection for a
/// silence the guest could not break, and a retry that waited is made at once. A guest that stops answering while it
/// runs still ends the connection.
@MainActor
struct ClipboardHostSuspendTests {
    /// A host with a MARK pending: the app is in front, the link is open, and the guest has not echoed.
    private func markPending() -> ClipboardKit {
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.activate()
        kit.guest.holdEchoes = true
        kit.rig.connect()
        #expect(kit.host.link == .open)
        #expect(kit.host.phase == .syncing(1))
        return kit
    }

    private func marksSent(_ kit: ClipboardKit) -> Int {
        kit.env.traces.filter { $0.hasPrefix("P-mark ") }.count
    }

    // MARK: H15m

    @Test func aSuspendShorterThanTheMarkDeadlineKeepsTheConnectionAndGetsTheWholeTimeAgain() {
        let kit = markPending()
        let closes = kit.env.closeLinkCalls
        kit.rig.wait(500)
        kit.host.setGuestPaused(true)
        kit.rig.wait(300)
        kit.host.setGuestPaused(false)
        #expect(kit.host.link == .open && kit.host.phase == .syncing(1))
        #expect(marksSent(kit) == 1, "a MARK whose time did not run out is not sent again")
        // The guest needs a moment to answer after it wakes: the time starts again from the resume.
        kit.rig.wait(1_999)
        #expect(kit.host.link == .open)
        kit.rig.releaseEchoes()
        #expect(kit.host.phase == .live && kit.host.link == .open)
        #expect(kit.env.closeLinkCalls == closes)
    }

    @Test func aSuspendLongerThanTheMarkDeadlineTearsNothingDownAndRetriesOnceAtTheResume() {
        let kit = markPending()
        let closes = kit.env.closeLinkCalls
        kit.rig.wait(500)
        kit.host.setGuestPaused(true)
        kit.rig.wait(60_000)
        #expect(kit.host.link == .open && kit.host.phase == .syncing(1), "the deadline did not run across the suspend")
        #expect(kit.env.closeLinkCalls == closes)
        #expect(marksSent(kit) == 1)
        kit.host.setGuestPaused(false)
        kit.rig.pump()
        #expect(kit.host.link == .open && kit.env.closeLinkCalls == closes)
        #expect(marksSent(kit) == 2, "one immediate retry")
        #expect(kit.host.phase == .syncing(2))
        kit.rig.wait(1_999)
        #expect(marksSent(kit) == 2, "only one")
        #expect(kit.host.link == .open)
        // The guest answers both: the first echo is stale, the second is the retry's.
        kit.rig.releaseEchoes()
        #expect(kit.host.phase == .live && kit.host.link == .open)
        #expect(kit.env.closeLinkCalls == closes)
    }

    @Test func aMarkSentWhileTheGuestIsPausedHasItsTwoSecondsFromTheResume() {
        // H17 comes while the guest is still paused: the deadline that it arms is not the pause's.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.host.setGuestPaused(true)
        kit.rig.wait(30_000)
        kit.guest.holdEchoes = true
        let sent = marksSent(kit)
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(marksSent(kit) == sent + 1)
        kit.host.setGuestPaused(false)
        kit.rig.pump()
        #expect(marksSent(kit) == sent + 1, "it could not have been answered before the resume: no retry")
        kit.rig.wait(1_999)
        #expect(kit.host.link == .open)
        kit.rig.wait(1)
        #expect(kit.host.link == .backoff, "two seconds of a running guest, counted from the resume")
    }

    @Test func aMarkSentInTheMillisecondOfTheSuspendIsNotTakenForOneThatWasOutBeforeIt() {
        // The order, not the clock, says which MARK was out when the pause began: this one came after it.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.host.setGuestPaused(true)
        kit.guest.holdEchoes = true
        let sent = marksSent(kit)
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(marksSent(kit) == sent + 1)
        kit.rig.wait(2_000)
        kit.host.setGuestPaused(false)
        kit.rig.pump()
        #expect(marksSent(kit) == sent + 1, "it could not have been answered before the resume: no retry")
        kit.rig.wait(1_999)
        #expect(kit.host.link == .open)
    }

    @Test func aGuestThatStopsAnsweringWhileItRunsStillEndsTheConnectionAfterASuspend() {
        let kit = markPending()
        kit.rig.wait(500)
        kit.host.setGuestPaused(true)
        kit.rig.wait(300)
        kit.host.setGuestPaused(false)
        kit.rig.wait(2_000)
        #expect(kit.host.link == .backoff)
        #expect(kit.host.phase == .live)
    }

    @Test func aDeadlineThatRanOutBeforeTheSuspendEndsTheConnectionAtTheSuspend() {
        // The time ran out while the guest could answer; the timer had not run yet.
        let kit = markPending()
        kit.env.tick(2_000)
        kit.host.setGuestPaused(true)
        #expect(kit.host.link == .backoff)
    }

    // MARK: H2

    @Test func aSuspendDuringAPendingRetryRetriesOnceAtTheResume() {
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.wait(1_000)
        #expect(kit.env.openLinkCalls == 1)
        kit.host.linkAttemptFailed()
        kit.rig.wait(500)
        kit.host.setGuestPaused(true)
        kit.rig.wait(60_000)
        #expect(kit.env.openLinkCalls == 1, "no attempt runs across the suspend")
        kit.host.setGuestPaused(false)
        #expect(kit.env.openLinkCalls == 2, "the retry that waited is made at once")
        kit.rig.wait(30_000)
        #expect(kit.env.openLinkCalls == 2, "once: the attempt is in flight")
        kit.host.linkAttemptFailed()
        #expect(kit.host.nextWake == kit.env.now + 4_000, "the delay goes on from the one before the suspend")
    }

    @Test func anAttemptThatFailsDuringASuspendDoesNotLengthenTheDelay() {
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.wait(1_000)
        #expect(kit.env.openLinkCalls == 1)
        kit.host.setGuestPaused(true)
        kit.host.linkAttemptFailed()
        #expect(kit.host.nextWake == nil, "nothing runs while the guest is paused")
        kit.rig.wait(60_000)
        #expect(kit.env.openLinkCalls == 1)
        kit.host.setGuestPaused(false)
        #expect(kit.env.openLinkCalls == 2)
        kit.host.linkAttemptFailed()
        #expect(kit.host.nextWake == kit.env.now + 2_000, "one doubling: the failure in the pause said nothing")
    }

    @Test func anAttemptInFlightAcrossAShortSuspendThatFailsAfterTheResumeIsRetriedAtOnceWithoutALongerDelay() {
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.wait(1_000)
        kit.host.linkAttemptFailed()
        kit.rig.wait(2_000)
        #expect(kit.env.openLinkCalls == 2, "the second attempt, after the first delay of two")
        // The suspend begins and ends while the attempt is out.
        kit.host.setGuestPaused(true)
        kit.rig.wait(100)
        kit.host.setGuestPaused(false)
        #expect(kit.env.openLinkCalls == 2, "the attempt is still in flight")
        kit.host.linkAttemptFailed()
        #expect(kit.env.openLinkCalls == 3, "its failure is not the guest's: the retry is made at once")
        // The one after the resume counts: the delay was two and doubles to four.
        kit.host.linkAttemptFailed()
        #expect(kit.host.nextWake == kit.env.now + 4_000)
    }

    // MARK: H4, H15e and H15r

    @Test func theHelloDeadlineStartsAgainAtTheResume() {
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.wait(1_000)
        kit.host.linkOpened()
        #expect(kit.host.link == .awaitHelloG)
        kit.rig.wait(1_000)
        kit.host.setGuestPaused(true)
        kit.rig.wait(30_000)
        #expect(kit.host.link == .awaitHelloG)
        kit.host.setGuestPaused(false)
        kit.rig.wait(1_999)
        #expect(kit.host.link == .awaitHelloG)
        kit.rig.wait(1)
        #expect(kit.host.link == .backoff)
    }

    @Test func theStateDeadlineStartsAgainAtTheResume() {
        let kit = ClipboardKit(up: false)
        kit.rig.boot()
        kit.rig.wait(1_000)
        kit.host.linkOpened()
        kit.host.received(.helloG(epoch: 5, session: 9, seq: 0, eligGen: 1, elig: .eligible, clip: .empty))
        #expect(kit.host.link == .open)
        kit.rig.wait(1_000)
        kit.host.setGuestPaused(true)
        kit.rig.wait(30_000)
        #expect(kit.host.link == .open)
        kit.host.setGuestPaused(false)
        kit.rig.wait(1_999)
        #expect(kit.host.link == .open)
        kit.rig.wait(1)
        #expect(kit.host.link == .backoff)
    }

    @Test func theRecoveryDeadlineStartsAgainAtTheResume() {
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "t"))
        kit.env.tick(9_000)
        kit.host.advance()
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

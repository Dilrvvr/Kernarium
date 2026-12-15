// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The Paste control: C1a, C1b, C1x and C3, with P-startTap.
@MainActor
struct ClipboardHostControlTests {
    private func body(_ text: String) -> ClipboardFrame.Body { .init(plain: text) }

    @Test func aTapPutsTheTextOnAndroidsClipboardAndConfirms() {
        // C1a, C1b, P-sendSet (not based), H12a, C3.
        let kit = ClipboardKit()
        let tap = kit.host.pasteControlActivated()
        #expect(tap == 1)
        kit.host.pasteControlLoaded(tapNo: 1, body: .init(plain: "tap", html: "<i>tap</i>"))
        kit.rig.pump()
        #expect(kit.guest.appliedSets == [.init(plain: "tap", html: "<i>tap</i>")])
        #expect(kit.guest.setBases == [nil], "a control SET is not based")
        #expect(kit.env.confirmations == 1)
        #expect(kit.env.failures == 0)
        #expect(kit.keys.isEmpty, "the control injects nothing")
        #expect(kit.host.iosMark == nil, "the count at the control's read is unknown")
        #expect(kit.host.androidSeq == 1)
        #expect(kit.env.contentReads == 0, "the host reads nothing: the control's providers hand it the text")
    }

    @Test func aTapThatAndroidRefusesIsOneFailure() {
        // H13 and C3 (refused).
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: body("tap"))
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        #expect(kit.env.failures == 1)
        #expect(kit.env.confirmations == 0)
        #expect(kit.host.set == nil)
    }

    @Test func aLaterTapSupersedesTheEarlierLoadWithoutAnOutcomeForIt() {
        // C1a: the earlier tap's load is cancelled and its tap has no outcome.
        let kit = ClipboardKit()
        #expect(kit.host.pasteControlActivated() == 1)
        #expect(kit.host.pasteControlActivated() == 2)
        #expect(kit.env.cancelledLoads == 1)
        kit.host.pasteControlLoaded(tapNo: 1, body: body("first"))
        #expect(kit.env.failures == 0)
        #expect(kit.host.set == nil)
        kit.host.pasteControlLoaded(tapNo: 2, body: body("second"))
        kit.rig.pump()
        #expect(kit.guest.appliedSets.map(\.plain) == ["second"])
        #expect(kit.env.confirmations == 1)
        #expect(kit.env.failures == 0)
    }

    @Test func aTapThatCannotStartIsAFailureAndDoesNothingElse() {
        // C1x: the C1a guard fails.
        let away = ClipboardKit()
        away.host.willResignActive()
        #expect(away.host.pasteControlActivated() == nil)
        #expect(away.env.failures == 1)
        #expect(away.host.loading == nil)
        #expect(away.host.tapCounter == 0)

        let locked = ClipboardKit()
        locked.guest.setEligibility(.locked)
        locked.rig.pump()
        #expect(locked.host.pasteControlActivated() == nil)
        #expect(locked.env.failures == 1)

        let down = ClipboardKit()
        down.host.linkLost()
        #expect(down.host.pasteControlActivated() == nil)
        #expect(down.env.failures == 1)

        let off = ClipboardKit(capability: false, up: false)
        off.rig.activate()
        #expect(!off.host.controlAvailable)
        #expect(off.host.pasteControlActivated() == nil)
    }

    @Test func providersWithNoTextOrTooMuchAreAFailure() {
        // C1b.
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: nil)
        #expect(kit.env.failures == 1)
        #expect(kit.host.loading == nil)
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 2, body: body(String(repeating: "x", count: ClipboardProtocol.maximumUTF16 + 1)))
        #expect(kit.env.failures == 2)
        #expect(kit.guest.setIDs.isEmpty)
    }

    @Test func aTapMadeWhileASetIsOpenWaitsForItAndThenGoes() {
        // C1b: waitingTap; H12a: P-flush, then P-startTap.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: body("tap"))
        #expect(kit.host.waitingTap != nil)
        #expect(kit.guest.setIDs.isEmpty)
        kit.rig.pump()
        #expect(kit.guest.appliedSets.map(\.plain) == ["phone", "tap"])
        #expect(kit.env.confirmations == 1)
        #expect(kit.env.failures == 0)
        #expect(kit.host.waitingTap == nil)
    }

    @Test func aLaterTapReplacesAWaitingOneWhichThenHasNoOutcome() {
        // C1b: replacing any older waitingTap; P-startTap, step 3.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: body("one"))
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 2, body: body("two"))
        kit.rig.pump()
        #expect(kit.guest.appliedSets.map(\.plain) == ["phone", "two"])
        #expect(kit.env.confirmations == 1)
        #expect(kit.env.failures == 0)

        let first = ClipboardKit()
        first.env.copyElsewhere("phone")
        first.cmdV(pump: false)
        _ = first.host.pasteControlActivated()
        first.host.pasteControlLoaded(tapNo: 1, body: body("one"))
        _ = first.host.pasteControlActivated()
        first.rig.pump()
        #expect(first.guest.appliedSets.map(\.plain) == ["phone"], "tap 1 was superseded before its turn")
        first.host.pasteControlLoaded(tapNo: 2, body: body("two"))
        first.rig.pump()
        #expect(first.guest.appliedSets.map(\.plain) == ["phone", "two"])
        #expect(first.env.failures == 0)
    }

    @Test func aTapDuringTheEchoWaitGoesWhenTheEchoComes() {
        // C1a with phase Syncing, C1b: waitingTap; H14: P-startTap.
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.guest.holdEchoes = true
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(kit.host.phase == .syncing(2))
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: body("tap"))
        #expect(kit.host.waitingTap != nil)
        kit.rig.releaseEchoes()
        #expect(kit.guest.appliedSets.map(\.plain) == ["tap"])
        #expect(kit.env.confirmations == 1)
    }

    @Test func aResetEndsAWaitingTapAndALoadingOne() {
        // H6: waitingTap ≠ none: K8; loading ≠ none: K8, cancel.
        let kit = ClipboardKit()
        kit.env.copyElsewhere("phone")
        kit.cmdV(pump: false)
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: body("tap"))
        _ = kit.host.pasteControlActivated()
        kit.host.linkLost()
        #expect(kit.env.failures == 3, "the press, the waiting tap and the loading one")
        #expect(kit.env.cancelledLoads == 1)
        #expect(kit.host.waitingTap == nil)
        #expect(kit.host.loading == nil)
    }

    @Test func leavingEndsALoadingTapWithAFailure() {
        // H16: loading ≠ none: K8; cancel its load.
        let kit = ClipboardKit()
        _ = kit.host.pasteControlActivated()
        kit.host.willResignActive()
        #expect(kit.env.failures == 1)
        #expect(kit.env.cancelledLoads == 1)
        #expect(kit.host.loading == nil)
    }
}

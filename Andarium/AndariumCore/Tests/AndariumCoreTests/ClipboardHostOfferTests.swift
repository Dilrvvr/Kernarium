// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The offer of the Paste control, O1: when a copy made on this device is worth showing the person the control for.
/// It is decided from the pasteboard's count and `hasStrings` alone; the host reads no content for it.
@MainActor
struct ClipboardHostOfferTests {
    @Test func aCopyOnThisDeviceIsOfferedOnceAndTheNextCopyIsOfferedAgain() {
        let kit = ClipboardKit()
        #expect(!kit.host.pasteOfferDue(), "nothing was copied since the run began")
        kit.env.copyElsewhere("one")
        #expect(kit.host.pasteOfferDue())
        #expect(!kit.host.pasteOfferDue(), "the same copy is not offered again")
        kit.env.copyElsewhere("two")
        #expect(kit.host.pasteOfferDue(), "a later copy is a new offer")
        #expect(!kit.host.pasteOfferDue())
        #expect(kit.env.contentReads == 0, "the offer is decided from the count and hasStrings, never the content")
    }

    @Test func aCopyThatWasSentIsNeverOfferedAgain() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("sent")
        #expect(kit.host.pasteOfferDue())
        let tap = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: tap ?? 0, body: .init(plain: "sent"))
        kit.rig.pump()
        #expect(kit.env.confirmations == 1)
        #expect(!kit.host.pasteOfferDue())
    }

    @Test func theHostsOwnWriteOfAndroidsCopyIsNotOfferedButTheNextCopyOnThisDeviceIs() {
        let kit = ClipboardKit()
        kit.androidCopies("from android")
        kit.settle()
        #expect(kit.env.writes.map(\.body.plain) == ["from android"])
        #expect(!kit.host.pasteOfferDue(), "Android's copy, written by the host, is not this device's")
        kit.env.copyElsewhere("from here")
        #expect(kit.host.pasteOfferDue(), "the count is past the host's own write")
    }

    @Test func aCountThatJumpedTwiceAfterTheHostsWriteIsOffered() {
        let kit = ClipboardKit()
        kit.androidCopies("from android")
        kit.settle()
        kit.env.copyElsewhere("first")
        kit.env.copyElsewhere("second")
        #expect(kit.host.pasteOfferDue())
        #expect(!kit.host.pasteOfferDue())
    }

    @Test func aCopyThatIsNotTextIsNotOfferedAndNeitherIsAnEmptiedPasteboard() {
        let kit = ClipboardKit()
        kit.env.copyNonText()
        #expect(!kit.host.pasteOfferDue(), "an image has nothing to paste")
        kit.env.clearElsewhere()
        #expect(!kit.host.pasteOfferDue())
        kit.env.copyElsewhere("text")
        #expect(kit.host.pasteOfferDue())
    }

    @Test func nothingIsOfferedWhenTheControlCannotStartATap() {
        let down = ClipboardKit()
        down.host.linkLost()
        down.env.copyElsewhere("a copy")
        #expect(!down.host.pasteOfferDue(), "the link is down")
        down.rig.connect()
        #expect(down.host.pasteOfferDue(), "the link is open again: the copy is offered then")

        let locked = ClipboardKit()
        locked.guest.setEligibility(.locked)
        locked.rig.pump()
        locked.env.copyElsewhere("a copy")
        #expect(!locked.host.pasteOfferDue(), "Android's lock screen takes no paste")

        let off = ClipboardKit(capability: false, up: false)
        off.rig.activate()
        off.env.copyElsewhere("a copy")
        #expect(!off.host.pasteOfferDue(), "the run has no clipboard")
    }

    @Test func aCopyMadeWhileTheAppWasAwayIsOfferedWhenItIsBack() {
        let kit = ClipboardKit()
        kit.host.willResignActive()
        kit.env.copyElsewhere("copied in another app")
        #expect(!kit.host.pasteOfferDue(), "the app is not in front")
        kit.host.didBecomeActive()
        kit.rig.pump()
        #expect(kit.host.pasteOfferDue())
    }

    @Test func aCopyMadeBeforeTheRunBeganIsNotOffered() {
        let rig = ClipboardRig()
        rig.env.copyElsewhere("copied before the run")
        rig.bringUp()
        #expect(!rig.host.pasteOfferDue(), "the run's baseline is the count when its clipboard started")
        rig.env.copyElsewhere("copied during the run")
        #expect(rig.host.pasteOfferDue())
    }

    @Test func aGuestRestartInsideTheRunKeepsTheBaseline() {
        let rig = ClipboardRig()
        rig.env.copyElsewhere("copied before the run")
        rig.bringUp()
        rig.env.copyElsewhere("copied during the run, not yet offered")
        rig.host.guestDidStop()
        rig.host.guestWillStart()
        rig.host.guestDidBoot()
        rig.connect()
        #expect(rig.host.pasteOfferDue(), "a restart is not a new run: the copy made since the run began is offered")
        #expect(!rig.host.pasteOfferDue())

        let before = ClipboardRig()
        before.env.copyElsewhere("copied before the run")
        before.bringUp()
        before.host.guestDidStop()
        before.host.guestWillStart()
        before.host.guestDidBoot()
        before.connect()
        #expect(!before.host.pasteOfferDue(), "and the one made before it still is not")
    }
}

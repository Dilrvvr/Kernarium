// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
@testable import Andarium

/// What the run's clipboard adds for the Paste card: when a copy made on this device is offered, which events end the
/// offer, and that none of it reads the copy. The machine's rule table is in the package's `ClipboardHostOfferTests`;
/// the model's side (the card, its time, VoiceOver) is `ClipboardOfferTests`.
@MainActor
@Suite(.serialized)
struct ClipboardOfferSyncTests {
    @Test func aCopyOnTheDeviceIsOfferedOnceAndTheContentIsNeverRead() {
        let rig = SyncRig()
        rig.bringUp()
        rig.sync.checkOffer()
        #expect(rig.offers == 0, "nothing was copied")
        rig.pasteboard.copyOnDevice("a few words")
        rig.sync.checkOffer()
        rig.sync.checkOffer()
        #expect(rig.offers == 1, "a copy is offered once however often the pasteboard is looked at")
        rig.pasteboard.copyOnDevice("some more")
        rig.sync.checkOffer()
        #expect(rig.offers == 2, "the next copy is offered again")
        #expect(rig.pasteboard.contentReads == 0, "the card looks at the count and at whether there is text only")
        #expect(rig.pasteboard.metadataReads > 0)
    }

    @Test func aCopyFromBeforeTheRunIsNotOfferedAndTheNextOneIs() {
        let rig = SyncRig()
        rig.pasteboard.copyOnDevice("copied long before the run")
        rig.bringUp()
        rig.sync.checkOffer()
        #expect(rig.offers == 0)
        rig.pasteboard.copyOnDevice("copied in the run")
        rig.sync.checkOffer()
        #expect(rig.offers == 1)
    }

    @Test func aCopyThatCameWhereTheCardCannotBeShownIsOfferedWhenItCan() {
        let rig = SyncRig()
        rig.bringUp()
        rig.canOffer = false
        rig.pasteboard.copyOnDevice("while Settings was open")
        rig.sync.checkOffer()
        #expect(rig.offers == 0)
        rig.canOffer = true
        rig.sync.checkOffer()
        #expect(rig.offers == 1, "it was not marked as offered while the card could not be shown")
    }

    @Test func aTapOnTheControlEndsTheOfferAndTheCopyIsNotOfferedAgain() {
        let rig = SyncRig()
        rig.bringUp()
        rig.pasteboard.copyOnDevice("to send")
        rig.sync.checkOffer()
        #expect(rig.offers == 1)
        let tap = rig.sync.pasteControlActivated()
        #expect(tap != nil)
        #expect(rig.offerEnds == 1)
        rig.sync.pasteControlLoaded(tapNo: tap ?? 0, body: ClipboardFrame.Body(plain: "to send"))
        rig.pump()
        rig.sync.checkOffer()
        #expect(rig.offers == 1, "the copy that was sent is not offered again")
    }

    @Test func theApplicationLeavingTheFrontEndsTheOfferAndACopyWhileAwayIsOfferedOnTheReturn() {
        let rig = SyncRig()
        rig.bringUp()
        rig.pasteboard.copyOnDevice("before leaving")
        rig.sync.checkOffer()
        #expect(rig.offers == 1)
        rig.sync.willResignActive()
        #expect(rig.offerEnds == 1)
        rig.pasteboard.copyOnDevice("while away")
        rig.sync.checkOffer()
        #expect(rig.offers == 1, "nothing is offered to an application that is not in front")
        rig.sync.didBecomeActive()
        rig.pump()
        #expect(rig.offers == 2, "the copy made while away is offered when the application is back")
    }

    @Test func aLostConnectionAndAnEndedGuestEndTheOffer() {
        let rig = SyncRig()
        rig.bringUp()
        rig.pasteboard.copyOnDevice("one")
        rig.sync.checkOffer()
        #expect(rig.offers == 1)
        rig.sync.linkEvent(.lost)
        #expect(rig.offerEnds == 1)
        rig.sync.checkOffer()
        #expect(rig.offers == 1, "the copy that was offered is not offered again")
        rig.pasteboard.copyOnDevice("two")
        rig.sync.checkOffer()
        #expect(rig.offers == 1, "nothing is offered while Android cannot be asked")
        rig.connect()
        rig.sync.checkOffer()
        #expect(rig.offers == 2, "the copy that was not offered is offered when the link is back")
        rig.sync.guestDidStop()
        #expect(rig.offerEnds == 2)
    }

    @Test func aPausedGuestIsNotOfferedAnythingAndTheOfferEndsAtThePause() {
        let rig = SyncRig()
        rig.bringUp()
        rig.pasteboard.copyOnDevice("one")
        rig.sync.checkOffer()
        #expect(rig.offers == 1)
        rig.sync.setGuestPaused(true)
        #expect(rig.offerEnds == 1)
        rig.pasteboard.copyOnDevice("two")
        rig.sync.checkOffer()
        #expect(rig.offers == 1)
        rig.sync.setGuestPaused(false)
        rig.pump()
        rig.sync.checkOffer()
        #expect(rig.offers == 2)
    }

    @Test func aRunWithoutTheCapabilityOffersNothing() {
        let rig = SyncRig(capability: false)
        rig.pasteboard.copyOnDevice("anything")
        rig.sync.didBecomeActive()
        rig.sync.checkOffer()
        #expect(rig.offers == 0)
    }

    // MARK: On the model

    private func model() -> (AppModel, ClipboardNoticePace) {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let pace = ClipboardNoticePace()
        pace.attach(to: model)
        return (model, pace)
    }

    @Test func theRunsClipboardRaisesTheCardAndATapTakesItDown() {
        let rig = SyncRig()
        let (model, _) = model()
        rig.sync.offer(on: model)
        rig.bringUp()
        rig.pasteboard.copyOnDevice("copied elsewhere")
        rig.sync.checkOffer()
        #expect(model.clipboardOffer != nil)
        _ = rig.sync.pasteControlActivated()
        #expect(model.clipboardOffer == nil, "the tap is the end of the card")
        rig.sync.stopOffering()
    }

    @Test func settingsCoveringTheSessionHoldsTheCardBackUntilItCloses() {
        let rig = SyncRig()
        let (model, _) = model()
        rig.sync.offer(on: model)
        rig.bringUp()
        let reader = model.settingsOpened()
        rig.pasteboard.copyOnDevice("copied with Settings open")
        rig.sync.checkOffer()
        #expect(model.clipboardOffer == nil)
        model.settingsClosed(reader)
        rig.sync.checkOffer()
        #expect(model.clipboardOffer != nil, "the poll offers it once Settings is gone")
        rig.sync.stopOffering()
    }
}

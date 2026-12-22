// SPDX-License-Identifier: GPL-2.0-or-later

import Testing
@testable import AndariumCore

/// A host that does not take Android's copies: whatever Android reports, the device's pasteboard is neither read nor
/// written nor cleared and no text is held, while the Paste control still sends the device's text to Android. Not even
/// the pasteboard's count is read: the host runs on the main thread, and a read waits for the system's service.
@MainActor
struct ClipboardHostOneWayTests {
    /// Every road a report takes to the pasteboard: live, staged behind another, sensitive, away and back, deferred by
    /// a lock and released, a cleared clip, and the reconcile of a restarted monitor. `check` runs after each.
    private func androidCopies(_ kit: ClipboardKit, check: () -> Void) {
        let steps: [() -> Void] = [
            { kit.guest.copy("live") },
            { kit.guest.copy("staged", html: "<b>staged</b>") },
            { kit.guest.copy("sensitive", sensitive: true) },
            { kit.guest.clearClip() },
            {
                kit.host.willResignActive()
                kit.guest.copy("while away")
            },
            { kit.host.didBecomeActive() },
            {
                kit.guest.setEligibility(.locked)
                kit.guest.copy("while locked")
            },
            { kit.guest.setEligibility(.eligible) },
            {
                kit.guest.restartMonitor()
                kit.guest.copy("after the restart")
                kit.rig.connect()
            },
        ]
        for step in steps {
            step()
            kit.rig.pump()
            check()
            kit.rig.wait(600)
            check()
        }
    }

    @Test(arguments: [false, true])
    func androidsCopiesReachTheDeviceOnlyWhenTheRunTakesThem(receives: Bool) {
        let kit = ClipboardKit(receivesAndroidCopies: receives)
        kit.env.copyElsewhere("on the device")
        let reads = kit.env.metadataReads
        androidCopies(kit) {
            guard !receives else { return }
            #expect(kit.host.held == nil && kit.host.pending == nil && kit.host.pendingWrite == nil)
            // Nothing says the device holds Android's copy, and nothing waits for the return.
            #expect(kit.host.iosMark == nil && !kit.host.changedAway)
        }
        #expect(kit.env.writes.isEmpty == !receives)
        #expect(kit.env.contentReads == 0)
        #expect((kit.env.metadataReads == reads) == !receives)
        if !receives { #expect(kit.env.clears == 0) }
    }

    /// A one-way run that is Live and has not looked at the pasteboard yet: `ClipboardRig.boot` looks.
    private func beforeTheFirstLook() -> ClipboardKit {
        let kit = ClipboardKit(receivesAndroidCopies: false, up: false)
        kit.host.guestWillStart()
        kit.host.guestDidBoot()
        kit.rig.activate()
        kit.rig.connect()
        return kit
    }

    @Test func aRunFromStartToRestartReadsNothingOfThePasteboard() {
        let kit = beforeTheFirstLook()
        #expect(kit.host.controlAvailable)
        kit.host.willResignActive()
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.host.linkLost()
        kit.rig.connect()
        kit.host.guestDidStop()
        kit.host.guestWillStart()
        #expect(kit.env.metadataReads == 0 && kit.env.contentReads == 0)
    }

    @Test func theFirstLookIsTheBaselineAndWhatIsSettledIsNotOffered() {
        let kit = ClipboardKit(receivesAndroidCopies: false, up: false)
        #expect(kit.host.settledCounts == nil, "the first look is for the count alone")
        kit.rig.bringUp()
        let first = kit.env.changeCount
        #expect(kit.host.settledCounts == [first])
        #expect(!kit.host.pasteOfferDue(count: first, hasStrings: true))
        #expect(!kit.host.pasteOfferDue(count: first + 1, hasStrings: false))
        #expect(kit.host.pasteOfferDue(count: first + 2, hasStrings: true))
        kit.host.lookedAtPasteboard(count: first + 3)
        #expect(kit.host.settledCounts == [first, first + 2], "a later look moves no baseline")
    }

    @Test func nothingIsOfferedBeforeTheFirstLookIsOver() {
        let kit = beforeTheFirstLook()
        #expect(kit.host.controlAvailable && kit.host.settledCounts == nil)
        #expect(!kit.host.pasteOfferDue(count: 100, hasStrings: true))
    }

    /// The look waited, and a copy may have been made meanwhile: what is there is offered, once.
    @Test func aFirstLookThatGivesNoBaselineSettlesNothing() {
        let kit = beforeTheFirstLook()
        kit.host.lookedAtPasteboard(count: nil)
        #expect(kit.host.settledCounts == [])
        kit.host.lookedAtPasteboard(count: 101)
        #expect(kit.host.settledCounts == [], "a later look gives no baseline")
        #expect(kit.host.pasteOfferDue(count: 101, hasStrings: true))
        #expect(!kit.host.pasteOfferDue(count: 101, hasStrings: true))
    }

    /// From the start of a run to the text on Android's clipboard: the look is the application's, and the text comes
    /// from the Paste control's providers.
    @Test func aWholeOfferReadsNothingOfThePasteboard() {
        let kit = beforeTheFirstLook()
        kit.host.lookedAtPasteboard(count: 100)
        kit.env.copyElsewhere("on the device")
        kit.host.lookedAtPasteboard(count: 101)
        #expect(kit.host.pasteOfferDue(count: 101, hasStrings: true))
        #expect(kit.env.metadataReads == 0 && kit.env.contentReads == 0, "before the tap")
        let tap = kit.host.pasteControlActivated()
        #expect(kit.env.metadataReads == 0 && kit.env.contentReads == 0, "at the tap")
        kit.host.pasteControlLoaded(tapNo: tap ?? 0, body: ClipboardFrame.Body(plain: "on the device"))
        kit.rig.pump()
        kit.rig.wait(600)
        #expect(kit.env.confirmations == 1 && kit.guest.appliedSets.map(\.plain) == ["on the device"])
        #expect(!kit.host.pasteOfferDue(count: 101, hasStrings: true))
        #expect(kit.env.metadataReads == 0 && kit.env.contentReads == 0, "after it")
    }

    @Test(arguments: [false, true])
    func theDevicesTextReachesAndroidEitherWay(receives: Bool) {
        let kit = ClipboardKit(receivesAndroidCopies: receives)
        kit.guest.copy("on android")
        kit.rig.pump()
        kit.env.copyElsewhere("on the device")
        #expect(kit.host.pasteOfferDue())
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: ClipboardFrame.Body(plain: "on the device"))
        kit.rig.pump()
        #expect(kit.guest.appliedSets.map(\.plain) == ["on the device"])
        #expect(kit.env.confirmations == 1 && kit.env.failures == 0)
    }

    /// A SET that is open holds reports back: none of them may keep its text either.
    @Test func aReportHeldBehindATapKeepsNoText() {
        let kit = ClipboardKit(receivesAndroidCopies: false)
        _ = kit.host.pasteControlActivated()
        kit.host.pasteControlLoaded(tapNo: 1, body: ClipboardFrame.Body(plain: "on the device"))
        kit.guest.copy("copied while the set is open")
        for frame in kit.guest.drain() { kit.host.received(frame) }
        #expect(kit.host.set != nil)
        #expect(kit.host.held?.body == nil)
        kit.rig.pump()
        kit.rig.wait(600)
        #expect(kit.env.writes.isEmpty)
    }
}

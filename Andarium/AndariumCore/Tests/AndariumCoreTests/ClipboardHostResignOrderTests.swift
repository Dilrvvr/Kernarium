// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The events that end what the pasteboard coalescer needs (the app resigning, the guest stopping, the link lost)
/// are processed before any due write: no write is made once the app is inactive or the link is gone, and the
/// write that was staged waits for the reconciliation on return.
@MainActor
struct ClipboardHostResignOrderTests {
    /// A host that has written Android's first clip and holds a second one staged behind the coalescer's spacing,
    /// with the spacing elapsed on the clock and no timer fired.
    private func staged() -> ClipboardKit {
        let kit = ClipboardKit()
        kit.androidCopies("first")
        #expect(kit.env.writes.count == 1)
        kit.guest.copy("second")
        kit.rig.pump()
        #expect(kit.host.pendingWrite != nil, "the second clip waits for the spacing")
        #expect(kit.env.writes.count == 1)
        kit.env.tick(501)
        return kit
    }

    private func returns(_ kit: ClipboardKit) {
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.settle()
    }

    @Test func noWriteIsMadeInsideTheResignationAndTheStagedClipWaitsForTheReturn() {
        let kit = staged()
        kit.host.willResignActive()
        #expect(kit.env.writes.count == 1, "the write ran inside the resignation")
        #expect(kit.env.text == "first")
        kit.rig.wait(5_000)
        #expect(kit.env.writes.count == 1, "nothing is written while the app is away")
        returns(kit)
        #expect(kit.env.text == "second", "the reconciliation on return writes it")
        #expect(kit.env.writes.count == 2)
    }

    @Test func aCopyOnTheDeviceBeforeTheReturnKeepsTheStagedClipOut() {
        let kit = staged()
        kit.host.willResignActive()
        kit.env.copyElsewhere("typed meanwhile")
        returns(kit)
        #expect(kit.env.text == "typed meanwhile")
        #expect(kit.env.writes.count == 1)
    }

    @Test func noWriteIsMadeInsideTheStopOfTheGuest() {
        let kit = staged()
        kit.host.guestDidStop()
        #expect(kit.env.writes.count == 1)
        #expect(kit.env.text == "first")
    }

    @Test func noWriteIsMadeInsideALinkLossAndTheClipIsReconciledOnReconnection() {
        let kit = staged()
        kit.host.linkLost()
        #expect(kit.env.writes.count == 1, "the write ran inside the loss")
        #expect(kit.env.text == "first")
        kit.rig.connect()
        kit.settle()
        #expect(kit.env.text == "second")
        #expect(kit.env.writes.count == 2)
    }

    @Test func noWriteIsMadeInsideAProtocolError() {
        let kit = staged()
        kit.host.protocolError()
        #expect(kit.env.writes.count == 1)
    }

    @Test func aWriteThatIsDueInAnOrdinaryTurnIsStillMade() {
        let kit = staged()
        kit.host.advance()
        #expect(kit.env.writes.count == 2)
        #expect(kit.env.text == "second")
    }
}

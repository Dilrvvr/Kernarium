// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// A report that arrives while a SET is open is held until the answer (H9b). The release CLIP of a deferred NOTICE
/// that is held replaces it: it carries the text the notice only announced.
@MainActor
struct ClipboardHostHeldReleaseTests {
    private static let command = ClipboardKit.command
    private static let v = ClipboardKit.v

    /// The phone has newer text and Cmd-V sent a based SET that the guest has not yet read.
    private func openSet() -> ClipboardKit {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("typed on the phone")
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        kit.host.paste()
        #expect(kit.host.set != nil)
        return kit
    }

    private func deliverFromGuest(_ kit: ClipboardKit) {
        for frame in kit.guest.drain() { kit.host.received(frame) }
    }

    @Test func theReleaseOfAHeldDeferredNoticeWinsAndTheNewerAndroidTextReachesThePhone() {
        let kit = openSet()
        // Android copies, and locks before the report leaves: a deferred NOTICE.
        kit.guest.copy("newer on android")
        kit.guest.setEligibility(.locked)
        deliverFromGuest(kit)
        #expect(kit.host.held?.kind == .notice)
        // The unlock releases the same sequence.
        kit.guest.setEligibility(.eligible)
        deliverFromGuest(kit)
        #expect(kit.host.held?.kind == .clip, "the release was dropped as a duplicate of the notice")
        #expect(kit.host.held?.release == true)
        // The guest refuses the SET as older than its own copy.
        for frame in kit.env.drainSent() { kit.guest.receive(frame) }
        deliverFromGuest(kit)
        kit.rig.pump()
        kit.settle()
        #expect(kit.guest.refusals == [.newer])
        #expect(kit.env.text == "newer on android")
        #expect(kit.host.deferred == nil, "the notice's sequence was released")
    }

    @Test func aHeldDeferredNoticeOfALaterSequenceKeepsItsPlaceAgainstAnEarlierRelease() {
        let kit = openSet()
        let epoch = kit.guest.epoch
        let session = kit.guest.session
        kit.host.received(
            .notice(epoch: epoch, session: session, seq: 2, reason: .locked, clip: .text, flags: [.deferred]))
        kit.host.received(
            .clip(epoch: epoch, session: session, seq: 1, body: .init(plain: "older"), flags: [.release]))
        #expect(kit.host.held?.seq == 2)
        #expect(kit.host.held?.kind == .notice)
    }

    @Test func aReleaseDoesNotReplaceAHeldClipOfTheSameSequence() {
        let kit = openSet()
        let epoch = kit.guest.epoch
        let session = kit.guest.session
        kit.host.received(.clip(epoch: epoch, session: session, seq: 2, body: .init(plain: "first"), flags: []))
        kit.host.received(
            .clip(epoch: epoch, session: session, seq: 2, body: .init(plain: "again"), flags: [.release]))
        #expect(kit.host.held?.body?.plain == "first")
    }

    @Test func aReleaseDoesNotReplaceAHeldNoticeThatWasNotDeferred() {
        let kit = openSet()
        let epoch = kit.guest.epoch
        let session = kit.guest.session
        kit.host.received(.notice(epoch: epoch, session: session, seq: 2, reason: .notText, clip: .other))
        kit.host.received(
            .clip(epoch: epoch, session: session, seq: 2, body: .init(plain: "late"), flags: [.release]))
        #expect(kit.host.held?.kind == .notice)
    }

    @Test func aReleaseOfASequenceThatIsAlreadyAppliedStillGoesThroughH9r() {
        let kit = ClipboardKit()
        kit.guest.copy("held back")
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        #expect(kit.host.deferred == 1)
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        kit.settle()
        #expect(kit.env.text == "held back")
        #expect(kit.host.deferred == nil)
    }
}

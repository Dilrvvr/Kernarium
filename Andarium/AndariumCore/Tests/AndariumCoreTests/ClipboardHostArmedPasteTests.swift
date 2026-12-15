// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// A Cmd-V that the bridge armed belongs to the connection, the session and the eligibility it was armed in: the
/// paste callback that UIKit delivers after any of them ended finds nothing armed (K5x), and the person is told once.
@MainActor
struct ClipboardHostArmedPasteTests {
    private static let command = ClipboardKit.command
    private static let v = ClipboardKit.v

    /// Command and V are down and the callback has not come.
    private func arm(_ kit: ClipboardKit) {
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        #expect(kit.host.vArmed)
    }

    private func sets(_ kit: ClipboardKit) -> Int { kit.guest.setIDs.count }

    @Test func anArmedPasteDoesNotReachTheSessionThatCameAfterAConnectionLoss() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("typed before the loss")
        arm(kit)
        kit.host.linkLost()
        #expect(kit.env.failures == 1, "the paste that cannot happen is told once")
        #expect(!kit.host.vArmed)
        kit.guest.restartMonitor()
        kit.rig.connect()
        kit.env.copyElsewhere("typed after the reconnection")
        let reads = kit.env.contentReads
        kit.host.paste()
        kit.host.paste()
        kit.rig.pump()
        #expect(kit.env.contentReads == reads, "the late callback read nothing")
        #expect(sets(kit) == 0, "and the new session got nothing")
        #expect(kit.env.failures == 1)
        // The V is still taken: its release goes up the chain and is no V up for Android.
        #expect(kit.keyUp(Self.v) == true)
        _ = kit.keyUp(Self.command)
        #expect(kit.env.failures == 1)
        #expect(kit.held.isEmpty)
        // The next Cmd-V is a paste again.
        kit.cmdV()
        #expect(kit.guest.appliedSets.map(\.plain) == ["typed after the reconnection"])
    }

    @Test func anArmedPasteDoesNotReachTheSameSessionAfterAConnectionLoss() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("typed before the loss")
        arm(kit)
        kit.rig.guest.disconnect()
        kit.host.linkLost()
        kit.rig.connect()
        kit.env.copyElsewhere("changed meanwhile")
        let reads = kit.env.contentReads
        kit.host.paste()
        #expect(kit.env.contentReads == reads)
        #expect(sets(kit) == 0)
        #expect(kit.env.failures == 1)
    }

    @Test func anArmedPasteDoesNotSurviveTheGuestLosingItsEligibility() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("typed before the lock")
        arm(kit)
        kit.guest.setEligibility(.locked)
        kit.rig.pump()
        #expect(kit.env.failures == 1)
        #expect(!kit.host.vArmed)
        kit.guest.setEligibility(.eligible)
        kit.rig.pump()
        let reads = kit.env.contentReads
        kit.host.paste()
        kit.rig.pump()
        #expect(kit.env.contentReads == reads)
        #expect(sets(kit) == 0)
        #expect(kit.env.failures == 1)
        #expect(kit.keyUp(Self.v) == true)
    }

    @Test func anArmedPasteDoesNotSurviveTheStopOfTheGuest() {
        let kit = ClipboardKit()
        arm(kit)
        kit.host.guestDidStop()
        #expect(kit.env.failures == 1)
        #expect(!kit.host.vArmed)
        let reads = kit.env.contentReads
        kit.host.paste()
        #expect(kit.env.contentReads == reads)
    }

    @Test func aProtocolErrorEndsAnArmedPasteToo() {
        let kit = ClipboardKit()
        arm(kit)
        kit.host.protocolError()
        #expect(kit.env.failures == 1)
        #expect(!kit.host.vArmed)
    }

    @Test func aLiftOfTheKeysTellsOfAnArmedPasteOnceAndNotTwice() {
        let kit = ClipboardKit()
        arm(kit)
        kit.host.hardwareKeysReleased()
        #expect(kit.env.failures == 1)
        kit.host.willResignActive()
        #expect(kit.env.failures == 1)
    }

    @Test func aPasteThatTheConnectionSurvivedIsStillMade() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("typed on the phone")
        arm(kit)
        kit.host.paste()
        kit.rig.pump()
        kit.releaseCmdV()
        #expect(kit.guest.appliedSets.map(\.plain) == ["typed on the phone"])
        #expect(kit.env.failures == 0)
        #expect(kit.keys == ClipboardKit.controlV)
    }
}

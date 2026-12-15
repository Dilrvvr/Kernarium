// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// K7 types Control+V for Android. It never releases or doubles a modifier that the person holds: a modifier that
/// Android holds when the injection is due makes it unsafe, and the paste fails once (K8) instead.
@MainActor
struct ClipboardHostInjectionTests {
    private typealias Key = FakeClipboardEnvironment.Key
    private static let command = ClipboardKit.command
    private static let control = ClipboardKit.control
    private static let rightControl: UInt32 = 0xE4
    private static let shift = ClipboardKit.shift
    private static let v = ClipboardKit.v

    /// Android's clip is the phone's: Cmd-V injects at once (D1: the phone is not newer).
    private func equalClips() -> ClipboardKit {
        let kit = ClipboardKit()
        kit.androidCopies("same on both")
        kit.settle()
        #expect(kit.env.text == "same on both")
        return kit
    }

    private func controlCount(_ kit: ClipboardKit, pressed: Bool) -> Int {
        kit.keys.filter { $0.usage == Self.control && $0.pressed == pressed }.count
    }

    @Test func aPhysicalControlBetweenVAndThePasteCallbackIsNeitherDoubledNorReleased() {
        let kit = equalClips()
        kit.env.resetRecords()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        _ = kit.keyDown(Self.control)
        kit.host.paste()
        kit.rig.pump()
        #expect(kit.env.failures == 1, "the paste cannot be typed over a Control that Android holds")
        #expect(controlCount(kit, pressed: true) == 1, "the injection doubled the person's Control")
        #expect(controlCount(kit, pressed: false) == 0, "the injection released the person's Control")
        #expect(kit.held.contains(Self.control))
        // The person lets go: Android sees the one release then.
        _ = kit.keyUp(Self.control)
        #expect(controlCount(kit, pressed: false) == 1)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        #expect(kit.held.isEmpty)
        #expect(kit.env.failures == 1)
    }

    @Test func aPhysicalShiftOrRightControlMakesTheInjectionUnsafeToo() {
        for modifier in [Self.shift, Self.rightControl] {
            let kit = equalClips()
            kit.env.resetRecords()
            _ = kit.keyDown(Self.command)
            _ = kit.keyDown(Self.v)
            _ = kit.keyDown(modifier)
            kit.host.paste()
            #expect(kit.env.failures == 1)
            #expect(!kit.keys.contains(Key(usage: Self.v, pressed: true)), "Control+V was typed over a held modifier")
            _ = kit.keyUp(modifier)
            _ = kit.keyUp(Self.v)
            _ = kit.keyUp(Self.command)
            #expect(kit.held.isEmpty)
        }
    }

    @Test func aPasteWithNoModifierBetweenIsTypedAsBefore() {
        let kit = equalClips()
        kit.env.resetRecords()
        kit.cmdV()
        #expect(kit.keys == ClipboardKit.controlV)
        #expect(kit.env.failures == 0)
    }

    @Test func aControlThatTheQueueHoldsBehindTheGestureIsTheRightOrderAfterTheInjection() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("newer on the phone")
        kit.env.resetRecords()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        kit.host.paste()
        // The SET is out and nothing answers yet: the person's Control waits in the queue behind the gesture.
        _ = kit.keyDown(Self.control)
        #expect(kit.keys.isEmpty)
        kit.rig.pump()
        #expect(kit.env.failures == 0)
        #expect(kit.guest.appliedSets.map(\.plain) == ["newer on the phone"])
        let meta = Key(usage: Self.command, pressed: true)
        let control = Key(usage: Self.control, pressed: true)
        #expect(kit.keys == ClipboardKit.controlV + [meta, control], "the paste goes first, the person's keys after")
        _ = kit.keyUp(Self.control)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        #expect(kit.held.isEmpty)
    }

    @Test func aModifierDeliveredBeforeADelayedInjectionFailsItOnceAfterTheSet() {
        let kit = ClipboardKit()
        kit.env.copyElsewhere("newer on the phone")
        kit.env.resetRecords()
        _ = kit.keyDown(Self.command)
        _ = kit.keyDown(Self.v)
        _ = kit.keyDown(Self.shift)
        kit.host.paste()
        kit.rig.pump()
        #expect(kit.env.failures == 1)
        #expect(kit.guest.appliedSets.map(\.plain) == ["newer on the phone"], "the text still reached Android")
        #expect(!kit.keys.contains(Key(usage: Self.v, pressed: true)))
        _ = kit.keyUp(Self.shift)
        _ = kit.keyUp(Self.v)
        _ = kit.keyUp(Self.command)
        #expect(kit.held.isEmpty)
    }
}

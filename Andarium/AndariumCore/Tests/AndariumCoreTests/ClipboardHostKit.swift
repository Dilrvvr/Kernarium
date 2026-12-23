// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

extension ClipboardHost {
    /// The application's look at the pasteboard, and whether the offer is due by it.
    func pasteOfferDue() -> Bool {
        guard let fake = env as? FakeClipboardEnvironment else { return false }
        let found = fake.look()
        lookedAtPasteboard(count: found.count)
        return pasteOfferDue(count: found.count, hasStrings: found.hasStrings)
    }
}

/// What the clipboard host's tests share: a host that is Live, connected and
/// eligible, the keys of the Cmd-V chord, and the key list a paste leaves.
@MainActor
struct ClipboardKit {
    typealias Key = FakeClipboardEnvironment.Key

    static let command = ClipboardKeys.leftCommand
    static let rightCommand = ClipboardKeys.rightCommand
    static let control = ClipboardKeys.leftControl
    static let shift: UInt32 = 0xE1
    static let v = ClipboardKeys.v
    static let a: UInt32 = 0x04
    static let c: UInt32 = 0x06

    /// What K7 delivers.
    static let controlV = [
        Key(usage: control, pressed: true), Key(usage: v, pressed: true),
        Key(usage: v, pressed: false), Key(usage: control, pressed: false),
    ]

    let rig: ClipboardRig
    var env: FakeClipboardEnvironment { rig.env }
    var host: ClipboardHost { rig.host }
    var guest: FakeClipboardGuest { rig.guest }

    /// Booted, in front with Android's display focused, connected, echoed: phase Live.
    init(capability: Bool = true, receivesAndroidCopies: Bool = true, up: Bool = true) {
        rig = ClipboardRig(capability: capability, receivesAndroidCopies: receivesAndroidCopies)
        if up { rig.bringUp() }
    }

    /// A host and a guest that has no session yet: the handshake is the test's.
    static func unconnected(capability: Bool = true) -> ClipboardKit {
        let kit = ClipboardKit(capability: capability, up: false)
        kit.rig.boot()
        kit.rig.activate()
        return kit
    }

    func keyDown(_ usage: UInt32) -> Bool { host.hardwareKey(usage: usage, pressed: true) }
    func keyUp(_ usage: UInt32) -> Bool { host.hardwareKey(usage: usage, pressed: false) }

    /// Types one key: down and up.
    func type(_ usage: UInt32) {
        _ = keyDown(usage)
        _ = keyUp(usage)
    }

    /// `paste(_:)`, and the answer of the read it asks for.
    func paste() {
        host.paste()
        env.deliver()
    }

    /// The Cmd-V chord as UIKit delivers it, without the release: Command down,
    /// V down (passed up), then `paste(_:)`.
    func pressCmdV(pump: Bool = true) {
        _ = keyDown(Self.command)
        _ = keyDown(Self.v)
        paste()
        if pump { rig.pump() }
    }

    func releaseCmdV(pump: Bool = true) {
        _ = keyUp(Self.v)
        _ = keyUp(Self.command)
        if pump { rig.pump() }
    }

    func cmdV(pump: Bool = true) {
        pressCmdV(pump: pump)
        releaseCmdV(pump: pump)
    }

    /// The keys delivered to Android since the last reset.
    var keys: [Key] { env.keys }

    /// The usages Android holds, by the deliveries so far.
    var held: Set<UInt32> {
        var down = Set<UInt32>()
        for key in env.keys {
            if key.pressed { down.insert(key.usage) } else { down.remove(key.usage) }
        }
        return down
    }

    /// Android copies text and the host writes it to the pasteboard.
    func androidCopies(_ text: String, sensitive: Bool = false) {
        guest.copy(text, sensitive: sensitive)
        rig.pump()
    }

    /// Time passes with the spacing of the pasteboard writes elapsed.
    func settle(_ milliseconds: Int64 = 600) { rig.wait(milliseconds) }
}

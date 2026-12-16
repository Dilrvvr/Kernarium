// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Command-Return for the control that asks for a person's Face ID, between the hardware keyboard
/// and Android. While the control is up and can take a tap (`claims`), the Command key is held back
/// from Android until the next key says what it was for: a Return takes the chord (`use` is called,
/// and Android sees neither key), any other key sends Command first and then itself as before, and a
/// Command that comes up alone is a tap Android sees after all. With nothing claimed every key goes
/// straight to Android, in order, exactly as it came.
///
/// Every call is made on one thread. Keys are by usage on the HID Keyboard/Keypad page.
public final class FaceIDKeyChord {
    public static let returnUsage: UInt32 = 0x28
    private static let commands: Set<UInt32> = [0xE3, 0xE7]

    private let deliver: (UInt32, Bool) -> Void
    private let claims: () -> Bool
    private let use: () -> Void
    private var commandsDown: Set<UInt32> = []
    private var metaUsage: UInt32 = 0xE3
    /// Command is down and Android has not been told.
    private var held = false
    /// Android has Command down.
    private var metaSent = false
    private var chordFired = false
    private var keyUnder = false
    /// The Return of a chord, until it comes up: Android never saw it go down.
    private var returnTaken = false
    private var androidDown: Set<UInt32> = []

    /// `deliver` hands a key to Android and must not come back here; `claims` says whether the control can
    /// take a tap now; `use` is the tap.
    public init(
        deliver: @escaping (UInt32, Bool) -> Void, claims: @escaping () -> Bool, use: @escaping () -> Void
    ) {
        self.deliver = deliver
        self.claims = claims
        self.use = use
    }

    /// One key, in the order the keyboard reports them.
    public func key(usage: UInt32, pressed: Bool) {
        if Self.commands.contains(usage) {
            if pressed { commandDown(usage) } else { commandUp(usage) }
        } else {
            if pressed { keyDown(usage) } else { keyUp(usage) }
        }
    }

    /// The keys went elsewhere or were cancelled: no physical key is down, and none will come up on its own.
    public func keysReleased() {
        for usage in androidDown.sorted() { deliver(usage, false) }
        if metaSent { deliver(metaUsage, false) }
        androidDown = []
        commandsDown = []
        held = false
        metaSent = false
        chordFired = false
        keyUnder = false
        returnTaken = false
    }

    private func commandDown(_ usage: UInt32) {
        let first = commandsDown.isEmpty
        commandsDown.insert(usage)
        guard first else { return }
        metaUsage = usage
        chordFired = false
        keyUnder = false
        if claims() {
            held = true
        } else {
            deliver(usage, true)
            metaSent = true
        }
    }

    private func commandUp(_ usage: UInt32) {
        commandsDown.remove(usage)
        guard commandsDown.isEmpty else { return }
        if metaSent {
            deliver(metaUsage, false)
            metaSent = false
        } else if held, !chordFired, !keyUnder {
            // A lone tap of Command is Android's.
            deliver(metaUsage, true)
            deliver(metaUsage, false)
        }
        held = false
    }

    private func keyDown(_ usage: UInt32) {
        if usage == Self.returnUsage, held, !returnTaken {
            let live = claims()
            // A second Return under the same Command stays the control's, though it can take no more tap.
            if live || chordFired {
                returnTaken = true
                chordFired = true
                if live { use() }
                return
            }
        }
        if returnTaken, usage == Self.returnUsage { return }
        if held {
            deliver(metaUsage, true)
            metaSent = true
            held = false
        }
        if !commandsDown.isEmpty { keyUnder = true }
        deliver(usage, true)
        androidDown.insert(usage)
    }

    private func keyUp(_ usage: UInt32) {
        if usage == Self.returnUsage, returnTaken {
            returnTaken = false
            return
        }
        if androidDown.remove(usage) != nil { deliver(usage, false) }
    }
}

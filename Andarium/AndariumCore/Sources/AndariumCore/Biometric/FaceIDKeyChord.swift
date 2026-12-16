// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Command-Return for the control that asks for a person's Face ID, between the hardware keyboard
/// and Android. While the control is up and can take a tap (`claims`), a Command key that goes down
/// alone is held back from Android until the next key says what it was for: a Return takes the chord
/// (`use` is called, and Android sees neither key), any other key sends the Command keys first and
/// then itself as before, and a Command that comes up alone is a tap Android sees after all. With
/// nothing claimed every key goes straight to Android, in order, exactly as it came.
///
/// The chord is only for Command alone: where another modifier is down (Shift, Control or Option, in
/// either place) or Android already has a Command, the chord is Android's and the keys go straight on.
/// Each Command key is its own: Android sees every one that went down go up with the same usage.
///
/// Every call is made on one thread. Keys are by usage on the HID Keyboard/Keypad page.
public final class FaceIDKeyChord {
    public static let returnUsage: UInt32 = 0x28
    private static let commands: Set<UInt32> = [0xE3, 0xE7]
    /// Left and right Control, Shift and Option: the modifiers that take the chord away from the control.
    private static let otherModifiers: Set<UInt32> = [0xE0, 0xE1, 0xE2, 0xE4, 0xE5, 0xE6]

    private let deliver: (UInt32, Bool) -> Void
    private let claims: () -> Bool
    private let use: () -> Void
    /// Command keys that are down, and the other modifiers that are down.
    private var commandsDown: Set<UInt32> = []
    private var modifiersDown: Set<UInt32> = []
    /// Command keys that are down and Android has not been told, in the order they went down.
    private var heldBack: [UInt32] = []
    /// Command keys Android has down.
    private var commandsSent: Set<UInt32> = []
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
        for usage in commandsSent.sorted() { deliver(usage, false) }
        androidDown = []
        commandsSent = []
        commandsDown = []
        modifiersDown = []
        heldBack = []
        chordFired = false
        keyUnder = false
        returnTaken = false
    }

    private func commandDown(_ usage: UInt32) {
        guard commandsDown.insert(usage).inserted else { return }
        if commandsDown.count == 1 {
            chordFired = false
            keyUnder = false
        }
        // Held back only while Command is alone: no other modifier is down and Android has no Command.
        if claims(), modifiersDown.isEmpty, commandsSent.isEmpty {
            heldBack.append(usage)
        } else {
            deliver(usage, true)
            commandsSent.insert(usage)
        }
    }

    private func commandUp(_ usage: UInt32) {
        guard commandsDown.remove(usage) != nil else { return }
        if commandsSent.remove(usage) != nil {
            deliver(usage, false)
        } else if let index = heldBack.firstIndex(of: usage) {
            heldBack.remove(at: index)
            if !chordFired, !keyUnder {
                // A lone tap of this Command is Android's.
                deliver(usage, true)
                deliver(usage, false)
            }
        }
    }

    private func keyDown(_ usage: UInt32) {
        if usage == Self.returnUsage, !heldBack.isEmpty, !returnTaken {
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
        for command in heldBack {
            deliver(command, true)
            commandsSent.insert(command)
        }
        heldBack = []
        if !commandsDown.isEmpty { keyUnder = true }
        if Self.otherModifiers.contains(usage) { modifiersDown.insert(usage) }
        deliver(usage, true)
        androidDown.insert(usage)
    }

    private func keyUp(_ usage: UInt32) {
        modifiersDown.remove(usage)
        if usage == Self.returnUsage, returnTaken {
            returnTaken = false
            return
        }
        if androidDown.remove(usage) != nil { deliver(usage, false) }
    }
}

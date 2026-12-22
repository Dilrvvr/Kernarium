// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Command-Return between the hardware keyboard and Android, for the control that asks for a person's Face ID
/// (`FaceIDKeyChord`). The display takes every key it is given, so the control's own key shortcut never runs
/// while the display has the keyboard; this is the way the shortcut reaches the control. Anything that is not the
/// chord goes to Android as before, in order.
@MainActor
final class FaceIDKeyGate: GuestKeyGate {
    private let chord: FaceIDKeyChord

    /// `deliver` hands a key to Android and does not come back here; `claims` gives the showing of the control that
    /// can take a tap now, nil where there is none; `use` is the tap on the showing a chord named.
    init(
        deliver: @escaping (UInt32, Bool) -> Void, claims: @escaping () -> Int?, use: @escaping (Int) -> Void
    ) {
        chord = FaceIDKeyChord(deliver: deliver, claims: claims, use: use)
    }

    func gateKey(usage: UInt32, pressed: Bool) -> Bool {
        chord.key(usage: usage, pressed: pressed)
        // The display consumes the key: Android has it, or the control does.
        return false
    }

    func gateKeysReleased() { chord.keysReleased() }
    var gateClaimsPaste: Bool { false }
    func gatePaste() {}
    func gateResponderChanged(_ isFirstResponder: Bool) {}
}

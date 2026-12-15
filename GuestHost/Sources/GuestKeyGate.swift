// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What may stand between the hardware keyboard and the guest: the clipboard
/// bridge, which claims Cmd-V while it can answer it. With a gate, every key
/// of the keyboard goes to it in order, and the gate delivers to the guest
/// what Android is to see; without one the keys go straight to the sink.
@MainActor
protocol GuestKeyGate: AnyObject {
    /// One key, in the order the keyboard reports them. Answers whether the
    /// press or release goes on up the responder chain, which only the V of a
    /// Cmd-V the bridge claims does: UIKit then runs the key command, and
    /// Android sees no V.
    func gateKey(usage: UInt32, pressed: Bool) -> Bool
    /// UIKit cancelled the presses, the keys went elsewhere or the input went
    /// away: no physical key is down, and none will come up on its own.
    func gateKeysReleased()
    /// Whether Cmd-V is the bridge's now, which is when the key command exists.
    var gateClaimsPaste: Bool { get }
    /// The key command `paste(_:)` ran.
    func gatePaste()
    /// The display gained or lost the keyboard focus.
    func gateResponderChanged(_ isFirstResponder: Bool)
}

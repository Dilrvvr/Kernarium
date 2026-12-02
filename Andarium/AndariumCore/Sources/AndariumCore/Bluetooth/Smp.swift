// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The security manager channel: pairing is refused. Core Bluetooth has no
/// bonding API and iOS pairs on its own when an encrypted attribute is
/// accessed, so a pairing the guest starts has nothing to talk to. Every
/// pairing PDU of the guest but Pairing Failed is answered with Pairing Failed,
/// reason 0x05 (Pairing Not Supported), at most once for a link in
/// `BluetoothLimits.smpRefusalInterval`; Pairing Failed itself is not answered.
struct SmpRefusal {
    static let pairingFailed: UInt8 = 0x05
    static let pairingNotSupported: UInt8 = 0x05

    enum Outcome: Equatable {
        case refused([UInt8])
        /// The guest sent Pairing Failed: nothing to say.
        case ignored
        /// A refusal was sent less than the interval ago.
        case suppressed
    }

    private var lastRefusal: UInt64?

    mutating func answer(_ pdu: [UInt8], now: UInt64) -> Outcome {
        guard let code = pdu.first, code != SmpRefusal.pairingFailed else { return .ignored }
        if let last = lastRefusal, now >= last, now - last < BluetoothLimits.smpRefusalInterval { return .suppressed }
        lastRefusal = now
        return .refused([SmpRefusal.pairingFailed, SmpRefusal.pairingNotSupported])
    }
}

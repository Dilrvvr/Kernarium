// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

public typealias SlowStart = GuestHostCore.SlowStart

extension SlowStart {
    /// A Magisk update uses the ordinary wait with the plain wording.
    public var rootedUpdate: Bool { usesOrdinaryPatience }

    /// Whether a start of `kind` is long by its nature.
    public static func isLongByNature(_ kind: BootKind) -> Bool {
        kind == .firstStart || kind == .upgrade
    }

    /// A start of `kind` begins at `reading`: nothing has been said of it.
    /// `firstBootPending` says that the guest's first Android boot has not been
    /// seen to complete (`InstanceFiles.firstBootPending`): an ordinary start
    /// of such a guest is its first still, though the data disk exists. A
    /// Recovery start is not the boot that completes it. `rooted` says that the
    /// start boots the Magisk ramdisk: with an update (`.upgrade`) it has the
    /// ordinary patience.
    public mutating func begin(
        at reading: TimeInterval, kind: BootKind = .normal, firstBootPending: Bool = false, rooted: Bool = false
    ) {
        begin(
            at: reading, longByNature: Self.isLongByNature(kind) || (kind == .normal && firstBootPending),
            usesOrdinaryPatience: rooted && kind == .upgrade)
    }
}

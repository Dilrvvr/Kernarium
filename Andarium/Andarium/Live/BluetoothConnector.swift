// SPDX-License-Identifier: GPL-2.0-or-later

#if ANDARIUM_BLUETOOTH

import AndariumCore
import Foundation

/// The connection to the guest's Bluetooth HAL: vsock 5561, each attempt bounded at a second.
nonisolated struct BluetoothConnector: GuestStreamOpener {
    func openStream() throws -> Int32 {
        let descriptor = kernarium_runtime_loader_connect_vsock(
            BluetoothWire.port, UInt32(BluetoothLimits.connectAttemptBoundMilliseconds))
        guard descriptor >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: -descriptor) ?? .EIO) }
        return descriptor
    }
}

#endif

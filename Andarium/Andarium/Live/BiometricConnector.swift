// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// vsock 706, with the same bound on one attempt as the other private services'.
nonisolated struct BiometricConnector: GuestStreamOpener {
    func openStream() throws -> Int32 {
        let descriptor = kernarium_runtime_loader_connect_vsock(BiometricProtocol.port, 250)
        guard descriptor >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: -descriptor) ?? .EIO) }
        return descriptor
    }
}

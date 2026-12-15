// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Metal

enum GuestHostDeviceProbe {
    /// What the loader read of the application's signing and the system's
    /// measurements (`kernarium_runtime_loader_memory_entitlements`): not
    /// applicable in the Simulator and on a Mac.
    static func memoryEntitlements() -> MemoryEntitlements {
        let read = kernarium_runtime_loader_memory_entitlements()
        return MemoryEntitlements(
            increasedMemoryLimit: EntitlementStatus(code: read.increased_memory_limit),
            extendedVirtualAddressing: EntitlementStatus(code: read.extended_virtual_addressing))
    }

    /// The guest is drawn with Metal 4 (the A14 and later). The Simulator
    /// draws it with the CPU and has no Metal 4 device, so it always can.
    static func graphicsRequirement() -> GuestDeviceRequirement? {
        #if targetEnvironment(simulator)
        return nil
        #else
        return GuestDeviceRequirement(supportsMetal4: MTLCreateSystemDefaultDevice()?.supportsFamily(.metal4) ?? false)
        #endif
    }
}

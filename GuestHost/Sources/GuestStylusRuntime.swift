// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore
import UIKit

extension GuestStylusState {
    /// The state of the guest's stylus, whose samples go to the loaded runtime
    /// (`kernarium_runtime_loader_send_stylus`). The runtime has the stylus
    /// only when the run asked for it (`kernarium_runtime_boot.stylus`).
    static func forRuntime() -> GuestStylusState {
        GuestStylusState { sample in
            var flags: UInt32 = 0
            if sample.inRange { flags |= UInt32(KERNARIUM_RUNTIME_STYLUS_IN_RANGE) }
            if sample.contact { flags |= UInt32(KERNARIUM_RUNTIME_STYLUS_CONTACT) }
            if sample.eraser { flags |= UInt32(KERNARIUM_RUNTIME_STYLUS_ERASER) }
            if sample.button { flags |= UInt32(KERNARIUM_RUNTIME_STYLUS_BUTTON) }
            if sample.noForce { flags |= UInt32(KERNARIUM_RUNTIME_STYLUS_NO_FORCE) }
            var report = kernarium_runtime_stylus_sample(
                struct_size: UInt32(MemoryLayout<kernarium_runtime_stylus_sample>.size), flags: flags,
                x: sample.x, y: sample.y, force: sample.force, altitude: sample.altitude,
                azimuth_x: sample.azimuthX, azimuth_y: sample.azimuthY, distance: sample.distance)
            kernarium_runtime_loader_send_stylus(&report)
        }
    }
}

extension GuestApplicationHost {
    /// Whether this process's guest has a stylus device from boot: an iPad
    /// itself, never the iPad app on a Mac or on a Vision Pro. Both applications
    /// ask this and nothing else (the raw interface idiom is the iPad's on all
    /// three).
    @MainActor static var systemHasStylusDevice: Bool {
        hasStylusDevice(
            isPad: UIDevice.current.userInterfaceIdiom == .pad,
            isiOSAppOnMac: ProcessInfo.processInfo.isiOSAppOnMac,
            isiOSAppOnVision: isiOSAppOnVision(answer: systemVisionAnswer, machine: hardwareMachine()))
    }
}

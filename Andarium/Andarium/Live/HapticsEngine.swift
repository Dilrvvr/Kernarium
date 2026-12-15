// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import CoreHaptics
import Foundation

/// The connection to the guest's vibrator HAL: vsock 5557, with the same
/// bound on one attempt as motion's.
nonisolated struct HapticsConnector: GuestStreamOpener {
    func openStream() throws -> Int32 {
        let descriptor = kernarium_runtime_loader_connect_vsock(HapticsProtocol.port, 250)
        guard descriptor >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: -descriptor) ?? .EIO) }
        return descriptor
    }
}

/// Whether this device has haptics for the guest to play: a Taptic Engine.
/// Every iPhone that Andarium supports has one; an iPad, the Simulator and a
/// Mac do not, and there the guest finds no vibrator and nothing is created.
nonisolated enum DeviceHaptics {
    static var isAvailable: Bool { CHHapticEngine.capabilitiesForHardware().supportsHaptics }
}

/// The device's own engine, which only target 0 plays on. It plays haptics
/// only and is not bound to the runtime's audio session, which belongs to the
/// guest's audio: an engine bound to that one would follow its category,
/// interrupt other applications' music or be interrupted with the guest's
/// sound. With auto shutdown on, the hardware idles between taps.
nonisolated struct DeviceHapticEngines: HapticEngineSource {
    func engine(for target: HapticTarget) throws -> CHHapticEngine {
        guard target == .device else { throw CHHapticError(.notSupported) }
        let engine = try CHHapticEngine()
        engine.playsHapticsOnly = true
        engine.isAutoShutdownEnabled = true
        return engine
    }
}

extension CoreHapticsPlayer {
    convenience init(source: any HapticEngineSource = DeviceHapticEngines()) {
        self.init(source: source, log: { HapticsDiagnostics.note($0) })
    }
}

/// What the haptics say about themselves, in the development builds only.
nonisolated enum HapticsDiagnostics {
    static func note(_ text: @autoclosure () -> String) {
        print("Andarium: \(text())")
    }
}

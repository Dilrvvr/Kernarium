// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The built-in controller of a SteamOS handheld: Valve's USB device
/// 28de:12f0, which the guest's hid-generic binds, so that only a program that
/// reads its hidraw node sees it, as Steam does. The buttons, the state report
/// and the commands are those of Valve's handheld controller as the Linux
/// kernel's drivers/hid/hid-steam.c (GPL-2.0-or-later) reads and writes them;
/// that driver is not the one that binds it. The identity and the descriptor
/// are the device's as InputPlumber records them.
///
/// **State report** (64 bytes, no report ID): 0..3 are 01 00 09 40, 4..7 a
/// sequence number that each report increases, little endian, 8..14 the
/// buttons, 44 and 46 the triggers (0 through 32767) and 48..55 the two
/// sticks (x then y, little endian and signed, y up positive).
///
/// **Commands** are feature reports: report ID 0, the command, the length of
/// its payload and the payload. The rumble command plays the two motors; the
/// others, the settings among them, are taken and change nothing, as the
/// device takes a command it has no output for.
public struct SteamHandheldProfile: GamepadProfile {
    public init() {}

    public var family: GamepadFamily { .steamHandheld }

    static let reportSize = 64

    /// A vendor page, one 64-byte input and one 64-byte feature report,
    /// neither with a report ID.
    static let descriptor: [UInt8] = [
        0x06, 0xff, 0xff,  // usage page 0xffff, vendor defined
        0x09, 0x01,  // usage 1
        0xa1, 0x01,  // application collection
        0x09, 0x02, 0x09, 0x03,  // usages 2 and 3
        0x15, 0x00, 0x26, 0xff, 0x00,  // 0 through 255
        0x75, 0x08, 0x95, 0x40,  // 64 bytes
        0x81, 0x02,  // input
        0x09, 0x06, 0x09, 0x07,  // usages 6 and 7
        0x15, 0x00, 0x26, 0xff, 0x00,
        0x75, 0x08, 0x95, 0x40,
        0xb1, 0x02,  // feature
        0xc0,  // end of the collection
    ]

    /// Byte and bit of each button in the state report.
    static let buttonBits: [(button: GamepadButtons, byte: Int, mask: UInt8)] = [
        (.rightTrigger, 8, 0x01), (.leftTrigger, 8, 0x02), (.rightShoulder, 8, 0x04), (.leftShoulder, 8, 0x08),
        (.north, 8, 0x10), (.east, 8, 0x20), (.west, 8, 0x40), (.south, 8, 0x80),
        (.select, 9, 0x10), (.mode, 9, 0x20), (.start, 9, 0x40),
        (.leftThumbstick, 10, 0x40), (.rightThumbstick, 11, 0x04),
        (.quickAccess, 14, 0x04),
    ]

    /// The direction pad's bits, in byte 9. Opposite directions cancel.
    static let directionBits: [(direction: GamepadDirections, opposite: GamepadDirections, mask: UInt8)] = [
        (.up, .down, 0x01), (.right, .left, 0x02), (.left, .right, 0x04), (.down, .up, 0x08),
    ]

    /// The command that sets the two motors' speeds (hid-steam.c,
    /// `ID_TRIGGER_RUMBLE_CMD`), and the bytes of its payload: type,
    /// intensity, left speed, right speed, left gain, right gain.
    static let rumbleCommand: UInt8 = 0xeb
    static let rumblePayload = 9

    public func create(slot: Int) -> GamepadCreate {
        // The bus is USB; the version is the device's own.
        GamepadCreate(
            slot: slot, bus: 3, vendor: 0x28de, product: 0x12f0, version: 0x1000, name: "Steam Controller",
            uniq: "kernarium-gamepad-\(slot)", descriptor: Self.descriptor)
    }

    /// Steam asks for none.
    public func featureReport(number: UInt8, slot: Int) -> [UInt8]? { nil }

    public func makeEncoder() -> any GamepadReportEncoder { SteamHandheldEncoder() }

    /// The descriptor has no output report.
    public func decodeOutput(_ report: [UInt8]) -> GamepadOutputEffects { GamepadOutputEffects() }

    public func setReport(type: UInt8, number: UInt8, data: [UInt8]) -> GamepadOutputEffects? {
        // Report ID 0, the command, the payload's length and the payload.
        guard type == GamepadReportType.feature, number == 0, data.count >= 3, data.count <= 1 + Self.reportSize,
            data[0] == 0, Int(data[2]) <= data.count - 3
        else { return nil }
        guard data[1] == Self.rumbleCommand else { return GamepadOutputEffects() }
        guard Int(data[2]) >= Self.rumblePayload else { return nil }
        let left = UInt16(data[6]) | UInt16(data[7]) << 8
        let right = UInt16(data[8]) | UInt16(data[9]) << 8
        return GamepadOutputEffects(rumble: .init(strong: Float(left) / 65535, weak: Float(right) / 65535))
    }

    static func report(for state: GamepadState, sequence: UInt32) -> [UInt8] {
        var report = [UInt8](repeating: 0, count: reportSize)
        report[0] = 0x01
        report[2] = 0x09  // the state of the handheld's controller
        report[3] = 0x40
        for shift in 0..<4 { report[4 + shift] = UInt8(truncatingIfNeeded: sequence >> (8 * shift)) }
        for (button, byte, mask) in buttonBits where state.buttons.contains(button) { report[byte] |= mask }
        for (direction, opposite, mask) in directionBits
        where state.directions.contains(direction) && !state.directions.contains(opposite) {
            report[9] |= mask
        }
        write(UInt16((state.leftTrigger * 32767).rounded()), to: &report, at: 44)
        write(UInt16((state.rightTrigger * 32767).rounded()), to: &report, at: 46)
        for (axis, value) in [state.leftStick.x, state.leftStick.y, state.rightStick.x, state.rightStick.y].enumerated()
        {
            write(UInt16(bitPattern: Int16((value * 32767).rounded())), to: &report, at: 48 + 2 * axis)
        }
        return report
    }

    private static func write(_ value: UInt16, to report: inout [UInt8], at offset: Int) {
        report[offset] = UInt8(truncatingIfNeeded: value)
        report[offset + 1] = UInt8(truncatingIfNeeded: value >> 8)
    }
}

struct SteamHandheldEncoder: GamepadReportEncoder {
    private var sequence: UInt32 = 0

    mutating func reports(for state: GamepadState, after previous: GamepadState?) -> [[UInt8]] {
        sequence &+= 1
        return [SteamHandheldProfile.report(for: state, sequence: sequence)]
    }
}

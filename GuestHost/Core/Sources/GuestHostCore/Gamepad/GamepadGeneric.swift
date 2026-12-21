// SPDX-License-Identifier: GPL-2.0-or-later

// The profiles of a plain HID gamepad and of the Xbox Wireless Controller.
//
// The Xbox profile's force feedback report is transcribed from the Linux
// kernel's drivers/hid/hid-microsoft.c (SPDX GPL-2.0-or-later), the driver
// that the guest binds to that device: the report's ID, size and field offsets
// are the ones the driver writes. This file keeps the driver's licence
// identifier for that reason.

import Foundation

/// The report of a plain HID gamepad (report 1) and the descriptor that
/// declares it, built from one list of fields so that the two cannot drift
/// apart. The guest's hid-generic turns the descriptor into an input device,
/// and Android's stock `Generic.kl` maps its codes, so the usages are chosen
/// for those codes. Only the elements the controller has are listed, which
/// makes Android's answer to "has this key" true. Every field is whole bytes:
///
/// - a stick axis: 16 bits, 0 through 65535, centered at 32768, y down;
/// - a trigger: 10 bits, 0 through 1023, in 16 bits (Brake is the left
///   trigger, Accelerator the right one);
/// - the hat switch: 4 bits, 0 for neutral and 1 through 8 clockwise from up,
///   in 8 bits;
/// - the buttons: one bit each in the order of `buttonUsages`, padded to whole
///   bytes.
struct GamepadGenericLayout: Equatable, Sendable {
    enum Field: Equatable, Sendable {
        case leftX, leftY, rightX, rightY
        case leftTrigger, rightTrigger
        case hat
        case buttons([GamepadButtons])
    }

    /// The button page's usage of each button. A usage becomes the evdev code
    /// `BTN_GAMEPAD + usage - 1`, and `Generic.kl` names the codes: A, B, X, Y,
    /// L1, R1, L2, R2, Select, Start, Mode, Thumb L, Thumb R. Usages 3 and 6
    /// stay empty, as on an Xbox controller, so that X and Y are the codes Android
    /// calls BUTTON_X and BUTTON_Y.
    static let buttonUsages: [(button: GamepadButtons, usage: Int)] = [
        (.south, 1), (.east, 2), (.west, 4), (.north, 5), (.leftShoulder, 7), (.rightShoulder, 8),
        (.leftTrigger, 9), (.rightTrigger, 10), (.select, 11), (.start, 12), (.mode, 13),
        (.leftThumbstick, 14), (.rightThumbstick, 15),
    ]

    /// The report ID of the report the layout describes.
    static let reportID: UInt8 = 1

    let fields: [Field]

    init(elements: GamepadElements) {
        var fields = [Field]()
        if elements.leftStick { fields += [.leftX, .leftY] }
        if elements.rightStick { fields += [.rightX, .rightY] }
        if elements.triggers { fields += [.leftTrigger, .rightTrigger] }
        if elements.directionPad { fields.append(.hat) }
        let present = Self.buttonUsages.map(\.button).filter { elements.buttons.contains($0) }
        if !present.isEmpty { fields.append(.buttons(present)) }
        self.fields = fields
    }

    /// The report's size in bytes, with its ID.
    var reportSize: Int {
        1 + fields.reduce(0) { total, field in
            switch field {
            case .leftX, .leftY, .rightX, .rightY, .leftTrigger, .rightTrigger: total + 2
            case .hat: total + 1
            case .buttons(let buttons): total + (buttons.count + 7) / 8
            }
        }
    }

    /// The descriptor of report 1.
    func descriptor() -> [UInt8] {
        var d = HIDDescriptor()
        d.usagePage(0x01)
        d.usage(0x05)
        d.beginApplication()
        d.reportID(Int(Self.reportID))
        for field in fields {
            switch field {
            case .leftX: axis(&d, usage: 0x30)
            case .leftY: axis(&d, usage: 0x31)
            case .rightX: axis(&d, usage: 0x32)
            case .rightY: axis(&d, usage: 0x35)
            case .leftTrigger: trigger(&d, usage: 0xc5)
            case .rightTrigger: trigger(&d, usage: 0xc4)
            case .hat:
                d.usagePage(0x01)
                d.usage(0x39)
                d.logicalMinimum(1)
                d.logicalMaximum(8)
                d.physicalMinimum(0)
                d.physicalMaximum(315)
                d.unit(0x14)
                d.reportSize(4)
                d.reportCount(1)
                d.input([.value, .nullState])
                d.unit(0)
                d.paddingInput(bits: 4)
            case .buttons(let buttons):
                d.usagePage(0x09)
                for button in buttons { d.usage(Self.usage(of: button)) }
                d.logicalMinimum(0)
                d.logicalMaximum(1)
                d.reportSize(1)
                d.reportCount(buttons.count)
                d.input(.value)
                d.paddingInput(bits: (8 - buttons.count % 8) % 8)
            }
        }
        d.endCollection()
        return d.bytes
    }

    private func axis(_ d: inout HIDDescriptor, usage: Int) {
        d.usagePage(0x01)
        d.usage(usage)
        d.logicalMinimum(0)
        d.logicalMaximum(65535)
        d.reportSize(16)
        d.reportCount(1)
        d.input(.value)
    }

    private func trigger(_ d: inout HIDDescriptor, usage: Int) {
        d.usagePage(0x02)
        d.usage(usage)
        d.logicalMinimum(0)
        d.logicalMaximum(1023)
        d.reportSize(10)
        d.reportCount(1)
        d.input(.value)
        d.paddingInput(bits: 6)
    }

    private static func usage(of button: GamepadButtons) -> Int {
        buttonUsages.first { $0.button == button }!.usage
    }

    /// The report for `state`, with its ID.
    func report(for state: GamepadState) -> [UInt8] {
        var report = [UInt8]()
        report.reserveCapacity(reportSize)
        report.append(Self.reportID)
        for field in fields {
            switch field {
            case .leftX: append(axis: state.leftStick.x, to: &report)
            case .leftY: append(axis: -state.leftStick.y, to: &report)
            case .rightX: append(axis: state.rightStick.x, to: &report)
            case .rightY: append(axis: -state.rightStick.y, to: &report)
            case .leftTrigger: append(trigger: state.leftTrigger, to: &report)
            case .rightTrigger: append(trigger: state.rightTrigger, to: &report)
            case .hat: report.append(state.directions.hat)
            case .buttons(let buttons):
                var bytes = [UInt8](repeating: 0, count: (buttons.count + 7) / 8)
                for (index, button) in buttons.enumerated() where state.buttons.contains(button) {
                    bytes[index / 8] |= 1 << UInt8(index % 8)
                }
                report.append(contentsOf: bytes)
            }
        }
        return report
    }

    private func append(axis value: Float, to report: inout [UInt8]) {
        let scaled = UInt16(((value + 1) / 2 * 65535).rounded())
        report.append(UInt8(scaled & 0xff))
        report.append(UInt8(scaled >> 8))
    }

    private func append(trigger value: Float, to report: inout [UInt8]) {
        let scaled = UInt16((value * 1023).rounded())
        report.append(UInt8(scaled & 0xff))
        report.append(UInt8(scaled >> 8))
    }
}

/// The input report of a plain HID gamepad.
struct GamepadGenericEncoder: GamepadReportEncoder {
    var layout: GamepadGenericLayout

    mutating func reports(for state: GamepadState, after previous: GamepadState?) -> [[UInt8]] {
        [layout.report(for: state)]
    }
}

/// The Bluetooth Xbox Wireless Controller (Model 1914, `045e:0b13`) HID report
/// descriptor and 17-byte input report (ID 1), plus force feedback output
/// report (ID 3).
///
/// The descriptor is built from the documented HID layout rather than copied
/// as raw bytes:
///
/// - sticks `0x01:0x30`, `0x31`, `0x32`, `0x35`: 16 bits each, 0 through
///   65535, centered at 32768, y down (bytes 1...8);
/// - triggers `0x02:0xc5` (Brake) and `0x02:0xc4` (Accelerator): 10 bits,
///   0 through 1023, padded to 16 bits each (bytes 9...12);
/// - hat `0x01:0x39`: 4 bits, 1 through 8 clockwise from up (0 neutral),
///   padded to 8 bits (byte 13);
/// - buttons `0x09:0x01...0x0f`: 15 contiguous 1-bit slots plus 1 padding bit
///   (bytes 14...15). Usages 3 and 6 stay 0. Usages 9 and 10 carry the digital
///   left/right trigger buttons for Android's `Generic.kl` (`BTN_TL2` /
///   `BTN_TR2`); SDL's `button_map_15` and 17-byte Bluetooth fallback both
///   ignore them;
/// - Share/Record `0x0c:0xb2`: 1 bit plus 7 padding bits in byte 16;
/// - output report 3 (PID `0x0f:0x21`): 9 bytes matching `hid-microsoft.c`'s
///   `xb1s_ff_report`.
///
/// Keeping all 15 button slots contiguous lets SDL3's Xbox One HIDAPI driver
/// accept the descriptor (`button_count == 15`) and lets both its descriptor
/// parser (`button_map_15`) and its 17-byte Bluetooth fallback
/// (`HandleButtons`) read every button, including Guide (`byte 15 & 0x10`)
/// and Share (`byte 16 & 0x01`).
struct XboxBluetoothLayout: Equatable, Sendable {
    static let inputReportID: UInt8 = 1
    static let outputReportID: UInt8 = 3
    static let reportSize = 17

    /// Zero-based bit index inside the 15-bit Button Page field (bytes 14...15).
    static let buttonBits: [(button: GamepadButtons, bit: Int)] = [
        (.south, 0),  // usage 1:  byte 14 0x01 (A)
        (.east, 1),  // usage 2:  byte 14 0x02 (B)
        (.west, 3),  // usage 4:  byte 14 0x08 (X)
        (.north, 4),  // usage 5:  byte 14 0x10 (Y)
        (.leftShoulder, 6),  // usage 7:  byte 14 0x40 (LB)
        (.rightShoulder, 7),  // usage 8:  byte 14 0x80 (RB)
        (.leftTrigger, 8),  // usage 9:  byte 15 0x01 (LT digital; Android BTN_TL2)
        (.rightTrigger, 9),  // usage 10: byte 15 0x02 (RT digital; Android BTN_TR2)
        (.select, 10),  // usage 11: byte 15 0x04 (View / Back)
        (.start, 11),  // usage 12: byte 15 0x08 (Menu / Start)
        (.mode, 12),  // usage 13: byte 15 0x10 (Guide / Xbox)
        (.leftThumbstick, 13),  // usage 14: byte 15 0x20 (L3)
        (.rightThumbstick, 14),  // usage 15: byte 15 0x40 (R3)
    ]

    static func descriptor() -> [UInt8] {
        var d = HIDDescriptor()
        d.usagePage(0x01)
        d.usage(0x05)
        d.beginApplication()
        d.reportID(Int(inputReportID))

        // Left stick (X, Y)
        d.usage(0x01)
        d.beginPhysical()
        d.usage(0x30)
        d.usage(0x31)
        d.logicalMinimum(0)
        d.logicalMaximum(65535)
        d.reportCount(2)
        d.reportSize(16)
        d.input(.value)
        d.endCollection()

        // Right stick (Z, Rz)
        d.usage(0x01)
        d.beginPhysical()
        d.usage(0x32)
        d.usage(0x35)
        d.logicalMinimum(0)
        d.logicalMaximum(65535)
        d.reportCount(2)
        d.reportSize(16)
        d.input(.value)
        d.endCollection()

        // Triggers: Brake (left) and Accelerator (right), 10 bits in 16 bits.
        for usage in [0xc5, 0xc4] {
            d.usagePage(0x02)
            d.usage(usage)
            d.logicalMinimum(0)
            d.logicalMaximum(1023)
            d.reportCount(1)
            d.reportSize(10)
            d.input(.value)
            d.logicalMinimum(0)
            d.logicalMaximum(0)
            d.paddingInput(bits: 6)
        }

        // Hat switch (1...8 clockwise from up, 0 neutral / null state).
        d.usagePage(0x01)
        d.usage(0x39)
        d.logicalMinimum(1)
        d.logicalMaximum(8)
        d.physicalMinimum(0)
        d.physicalMaximum(315)
        d.unit(0x14)
        d.reportSize(4)
        d.reportCount(1)
        d.input([.value, .nullState])
        d.logicalMinimum(0)
        d.logicalMaximum(0)
        d.physicalMinimum(0)
        d.physicalMaximum(0)
        d.unit(0)
        d.paddingInput(bits: 4)

        // 15 contiguous button slots (usages 1...15) + 1 padding bit.
        d.usagePage(0x09)
        d.usageRange(1, 15)
        d.logicalMinimum(0)
        d.logicalMaximum(1)
        d.reportSize(1)
        d.reportCount(15)
        d.input(.value)
        d.logicalMinimum(0)
        d.logicalMaximum(0)
        d.paddingInput(bits: 1)

        // Share / Record button (Consumer Record, 0x0c:0x00b2) + 7 padding bits.
        d.usagePage(0x0c)
        d.usage(0xb2)
        d.logicalMinimum(0)
        d.logicalMaximum(1)
        d.reportCount(1)
        d.reportSize(1)
        d.input(.value)
        d.logicalMinimum(0)
        d.logicalMaximum(0)
        d.paddingInput(bits: 7)

        // Output report 3: force feedback (hid-microsoft.c xb1s_ff_report).
        d.usagePage(0x0f)
        d.usage(0x21)
        d.reportID(Int(outputReportID))
        d.beginLogical()
        d.usage(0x97)
        d.logicalMinimum(0)
        d.logicalMaximum(1)
        d.reportSize(4)
        d.reportCount(1)
        d.output(.value)
        d.logicalMinimum(0)
        d.logicalMaximum(0)
        d.paddingOutput(bits: 4)
        d.usage(0x70)
        d.logicalMinimum(0)
        d.logicalMaximum(100)
        d.reportSize(8)
        d.reportCount(4)
        d.output(.value)
        d.usage(0x50)
        d.unit(0x1001)
        d.unitExponent(0x0e)
        d.logicalMinimum(0)
        d.logicalMaximum(255)
        d.reportSize(8)
        d.reportCount(1)
        d.output(.value)
        d.usage(0xa7)
        d.logicalMinimum(0)
        d.logicalMaximum(255)
        d.reportSize(8)
        d.reportCount(1)
        d.output(.value)
        d.unit(0)
        d.unitExponent(0)
        d.usage(0x7c)
        d.logicalMinimum(0)
        d.logicalMaximum(255)
        d.reportSize(8)
        d.reportCount(1)
        d.output(.value)
        d.endCollection()

        d.endCollection()
        return d.bytes
    }

    static func report(for state: GamepadState) -> [UInt8] {
        var report = [UInt8](repeating: 0, count: reportSize)
        report[0] = inputReportID
        writeAxis(state.leftStick.x, to: &report, at: 1)
        writeAxis(-state.leftStick.y, to: &report, at: 3)
        writeAxis(state.rightStick.x, to: &report, at: 5)
        writeAxis(-state.rightStick.y, to: &report, at: 7)
        writeTrigger(state.leftTrigger, to: &report, at: 9)
        writeTrigger(state.rightTrigger, to: &report, at: 11)
        report[13] = state.directions.hat
        for (button, bit) in buttonBits where state.buttons.contains(button) {
            report[14 + bit / 8] |= 1 << UInt8(bit % 8)
        }
        if state.buttons.contains(.record) {
            report[16] = 0x01
        }
        return report
    }

    private static func writeAxis(_ value: Float, to report: inout [UInt8], at offset: Int) {
        let scaled = UInt16(((value + 1) / 2 * 65535).rounded())
        report[offset] = UInt8(scaled & 0xff)
        report[offset + 1] = UInt8(scaled >> 8)
    }

    private static func writeTrigger(_ value: Float, to report: inout [UInt8], at offset: Int) {
        let scaled = UInt16((value * 1023).rounded())
        report[offset] = UInt8(scaled & 0xff)
        report[offset + 1] = UInt8(scaled >> 8)
    }
}

struct XboxBluetoothEncoder: GamepadReportEncoder {
    mutating func reports(for state: GamepadState, after previous: GamepadState?) -> [[UInt8]] {
        [XboxBluetoothLayout.report(for: state)]
    }
}

/// Any controller with a gamepad profile that is not a PlayStation or Xbox
/// one: a USB HID gamepad with no vendor or product, which the guest's
/// hid-generic binds and Android maps with `Generic.kl`. Its guest name is
/// the controller's own.
public struct GenericProfile: GamepadProfile {
    public let name: String
    public let elements: GamepadElements

    public init(name: String, elements: GamepadElements) {
        self.name = name
        self.elements = elements
    }

    public var family: GamepadFamily { .generic }

    private var layout: GamepadGenericLayout { GamepadGenericLayout(elements: elements) }

    public func create(slot: Int) -> GamepadCreate {
        GamepadCreate(
            slot: slot, bus: 3, vendor: 0, product: 0, version: 0, name: GamepadNames.deviceName(name),
            uniq: "kernarium-gamepad-\(slot)", descriptor: layout.descriptor())
    }

    public func featureReport(number: UInt8, slot: Int) -> [UInt8]? { nil }

    public func makeEncoder() -> any GamepadReportEncoder {
        GamepadGenericEncoder(layout: layout)
    }

    public func decodeOutput(_ report: [UInt8]) -> GamepadOutputEffects { GamepadOutputEffects() }
}

/// An Xbox Wireless Controller (Model 1914) on Bluetooth, which the guest's
/// hid-microsoft binds: it adds force feedback to what hid-input maps from
/// the descriptor, so Android sees the stock mapping (with Share as Record)
/// and SDL/Steam's raw hidraw Xbox One HIDAPI driver sees the real 17-byte
/// report with 15 contiguous button bits, Guide at byte 15 `0x10`, and Share
/// at byte 16 `0x01`.
///
/// The force feedback report is transcribed from the Linux kernel's
/// drivers/hid/hid-microsoft.c (GPL-2.0-or-later), whose driver sends it: one
/// output report, ID 3, of 9 bytes, `enable` (bit 0 weak, bit 1 strong), four
/// magnitudes (the two triggers' motors, then strong, then weak, each 0
/// through 100), a duration, a start delay and a loop count.
public struct XboxProfile: GamepadProfile {
    public init() {}

    public var family: GamepadFamily { .xbox }

    public func create(slot: Int) -> GamepadCreate {
        // The Bluetooth bus and the product hid-microsoft lists. The uniq is
        // text that is no Bluetooth address, so that Android never looks the
        // device up in a Bluetooth stack the image does not have.
        GamepadCreate(
            slot: slot, bus: 5, vendor: 0x045e, product: 0x0b13, version: 0x0100, name: "Xbox Wireless Controller",
            uniq: "kernarium-gamepad-\(slot)", descriptor: XboxBluetoothLayout.descriptor())
    }

    public func featureReport(number: UInt8, slot: Int) -> [UInt8]? { nil }

    public func makeEncoder() -> any GamepadReportEncoder {
        XboxBluetoothEncoder()
    }

    public func decodeOutput(_ report: [UInt8]) -> GamepadOutputEffects {
        guard report.count >= 6, report[0] == 3 else { return GamepadOutputEffects() }
        let enable = report[1]
        let strong = enable & 0x02 != 0 ? Float(min(report[4], 100)) / 100 : 0
        let weak = enable & 0x01 != 0 ? Float(min(report[5], 100)) / 100 : 0
        return GamepadOutputEffects(rumble: .init(strong: strong, weak: weak))
    }
}

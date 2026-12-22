// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import GuestHostCore

/// The built-in controller of a SteamOS handheld: the device, its state report
/// and the commands set on it. The bytes and bits are those the Linux kernel's
/// hid-steam.c reads and writes, written out here on purpose and not shared
/// with the code under test.
struct GamepadSteamHandheldTests {
    private let profile = SteamHandheldProfile()

    private func report(_ state: GamepadState) -> [UInt8] {
        var encoder = profile.makeEncoder()
        return encoder.reports(for: state, after: nil)[0]
    }

    /// Bytes 8..63 of a report, the part that carries the controls, with the
    /// bytes that are not zero as `offset: value`.
    private func controls(_ state: GamepadState) -> [Int: UInt8] {
        let bytes = report(state)
        return Dictionary(uniqueKeysWithValues: (8..<bytes.count).filter { bytes[$0] != 0 }.map { ($0, bytes[$0]) })
    }

    // MARK: Identity

    @Test func theDeviceIsValvesHandheldOnUsbAndTheSameInASlotEveryTime() {
        let create = profile.create(slot: 3)
        #expect(create.slot == 3)
        #expect(create.bus == 3)
        #expect(create.vendor == 0x28de)
        #expect(create.product == 0x12f0)
        #expect(create.version == 0x1000)
        #expect(create.name == "Steam Controller")
        #expect(create.uniq == "kernarium-gamepad-3")
        #expect(profile.create(slot: 3) == create)
        #expect(profile.family == .steamHandheld)
        #expect(
            GamepadProfiles.profile(family: .steamHandheld, name: "x", elements: .extended).create(slot: 0)
                == profile.create(slot: 0))
    }

    @Test func theDescriptorIsTheVendorOneOfTheDevice() throws {
        let descriptor = profile.create(slot: 0).descriptor
        #expect(
            descriptor == [
                0x06, 0xff, 0xff, 0x09, 0x01, 0xa1, 0x01, 0x09, 0x02, 0x09, 0x03, 0x15, 0x00, 0x26, 0xff, 0x00,
                0x75, 0x08, 0x95, 0x40, 0x81, 0x02, 0x09, 0x06, 0x09, 0x07, 0x15, 0x00, 0x26, 0xff, 0x00, 0x75,
                0x08, 0x95, 0x40, 0xb1, 0x02, 0xc0,
            ])
        let model = try HIDDescriptorModel(descriptor)
        #expect(model.collections == 1)
        #expect(model.fields.allSatisfy { $0.usagePage == 0xffff && $0.reportID == 0 })
        // The parser counts an ID byte, which a report without IDs has not.
        #expect(model.reportSize(.input, id: 0) == 1 + 64)
        #expect(model.reportSize(.feature, id: 0) == 1 + 64)
        #expect(model.reportSize(.output, id: 0) == nil)
    }

    // MARK: The state report

    @Test func aNeutralReportIsTheHeaderAndTheSequenceAlone() {
        let bytes = report(.neutral)
        #expect(bytes.count == 64)
        #expect(Array(bytes[0..<8]) == [0x01, 0x00, 0x09, 0x40, 1, 0, 0, 0])
        #expect(bytes[8...].allSatisfy { $0 == 0 })
    }

    @Test func everyButtonHasItsOwnBit() {
        let expected: [(GamepadButtons, Int, UInt8)] = [
            (.south, 8, 0x80), (.east, 8, 0x20), (.west, 8, 0x40), (.north, 8, 0x10), (.leftShoulder, 8, 0x08),
            (.rightShoulder, 8, 0x04), (.leftTrigger, 8, 0x02), (.rightTrigger, 8, 0x01), (.select, 9, 0x10),
            (.mode, 9, 0x20), (.start, 9, 0x40), (.leftThumbstick, 10, 0x40), (.rightThumbstick, 11, 0x04),
            (.quickAccess, 14, 0x04),
        ]
        for (button, byte, mask) in expected {
            #expect(controls(GamepadState(buttons: button)) == [byte: mask], "button \(button.rawValue)")
        }
        // Every button the handheld has, and Record, which it has not.
        let all = expected.reduce(into: GamepadButtons()) { $0.formUnion($1.0) }
        #expect(all == GamepadButtons.standard.union(.quickAccess))
        #expect(controls(GamepadState(buttons: .record)).isEmpty)
        #expect(
            controls(GamepadState(buttons: all)) == [
                8: 0xff, 9: 0x70, 10: 0x40, 11: 0x04, 14: 0x04,
            ])
    }

    @Test func theDirectionPadSetsItsBitsAndOppositeDirectionsCancel() {
        #expect(controls(GamepadState(directions: .up)) == [9: 0x01])
        #expect(controls(GamepadState(directions: .right)) == [9: 0x02])
        #expect(controls(GamepadState(directions: .left)) == [9: 0x04])
        #expect(controls(GamepadState(directions: .down)) == [9: 0x08])
        #expect(controls(GamepadState(directions: [.up, .right])) == [9: 0x03])
        #expect(controls(GamepadState(directions: [.down, .left])) == [9: 0x0c])
        #expect(controls(GamepadState(directions: [.up, .down])).isEmpty)
        #expect(controls(GamepadState(directions: [.left, .right])).isEmpty)
        #expect(controls(GamepadState(directions: [.up, .down, .right])) == [9: 0x02])
        // The pad shares its byte with three buttons.
        #expect(controls(GamepadState(buttons: .mode, directions: .up)) == [9: 0x21])
    }

    @Test func theSticksAreSignedLittleEndianWithUpPositive() {
        #expect(controls(GamepadState(leftStick: GamepadStick(x: 1))) == [48: 0xff, 49: 0x7f])
        #expect(controls(GamepadState(leftStick: GamepadStick(x: -1))) == [48: 0x01, 49: 0x80])
        #expect(controls(GamepadState(leftStick: GamepadStick(y: 1))) == [50: 0xff, 51: 0x7f])
        #expect(controls(GamepadState(leftStick: GamepadStick(y: -1))) == [50: 0x01, 51: 0x80])
        #expect(controls(GamepadState(rightStick: GamepadStick(x: 1))) == [52: 0xff, 53: 0x7f])
        #expect(controls(GamepadState(rightStick: GamepadStick(y: -1))) == [54: 0x01, 55: 0x80])
        // Half: 16383.5 rounds away from zero.
        #expect(controls(GamepadState(leftStick: GamepadStick(x: 0.5))) == [49: 0x40])
        #expect(controls(GamepadState(leftStick: GamepadStick(x: -0.5))) == [49: 0xc0])
    }

    @Test func theTriggersAreValuesAndTheirPressIsABit() {
        #expect(controls(GamepadState(leftTrigger: 1)) == [44: 0xff, 45: 0x7f])
        #expect(controls(GamepadState(rightTrigger: 1)) == [46: 0xff, 47: 0x7f])
        #expect(controls(GamepadState(leftTrigger: 0.25)) == [45: 0x20])
        #expect(controls(GamepadState(buttons: .leftTrigger, leftTrigger: 1)) == [8: 0x02, 44: 0xff, 45: 0x7f])
        #expect(controls(GamepadState(buttons: .rightTrigger, rightTrigger: 1)) == [8: 0x01, 46: 0xff, 47: 0x7f])
    }

    @Test func theSequenceStartsAtOneAndCountsEveryReportLittleEndian() {
        var encoder = profile.makeEncoder()
        for number in 1...300 {
            let bytes = encoder.reports(for: .neutral, after: nil)[0]
            let sequence = (0..<4).reduce(0) { $0 | Int(bytes[4 + $1]) << (8 * $1) }
            #expect(sequence == number)
        }
        // Each device starts its own.
        #expect(report(.neutral)[4] == 1)
    }

    @Test func theEncoderWritesOneReportForEveryState() {
        var encoder = profile.makeEncoder()
        #expect(encoder.reports(for: .neutral, after: nil).count == 1)
        #expect(encoder.reports(for: GamepadState(buttons: .south), after: .neutral).count == 1)
    }

    // MARK: What is set on the device

    /// A command as a feature report: ID 0, the command, the payload's length
    /// and the payload, padded to the report's size.
    private func command(_ id: UInt8, _ payload: [UInt8], length: Int? = nil, size: Int = 65) -> [UInt8] {
        var data: [UInt8] = [0, id, UInt8(length ?? payload.count)] + payload
        while data.count < size { data.append(0) }
        return data
    }

    private func set(_ data: [UInt8], type: UInt8 = 0, number: UInt8 = 0) -> GamepadOutputEffects? {
        profile.setReport(type: type, number: number, data: data)
    }

    @Test func theSettingsAndHapticCommandsAreTakenAndChangeNothing() {
        let settings: [UInt8] = [0x87, 0x8f, 0xea]
        for id in settings {
            #expect(set(command(id, [7, 7, 0])) == GamepadOutputEffects(), "command \(id)")
        }
        // A command the device has no output for is taken as it is.
        #expect(set(command(0x81, [])) == GamepadOutputEffects())
    }

    @Test func theRumbleCommandSetsTheStrongMotorFromTheLeftSpeed() throws {
        // Type 1, intensity 1, left 0xffff, right 0x8000, gains 0 and 0.
        let rumble = try #require(set(command(0xeb, [1, 1, 0, 0xff, 0xff, 0x00, 0x80, 0, 0]))?.rumble)
        #expect(rumble.strong == 1)
        #expect(abs(rumble.weak - 0x8000 / 65535) < 1e-6)
        let other = try #require(set(command(0xeb, [0, 0, 0, 0x34, 0x12, 0x78, 0x56, 2, 0]))?.rumble)
        #expect(abs(other.strong - 0x1234 / 65535) < 1e-6)
        #expect(abs(other.weak - 0x5678 / 65535) < 1e-6)
        let stop = try #require(set(command(0xeb, [1, 1, 0, 0, 0, 0, 0, 0, 0]))?.rumble)
        #expect(stop == GamepadOutputEffects.Rumble(strong: 0, weak: 0))
        #expect(set(command(0xeb, [1, 1, 0, 0, 0, 0, 0, 0, 0]))?.light == nil)
    }

    @Test func whatIsNotACommandIsRefused() {
        let good = command(0x87, [7, 7, 0])
        // An output or input report, and a report number.
        #expect(set(good, type: 1) == nil)
        #expect(set(good, type: 2) == nil)
        #expect(set(good, number: 1) == nil)
        // No command, no length, or a report ID that is not 0.
        #expect(set([]) == nil)
        #expect(set([0]) == nil)
        #expect(set([0, 0x87]) == nil)
        #expect(set([1] + good.dropFirst()) == nil)
        // A payload longer than the bytes that were sent, and more bytes than
        // the report has.
        #expect(set(command(0x87, [7, 7], length: 3, size: 5)) == nil)
        #expect(set(command(0x87, [], size: 66)) == nil)
        #expect(set(command(0x87, [], size: 65)) != nil)
        // A rumble that is short of its fields.
        #expect(set(command(0xeb, [1, 1, 0, 0xff, 0xff, 0xff, 0xff, 0])) == nil)
    }

    @Test func thereIsNoFeatureReportToReadAndNoOutputReport() {
        for number in 0...255 {
            #expect(profile.featureReport(number: UInt8(number), slot: 0) == nil)
        }
        #expect(profile.decodeOutput([0, 0xeb, 9]) == GamepadOutputEffects())
    }

    @Test func theOtherFamiliesTakeWhatIsSetOnThem() {
        for family in [GamepadFamily.dualSense, .dualSenseEdge, .dualShock4, .xbox, .generic] {
            let other = GamepadProfiles.profile(family: family, name: "x", elements: .extended)
            #expect(other.setReport(type: 1, number: 9, data: []) == GamepadOutputEffects())
        }
    }
}

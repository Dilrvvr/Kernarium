// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import GuestHostCore

/// The per-family devices a guest sees: each profile's descriptor is read back
/// by a test-only HID parser and every report the encoder writes is read the
/// way the guest's kernel reads it, so the descriptor, the reports and the
/// numbers the kernel drivers expect cannot drift apart. The driver numbers
/// (bit positions, sizes, offsets) are written out here on purpose and not
/// shared with the code under test.
struct GamepadProfileTests {
    private static let all: [(String, any GamepadProfile)] = [
        ("DualSense", DualSenseProfile(edge: false)),
        ("DualSense Edge", DualSenseProfile(edge: true)),
        ("DualShock 4", DualShock4Profile()),
        ("Xbox", XboxProfile()),
        ("generic", GenericProfile(name: "Pad", elements: .extended)),
    ]

    private func encode(_ profile: any GamepadProfile, _ state: GamepadState, previous: GamepadState? = nil) -> [UInt8] {
        var encoder = profile.makeEncoder()
        return encoder.reports(for: state, after: previous)[0]
    }

    // MARK: Identity

    @Test func everyProfileIsTheSameDeviceInASlotEveryTime() {
        for (name, profile) in Self.all {
            #expect(profile.create(slot: 3) == profile.create(slot: 3), "\(name)")
            #expect(profile.create(slot: 3).slot == 3)
        }
    }

    @Test func thePlayStationDevicesHaveTheIdsAndVersionTheDriverMatches() {
        let ds = DualSenseProfile(edge: false).create(slot: 0)
        let edge = DualSenseProfile(edge: true).create(slot: 0)
        let ds4 = DualShock4Profile().create(slot: 0)
        for create in [ds, edge, ds4] {
            // USB, Sony, and 0x0100 which the guest's driver ORs 0x8000 into.
            #expect(create.bus == 3)
            #expect(create.vendor == 0x054c)
            #expect(create.version == 0x0100)
            #expect(create.uniq.isEmpty)
        }
        #expect(ds.product == 0x0ce6)
        #expect(edge.product == 0x0df2)
        #expect(ds4.product == 0x09cc)
        #expect(DualSenseProfile(edge: false).family == .dualSense)
        #expect(DualSenseProfile(edge: true).family == .dualSenseEdge)
        #expect(DualShock4Profile().family == .dualShock4)
    }

    @Test func theXboxDeviceIsTheBluetoothOneWithANonAddressUniq() {
        let create = XboxProfile().create(slot: 5)
        #expect(create.bus == 5)
        #expect(create.vendor == 0x045e)
        #expect(create.product == 0x0b13)
        #expect(create.name == "Xbox Wireless Controller")
        // No Bluetooth address, so Android never looks the device up.
        #expect(create.uniq == "kernarium-gamepad-5")
        #expect(!create.uniq.contains(":"))
    }

    @Test func aGenericDeviceHasNoVendorOrProductAndTheControllersName() {
        let create = GenericProfile(name: "  Backbone One\u{0007}  ", elements: .extended).create(slot: 1)
        #expect(create.vendor == 0)
        #expect(create.product == 0)
        #expect(create.name == "Backbone One")
        #expect(GenericProfile(name: "", elements: .extended).create(slot: 0).name == "Game Controller")
        #expect(GenericProfile(name: String(repeating: "x", count: 300), elements: .extended).create(slot: 0).name.utf8.count == 127)
    }

    @Test func profilesAreChosenByFamily() {
        for family in [GamepadFamily.dualSense, .dualSenseEdge, .dualShock4, .xbox, .generic, .steamHandheld] {
            #expect(GamepadProfiles.profile(family: family, name: "x", elements: .extended).family == family)
        }
    }

    // MARK: Descriptors

    @Test func everyDescriptorParsesAndTheReportsMatchIt() throws {
        for (name, profile) in Self.all {
            let create = profile.create(slot: 0)
            let model = try HIDDescriptorModel(create.descriptor)
            #expect(model.collections >= 1, "\(name)")
            let inputSize = try #require(model.reportSize(.input, id: 1), "\(name)")
            #expect(encode(profile, .neutral).count == inputSize, "\(name)")
        }
    }

    @Test func dualSenseReportsHaveTheSizesTheDriverChecks() throws {
        let profile = DualSenseProfile(edge: false)
        let model = try HIDDescriptorModel(profile.create(slot: 0).descriptor)
        #expect(model.reportSize(.input, id: 1) == 64)
        #expect(model.reportSize(.output, id: 2) == 63)
        #expect(model.reportSize(.feature, id: 0x05) == 41)
        #expect(model.reportSize(.feature, id: 0x09) == 20)
        #expect(model.reportSize(.feature, id: 0x20) == 64)
        #expect(profile.featureReport(number: 0x05, slot: 0)?.count == 41)
        #expect(profile.featureReport(number: 0x09, slot: 0)?.count == 20)
        #expect(profile.featureReport(number: 0x20, slot: 0)?.count == 64)
        #expect(profile.featureReport(number: 0x02, slot: 0) == nil)
    }

    @Test func dualShock4ReportsHaveTheSizesTheDriverChecks() throws {
        let profile = DualShock4Profile()
        let model = try HIDDescriptorModel(profile.create(slot: 0).descriptor)
        #expect(model.reportSize(.input, id: 1) == 64)
        #expect(model.reportSize(.output, id: 5) == 32)
        #expect(model.reportSize(.feature, id: 0x02) == 37)
        #expect(model.reportSize(.feature, id: 0x12) == 16)
        #expect(model.reportSize(.feature, id: 0xa3) == 49)
        #expect(profile.featureReport(number: 0x02, slot: 0)?.count == 37)
        #expect(profile.featureReport(number: 0x12, slot: 0)?.count == 16)
        #expect(profile.featureReport(number: 0xa3, slot: 0)?.count == 49)
        #expect(profile.featureReport(number: 0x05, slot: 0) == nil)
    }

    @Test func aFeatureReportStartsWithItsOwnNumber() {
        for (name, profile) in Self.all {
            for number in 0...255 {
                guard let report = profile.featureReport(number: UInt8(number), slot: 2) else { continue }
                #expect(report.first == UInt8(number), "\(name) feature \(number)")
            }
        }
    }

    @Test func aMalformedDescriptorIsRefusedByTheTestParser() {
        // A collection that is never closed, and an item that runs off the end.
        #expect(throws: HIDDescriptorModel.Invalid.self) { _ = try HIDDescriptorModel([0x05, 0x01, 0x09, 0x05, 0xa1, 0x01]) }
        #expect(throws: HIDDescriptorModel.Invalid.self) { _ = try HIDDescriptorModel([0x06, 0x00]) }
    }

    // MARK: Pairing addresses

    @Test func eachSlotsPairingAddressIsLocallyAdministeredAndDifferent() throws {
        var seen = Set<[UInt8]>()
        for profile in [DualSenseProfile(edge: false) as any GamepadProfile, DualShock4Profile()] {
            let number: UInt8 = profile.family == .dualShock4 ? 0x12 : 0x09
            for slot in 0..<8 {
                let report = try #require(profile.featureReport(number: number, slot: slot))
                let address = Array(report[1..<7])
                // Little endian: the first octet is the last byte. Bit 1 is
                // locally administered and bit 0 clear is unicast.
                #expect(address[5] & 0x02 != 0)
                #expect(address[5] & 0x01 == 0)
                seen.insert(address + [UInt8(profile.family == .dualShock4 ? 1 : 0)])
            }
        }
        #expect(seen.count == 16)
    }

    @Test func theFirmwareReportMakesTheDriverRumbleTheWayTheConsoleDoes() throws {
        let report = try #require(DualSenseProfile(edge: false).featureReport(number: 0x20, slot: 0))
        // update_version at offset 44 (little endian) is 0x0215: 2.21.
        #expect(Int(report[44]) | Int(report[45]) << 8 >= 0x0224 - 0x0f)
        #expect(Int(report[44]) | Int(report[45]) << 8 >= 0x0215)
    }

    // MARK: PlayStation input reports

    private func dualSense(_ state: GamepadState) -> [UInt8] { encode(DualSenseProfile(edge: false), state) }
    private func dualShock(_ state: GamepadState) -> [UInt8] { encode(DualShock4Profile(), state) }

    @Test func aNeutralDualSenseReportIsCenteredWithNothingPressed() {
        let report = dualSense(.neutral)
        #expect(report[0] == 1)
        #expect(Array(report[1...4]) == [128, 128, 128, 128])
        #expect(Array(report[5...6]) == [0, 0])
        // Hat neutral is 8, and no button.
        #expect(Array(report[8...10]) == [8, 0, 0])
    }

    @Test func aDualSenseReportCarriesTheSticksTriggersAndTheYAxisDown() {
        let state = GamepadState(
            leftStick: GamepadStick(x: 1, y: 1), rightStick: GamepadStick(x: -1, y: -1), leftTrigger: 1, rightTrigger: 0.5)
        let report = dualSense(state)
        #expect(report[1] == 255)  // Left x
        #expect(report[2] == 0)  // Left y: iOS up is the report's 0
        #expect(report[3] == 0)  // Right x
        #expect(report[4] == 255)  // Right y: iOS down is the report's 255
        #expect(report[5] == 255)
        #expect(report[6] == 128)
    }

    @Test func eachButtonSetsTheBitTheDriverReadsInBothPlayStationGenerations() {
        // The bit each button has in the three button bytes of the DualSense
        // (bytes 8 through 10) and the DualShock 4 (5 through 7).
        let expected: [(GamepadButtons, Int, UInt8)] = [
            (.west, 0, 0x10), (.south, 0, 0x20), (.east, 0, 0x40), (.north, 0, 0x80),
            (.leftShoulder, 1, 0x01), (.rightShoulder, 1, 0x02), (.leftTrigger, 1, 0x04), (.rightTrigger, 1, 0x08),
            (.select, 1, 0x10), (.start, 1, 0x20), (.leftThumbstick, 1, 0x40), (.rightThumbstick, 1, 0x80),
            (.mode, 2, 0x01),
        ]
        for (button, byte, bit) in expected {
            var neutralBytes: [UInt8] = [8, 0, 0]
            neutralBytes[byte] |= bit
            #expect(Array(dualSense(GamepadState(buttons: button))[8...10]) == neutralBytes, "DualSense \(button)")
            #expect(Array(dualShock(GamepadState(buttons: button))[5...7]) == neutralBytes, "DualShock 4 \(button)")
        }
    }

    @Test func theDirectionPadIsTheHatTheDriverReads() {
        // 0 is up, then clockwise; 8 is neutral.
        let cases: [(GamepadDirections, UInt8)] = [
            ([], 8), (.up, 0), ([.up, .right], 1), (.right, 2), ([.down, .right], 3), (.down, 4),
            ([.down, .left], 5), (.left, 6), ([.up, .left], 7), ([.up, .down], 8), ([.left, .right], 8),
        ]
        for (directions, hat) in cases {
            #expect(dualSense(GamepadState(directions: directions))[8] & 0x0f == hat, "\(directions)")
            #expect(dualShock(GamepadState(directions: directions))[5] & 0x0f == hat, "\(directions)")
        }
    }

    @Test func theDualShockReportHasItsOwnOffsets() {
        let state = GamepadState(
            leftStick: GamepadStick(x: 1, y: 0), rightStick: GamepadStick(x: 0, y: 1), leftTrigger: 1, rightTrigger: 0.25)
        let report = dualShock(state)
        #expect(Array(report[1...4]) == [255, 128, 128, 0])
        #expect(report[8] == 255)
        #expect(report[9] == 64)
    }

    @Test func theDualSenseSequenceNumberCountsAndTheTouchpadIsInactive() {
        var encoder = DualSenseProfile(edge: false).makeEncoder()
        let first = encoder.reports(for: .neutral, after: nil)[0]
        let second = encoder.reports(for: .neutral, after: .neutral)[0]
        #expect(second[7] == first[7] &+ 1)
        // Both contacts have the "no finger" bit set: no phantom touch.
        #expect(first[33] & 0x80 != 0)
        #expect(first[37] & 0x80 != 0)
    }

    @Test func theDualShockTouchContactsAreInactive() {
        let report = dualShock(.neutral)
        for contact in [35, 39, 44, 48, 53, 57] { #expect(report[contact] & 0x80 != 0, "contact at \(contact)") }
    }

    @Test func theDualSenseBatteryIsInTenthsWithItsCableState() {
        func status(_ battery: GamepadBattery) -> UInt8 { dualSense(GamepadState(battery: battery))[53] }
        #expect(status(.init(level: 0.55, state: .discharging)) == 5)
        #expect(status(.init(level: 1, state: .discharging)) == 10)
        #expect(status(.init(level: 0, state: .unknown)) == 0)
        #expect(status(.init(level: 0.42, state: .charging)) == 0x10 | 4)
        // Full: the driver's "complete" state, 2, at 100%.
        #expect(status(.init(level: 1, state: .full)) == 0x20 | 10)
        #expect(status(.none) == 0x20 | 10)
    }

    @Test func theDualShockBatteryIsInTenthsAndFullIsOnACable() {
        func status(_ battery: GamepadBattery) -> UInt8 { dualShock(GamepadState(battery: battery))[30] }
        #expect(status(.init(level: 0.55, state: .discharging)) == 5)
        #expect(status(.init(level: 0.99, state: .charging)) == 0x10 | 9)
        #expect(status(.init(level: 1, state: .full)) == 0x10 | 11)
    }

    // MARK: PlayStation output reports

    private func dualSenseOutput(
        flag0: UInt8 = 0, flag1: UInt8 = 0, flag2: UInt8 = 0, right: UInt8 = 0, left: UInt8 = 0, leds: UInt8 = 0,
        color: (UInt8, UInt8, UInt8) = (0, 0, 0)
    ) -> [UInt8] {
        var report = [UInt8](repeating: 0, count: 63)
        report[0] = 2
        report[1] = flag0
        report[2] = flag1
        report[3] = right
        report[4] = left
        report[39] = flag2
        report[44] = leds
        (report[45], report[46], report[47]) = color
        return report
    }

    @Test func aDualSenseRumbleReportIsTheTwoMotorsFromEitherGenerationOfFirmware() {
        let profile = DualSenseProfile(edge: false)
        // Haptics select (bit 1) with the compatible vibration flag of the first or the second flag byte.
        let one = profile.decodeOutput(dualSenseOutput(flag0: 0x03, right: 51, left: 255))
        #expect(one.rumble == .init(strong: 1, weak: 0.2))
        let two = profile.decodeOutput(dualSenseOutput(flag0: 0x02, flag2: 0x04, right: 0, left: 102))
        #expect(two.rumble == .init(strong: 0.4, weak: 0))
        // Without the select bit, or without either enable, the report says nothing about rumble.
        #expect(profile.decodeOutput(dualSenseOutput(flag0: 0x01, right: 9, left: 9)).rumble == nil)
        #expect(profile.decodeOutput(dualSenseOutput(flag0: 0x02, right: 9, left: 9)).rumble == nil)
    }

    @Test func aDualSenseLightbarAndPlayerLedsAreDecodedWhenTheirFlagsAreSet() {
        let profile = DualSenseProfile(edge: true)
        let effects = profile.decodeOutput(dualSenseOutput(flag1: 0x04 | 0x10, leds: 0b01010, color: (1, 2, 3)))
        #expect(effects.light == .init(red: 1, green: 2, blue: 3))
        #expect(effects.player == .set(1))
        #expect(effects.rumble == nil)
        #expect(profile.decodeOutput(dualSenseOutput(leds: 0b01010, color: (1, 2, 3))).isEmpty)
    }

    @Test func thePlayerLedPatternsAreIOSPlayersOneThroughFour() {
        let profile = DualSenseProfile(edge: false)
        let patterns: [(UInt8, GamepadOutputEffects.Player)] = [
            (0b00100, .set(0)), (0b01010, .set(1)), (0b10101, .set(2)), (0b11011, .set(3)), (0, .unset), (0b11111, .unset),
        ]
        for (leds, player) in patterns {
            #expect(profile.decodeOutput(dualSenseOutput(flag1: 0x10, leds: leds)).player == player, "leds \(leds)")
        }
    }

    @Test func aDualShockReportCarriesRumbleAndLightbarByItsFlags() {
        let profile = DualShock4Profile()
        var report = [UInt8](repeating: 0, count: 32)
        report[0] = 5
        report[1] = 0x01 | 0x02
        report[4] = 255  // Right (weak) motor
        report[5] = 51  // Left (strong) motor
        (report[6], report[7], report[8]) = (10, 20, 30)
        let effects = profile.decodeOutput(report)
        #expect(effects.rumble == .init(strong: 0.2, weak: 1))
        #expect(effects.light == .init(red: 10, green: 20, blue: 30))
        report[1] = 0x02
        #expect(profile.decodeOutput(report).rumble == nil)
        report[1] = 0x01
        #expect(profile.decodeOutput(report).light == nil)
    }

    @Test func anOutputReportThatIsNotTheFamilysOrIsShortAsksNothing() {
        #expect(DualSenseProfile(edge: false).decodeOutput([]).isEmpty)
        #expect(DualSenseProfile(edge: false).decodeOutput([5] + [UInt8](repeating: 0xff, count: 62)).isEmpty)
        #expect(DualSenseProfile(edge: false).decodeOutput([2, 0xff, 0xff, 0xff]).isEmpty)
        #expect(DualShock4Profile().decodeOutput([2] + [UInt8](repeating: 0xff, count: 31)).isEmpty)
        #expect(DualShock4Profile().decodeOutput([5, 3]).isEmpty)
        #expect(XboxProfile().decodeOutput([5, 3, 0, 0, 100, 100]).isEmpty)
        #expect(GenericProfile(name: "x", elements: .extended).decodeOutput([3, 3, 0, 0, 100, 100, 0, 0, 0]).isEmpty)
    }

    // MARK: Xbox output

    @Test func anXboxRumbleReportCarriesStrongAndWeakInPercent() {
        let profile = XboxProfile()
        // report ID 3, enable (bit 0 weak, bit 1 strong), four magnitudes (the
        // two trigger motors, strong, weak), duration, delay, loop.
        let both = profile.decodeOutput([3, 0x03, 0, 0, 100, 50, 255, 0, 0])
        #expect(both.rumble == .init(strong: 1, weak: 0.5))
        let weakOnly = profile.decodeOutput([3, 0x01, 0, 0, 100, 40, 255, 0, 0])
        #expect(weakOnly.rumble == .init(strong: 0, weak: 0.4))
        let strongOnly = profile.decodeOutput([3, 0x02, 0, 0, 25, 40, 255, 0, 0])
        #expect(strongOnly.rumble == .init(strong: 0.25, weak: 0))
        #expect(profile.decodeOutput([3, 0x03, 0, 0, 0, 0, 0, 0, 0]).rumble == .init(strong: 0, weak: 0))
        // A magnitude past 100 is 100.
        #expect(profile.decodeOutput([3, 0x03, 0, 0, 200, 0, 0, 0, 0]).rumble == .init(strong: 1, weak: 0))
    }

    // MARK: Generic and Xbox input, read by the descriptor

    private let hidPage = 0x09

    private func button(_ usage: Int, _ model: HIDDescriptorModel, _ report: [UInt8]) -> Int? {
        model.value(page: hidPage, usage: usage, in: report)
    }

    @Test func aGenericReportIsReadBackThroughItsDescriptor() throws {
        let profile = GenericProfile(name: "Pad", elements: .extended)
        let model = try HIDDescriptorModel(profile.create(slot: 0).descriptor)
        let state = GamepadState(
            buttons: [.south, .rightShoulder, .mode], directions: [.down, .left], leftStick: GamepadStick(x: 1, y: 1),
            rightStick: GamepadStick(x: -1, y: -1), leftTrigger: 1, rightTrigger: 0)
        let report = encode(profile, state)
        #expect(report.count == model.reportSize(.input, id: 1))
        #expect(model.value(page: 1, usage: 0x30, in: report) == 65535)
        #expect(model.value(page: 1, usage: 0x31, in: report) == 0)
        #expect(model.value(page: 1, usage: 0x32, in: report) == 0)
        #expect(model.value(page: 1, usage: 0x35, in: report) == 65535)
        // Brake is the left trigger and Accelerator the right one, 10 bits.
        #expect(model.value(page: 2, usage: 0xc5, in: report) == 1023)
        #expect(model.value(page: 2, usage: 0xc4, in: report) == 0)
        // The hat is 1 through 8 clockwise from up; down and left is 6.
        #expect(model.value(page: 1, usage: 0x39, in: report) == 6)
        #expect(button(1, model, report) == 1)  // South: BTN_SOUTH
        #expect(button(8, model, report) == 1)  // Right shoulder: BTN_TR
        #expect(button(13, model, report) == 1)  // Mode
        #expect(button(2, model, report) == 0)
    }

    @Test func aCenteredGenericReportIsAtTheMiddleOfEachAxis() throws {
        let profile = GenericProfile(name: "Pad", elements: .extended)
        let model = try HIDDescriptorModel(profile.create(slot: 0).descriptor)
        let report = encode(profile, .neutral)
        for usage in [0x30, 0x31, 0x32, 0x35] {
            let value = try #require(model.value(page: 1, usage: usage, in: report))
            #expect(abs(value - 32768) <= 1)
        }
        #expect(model.value(page: 1, usage: 0x39, in: report) == 0)
        #expect(model.value(page: 2, usage: 0xc5, in: report) == 0)
    }

    @Test func eachGenericButtonIsItsOwnUsageOnTheButtonPage() throws {
        let profile = GenericProfile(name: "Pad", elements: .extended)
        let model = try HIDDescriptorModel(profile.create(slot: 0).descriptor)
        // The usages become BTN_SOUTH, BTN_EAST, BTN_WEST, BTN_NORTH, L1, R1, L2, R2,
        // Select, Start, Mode, Thumb L, Thumb R; 3 and 6 stay empty.
        let usages: [(GamepadButtons, Int)] = [
            (.south, 1), (.east, 2), (.west, 4), (.north, 5), (.leftShoulder, 7), (.rightShoulder, 8),
            (.leftTrigger, 9), (.rightTrigger, 10), (.select, 11), (.start, 12), (.mode, 13),
            (.leftThumbstick, 14), (.rightThumbstick, 15),
        ]
        for (pressed, usage) in usages {
            let report = encode(profile, GamepadState(buttons: pressed))
            for (_, other) in usages {
                #expect(button(other, model, report) == (other == usage ? 1 : 0), "\(pressed) reads usage \(other)")
            }
        }
        #expect(button(3, model, encode(profile, GamepadState(buttons: .standard))) == nil)
        #expect(button(6, model, encode(profile, GamepadState(buttons: .standard))) == nil)
    }

    @Test func aGenericDeviceListsOnlyWhatTheControllerHas() throws {
        let elements = GamepadElements(buttons: [.south, .east], leftStick: true, directionPad: true)
        let profile = GenericProfile(name: "Micro", elements: elements)
        let model = try HIDDescriptorModel(profile.create(slot: 0).descriptor)
        #expect(model.field(page: 1, usage: 0x30) != nil)
        #expect(model.field(page: 1, usage: 0x32) == nil)
        #expect(model.field(page: 2, usage: 0xc5) == nil)
        #expect(model.field(page: 1, usage: 0x39) != nil)
        #expect(model.field(page: 9, usage: 1) != nil)
        #expect(model.field(page: 9, usage: 4) == nil)
        let report = encode(profile, GamepadState(buttons: [.south, .north], directions: .up, leftStick: GamepadStick(x: 0.5, y: 0)))
        #expect(report.count == model.reportSize(.input, id: 1))
        #expect(button(1, model, report) == 1)
        #expect(button(2, model, report) == 0)
        #expect(model.value(page: 1, usage: 0x39, in: report) == 1)
        let x = try #require(model.value(page: 1, usage: 0x30, in: report))
        #expect(abs(x - 49151) <= 1)
    }

    @Test func aGenericDeviceWithNoElementsStillHasAnInputReport() throws {
        // Nothing listed: the descriptor declares no field, and the encoder keeps up.
        let profile = GenericProfile(name: "None", elements: GamepadElements())
        let report = encode(profile, GamepadState(buttons: .standard))
        #expect(report == [1])
    }

    @Test func theXboxRecordButtonIsInReport1Byte16AndThereIsNoReport2() throws {
        let profile = XboxProfile()
        let model = try HIDDescriptorModel(profile.create(slot: 0).descriptor)
        #expect(model.reportSize(.input, id: 1) == 17)
        #expect(model.reportSize(.input, id: 2) == nil)
        #expect(model.reportSize(.output, id: 3) == 9)

        var encoder = profile.makeEncoder()
        let first = encoder.reports(for: .neutral, after: nil)
        #expect(first.count == 1)
        #expect(first[0].count == 17)
        #expect(first[0][16] == 0)

        let held = GamepadState(buttons: .record)
        let pressed = encoder.reports(for: held, after: .neutral)
        #expect(pressed.count == 1)
        #expect(pressed[0].count == 17)
        #expect(pressed[0][16] == 0x01)
        #expect(model.value(page: 0x0c, usage: 0xb2, in: pressed[0], reportID: 1) == 1)
        for usage in 1...15 { #expect(button(usage, model, pressed[0]) == 0, "usage \(usage)") }

        let released = encoder.reports(for: .neutral, after: held)
        #expect(released.count == 1)
        #expect(released[0][16] == 0)
        #expect(model.value(page: 0x0c, usage: 0xb2, in: released[0], reportID: 1) == 0)
    }

    // MARK: Real Xbox 045e:0b13 Bluetooth decoder (SDL HIDAPI layout)

    /// Mirrors SDL3's `HIDAPI_DriverXboxOne_InitDevice` check for Linux hidraw:
    /// expands the descriptor's input fields, requires Generic Desktop X and Y,
    /// and counts contiguous 1-bit Button Page usages starting at usage 1.
    private func sdlAcceptedXboxButtonCount(descriptor: [UInt8]) throws -> Int? {
        let model = try HIDDescriptorModel(descriptor)
        guard model.field(page: 0x01, usage: 0x30) != nil, model.field(page: 0x01, usage: 0x31) != nil else {
            return nil
        }
        var flat: [(reportID: Int, page: Int, usage: Int, bitOffset: Int, bitSize: Int)] = []
        for field in model.fields where field.kind == .input && !field.isConstant {
            for (index, usage) in field.usages.enumerated() {
                guard let usage else { continue }
                flat.append(
                    (
                        field.reportID, field.usagePage, usage,
                        field.bitOffset + index * field.bitSize, field.bitSize
                    ))
            }
        }
        guard let start = flat.firstIndex(where: { $0.page == 0x09 && $0.usage == 1 }) else { return nil }
        var expectedUsage = 1
        var expectedOffset = flat[start].bitOffset
        var count = 0
        for field in flat[start...] {
            if field.page != 0x09 || field.usage != expectedUsage || field.bitOffset != expectedOffset { break }
            count += 1
            expectedUsage += 1
            expectedOffset += 1
        }
        return (count == 12 || count == 15) ? count : nil
    }

    private struct SDLDecodedXboxReport: Equatable {
        var buttons: Set<String>
        var hat: UInt8
        var leftX: Int
        var leftY: Int
        var rightX: Int
        var rightY: Int
        var leftTrigger: Int
        var rightTrigger: Int
    }

    /// Mirrors SDL's 17-byte Bluetooth `HIDAPI_DriverXboxOneBluetooth_HandleButtons`
    /// and `HandleStatePacket` for `045e:0b13` (Series X|S BLE, `has_share_button = true`).
    private func decodeRealXboxBT17(_ report: [UInt8]) -> SDLDecodedXboxReport? {
        guard report.count == 17, report[0] == 0x01 else { return nil }
        var buttons = Set<String>()
        let b14 = report[14]
        if b14 & 0x01 != 0 { buttons.insert("south") }
        if b14 & 0x02 != 0 { buttons.insert("east") }
        if b14 & 0x08 != 0 { buttons.insert("west") }
        if b14 & 0x10 != 0 { buttons.insert("north") }
        if b14 & 0x40 != 0 { buttons.insert("leftShoulder") }
        if b14 & 0x80 != 0 { buttons.insert("rightShoulder") }
        let b15 = report[15]
        if b15 & 0x04 != 0 { buttons.insert("back") }
        if b15 & 0x08 != 0 { buttons.insert("start") }
        if b15 & 0x10 != 0 { buttons.insert("guide") }
        if b15 & 0x20 != 0 { buttons.insert("leftStick") }
        if b15 & 0x40 != 0 { buttons.insert("rightStick") }
        if report[16] & 0x01 != 0 { buttons.insert("share") }

        func u16(_ offset: Int) -> Int { Int(report[offset]) | Int(report[offset + 1]) << 8 }
        func trigger(_ raw: Int) -> Int {
            let scaled = raw * 64 - 32768
            return scaled == 32704 ? 32767 : scaled
        }
        return SDLDecodedXboxReport(
            buttons: buttons,
            hat: report[13],
            leftX: u16(1) - 0x8000,
            leftY: u16(3) - 0x8000,
            rightX: u16(5) - 0x8000,
            rightY: u16(7) - 0x8000,
            leftTrigger: trigger(u16(9)),
            rightTrigger: trigger(u16(11)))
    }

    @Test func theXboxProfileMatchesTheReal045e0b13Decoder() throws {
        let profile = XboxProfile()
        let descriptor = profile.create(slot: 0).descriptor
        #expect(try sdlAcceptedXboxButtonCount(descriptor: descriptor) == 15)

        let buttonCases: [(GamepadButtons, String?)] = [
            (.south, "south"), (.east, "east"), (.west, "west"), (.north, "north"),
            (.leftShoulder, "leftShoulder"), (.rightShoulder, "rightShoulder"),
            (.leftTrigger, nil), (.rightTrigger, nil),
            (.select, "back"), (.start, "start"), (.mode, "guide"),
            (.leftThumbstick, "leftStick"), (.rightThumbstick, "rightStick"),
            (.record, "share"),
        ]
        for (pressed, expectedName) in buttonCases {
            let report = encode(profile, GamepadState(buttons: pressed))
            let decoded = try #require(decodeRealXboxBT17(report), "\(pressed)")
            let expected: Set<String> = expectedName.map { [$0] } ?? []
            #expect(decoded.buttons == expected, "\(pressed)")
        }

        // Verify the descriptor path (button_map_15 + Consumer Record) agrees with HandleButtons.
        let model = try HIDDescriptorModel(descriptor)
        let buttonMap15: [Int: String] = [
            1: "south", 2: "east", 4: "west", 5: "north", 7: "leftShoulder", 8: "rightShoulder",
            11: "back", 12: "start", 13: "guide", 14: "leftStick", 15: "rightStick",
        ]
        for (pressed, expectedName) in buttonCases {
            let report = encode(profile, GamepadState(buttons: pressed))
            var decodedButtons = Set<String>()
            for (usage, name) in buttonMap15 where button(usage, model, report) == 1 {
                decodedButtons.insert(name)
            }
            if model.value(page: 0x0c, usage: 0xb2, in: report, reportID: 1) == 1 {
                decodedButtons.insert("share")
            }
            let expected: Set<String> = expectedName.map { [$0] } ?? []
            #expect(decodedButtons == expected, "descriptor path \(pressed)")
        }

        // Hat switch, sticks (y down), and triggers.
        let hatCases: [(GamepadDirections, UInt8)] = [
            ([], 0), (.up, 1), ([.up, .right], 2), (.right, 3), ([.down, .right], 4),
            (.down, 5), ([.down, .left], 6), (.left, 7), ([.up, .left], 8),
        ]
        for (directions, expectedHat) in hatCases {
            let decoded = try #require(decodeRealXboxBT17(encode(profile, GamepadState(directions: directions))))
            #expect(decoded.hat == expectedHat, "\(directions)")
        }
        let analog = GamepadState(
            leftStick: GamepadStick(x: 1, y: 1), rightStick: GamepadStick(x: -1, y: -1),
            leftTrigger: 1, rightTrigger: 0)
        let decodedAnalog = try #require(decodeRealXboxBT17(encode(profile, analog)))
        #expect(decodedAnalog.leftX == 32767)
        #expect(decodedAnalog.leftY == -32768)
        #expect(decodedAnalog.rightX == -32768)
        #expect(decodedAnalog.rightY == 32767)
        #expect(decodedAnalog.leftTrigger == 32767)
        #expect(decodedAnalog.rightTrigger == -32768)

        // Staggered Quick Access chord: Guide -> Guide + A -> Guide -> neutral.
        let chord: [(GamepadState, Set<String>)] = [
            (GamepadState(buttons: .mode), ["guide"]),
            (GamepadState(buttons: [.mode, .south]), ["guide", "south"]),
            (GamepadState(buttons: .mode), ["guide"]),
            (.neutral, []),
        ]
        for (state, expected) in chord {
            let decoded = try #require(decodeRealXboxBT17(encode(profile, state)))
            #expect(decoded.buttons == expected)
        }
    }

    @Test func theOld16ByteXboxLayoutFailsTheRealPadDecoder() throws {
        // The old XboxProfile used GamepadGenericLayout(elements: .extended) for report 1.
        let oldLayout = GamepadGenericLayout(elements: .extended)
        let oldDescriptor = oldLayout.descriptor()
        // SDL3 rejects the old descriptor because usages 3 and 6 are omitted without padding.
        #expect(try sdlAcceptedXboxButtonCount(descriptor: oldDescriptor) == nil)
        // The 16-byte report is rejected by the 17-byte real-pad decoder.
        let oldGuide = oldLayout.report(for: GamepadState(buttons: .mode))
        #expect(oldGuide.count == 16)
        #expect(decodeRealXboxBT17(oldGuide) == nil)
        // Under SDL's 16-byte legacy fallback (HandleButtons16), Guide is unread and RT reads as Start.
        #expect(oldGuide[14] == 0)
        #expect(oldGuide[15] == 0x04)
        let oldRT = oldLayout.report(for: GamepadState(buttons: .rightTrigger))
        #expect(oldRT[14] == 0x80)
    }

    @Test func theXboxProfileKeepsEveryAndroidHIDUsageAndAxisRangeUnchanged() throws {
        let oldLayout = GamepadGenericLayout(elements: .extended)
        let oldModel = try HIDDescriptorModel(oldLayout.descriptor())
        let profile = XboxProfile()
        let newModel = try HIDDescriptorModel(profile.create(slot: 0).descriptor)

        // All 13 standard button usages match between old and new descriptors and reports.
        let usages: [(GamepadButtons, Int)] = [
            (.south, 1), (.east, 2), (.west, 4), (.north, 5), (.leftShoulder, 7), (.rightShoulder, 8),
            (.leftTrigger, 9), (.rightTrigger, 10), (.select, 11), (.start, 12), (.mode, 13),
            (.leftThumbstick, 14), (.rightThumbstick, 15),
        ]
        var compared = 0
        for (pressed, usage) in usages {
            let oldReport = oldLayout.report(for: GamepadState(buttons: pressed))
            let newReport = encode(profile, GamepadState(buttons: pressed))
            for (_, other) in usages {
                #expect(
                    button(other, newModel, newReport) == button(other, oldModel, oldReport),
                    "\(pressed) usage \(other)")
                #expect(button(other, newModel, newReport) == (other == usage ? 1 : 0))
            }
            compared += 1
        }
        // Consumer Record (0x0c:0x00b2) keeps its exact usage and boolean value.
        #expect(
            newModel.value(page: 0x0c, usage: 0xb2, in: encode(profile, GamepadState(buttons: .record)), reportID: 1)
                == 1)
        #expect(newModel.value(page: 0x0c, usage: 0xb2, in: encode(profile, .neutral), reportID: 1) == 0)
        compared += 1
        #expect(compared == 14)

        // Unused usages 3 and 6 stay 0 even with every button held.
        let allHeld = encode(profile, GamepadState(buttons: GamepadButtons.standard.union(.record)))
        #expect(button(3, newModel, allHeld) == 0)
        #expect(button(6, newModel, allHeld) == 0)

        // Stick axes, triggers, and hat switch keep identical logical ranges and decoded values.
        let analogState = GamepadState(
            directions: [.down, .left],
            leftStick: GamepadStick(x: 0.5, y: -0.5),
            rightStick: GamepadStick(x: -1, y: 1),
            leftTrigger: 0.75,
            rightTrigger: 0.25)
        let oldAnalog = oldLayout.report(for: analogState)
        let newAnalog = encode(profile, analogState)
        let axisSpecs: [(page: Int, usage: Int, min: Int, max: Int)] = [
            (0x01, 0x30, 0, 65535), (0x01, 0x31, 0, 65535), (0x01, 0x32, 0, 65535), (0x01, 0x35, 0, 65535),
            (0x02, 0xc5, 0, 1023), (0x02, 0xc4, 0, 1023),
            (0x01, 0x39, 1, 8),
        ]
        for spec in axisSpecs {
            let oldField = try #require(oldModel.field(page: spec.page, usage: spec.usage)).field
            let newField = try #require(newModel.field(page: spec.page, usage: spec.usage)).field
            #expect(newField.logicalMinimum == spec.min && oldField.logicalMinimum == spec.min)
            #expect(newField.logicalMaximum == spec.max && oldField.logicalMaximum == spec.max)
            #expect(newField.hasNullState == oldField.hasNullState)
            #expect(
                newModel.value(page: spec.page, usage: spec.usage, in: newAnalog)
                    == oldModel.value(page: spec.page, usage: spec.usage, in: oldAnalog))
        }
    }

    @Test func theXboxBluetoothFixtureMatchesXboxProfile() throws {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/gamepad-xbox-bluetooth.txt")
        let text = try String(contentsOf: url, encoding: .utf8)
        var entries: [String: [UInt8]] = [:]
        for line in text.split(separator: "\n") {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            guard !trimmed.isEmpty, !trimmed.hasPrefix("#"), let colon = trimmed.firstIndex(of: ":") else {
                continue
            }
            let name = String(trimmed[..<colon]).trimmingCharacters(in: .whitespaces)
            let bytes = trimmed[trimmed.index(after: colon)...].split(separator: " ").map { UInt8($0, radix: 16)! }
            entries[name] = bytes
        }

        let profile = XboxProfile()
        let create = profile.create(slot: 0)
        #expect(entries["descriptor"] == create.descriptor)

        let states: [(String, GamepadState)] = [
            ("neutral", .neutral),
            ("btn-a", GamepadState(buttons: .south)),
            ("btn-b", GamepadState(buttons: .east)),
            ("btn-x", GamepadState(buttons: .west)),
            ("btn-y", GamepadState(buttons: .north)),
            ("btn-l1", GamepadState(buttons: .leftShoulder)),
            ("btn-r1", GamepadState(buttons: .rightShoulder)),
            ("btn-l2", GamepadState(buttons: .leftTrigger)),
            ("btn-r2", GamepadState(buttons: .rightTrigger)),
            ("btn-select", GamepadState(buttons: .select)),
            ("btn-start", GamepadState(buttons: .start)),
            ("btn-mode", GamepadState(buttons: .mode)),
            ("btn-thumbl", GamepadState(buttons: .leftThumbstick)),
            ("btn-thumbr", GamepadState(buttons: .rightThumbstick)),
            ("btn-record", GamepadState(buttons: .record)),
            ("btn-a-and-record", GamepadState(buttons: [.south, .record])),
            ("btn-all", GamepadState(buttons: GamepadButtons.standard.union(.record))),
            ("left-x-low", GamepadState(leftStick: GamepadStick(x: -1, y: 0))),
            ("left-x-high", GamepadState(leftStick: GamepadStick(x: 1, y: 0))),
            ("left-y-low", GamepadState(leftStick: GamepadStick(x: 0, y: 1))),
            ("left-y-high", GamepadState(leftStick: GamepadStick(x: 0, y: -1))),
            ("left-diagonal", GamepadState(leftStick: GamepadStick(x: 0.5, y: 0.5))),
            ("right-x-low", GamepadState(rightStick: GamepadStick(x: -1, y: 0))),
            ("right-x-high", GamepadState(rightStick: GamepadStick(x: 1, y: 0))),
            ("right-y-low", GamepadState(rightStick: GamepadStick(x: 0, y: 1))),
            ("right-y-high", GamepadState(rightStick: GamepadStick(x: 0, y: -1))),
            ("ltrigger-half", GamepadState(leftTrigger: 0.5)),
            ("ltrigger-full", GamepadState(leftTrigger: 1.0)),
            ("ltrigger-full-digital", GamepadState(buttons: .leftTrigger, leftTrigger: 1.0)),
            ("rtrigger-half", GamepadState(rightTrigger: 0.5)),
            ("rtrigger-full", GamepadState(rightTrigger: 1.0)),
            ("rtrigger-full-digital", GamepadState(buttons: .rightTrigger, rightTrigger: 1.0)),
            ("hat-0", GamepadState(directions: .up)),
            ("hat-1", GamepadState(directions: [.up, .right])),
            ("hat-2", GamepadState(directions: .right)),
            ("hat-3", GamepadState(directions: [.down, .right])),
            ("hat-4", GamepadState(directions: .down)),
            ("hat-5", GamepadState(directions: [.down, .left])),
            ("hat-6", GamepadState(directions: .left)),
            ("hat-7", GamepadState(directions: [.up, .left])),
        ]
        #expect(Set(entries.keys) == Set(["descriptor"]).union(states.map(\.0)))
        for (name, state) in states {
            var encoder = profile.makeEncoder()
            let reports = encoder.reports(for: state, after: nil)
            #expect(reports.count == 1, "\(name)")
            #expect(entries[name] == reports[0], "\(name)")
        }
    }
}

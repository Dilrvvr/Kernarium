// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// Every command the controller answers: the bytes of its answer, what it needs,
/// what each bad value gets, and what the commands change.
struct BluetoothHciCommandTests {
    private func complete(_ opcode: UInt16, _ returned: [UInt8]) -> BluetoothEvent {
        BluetoothEvent(code: HciEventCode.commandComplete, parameters: [1, UInt8(opcode & 0xff), UInt8(opcode >> 8)] + returned)
    }

    private func status(_ opcode: UInt16, _ code: UInt8) -> BluetoothEvent {
        BluetoothEvent(code: HciEventCode.commandStatus, parameters: [code, 1, UInt8(opcode & 0xff), UInt8(opcode >> 8)])
    }

    private let address: [UInt8] = [0x11, 0x22, 0x33, 0x44, 0x55, 0x66]

    // MARK: What it says it is

    @Test func theStartTheStackSendsIsAnsweredWithTheValuesOfTheDesign() {
        let rig = BluetoothRig()
        #expect(rig.command(0x0c03) == [complete(0x0c03, [0])])
        #expect(rig.command(0x0c01, [0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3d]) == [complete(0x0c01, [0])])
        #expect(rig.command(0x0c63, [0x7f, 0, 0, 0, 0, 0, 0, 0]) == [complete(0x0c63, [0])])
        #expect(rig.command(0x0c6d, [1, 0]) == [complete(0x0c6d, [0])])
        #expect(
            rig.command(0x1001) == [complete(0x1001, [0, HciController.version, 0, 0, HciController.version, 0xff, 0xff, 0, 0])])
        let commands = rig.command(0x1002)
        #expect(commands == [complete(0x1002, [0] + HciCommandTable.supportedBitmap)])
        #expect(commands[0].returned.count == 65)
        #expect(rig.command(0x2003) == [complete(0x2003, [0, 1, 0, 0, 0, 0, 0, 0, 0])])
        #expect(rig.command(0x201c) == [complete(0x201c, [0, 0xff, 0xff, 0xff, 0xff, 0xff, 0x03, 0, 0])])
        #expect(rig.command(0x1004, [0]) == [complete(0x1004, [0, 0, 2, 0, 0, 0, 0, 0x40, 0, 0x08, 0])])
        #expect(rig.command(0x1004, [1]) == [complete(0x1004, [0, 1, 2, 2, 0, 0, 0, 0, 0, 0, 0])])
        #expect(rig.command(0x1004, [2]) == [complete(0x1004, [0, 2, 2, 0, 0, 0, 0, 0, 0, 0, 0])])
        #expect(rig.command(0x1004, [3]) == [complete(0x1004, [0x12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])])
        #expect(rig.command(0x2001, [0xff, 0x05, 0, 0, 0, 0, 0, 0]) == [complete(0x2001, [0])])
        #expect(rig.command(0x1005) == [complete(0x1005, [0, 0xfd, 0x03, 0, 4, 0, 0, 0])])
        #expect(rig.command(0x2002) == [complete(0x2002, [0, 0xfb, 0, 16])])
        #expect(rig.command(0x200f) == [complete(0x200f, [0, 16])])
        #expect(rig.command(0x0c56, [1]) == [complete(0x0c56, [0])])
        #expect(rig.command(0x1009) == [complete(0x1009, [0] + BluetoothRig.localAddress.bytes)])
        #expect(rig.command(0x1004, [1]) == [complete(0x1004, [0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 0])])
    }

    @Test func theHostSupportBitsFollowWhatTheHostWrote() {
        let rig = BluetoothRig()
        func page1() -> [UInt8] { rig.command(0x1004, [1])[0].returned }
        #expect(page1() == [0, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0])
        rig.command(0x0c56, [1])
        #expect(page1()[3] == 0x01)
        rig.command(0x0c6d, [1, 1])
        #expect(page1()[3] == 0x07)
        rig.command(0x0c7a, [1])
        #expect(page1()[3] == 0x0f)
        rig.command(0x0c6d, [0, 0])
        rig.command(0x0c56, [0])
        #expect(page1()[3] == 0x08)
        #expect(rig.answer(0x0c56, [2])?.status == 0x12)
        #expect(rig.answer(0x0c6d, [2, 0])?.status == 0x12)
    }

    @Test func page0OfTheFeaturesIsExactlyLESupportedAndSecureSimplePairing() {
        // The stack asserts Secure Simple Pairing (page 0 bit 51) every time it starts, and BR/EDR Not Supported
        // (bit 5 of byte 4) stays clear.
        let rig = BluetoothRig()
        let page0 = rig.command(0x1004, [0])[0].returned
        let features = (0..<8).reduce(UInt64(0)) { $0 | UInt64(page0[3 + $1]) << UInt64(8 * $1) }
        #expect(features == (1 << 38) | (1 << 51))
        #expect(features & (1 << 37) == 0)
        let legacy = rig.command(0x1003)[0].returned
        #expect(Array(legacy.dropFirst()) == Array(page0[3...]))
        // Nothing else of B1 moved: pages 1 and 2, the LE features.
        #expect(rig.command(0x1004, [2])[0].returned == [0, 2, 2, 0, 0, 0, 0, 0, 0, 0, 0])
        #expect(rig.command(0x2003)[0].returned == [0, 1, 0, 0, 0, 0, 0, 0, 0])
    }

    @Test func theLEFeaturesNameEncryptionOnlyAndTheLMPFeaturesLEAndSecureSimplePairingOnly() {
        #expect(HciController.leFeatures == 1)
        #expect(HciController.lmpFeatures == 1 << 38 | 1 << 51)
        #expect(HciController.leStates == 0x0000_03ff_ffff_ffff)
        #expect(HciController.version == 0x09)
        #expect(HciController.company == 0xffff)
    }

    // MARK: The Supported Commands bitmap

    @Test func theBitmapListsExactlyTheCommandsThatHaveAPosition() {
        let bitmap = HciCommandTable.supportedBitmap
        #expect(bitmap.count == 64)
        let listed = HciCommandTable.specs.filter { $0.supported != nil }
        for spec in listed {
            let position = spec.supported!
            #expect(bitmap[position.octet] & (1 << UInt8(position.bit)) != 0, "\(spec.name)")
        }
        let bits = bitmap.reduce(0) { $0 + $1.nonzeroBitCount }
        #expect(bits == listed.count, "no two commands share a position, and no other bit is set")
        let unlisted = HciCommandTable.specs.filter { $0.supported == nil }.map(\.opcode).sorted()
        #expect(unlisted == [0x0c7a, 0x1002])
        #expect(Set(HciCommandTable.specs.map(\.opcode)).count == HciCommandTable.specs.count)
    }

    @Test func thePositionsOfTheCommandsTheLinuxHostStackReadAreThoseItReads() {
        // Octet and bit of each, as the Bluetooth host stack of the Linux kernel reads them.
        let positions: [(UInt16, Int, Int)] = [
            (0x0406, 0, 5), (0x041d, 2, 7), (0x080f, 5, 4), (0x0c12, 6, 7), (0x0c63, 22, 2), (0x2007, 25, 6),
            (0x200c, 26, 3), (0x200d, 26, 4), (0x200f, 26, 6), (0x2010, 26, 7), (0x2013, 27, 2), (0x2016, 27, 5),
            (0x0c1c, 8, 1), (0x0c3a, 11, 4), (0x0c52, 17, 1), (0x0c56, 17, 6), (0x1001, 14, 3), (0x1004, 14, 6),
            (0x1005, 14, 7), (0x1009, 15, 1), (0x1405, 15, 5),
        ]
        for (opcode, octet, bit) in positions {
            let spec = HciCommandTable.byOpcode[opcode]
            #expect(spec?.supported?.octet == octet && spec?.supported?.bit == bit, "\(String(opcode, radix: 16))")
        }
    }

    @Test func noBitOfAFeatureTheControllerLacksIsSet() {
        let bitmap = HciCommandTable.supportedBitmap
        // Extended scanning and connecting, ISO, the codec lists, the minimum key size, the resolving list, data
        // length, PHYs, the extended advertising sets and the vendor commands: none is offered.
        let absent: [(Int, UInt8)] = [
            (37, 0x20), (37, 0x40), (37, 0x80), (41, 0x20), (29, 0x20), (45, 0x04), (45, 0x08), (34, 0x20), (34, 0x40),
            (35, 0x04), (35, 0x08), (35, 0x20), (35, 0x40), (33, 0x20), (33, 0x40), (36, 0x08), (36, 0x10), (36, 0x80),
            (38, 0x80), (18, 0x04), (18, 0x08), (20, 0x10), (28, 0x10), (28, 0x20),
        ]
        for (octet, mask) in absent { #expect(bitmap[octet] & mask == 0, "octet \(octet) \(mask)") }
    }

    // MARK: The answer of every command

    private var happyPaths: [(UInt16, [UInt8], BluetoothEvent)] {
        let name = [UInt8](repeating: 0, count: 248)
        let accept = BluetoothRig.acceptEntry(BluetoothRig.peer(1))
        let advertising: [UInt8] = [0, 8, 0, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7, 0]
        return [
            (0x0401, [0x00, 0x8b, 0x9e, 1, 0], status(0x0401, 0)),
            (0x0402, [], complete(0x0402, [0x0c])),
            (0x0405, address + [0x18, 0xcc, 1, 0, 0, 0, 1], status(0x0405, 0)),
            (0x0406, [1, 0, 0x13], status(0x0406, 0x02)),
            (0x0408, address, complete(0x0408, [0x02] + address)),
            (0x0419, address + [1, 0, 0, 0], status(0x0419, 0)),
            (0x041a, address, complete(0x041a, [0x02] + address)),
            (0x041d, [1, 0], status(0x041d, 0x02)),
            (0x080d, [1, 0, 0, 0], complete(0x080d, [0x02, 1, 0])),
            (0x080f, [0, 0], complete(0x080f, [0])),
            (0x0c01, [UInt8](repeating: 0xff, count: 8), complete(0x0c01, [0])),
            (0x0c03, [], complete(0x0c03, [0])),
            (0x0c05, [0], complete(0x0c05, [0])),
            (0x0c0a, [0], complete(0x0c0a, [0])),
            (0x0c12, address + [1], complete(0x0c12, [0, 0, 0])),
            (0x0c13, name, complete(0x0c13, [0])),
            (0x0c14, [], complete(0x0c14, [0] + name)),
            (0x0c17, [], complete(0x0c17, [0, 0x00, 0x20])),
            (0x0c18, [0x10, 0], complete(0x0c18, [0])),
            (0x0c19, [], complete(0x0c19, [0, 0])),
            (0x0c1a, [3], complete(0x0c1a, [0])),
            (0x0c1c, [0x00, 0x08, 0x12, 0], complete(0x0c1c, [0])),
            (0x0c1e, [0x00, 0x10, 0x12, 0], complete(0x0c1e, [0])),
            (0x0c20, [1], complete(0x0c20, [0])),
            (0x0c23, [], complete(0x0c23, [0, 0, 0, 0])),
            (0x0c24, [0x0c, 1, 0x5a], complete(0x0c24, [0])),
            (0x0c26, [0x60, 0], complete(0x0c26, [0])),
            (0x0c28, [2, 0, 0, 0], complete(0x0c28, [0x02, 2, 0])),
            (0x0c31, [0], complete(0x0c31, [0])),
            (0x0c33, [0xfd, 0x03, 0, 4, 0, 0, 0], complete(0x0c33, [0])),
            (0x0c37, [3, 0, 0x10, 0], complete(0x0c37, [0x02, 3, 0])),
            (0x0c3a, [1, 0x33, 0x8b, 0x9e], complete(0x0c3a, [0])),
            (0x0c43, [1], complete(0x0c43, [0])),
            (0x0c45, [2], complete(0x0c45, [0])),
            (0x0c47, [1], complete(0x0c47, [0])),
            (0x0c52, [UInt8](repeating: 0, count: 241), complete(0x0c52, [0])),
            (0x0c56, [1], complete(0x0c56, [0])),
            (0x0c63, [UInt8](repeating: 0, count: 8), complete(0x0c63, [0])),
            (0x0c6d, [1, 0], complete(0x0c6d, [0])),
            (0x0c7a, [0], complete(0x0c7a, [0])),
            (0x1001, [], complete(0x1001, [0, 9, 0, 0, 9, 0xff, 0xff, 0, 0])),
            (0x1002, [], complete(0x1002, [0] + HciCommandTable.supportedBitmap)),
            (0x1003, [], complete(0x1003, [0, 0, 0, 0, 0, 0x40, 0, 0x08, 0])),
            (0x1004, [0], complete(0x1004, [0, 0, 2, 0, 0, 0, 0, 0x40, 0, 0x08, 0])),
            (0x1005, [], complete(0x1005, [0, 0xfd, 3, 0, 4, 0, 0, 0])),
            (0x1009, [], complete(0x1009, [0] + BluetoothRig.localAddress.bytes)),
            (0x1405, [1, 0], complete(0x1405, [0x02, 1, 0, 0])),
            (0x2001, [UInt8](repeating: 0xff, count: 8), complete(0x2001, [0])),
            (0x2002, [], complete(0x2002, [0, 0xfb, 0, 16])),
            (0x2003, [], complete(0x2003, [0, 1, 0, 0, 0, 0, 0, 0, 0])),
            (0x2005, address, complete(0x2005, [0])),
            (0x2006, advertising, complete(0x2006, [0])),
            (0x2007, [], complete(0x2007, [0, 0])),
            (0x2008, [3, 2, 1, 6] + [UInt8](repeating: 0, count: 28), complete(0x2008, [0])),
            (0x2009, [UInt8](repeating: 0, count: 32), complete(0x2009, [0])),
            (0x200a, [0], complete(0x200a, [0])),
            (0x200b, [1, 0x10, 0, 0x10, 0, 0, 0], complete(0x200b, [0])),
            (0x200c, [0, 0], complete(0x200c, [0])),
            (0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(1)), status(0x200d, 0)),
            (0x200e, [], complete(0x200e, [0x0c])),
            (0x200f, [], complete(0x200f, [0, 16])),
            (0x2010, [], complete(0x2010, [0])),
            (0x2011, accept, complete(0x2011, [0])),
            (0x2012, accept, complete(0x2012, [0])),
            (0x2013, [1, 0, 0x18, 0, 0x18, 0, 0, 0, 0xf4, 1, 0, 0, 0, 0], status(0x2013, 0x02)),
            (0x2014, [0xff, 0xff, 0xff, 0xff, 0x1f], complete(0x2014, [0])),
            (0x2016, [1, 0], status(0x2016, 0x02)),
            (0x2018, [], complete(0x2018, [0, 1, 2, 3, 4, 5, 6, 7, 8])),
            (0x2019, [UInt8](repeating: 0, count: 28), status(0x2019, 0x0c)),
            (0x201c, [], complete(0x201c, [0, 0xff, 0xff, 0xff, 0xff, 0xff, 0x03, 0, 0])),
        ]
    }

    @Test func everyCommandIsAnsweredWithTheBytesOfItsAnswer() {
        for (opcode, parameters, expected) in happyPaths {
            let rig = BluetoothRig()
            let events = rig.command(opcode, parameters)
            #expect(events.first == expected, "opcode \(String(opcode, radix: 16)): \(events)")
        }
    }

    @Test func theTableAndTheAnswersCoverTheSameCommands() {
        var opcodes = Set(happyPaths.map(\.0))
        opcodes.insert(0x0c35)  // answered with no event
        #expect(opcodes == Set(HciCommandTable.specs.map(\.opcode)))
    }

    @Test func aCommandShorterThanItsFixedParametersGetsStatus12InItsOwnAnswerType() {
        for spec in HciCommandTable.specs where spec.minimumParameters > 0 {
            let rig = BluetoothRig()
            let events = rig.command(spec.opcode, [UInt8](repeating: 0, count: spec.minimumParameters - 1))
            guard let answer = events.first(where: { $0.opcode == spec.opcode }) else {
                Issue.record("no answer to \(spec.name)")
                continue
            }
            switch spec.answer {
            case .status:
                #expect(answer.isStatus && answer.status == 0x12, "\(spec.name)")
            case .complete(let length):
                #expect(answer.isComplete && answer.status == 0x12 && answer.returned.count == length, "\(spec.name)")
            }
        }
        let rig = BluetoothRig()
        _ = rig.command(0x0c03)
        #expect(rig.controller.counters.commandsTooShort == 0)
        _ = rig.command(0x200b, [1])
        #expect(rig.controller.counters.commandsTooShort == 1)
    }

    @Test func aValidHostNumberOfCompletedPacketsHasNoEventAndAMalformedOneGetsStatus12() {
        let rig = BluetoothRig()
        // Valid, whatever the handles: silent.
        #expect(rig.command(0x0c35, [1, 1, 0, 1, 0]).isEmpty)
        #expect(rig.command(0x0c35, [2, 1, 0, 2, 0, 3, 0, 4, 0]).isEmpty)
        #expect(rig.command(0x0c35, [1, 0xff, 0x0e, 0xff, 0xff]).isEmpty)
        // A handle without its count, no handle at all, a count too many or none declared: Command Complete 0x12.
        let malformed: [[UInt8]] = [
            [], [0], [1], [1, 1, 0], [1, 1, 0, 1], [2, 1, 0, 1, 0], [2, 1, 0, 2, 0, 1, 0, 1, 0, 9], [1, 1, 0, 1, 0, 9],
            [255] + [UInt8](repeating: 1, count: 254),
        ]
        for parameters in malformed {
            let events = rig.command(0x0c35, parameters)
            #expect(events == [BluetoothEvent(code: 0x0e, parameters: [1, 0x35, 0x0c, 0x12])], "\(parameters)")
        }
        #expect(rig.controller.counters.commandsTooShort == 1)
    }

    @Test func setEventFilterChecksTheLengthOfItsConditionToo() {
        let rig = BluetoothRig()
        let address: [UInt8] = [1, 2, 3, 4, 5, 6]
        let valid: [[UInt8]] = [
            [0],  // clear all filters
            [1, 0], [1, 1, 1, 2, 3, 0xff, 0xff, 0xff], [1, 2] + address,  // inquiry result: any, class of device, address
            [2, 0, 1], [2, 0, 3],  // connection setup: all devices, with auto accept 1 to 3
            [2, 1, 1, 2, 3, 0xff, 0xff, 0xff, 2], [2, 2] + address + [2],
        ]
        for parameters in valid {
            #expect(rig.answer(0x0c05, parameters)?.status == 0, "\(parameters)")
        }
        let invalid: [[UInt8]] = [
            [3], [1], [2], [0, 0], [0, 1, 2],  // no condition type, or a clear with more
            [1, 3], [2, 3, 1],  // an unknown condition type
            [1, 1, 1, 2, 3, 0xff, 0xff], [1, 1, 1, 2, 3, 0xff, 0xff, 0xff, 0], [1, 2, 1, 2, 3, 4, 5], [1, 2] + address + [0],
            [1, 0, 0],
            [2, 0], [2, 0, 0], [2, 0, 4], [2, 0, 1, 1],
            [2, 1, 1, 2, 3, 0xff, 0xff, 0xff], [2, 1, 1, 2, 3, 0xff, 0xff, 0xff, 2, 2],
            [2, 2] + address, [2, 2] + address + [0], [2, 2] + address + [2, 2],
        ]
        for parameters in invalid {
            #expect(rig.answer(0x0c05, parameters)?.status == 0x12, "\(parameters)")
        }
    }

    // MARK: Commands the controller does not handle

    @Test func anUnknownCommandIsAnsweredByTheTypeTheSpecificationUsesAndLoggedOnce() {
        let rig = BluetoothRig()
        // Add SCO Connection (status), Role Discovery (complete), a vendor command (status), LE Set PHY (status)
        #expect(rig.command(0x0407, [0, 0, 0, 0]) == [status(0x0407, 0x01)])
        #expect(rig.command(0x0809, [1, 0]) == [complete(0x0809, [0x01])])
        #expect(rig.command(0xfc01, [1, 2, 3]) == [status(0xfc01, 0x01)])
        #expect(rig.command(0x2032, [0, 0, 0, 0, 0]) == [status(0x2032, 0x01)])
        #expect(rig.command(0x0c54) == [complete(0x0c54, [0x01])])
        for _ in 0..<5 { _ = rig.command(0x0809, [1, 0]) }
        #expect(rig.controller.counters.unknownOpcodes == [0x0407, 0x0809, 0xfc01, 0x2032, 0x0c54])
        #expect(rig.controller.counters.unknownCommands == 10)
        #expect(rig.logs.filter { $0.contains("809") }.count == 1)
        #expect(rig.logs.allSatisfy { !$0.contains("1, 2, 3") })
    }

    @Test func theOpcodesAnsweredByCommandStatusAreTheStacksOwn56AndTheVendorGroup() {
        // The stack's packet definitions give each of these opcodes a Command Status response; a typed sender
        // of the others expects Command Complete.
        #expect(HciCommandTable.statusOpcodes.count == 56)
        for spec in HciCommandTable.specs {
            switch spec.answer {
            case .status: #expect(HciCommandTable.statusOpcodes.contains(spec.opcode), "\(spec.name)")
            case .complete: #expect(!HciCommandTable.statusOpcodes.contains(spec.opcode), "\(spec.name)")
            }
        }
        let rig = BluetoothRig()
        #expect(rig.command(0x2077, [1, 0, 0]) == [status(0x2077, 0x01)])  // LE Read Remote Transmit Power Level
        #expect(rig.command(0x0c53, [1, 0]) == [status(0x0c53, 0x01)])  // Refresh Encryption Key
        #expect(rig.command(0x0291, []) == [status(0x0291, 0x01)])  // LE CS Remove Config, as the definition has it
        #expect(rig.command(0x0c08, [1, 0]) == [complete(0x0c08, [0x01])])  // Flush: Command Complete, status only
        #expect(rig.command(0xfc00, []) == [status(0xfc00, 0x01)])  // a vendor command
        // Never in the supported commands, however it is answered.
        #expect(HciCommandTable.specs.map(\.opcode).contains(0x2077) == false)
    }

    @Test func everyOpcodeOfTheVendorGroupIsAnsweredByStatus() {
        for opcode in stride(from: UInt16(0xfc00), through: 0xffff, by: 0x55) {
            #expect(HciCommandTable.answersWithStatus(opcode))
        }
        #expect(!HciCommandTable.answersWithStatus(0x0c03))
        #expect(HciCommandTable.answersWithStatus(0x200d))
    }

    @Test func theUnknownOpcodesKeptAreBounded() {
        let rig = BluetoothRig()
        for opcode in 0x0100..<UInt16(0x0100 + 200) { _ = rig.command(opcode) }
        #expect(rig.controller.counters.unknownCommands == 200)
        #expect(rig.controller.counters.unknownOpcodes.count == BluetoothLimits.unknownOpcodesKept)
        #expect(rig.logs.count == BluetoothLimits.unknownOpcodesKept)
    }

    // MARK: Reset and the masks

    @Test func resetDropsLinksScanAcceptListAndStoredStateWithoutEvents() {
        let rig = BluetoothRig()
        rig.setMasks(primary: .max, le: .max)
        rig.command(0x0c56, [1])
        rig.command(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(9)))
        let peer = BluetoothRig.peer(1)
        let handle = rig.connect(peer)
        #expect(handle == 1)
        rig.command(0x200b, [0, 0x10, 0, 0x10, 0, 0, 0])
        rig.command(0x200c, [1, 0])
        rig.link.clearCalls()
        #expect(rig.command(0x0c03) == [complete(0x0c03, [0])])
        // The layer below drops its links, connects and scan itself.
        #expect(rig.layerCalls == [.reset])
        // Gone: the link, the host bits, the masks (LE meta is off by default), the scan.
        #expect(rig.answer(0x0406, [1, 0, 0x13])?.status == 0x02)
        #expect(rig.command(0x1004, [1])[0].returned == [0, 1, 2, 0, 0, 0, 0, 0, 0, 0, 0])
        #expect(rig.command(0x200d, BluetoothRig.createConnection(peer: peer)).count == 1)
        #expect(rig.answer(0x200e)?.status == 0)  // it was pending, as the new command made it
        #expect(rig.controller.counters.linksEndedByReset == 1)
        rig.command(0x0c03)
        #expect(rig.answer(0x200e)?.status == 0x0c)
        for number in 0..<16 { #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(number)))?.status == 0) }
        #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(99)))?.status == 0x07)
        rig.command(0x0c03)
        for number in 0..<16 { #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(number)))?.status == 0) }
    }

    @Test func theMasksGateTheEventsAndNeverTheAnswers() {
        let rig = BluetoothRig()
        let peer = BluetoothRig.peer(1)
        // Default masks: no LE meta event, but the connection and disconnection events.
        rig.link.knownPeers.insert(peer)
        #expect(rig.command(0x200d, BluetoothRig.createConnection(peer: peer)) == [status(0x200d, 0)])
        let handle = rig.connected(peer)
        #expect(handle == 1)
        #expect(rig.events().isEmpty)
        // Event mask with no bit: nothing but the answers.
        rig.command(0x0c01, [UInt8](repeating: 0, count: 8))
        rig.controller.linkDisconnected(handle: 1, reason: 0x13)
        #expect(rig.events().isEmpty)
        #expect(rig.command(0x1009).count == 1)
        // Disconnection Complete (bit 4) alone.
        let again = rig.connect(peer)
        #expect(again == 2)
        rig.command(0x0c01, HciEvents.le64(1 << 4))
        rig.controller.linkDisconnected(handle: 2, reason: 0x13)
        #expect(rig.events() == [BluetoothEvent(code: 0x05, parameters: [0, 2, 0, 0x13])])
    }

    @Test func eachMaskableEventHasItsOwnBit() {
        func firstEvent(bit: Int?, after action: (BluetoothRig) -> Void) -> BluetoothEvent? {
            let rig = BluetoothRig()
            rig.command(0x0c01, HciEvents.le64(bit.map { 1 << UInt64($0) } ?? 0))
            rig.command(0x2001, HciEvents.le64(.max))
            action(rig)
            return rig.events().first { !$0.isComplete && !$0.isStatus }
        }
        let inquiry: (BluetoothRig) -> Void = { rig in
            rig.send(.command(opcode: 0x0401, parameters: [0, 0x8b, 0x9e, 1, 0]))
            rig.advance(milliseconds: 1280)
        }
        #expect(firstEvent(bit: 0, after: inquiry)?.code == 0x01)
        #expect(firstEvent(bit: 1, after: inquiry) == nil)
        let create: (BluetoothRig) -> Void = { $0.send(.command(opcode: 0x0405, parameters: [UInt8](repeating: 1, count: 13))) }
        #expect(firstEvent(bit: 2, after: create)?.code == 0x03)
        #expect(firstEvent(bit: 3, after: create) == nil)
        let name: (BluetoothRig) -> Void = { $0.send(.command(opcode: 0x0419, parameters: [UInt8](repeating: 1, count: 10))) }
        #expect(firstEvent(bit: 6, after: name)?.code == 0x07)
        #expect(firstEvent(bit: 7, after: name) == nil)
        // LE Meta needs bit 61, and the subevent its own bit of the LE mask.
        let scan: (BluetoothRig) -> Void = { rig in
            rig.command(0x200c, [1, 0])
            rig.controller.linkAdvertisement(HciAdvertisingReport(address: BluetoothRig.peer(1), connectable: true, data: [2, 1, 6]))
        }
        #expect(firstEvent(bit: 61, after: scan)?.subevent == 0x02)
        #expect(firstEvent(bit: 60, after: scan) == nil)
    }

    @Test func eachLESubeventHasItsOwnBitOfTheLEMask() {
        let peer = BluetoothRig.peer(1)
        for (subevent, bit) in [(UInt8(0x01), UInt64(0)), (0x02, 1), (0x03, 2), (0x04, 3)] {
            for enabled in [true, false] {
                let rig = BluetoothRig()
                rig.command(0x0c01, HciEvents.le64(1 << 61))
                rig.command(0x2001, HciEvents.le64(enabled ? 1 << bit : 0))
                rig.link.knownPeers.insert(peer)
                rig.command(0x200c, [1, 0])
                var events = rig.command(0x200d, BluetoothRig.createConnection(peer: peer))
                if let handle = rig.connected(peer) {
                    events += rig.events()
                    events += rig.command(0x2013, HciEvents.le16(handle) + HciEvents.le16(0x18) + HciEvents.le16(0x18) + [0, 0, 0xf4, 1, 0, 0, 0, 0])
                    events += rig.command(0x2016, HciEvents.le16(handle))
                }
                rig.controller.linkAdvertisement(HciAdvertisingReport(address: peer, connectable: true, data: [1]))
                events += rig.events()
                #expect(events.contains { $0.subevent == subevent } == enabled, "subevent \(subevent) enabled \(enabled)")
            }
        }
    }

    // MARK: Stored values and ranges

    @Test func theNameClassPageTimeoutAndScanEnableAreStoredAndRead() {
        let rig = BluetoothRig()
        var name = Array("Pixel".utf8) + [0] + Array("hidden".utf8)
        name += [UInt8](repeating: 0x41, count: 248 - name.count)
        rig.command(0x0c13, name)
        #expect(rig.command(0x0c14)[0].returned == [0] + Array("Pixel".utf8) + [UInt8](repeating: 0, count: 243))
        rig.command(0x0c24, [0x0c, 0x01, 0x5a])
        #expect(rig.command(0x0c23)[0].returned == [0, 0x0c, 0x01, 0x5a])
        rig.command(0x0c18, [0x34, 0x12])
        #expect(rig.command(0x0c17)[0].returned == [0, 0x34, 0x12])
        #expect(rig.answer(0x0c18, [0, 0])?.status == 0x12)
        rig.command(0x0c1a, [3])
        #expect(rig.command(0x0c19)[0].returned == [0, 3])
        #expect(rig.answer(0x0c1a, [4])?.status == 0x12)
        #expect(rig.command(0x0c19)[0].returned == [0, 3])
    }

    @Test func settingsThatAreAcceptedWithNoEffectAreCheckedForRange() {
        let rig = BluetoothRig()
        #expect(rig.answer(0x0c05, [3])?.status == 0x12)
        #expect(rig.answer(0x0c0a, [2])?.status == 0x12)
        #expect(rig.answer(0x0c20, [2])?.status == 0x12)
        #expect(rig.answer(0x0c43, [2])?.status == 0x12)
        #expect(rig.answer(0x0c47, [2])?.status == 0x12)
        #expect(rig.answer(0x0c45, [3])?.status == 0x12)
        #expect(rig.answer(0x0c31, [4])?.status == 0x12)
        #expect(rig.answer(0x0c3a, [2, 1, 2, 3])?.status == 0x12)
        #expect(rig.answer(0x0c3a, [2, 1, 2, 3, 4, 5, 6])?.status == 0)
        #expect(rig.answer(0x0c52, [2] + [UInt8](repeating: 0, count: 240))?.status == 0x12)
    }

    @Test func leRandGivesTheSystemsRandomBytes() {
        let rig = BluetoothRig()
        rig.randomBytes = [9, 8, 7, 6, 5, 4, 3, 2]
        #expect(rig.command(0x2018)[0].returned == [0, 9, 8, 7, 6, 5, 4, 3, 2])
        let first = HciController.systemRandom(8), second = HciController.systemRandom(8)
        #expect(first.count == 8 && first != second)
    }

    @Test func theChannelClassificationNeedsAMapOfRealChannels() {
        let rig = BluetoothRig()
        #expect(rig.answer(0x2014, [0, 0, 0, 0, 0])?.status == 0x12)
        #expect(rig.answer(0x2014, [0xff, 0xff, 0xff, 0xff, 0x20])?.status == 0x12)
        #expect(rig.answer(0x2014, [0xff, 0xff, 0xff, 0xff, 0x1f])?.status == 0)
        #expect(rig.answer(0x2005, address)?.status == 0)
    }

    // MARK: Advertising: stored, nothing transmitted

    @Test func advertisingIsStoredAndNothingReachesTheRadio() {
        let rig = BluetoothRig()
        func parameters(type: UInt8 = 0, minimum: UInt16 = 0x800, maximum: UInt16 = 0x800, channels: UInt8 = 7, policy: UInt8 = 0) -> [UInt8] {
            HciEvents.le16(minimum) + HciEvents.le16(maximum) + [type, 0, 0] + [UInt8](repeating: 0, count: 6) + [channels, policy]
        }
        #expect(rig.answer(0x2006, parameters())?.status == 0)
        #expect(rig.answer(0x2006, parameters(type: 5))?.status == 0x12)
        #expect(rig.answer(0x2006, parameters(minimum: 0x1f))?.status == 0x12)
        #expect(rig.answer(0x2006, parameters(minimum: 0x900, maximum: 0x800))?.status == 0x12)
        #expect(rig.answer(0x2006, parameters(maximum: 0x4001))?.status == 0x12)
        #expect(rig.answer(0x2006, parameters(type: 1, minimum: 0, maximum: 0))?.status == 0)
        #expect(rig.answer(0x2006, parameters(channels: 0))?.status == 0x12)
        #expect(rig.answer(0x2006, parameters(channels: 8))?.status == 0x12)
        #expect(rig.answer(0x2006, parameters(policy: 4))?.status == 0x12)
        #expect(rig.answer(0x2008, [31] + [UInt8](repeating: 1, count: 31))?.status == 0)
        #expect(rig.answer(0x2008, [32] + [UInt8](repeating: 1, count: 31))?.status == 0x12)
        #expect(rig.answer(0x2009, [32] + [UInt8](repeating: 1, count: 31))?.status == 0x12)
        #expect(rig.answer(0x200a, [1])?.status == 0)
        #expect(rig.answer(0x200a, [2])?.status == 0x12)
        #expect(rig.layerCalls.isEmpty)
    }

    // MARK: Scan parameters and enable

    @Test func scanParametersAreCheckedAndRefusedWhileScanning() {
        let rig = BluetoothRig()
        func parameters(type: UInt8 = 1, interval: UInt16 = 0x10, window: UInt16 = 0x10, own: UInt8 = 0, policy: UInt8 = 0) -> [UInt8] {
            [type] + HciEvents.le16(interval) + HciEvents.le16(window) + [own, policy]
        }
        #expect(rig.answer(0x200b, parameters())?.status == 0)
        #expect(rig.answer(0x200b, parameters(type: 2))?.status == 0x12)
        #expect(rig.answer(0x200b, parameters(interval: 3, window: 3))?.status == 0x12)
        #expect(rig.answer(0x200b, parameters(interval: 0x4001, window: 0x10))?.status == 0x12)
        #expect(rig.answer(0x200b, parameters(window: 0x4000))?.status == 0x12)
        #expect(rig.answer(0x200b, parameters(interval: 0x4000, window: 0x4000))?.status == 0)
        #expect(rig.answer(0x200b, parameters(own: 4))?.status == 0x12)
        #expect(rig.answer(0x200b, parameters(policy: 2))?.status == 0x12)
        #expect(rig.answer(0x200b, parameters(policy: 1))?.status == 0)
        rig.command(0x200c, [1, 0])
        #expect(rig.answer(0x200b, parameters())?.status == 0x0c)
        #expect(rig.answer(0x200b, parameters(type: 2))?.status == 0x12)
        rig.command(0x200c, [0, 0])
        #expect(rig.answer(0x200b, parameters())?.status == 0)
    }

    @Test func scanEnableDrivesTheRadioScan() {
        let rig = BluetoothRig()
        #expect(rig.answer(0x200c, [2, 0])?.status == 0x12)
        #expect(rig.answer(0x200c, [1, 2])?.status == 0x12)
        #expect(rig.layerCalls.isEmpty)
        #expect(rig.answer(0x200c, [1, 0])?.status == 0)
        #expect(rig.layerCalls == [.scanning(true)])
        #expect(rig.answer(0x200c, [1, 1])?.status == 0)
        #expect(rig.layerCalls == [.scanning(true)])
        #expect(rig.answer(0x200c, [0, 0])?.status == 0)
        #expect(rig.layerCalls == [.scanning(true), .scanning(false)])
        #expect(rig.answer(0x200c, [0, 0])?.status == 0)
        #expect(rig.layerCalls.count == 2)
    }

    @Test func theRadioScanStartsAtMostTwiceASecondHoweverFastTheGuestToggles() {
        let rig = BluetoothRig()
        rig.command(0x200c, [1, 0])
        rig.command(0x200c, [0, 0])
        rig.advance(milliseconds: 100)
        rig.command(0x200c, [1, 0])
        // The stop was at once; the start waits for the half second since the last one.
        #expect(rig.layerCalls == [.scanning(true), .scanning(false)])
        #expect(rig.controller.nextDeadline == rig.now + 400 * BluetoothLimits.nanosecondsPerMillisecond)
        rig.advance(milliseconds: 399)
        #expect(rig.layerCalls.count == 2)
        rig.advance(milliseconds: 1)
        #expect(rig.layerCalls == [.scanning(true), .scanning(false), .scanning(true)])
        #expect(rig.controller.nextDeadline == nil)
        // A storm of toggles over ten seconds starts the scan no more than twice a second.
        rig.link.clearCalls()
        for step in 0..<1000 {
            rig.command(0x200c, [UInt8(step % 2), 0])
            rig.advance(milliseconds: 10)
        }
        let starts = rig.layerCalls.filter { $0 == .scanning(true) }.count
        #expect(starts <= 2 * 10 + 1)
        #expect(starts >= 10)
    }

    @Test func aScanThatIsOffWhenItsStartComesDueNeverStarts() {
        let rig = BluetoothRig()
        rig.command(0x200c, [1, 0])
        rig.command(0x200c, [0, 0])
        rig.command(0x200c, [1, 0])  // waits
        rig.command(0x200c, [0, 0])
        rig.link.clearCalls()
        rig.advance(milliseconds: 1000)
        #expect(rig.layerCalls.isEmpty)
        #expect(rig.controller.nextDeadline == nil)
    }

    // MARK: Inquiry and the BR/EDR commands

    @Test func anInquiryFindsNothingAndEndsAfterItsLength() {
        let rig = BluetoothRig()
        #expect(rig.command(0x0401, [0x00, 0x8b, 0x9e, 1, 0]) == [status(0x0401, 0)])
        #expect(rig.controller.nextDeadline == rig.now + 1_280_000_000)
        #expect(rig.answer(0x0401, [0x00, 0x8b, 0x9e, 1, 0])?.status == 0x0c)
        rig.advance(milliseconds: 1279)
        #expect(rig.events().isEmpty)
        rig.advance(milliseconds: 1)
        #expect(rig.events() == [BluetoothEvent(code: 0x01, parameters: [0])])
        #expect(rig.controller.nextDeadline == nil)
        // A long inquiry ends after at most 15 seconds.
        rig.command(0x0401, [0x33, 0x8b, 0x9e, 0x30, 0])
        #expect(rig.controller.nextDeadline == rig.now + 15 * BluetoothLimits.nanosecondsPerSecond)
    }

    @Test func anInquiryRefusesBadParametersAndCancelsWithoutAnEvent() {
        let rig = BluetoothRig()
        #expect(rig.answer(0x0401, [0x00, 0x8b, 0x9e, 0, 0])?.status == 0x12)
        #expect(rig.answer(0x0401, [0x00, 0x8b, 0x9e, 0x31, 0])?.status == 0x12)
        #expect(rig.answer(0x0401, [0x40, 0x8b, 0x9e, 1, 0])?.status == 0x12)
        #expect(rig.answer(0x0401, [0xff, 0x8a, 0x9e, 1, 0])?.status == 0x12)
        #expect(rig.answer(0x0402)?.status == 0x0c)
        rig.command(0x0401, [0x00, 0x8b, 0x9e, 5, 0])
        #expect(rig.command(0x0402) == [complete(0x0402, [0])])
        rig.advance(milliseconds: 20_000)
        #expect(rig.events().isEmpty)
        #expect(rig.answer(0x0402)?.status == 0x0c)
    }

    @Test func aBrEdrConnectionAndANameRequestTimeOutAtOnce() {
        let rig = BluetoothRig()
        let create = rig.command(0x0405, address + [0x18, 0xcc, 1, 0, 0, 0, 1])
        #expect(create == [status(0x0405, 0), BluetoothEvent(code: 0x03, parameters: [0x04, 0, 0] + address + [1, 0])])
        let request = rig.command(0x0419, address + [1, 0, 0, 0])
        #expect(request.count == 2)
        #expect(request[1] == BluetoothEvent(code: 0x07, parameters: [0x04] + address + [UInt8](repeating: 0, count: 248)))
        #expect(request[1].parameters.count == 255)
    }

    // MARK: The accept list

    @Test func theAcceptListHoldsSixteenEntries() {
        let rig = BluetoothRig()
        for number in 0..<16 { #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(number)))?.status == 0) }
        #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(16)))?.status == 0x07)
        // An entry already in it takes no place.
        #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(3)))?.status == 0)
        #expect(rig.answer(0x2012, BluetoothRig.acceptEntry(BluetoothRig.peer(3)))?.status == 0)
        #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(16)))?.status == 0)
        #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(17)))?.status == 0x07)
        #expect(rig.answer(0x2010)?.status == 0)
        #expect(rig.answer(0x2011, BluetoothRig.acceptEntry(BluetoothRig.peer(17)))?.status == 0)
        // Removing one that is not there succeeds; a type that is no address type does not.
        #expect(rig.answer(0x2012, BluetoothRig.acceptEntry(BluetoothRig.peer(40)))?.status == 0)
        #expect(rig.answer(0x2011, [2] + BluetoothRig.peer(1).bytes)?.status == 0x12)
    }

    @Test func theAcceptListCannotChangeWhileAScanOrAConnectUsesIt() {
        let rig = BluetoothRig()
        let entry = BluetoothRig.acceptEntry(BluetoothRig.peer(1))
        rig.command(0x2011, entry)
        rig.command(0x200b, [0, 0x10, 0, 0x10, 0, 0, 1])
        rig.command(0x200c, [1, 0])
        for opcode in [UInt16(0x2010), 0x2011, 0x2012] {
            #expect(rig.answer(opcode, opcode == 0x2010 ? [] : entry)?.status == 0x0c)
        }
        rig.command(0x200c, [0, 0])
        #expect(rig.answer(0x2010)?.status == 0)
        rig.command(0x2011, entry)
        rig.command(0x200d, BluetoothRig.createConnection(peer: BluetoothRig.peer(1), policy: 1))
        for opcode in [UInt16(0x2010), 0x2011, 0x2012] {
            #expect(rig.answer(opcode, opcode == 0x2010 ? [] : entry)?.status == 0x0c)
        }
        rig.command(0x200e)
        #expect(rig.answer(0x2010)?.status == 0)
        // A scan that does not use the list leaves it free.
        rig.command(0x200b, [0, 0x10, 0, 0x10, 0, 0, 0])
        rig.command(0x200c, [1, 0])
        #expect(rig.answer(0x2011, entry)?.status == 0)
    }
}

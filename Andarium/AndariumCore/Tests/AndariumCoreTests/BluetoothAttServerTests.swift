// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The ATT bridge: the guest is the client and the bridge is the server, answering from its table and asking
/// the radio for values.
struct BluetoothAttServerTests {
    typealias Box = BridgeRig.Box

    static let boxService = BluetoothUUID(bytes16: [0x6b, 0x6f, 0x78, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb])

    static func custom(_ number: UInt8) -> BluetoothUUID {
        BluetoothUUID(bytes16: [0x6b, 0x6f, 0x78, number, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb])
    }

    private func box(maxWriteWithoutResponse: Int = 512) -> (rig: BridgeRig, link: BridgeRig.Link, peripheral: ScriptedPeripheral) {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(1), name: "Box")
        peripheral.maximumWriteWithoutResponse = maxWriteWithoutResponse
        return (rig, rig.link(peripheral), peripheral)
    }

    private func exchangeMTU(_ rig: BridgeRig, _ link: BridgeRig.Link, client: UInt16 = 517) -> [UInt8]? {
        rig.request(link.handle, [0x02] + rig.le(client))
    }

    /// The guest's stack discovers before it writes: any request that needs the table makes the radio discover.
    private func discover(_ rig: BridgeRig, _ link: BridgeRig.Link) {
        _ = rig.request(link.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
    }

    private func error(_ opcode: UInt8, _ handle: UInt16, _ code: UInt8) -> [UInt8] {
        [0x01, opcode, UInt8(handle & 0xff), UInt8(handle >> 8), code]
    }

    // MARK: MTU

    @Test func theServerMTUIsWhatTheRadioWritesPlusThreeAndTheEffectiveOneTheSmallerOfTheTwo() {
        let (rig, link, _) = box()
        #expect(exchangeMTU(rig, link) == [0x03, 0x03, 0x02])  // 512 + 3
        // A second exchange on a link is not supported.
        #expect(exchangeMTU(rig, link) == error(0x02, 0, 0x06))
    }

    @Test func theMTUIsClampedBetween23And517AndTheClientsOwnIsRespected() {
        for (radio, client, server, effective) in [(100, 517, 103, 103), (5, 517, 23, 23), (1000, 517, 517, 517), (512, 100, 515, 100), (512, 10, 515, 23)] {
            let (rig, link, _) = box(maxWriteWithoutResponse: radio)
            #expect(exchangeMTU(rig, link, client: UInt16(client)) == [0x03, UInt8(server & 0xff), UInt8(server >> 8)])
            // A read of the 300 byte value returns what the effective MTU lets through.
            let read = rig.request(link.handle, [0x0a] + rig.le(Box.readable))
            #expect(read?.count == min(effective, 301))
        }
    }

    // MARK: The table

    @Test func theFirstRequestThatNeedsTheTableMakesTheRadioDiscoverAndIsAnsweredAfterIt() {
        let (rig, link, _) = box()
        #expect(!rig.radio.calls.contains(.discover(link.key)))
        _ = exchangeMTU(rig, link)
        #expect(!rig.radio.calls.contains(.discover(link.key)))
        let groups = rig.request(link.handle, [0x10, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28])
        #expect(rig.radio.calls.filter { $0 == .discover(link.key) }.count == 1)
        // The two synthetic services; the box's 128 bit UUID is another item length, so it follows in the next response.
        #expect(groups == [0x11, 6, 0x01, 0, 0x05, 0, 0x00, 0x18, 0x06, 0, 0x09, 0, 0x01, 0x18])
        let next = rig.request(link.handle, [0x10, 0x0a, 0x00, 0xff, 0xff, 0x00, 0x28])
        #expect(next == [0x11, 20, 0x0a, 0, 0x18, 0] + BluetoothAttServerTests.boxService.attBytes)
        #expect(rig.request(link.handle, [0x10, 0x19, 0x00, 0xff, 0xff, 0x00, 0x28]) == error(0x10, 0x19, 0x0a))
        // One discovery serves all of them.
        #expect(rig.radio.calls.filter { $0 == .discover(link.key) }.count == 1)
    }

    @Test func readByGroupTypeAnswersOnlyServiceTypesAndChecksTheRange() {
        let (rig, link, _) = box()
        #expect(rig.request(link.handle, [0x10, 0x01, 0x00, 0xff, 0xff, 0x03, 0x28]) == error(0x10, 1, 0x10))
        #expect(rig.request(link.handle, [0x10, 0x00, 0x00, 0xff, 0xff, 0x00, 0x28]) == error(0x10, 0, 0x01))
        #expect(rig.request(link.handle, [0x10, 0x05, 0x00, 0x01, 0x00, 0x00, 0x28]) == error(0x10, 5, 0x01))
        // Secondary services: none.
        #expect(rig.request(link.handle, [0x10, 0x01, 0x00, 0xff, 0xff, 0x01, 0x28]) == error(0x10, 1, 0x0a))
        // A 128 bit group type of a service.
        let wide = BluetoothUUID(short: 0x2800).bytes16.reversed()
        #expect(rig.request(link.handle, [0x10, 0x01, 0x00, 0x05, 0x00] + wide)?.first == 0x11)
        #expect(rig.request(link.handle, [0x10, 0x01, 0x00]) == error(0x10, 0, 0x04))
    }

    @Test func findInformationListsHandlesWithTheirTypesInOneFormat() {
        let (rig, link, _) = box()
        // The default MTU of 23 holds five items of 16 bit UUIDs.
        #expect(
            rig.request(link.handle, [0x04, 0x01, 0x00, 0xff, 0xff])
                == [0x05, 1, 1, 0, 0x00, 0x28, 2, 0, 0x03, 0x28, 3, 0, 0x00, 0x2a, 4, 0, 0x03, 0x28, 5, 0, 0x01, 0x2a])
        // The box's declaration, then its 128 bit value: the formats differ, so the first response ends there.
        #expect(rig.request(link.handle, [0x04, 0x0b, 0x00, 0x0c, 0x00]) == [0x05, 1, 0x0b, 0, 0x03, 0x28])
        #expect(
            rig.request(link.handle, [0x04, 0x0c, 0x00, 0x0d, 0x00])
                == [0x05, 2, 0x0c, 0] + BluetoothAttServerTests.custom(1).attBytes)
        #expect(rig.request(link.handle, [0x04, 0x19, 0x00, 0xff, 0xff]) == error(0x04, 0x19, 0x0a))
        #expect(rig.request(link.handle, [0x04, 0x05, 0x00, 0x02, 0x00]) == error(0x04, 5, 0x01))
        #expect(rig.request(link.handle, [0x04, 0x05, 0x00]) == error(0x04, 0, 0x04))
    }

    @Test func findByTypeValueFindsServicesByTheirUUID() {
        let (rig, link, _) = box()
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28, 0x00, 0x18]) == [0x07, 1, 0, 5, 0])
        #expect(
            rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28] + BluetoothAttServerTests.boxService.attBytes)
                == [0x07, 0x0a, 0, 0x18, 0])
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28, 0x34, 0x12]) == error(0x06, 1, 0x0a))
        // Only service types: any other is not found.
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x03, 0x28, 0x00, 0x18]) == error(0x06, 1, 0x0a))
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff]) == error(0x06, 0, 0x04))
        // A value of no bytes matches no service.
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28]) == error(0x06, 1, 0x0a))
    }

    @Test func readByTypeAnswersDeclarationsAndSyntheticValuesFromTheTable() {
        let (rig, link, _) = box()
        // Characteristic declarations: the synthetic ones have equal lengths and fit three to a response.
        #expect(
            rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff, 0x03, 0x28])
                == [0x09, 7, 2, 0, 0x02, 0x03, 0x00, 0x00, 0x2a, 4, 0, 0x02, 0x05, 0x00, 0x01, 0x2a, 7, 0, 0x20, 0x08, 0x00, 0x05, 0x2a])
        // The device name by its type: the peer's name.
        #expect(rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff, 0x00, 0x2a]) == [0x09, 5, 3, 0] + Array("Box".utf8))
        // No include declarations, no database hash: not found, so the guest stays off robust caching.
        #expect(rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff, 0x02, 0x28]) == error(0x08, 1, 0x0a))
        #expect(rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff, 0x3a, 0x2b]) == error(0x08, 1, 0x0a))
        // The Service Changed value cannot be read.
        #expect(rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff, 0x05, 0x2a]) == error(0x08, 8, 0x02))
        #expect(rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff, 0x05]) == error(0x08, 0, 0x04))
    }

    @Test func readByTypeOfAValueUUIDReadsTheFirstMatchFromTheRadio() {
        let (rig, link, peripheral) = box()
        let uuid = BluetoothAttServerTests.custom(2).bytes16.reversed()
        let response = rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff] + uuid)
        #expect(response == [0x09, 5, 0x0e, 0, 1, 2, 3])
        #expect(rig.radio.calls.filter { if case .read = $0 { return true } else { return false } }.count == 1)
        // A characteristic that cannot be read does not call the radio.
        rig.radio.clearCalls()
        let writeOnly = BluetoothAttServerTests.custom(3).bytes16.reversed()
        #expect(rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff] + writeOnly) == error(0x08, 0x10, 0x02))
        #expect(rig.radio.calls.isEmpty)
        _ = peripheral
    }

    @Test func aServiceIsFoundByItsFullBluetoothBaseSpellingAsByTheShortOne() {
        let (rig, link, _) = box()
        let base: [UInt8] = [0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00]
        let full = base + [0x01, 0x18, 0x00, 0x00]
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28] + full) == [0x07, 6, 0, 9, 0])
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28, 0x01, 0x18]) == [0x07, 6, 0, 9, 0])
        // A value that is no UUID finds nothing.
        #expect(rig.request(link.handle, [0x06, 0x01, 0x00, 0xff, 0xff, 0x00, 0x28, 0x01, 0x18, 0x00]) == error(0x06, 1, 0x0a))
    }

    @Test func aReadByTypeOfAConfigurationGivesOnePairNotOneForEachCharacteristic() {
        let (rig, link, _) = box()
        // The Service Changed configuration is the first of two (the box's indicating value has another).
        #expect(rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff, 0x02, 0x29]) == [0x09, 4, 9, 0, 0, 0])
        #expect(rig.request(link.handle, [0x08, 0x0a, 0x00, 0xff, 0xff, 0x02, 0x29]) == [0x09, 4, 0x13, 0, 0, 0])
    }

    @Test func aPeripheralValueThatCarriesADeclarationsUUIDIsNotADeclaration() {
        let rig = BridgeRig()
        let odd = ScriptedPeripheral.Characteristic(uuid: BluetoothUUID(short: 0x2803), properties: 0x02, value: [1])
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(3), name: "Odd", services: [.init(uuid: BluetoothUUID(short: 0x1234), characteristics: [odd])])
        let link = rig.link(peripheral)
        // 0x0a service, 0x0b its declaration, 0x0c the value that is of type 0x2803.
        #expect(rig.request(link.handle, [0x08, 0x0c, 0x00, 0x0c, 0x00, 0x03, 0x28]) == error(0x08, 0x0c, 0x0a))
        #expect(rig.radio.calls.filter { if case .read = $0 { return true } else { return false } }.isEmpty)
        // The real declaration is listed, once.
        #expect(rig.request(link.handle, [0x08, 0x0a, 0x00, 0xff, 0xff, 0x03, 0x28]) == [0x09, 7, 0x0b, 0, 0x02, 0x0c, 0, 0x03, 0x28])
    }

    @Test func theDeviceNameIsCutAtACharacterBoundary() {
        let rig = BridgeRig()
        // 300 bytes of three byte characters: 248 falls inside the 83rd.
        let name = String(repeating: "\u{20ac}", count: 100)
        let peripheral = ScriptedPeripheral(key: BridgeRig.key(4), name: name, services: [])
        let link = rig.link(peripheral)
        _ = rig.request(link.handle, [0x02, 0x05, 0x02])
        let value = rig.request(link.handle, [0x0a, 0x03, 0x00]).map { Array($0.dropFirst()) } ?? []
        #expect(value.count == 246)
        #expect(String(validatingUTF8: value.map { CChar(bitPattern: $0) } + [0]) == String(repeating: "\u{20ac}", count: 82))
    }

    // MARK: Reads

    @Test func aListedValueIsCutToWhatTheLengthByteOfTheResponseCanSay() {
        let (rig, link, peripheral) = box()
        _ = exchangeMTU(rig, link)
        let uuid = BluetoothAttServerTests.custom(1).bytes16.reversed()
        let response = rig.request(link.handle, [0x08, 0x01, 0x00, 0xff, 0xff] + uuid)
        #expect(response?.count == 2 + 2 + 253)
        #expect(response?[1] == 255)
        #expect(Array(response?.dropFirst(4) ?? []) == Array(peripheral.services[0].characteristics[0].value.prefix(253)))
    }

    @Test func aReadOfALocalValueNeedsNoRadio() {
        let (rig, link, _) = box()
        #expect(rig.request(link.handle, [0x0a, 0x03, 0x00]) == [0x0b] + Array("Box".utf8))
        #expect(rig.request(link.handle, [0x0a, 0x05, 0x00]) == [0x0b, 0, 0])
        #expect(rig.request(link.handle, [0x0a, 0x02, 0x00]) == [0x0b, 0x02, 0x03, 0x00, 0x00, 0x2a])
        #expect(!rig.radio.calls.contains { if case .read = $0 { return true } else { return false } })
    }

    @Test func aLongValueIsReadOnceAndBlobsSliceTheCachedValue() {
        let (rig, link, peripheral) = box()
        let value = peripheral.services[0].characteristics[0].value
        func radioReads() -> Int { rig.radio.calls.filter { if case .read = $0 { return true } else { return false } }.count }
        // The default MTU of 23 returns 22 bytes of it.
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.readable)) == [0x0b] + value[0..<22])
        #expect(radioReads() == 1)
        #expect(rig.request(link.handle, [0x0c] + rig.le(Box.readable) + rig.le(22)) == [0x0d] + value[22..<44])
        #expect(rig.request(link.handle, [0x0c] + rig.le(Box.readable) + rig.le(278)) == [0x0d] + value[278..<300])
        #expect(radioReads() == 1)
        // A blob at the end is empty, past it an invalid offset.
        #expect(rig.request(link.handle, [0x0c] + rig.le(Box.readable) + rig.le(300)) == [0x0d])
        #expect(rig.request(link.handle, [0x0c] + rig.le(Box.readable) + rig.le(301)) == error(0x0c, Box.readable, 0x07))
        // A blob at offset 0 reads again.
        #expect(rig.request(link.handle, [0x0c] + rig.le(Box.readable) + rig.le(0)) == [0x0d] + value[0..<22])
        #expect(radioReads() == 2)
        // With the MTU the radio allows, the whole value comes at once.
        _ = exchangeMTU(rig, link)
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.readable)) == [0x0b] + value)
    }

    @Test func aBlobBeyondTheStartWithNothingCachedReadsFirst() {
        let (rig, link, peripheral) = box()
        let value = peripheral.services[0].characteristics[0].value
        #expect(rig.request(link.handle, [0x0c] + rig.le(Box.readable) + rig.le(22)) == [0x0d] + value[22..<44])
        #expect(rig.radio.calls.contains { if case .read = $0 { return true } else { return false } })
    }

    @Test func theReadCacheHoldsAtMost64KiBAndForgetsTheLeastRecentlyRead() {
        let rig = BridgeRig()
        let characteristics = (0..<200).map {
            ScriptedPeripheral.Characteristic(
                uuid: BluetoothAttServerTests.custom(UInt8($0 & 0xff)), properties: 0x02, value: [UInt8](repeating: UInt8($0 & 0xff), count: 512))
        }
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(2), name: "Big", services: [.init(uuid: BluetoothAttServerTests.boxService, characteristics: characteristics)])
        let link = rig.link(peripheral)
        _ = exchangeMTU(rig, link)
        // Each characteristic takes two handles after the service's: values at 0x0c, 0x0e, ...
        for index in 0..<200 { _ = rig.request(link.handle, [0x0a] + rig.le(UInt16(0x0c + 2 * index))) }
        let reads = { rig.radio.calls.filter { if case .read = $0 { return true } else { return false } }.count }
        #expect(reads() == 200)
        // 128 values of 512 bytes are 64 KiB: the last 128 are cached, the first is not.
        _ = rig.request(link.handle, [0x0c] + rig.le(0x0c) + rig.le(100))
        #expect(reads() == 201)
        let before = reads()
        _ = rig.request(link.handle, [0x0c] + rig.le(UInt16(0x0c + 2 * 199)) + rig.le(100))
        #expect(reads() == before)
    }

    @Test func aReadOfWhatCannotBeReadOrIsNotThereIsAnError() {
        let (rig, link, _) = box()
        #expect(rig.request(link.handle, [0x0a, 0x00, 0x00]) == error(0x0a, 0, 0x01))
        #expect(rig.request(link.handle, [0x0a, 0x19, 0x00]) == error(0x0a, 0x19, 0x01))
        #expect(rig.request(link.handle, [0x0a, 0xff, 0xff]) == error(0x0a, 0xffff, 0x01))
        #expect(rig.request(link.handle, [0x0a, 0x08, 0x00]) == error(0x0a, 8, 0x02))  // Service Changed
        #expect(rig.request(link.handle, [0x0a, 0x10, 0x00]) == error(0x0a, 0x10, 0x02))  // write only
        #expect(rig.request(link.handle, [0x0a, 0x0a]) == error(0x0a, 0, 0x04))
        #expect(rig.request(link.handle, [0x0c, 0x0c, 0x00]) == error(0x0c, 0, 0x04))
        // An encrypted characteristic: the peer's error reaches the guest.
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.encrypted)) == error(0x0a, Box.encrypted, 0x05))
    }

    @Test func aDescriptorOfTheRadioIsReadFromTheRadio() {
        let (rig, link, _) = box()
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.description)) == [0x0b] + Array("Label".utf8))
    }

    @Test func readMultipleAndUnknownRequestsAreNotSupported() {
        let (rig, link, _) = box()
        #expect(rig.request(link.handle, [0x0e, 0x03, 0x00, 0x05, 0x00]) == error(0x0e, 0, 0x06))
        #expect(rig.request(link.handle, [0x20, 0x03, 0x00, 0x05, 0x00]) == error(0x20, 0, 0x06))
        #expect(rig.request(link.handle, [0x30, 1, 2]) == error(0x30, 0, 0x06))
        // Commands and responses it does not know are ignored; so is a signed write.
        #expect(rig.att(link.handle, [0x40, 1, 2]).isEmpty)
        #expect(rig.att(link.handle, [0xd2, 0x0e, 0x00, 1, 2, 3]).isEmpty)
        #expect(rig.att(link.handle, [0x0b, 1]).isEmpty)
        #expect(rig.att(link.handle, [0x1b, 0x03, 0x00, 1]).isEmpty)
    }

    // MARK: Writes

    @Test func aWriteRequestIsAWriteWithResponseAtTheRadio() {
        let (rig, link, peripheral) = box()
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.writable) + [4, 5, 6]) == [0x13])
        #expect(rig.radio.calls.contains { if case .write(_, _, [4, 5, 6], true) = $0 { return true } else { return false } })
        #expect(peripheral.received.last?.value == [4, 5, 6])
        // A write drops what was cached of the value.
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.writable)) == [0x0b, 4, 5, 6])
    }

    @Test func aWriteThatTheAttributeOrTheValueOrThePeerRefusesIsAnError() {
        let (rig, link, _) = box(maxWriteWithoutResponse: 514)
        _ = exchangeMTU(rig, link)
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.readable) + [1]) == error(0x12, Box.readable, 0x03))
        #expect(rig.request(link.handle, [0x12, 0x00, 0x00, 1]) == error(0x12, 0, 0x01))
        #expect(rig.request(link.handle, [0x12, 0x40, 0x00, 1]) == error(0x12, 0x40, 0x01))
        #expect(rig.request(link.handle, [0x12, 0x03, 0x00, 1]) == error(0x12, 3, 0x03))  // the device name
        #expect(rig.request(link.handle, [0x12, 0x0b, 0x00, 1]) == error(0x12, 0x0b, 0x03))  // a declaration
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.writable) + [UInt8](repeating: 1, count: 513)) == error(0x12, Box.writable, 0x0d))
        #expect(rig.request(link.handle, [0x12, 0x0e]) == error(0x12, 0, 0x04))
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.encrypted) + [1]) == error(0x12, Box.encrypted, 0x05))
        // 512 bytes are allowed.
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.writable) + [UInt8](repeating: 1, count: 512)) == [0x13])
    }

    @Test func aValueLongerThanTheRadioWritesIsRefused() {
        let (rig, link, peripheral) = box()
        peripheral.maximumWriteWithResponse = 20
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.writable) + [UInt8](repeating: 1, count: 20)) == [0x13])
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.writable)) == [0x13])
    }

    @Test func aWriteCommandIsAWriteWithoutResponseAndAnAttributeThatCannotTakeOneIsIgnored() {
        let (rig, link, peripheral) = box()
        // A command before the table exists names a handle the guest cannot know: dropped.
        #expect(rig.att(link.handle, [0x52] + rig.le(Box.noResponse) + [1]).isEmpty)
        #expect(peripheral.received.isEmpty)
        discover(rig, link)
        #expect(rig.att(link.handle, [0x52] + rig.le(Box.noResponse) + [9, 8, 7]).isEmpty)
        #expect(peripheral.received.last?.withResponse == false)
        #expect(peripheral.received.last?.value == [9, 8, 7])
        let before = peripheral.received.count
        _ = rig.att(link.handle, [0x52] + rig.le(Box.readable) + [1])  // no such property
        _ = rig.att(link.handle, [0x52, 0x70, 0x00, 1])  // no such handle
        _ = rig.att(link.handle, [0x52, 0x10])  // too short
        _ = rig.att(link.handle, [0x52] + rig.le(Box.noResponse) + [UInt8](repeating: 1, count: 600))  // too long
        #expect(peripheral.received.count == before)
        #expect(rig.bridge.counters.writesWithoutResponseDropped >= 3)
    }

    @Test func writesWithoutResponseGoInOrderAndTheGuestIsHeldByItsCredits() {
        let (rig, link, peripheral) = box()
        discover(rig, link)
        // The box takes eight writes, then asks the sender to wait for its ready signal.
        for number in 0..<24 {
            // The guest's stack sends only while it has credits.
            while rig.controller.state.creditsInUse >= BluetoothLimits.leCredits { rig.advance(milliseconds: 5) }
            rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [UInt8(number)])))
            rig.advance(milliseconds: 1)
            // The guest stops at 16 credits: what the controller holds is never more than that.
            #expect(rig.controller.state.creditsInUse <= BluetoothLimits.leCredits)
        }
        rig.advance(milliseconds: 100)
        rig.advance(milliseconds: 100)
        rig.advance(milliseconds: 100)
        #expect(peripheral.received.filter { !$0.withResponse }.map { $0.value[0] } == (0..<24).map { UInt8($0) })
        #expect(rig.controller.state.creditsInUse == 0)
        #expect(rig.controller.violation == nil)
    }

    @Test func theGuestsCreditsAreHeldWhileWritesWaitAndTheQueueIsBounded() {
        let (rig, link, peripheral) = box()
        discover(rig, link)
        peripheral.writeBurst = 1
        // The first goes to the radio, the next ones wait for its ready signal (which this test withholds).
        rig.radio.silent.insert(peripheral.key)
        for number in 0..<16 {
            rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [UInt8(number)])))
        }
        // Only the last fragment of an ATT command holds its credit: 15 of 16 packets are held, one went on.
        #expect(rig.controller.state.links[link.handle]?.held == 15)
        // The 17th packet is beyond the guest's credits: dropped and counted.
        let before = rig.controller.counters.aclOverCredit
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [99])))
        #expect(rig.controller.counters.aclOverCredit == before + 1)
    }

    // MARK: Subscriptions

    @Test func aCCCDWriteSubscribesAtTheRadioAndValuesArriveAsNotifications() {
        let rig = BridgeRig()
        let heart = rig.link(ScriptedPeripheral.heartRate(key: BridgeRig.key(3)))
        // 0x0a service, 0x0b declaration, 0x0c measurement, 0x0d its CCCD.
        #expect(rig.request(heart.handle, [0x0a, 0x0d, 0x00]) == [0x0b, 0, 0])
        #expect(rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x01, 0x00]) == [0x13])
        #expect(rig.radio.calls.contains { if case .setNotify(_, _, true) = $0 { return true } else { return false } })
        #expect(rig.request(heart.handle, [0x0a, 0x0d, 0x00]) == [0x0b, 1, 0])
        rig.advance(milliseconds: 350)
        let notifications = rig.take(heart.handle)
        #expect(notifications.count >= 3)
        #expect(notifications.allSatisfy { $0.count == 5 && $0[0] == 0x1b && $0[1] == 0x0c && $0[2] == 0 })
        // In order, none lost.
        #expect(zip(notifications, notifications.dropFirst()).allSatisfy { $1[4] == $0[4] &+ 1 })
        // Off again: no more.
        #expect(rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x00, 0x00]) == [0x13])
        rig.advance(milliseconds: 500)
        #expect(rig.take(heart.handle).isEmpty)
    }

    @Test func aCCCDWriteChecksItsValueAndTheRadiosAnswer() {
        let rig = BridgeRig()
        let heart = rig.link(ScriptedPeripheral.heartRate(key: BridgeRig.key(3)))
        #expect(rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x01]) == error(0x12, 0x0d, 0x0d))
        #expect(rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x04, 0x00]) == error(0x12, 0x0d, 0x13))
        #expect(rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x01, 0x00, 0x00]) == error(0x12, 0x0d, 0x0d))
        // Service Changed takes indications only.
        #expect(rig.request(heart.handle, [0x12, 0x09, 0x00, 0x01, 0x00]) == error(0x12, 9, 0x13))
        #expect(rig.request(heart.handle, [0x12, 0x09, 0x00, 0x02, 0x00]) == [0x13])
        #expect(rig.request(heart.handle, [0x0a, 0x09, 0x00]) == [0x0b, 2, 0])
        // Enabling again while the radio is already notifying asks nothing of it.
        _ = rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x01, 0x00])
        rig.radio.clearCalls()
        #expect(rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x01, 0x00]) == [0x13])
        #expect(rig.radio.calls.isEmpty)
    }

    @Test func aConfigurationKeepsTheGuestsModeAndDeliveryUsesWhatTheCharacteristicDoes() {
        let (rig, link, peripheral) = box()
        // The box's value at 0x12 indicates and does not notify. Any of the three modes enables, and the guest's is kept.
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x01, 0x00]) == [0x13])
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.indicateCCCD)) == [0x0b, 1, 0])
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x03, 0x00]) == [0x13])
        #expect(rig.request(link.handle, [0x0a] + rig.le(Box.indicateCCCD)) == [0x0b, 3, 0])
        // The value comes as an indication, which is what the characteristic does.
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [1])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1d] + rig.le(Box.indicate) + [1]])
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x00, 0x00]) == [0x13])
        // The heart rate value notifies and does not indicate: the indicate bit is taken, and the value is a notification.
        let rigHeart = BridgeRig()
        let heart = rigHeart.link(ScriptedPeripheral.heartRate(key: BridgeRig.key(3)))
        #expect(rigHeart.request(heart.handle, [0x12, 0x0d, 0x00, 0x02, 0x00]) == [0x13])
        #expect(rigHeart.request(heart.handle, [0x0a, 0x0d, 0x00]) == [0x0b, 2, 0])
        rigHeart.radio.notify(BridgeRig.key(3), service: 0, characteristic: 0, value: [0x42])
        rigHeart.settle()
        #expect(rigHeart.take(heart.handle) == [[0x1b, 0x0c, 0x00, 0x42]])
        // A mode with a bit that no configuration has is still refused.
        #expect(rigHeart.request(heart.handle, [0x12, 0x0d, 0x00, 0x04, 0x00]) == error(0x12, 0x0d, 0x13))
    }

    @Test func aConfirmationWithMoreThanTheOpcodeIsMalformedAndConfirmsNothing() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x02, 0x00])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [1])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [2])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1d] + rig.le(Box.indicate) + [1]])
        #expect(rig.att(link.handle, [0x1e, 0x00]).isEmpty)
        #expect(rig.bridge.counters.attMalformed == 1)
        // The first indication is still outstanding: the second waits for a proper confirmation.
        #expect(rig.att(link.handle, [0x1e]) == [[0x1d] + rig.le(Box.indicate) + [2]])
    }

    @Test func aWriteCommandLongerThanTheMTUIsDroppedLikeAnyOtherPDUThatLong() {
        let (rig, link, peripheral) = box()
        discover(rig, link)
        // The MTU is 23: a command of 23 bytes (20 of value) goes, one of 24 does not.
        #expect(rig.att(link.handle, [0x52] + rig.le(Box.noResponse) + [UInt8](repeating: 1, count: 20)).isEmpty)
        #expect(peripheral.received.count == 1)
        let before = rig.bridge.counters.writesWithoutResponseDropped
        #expect(rig.att(link.handle, [0x52] + rig.le(Box.noResponse) + [UInt8](repeating: 2, count: 21)).isEmpty)
        #expect(peripheral.received.count == 1)
        #expect(rig.bridge.counters.writesWithoutResponseDropped == before + 1)
        // After the MTU is exchanged, the longer one goes.
        _ = exchangeMTU(rig, link)
        #expect(rig.att(link.handle, [0x52] + rig.le(Box.noResponse) + [UInt8](repeating: 3, count: 21)).isEmpty)
        #expect(peripheral.received.count == 2)
    }

    @Test func aCommandThatWaitedIsCheckedAgainstWhatTheRadioWritesWhenItIsSent() {
        let (rig, link, peripheral) = box()
        discover(rig, link)
        peripheral.writeBurst = 1
        // The first goes; the second waits for the radio's ready signal.
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [1])))
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [UInt8](repeating: 2, count: 10))))
        #expect(peripheral.received.count == 1)
        // The radio's limit fell meanwhile: the command is dropped when it would be sent, and its credit is returned.
        peripheral.maximumWriteWithoutResponse = 3
        rig.advance(milliseconds: 50)
        #expect(peripheral.received.count == 1)
        #expect(rig.bridge.counters.writesWithoutResponseDropped == 1)
        #expect(rig.controller.state.creditsInUse == 0)
    }

    @Test func anIndicationIsSentOneAtATimeAndWaitsForItsConfirmation() {
        let (rig, link, peripheral) = box()
        #expect(rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x02, 0x00]) == [0x13])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [1])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [2])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [3])
        rig.settle()
        #expect(rig.take(link.handle) == [[0x1d] + rig.le(Box.indicate) + [1]])
        #expect(rig.att(link.handle, [0x1e]) == [[0x1d] + rig.le(Box.indicate) + [2]])
        #expect(rig.att(link.handle, [0x1e]) == [[0x1d] + rig.le(Box.indicate) + [3]])
        #expect(rig.att(link.handle, [0x1e]).isEmpty)
        // A confirmation of nothing is ignored.
        #expect(rig.att(link.handle, [0x1e]).isEmpty)
        #expect(rig.bridge.linkCount == 1)
    }

    @Test func theGuestThatDoesNotConfirmWithin30SecondsLosesTheLink() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x02, 0x00])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [1])
        rig.settle()
        #expect(rig.take(link.handle).count == 1)
        rig.advance(milliseconds: 29_000)
        #expect(rig.bridge.linkCount == 1)
        rig.advance(milliseconds: 1_100)
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        #expect(rig.radio.calls.contains(.disconnect(link.key)))
    }

    @Test func atMost32IndicationsWaitBehindTheOneOutstandingAndTheNewestIsDropped() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x02, 0x00])
        for number in 0..<40 { rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [UInt8(number)]) }
        rig.settle()
        var values: [UInt8] = rig.take(link.handle).map { $0.last! }
        for _ in 0..<40 {
            values += rig.att(link.handle, [0x1e]).map { $0.last! }
        }
        #expect(values == (0..<33).map { UInt8($0) })
        #expect(rig.bridge.counters.indicationsDropped == 7)
    }

    @Test func aValueForACharacteristicTheGuestDidNotSubscribeToIsDropped() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x0a, 0x03, 0x00])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 0, value: [1, 2, 3])
        rig.settle()
        #expect(rig.take(link.handle).isEmpty)
        #expect(rig.bridge.counters.valuesUnsubscribed == 1)
    }

    @Test func aNotificationIsCutToWhatTheMTUCarries() {
        let rig = BridgeRig()
        let heart = rig.link(ScriptedPeripheral.heartRate(key: BridgeRig.key(3)))
        _ = rig.request(heart.handle, [0x12, 0x0d, 0x00, 0x01, 0x00])
        rig.radio.notify(heart.key, service: 0, characteristic: 0, value: [UInt8](repeating: 7, count: 100))
        rig.settle()
        let pdus = rig.take(heart.handle).filter { $0.count > 5 }
        #expect(pdus.first?.count == 23)
        #expect(rig.bridge.counters.valuesCut >= 1)
    }

    @Test func aNotificationForTheCharacteristicBeingReadAnswersTheRead() {
        let rig = BridgeRig()
        let characteristic = ScriptedPeripheral.Characteristic(
            uuid: BluetoothUUID(short: 0x2a37), properties: 0x12, value: [1],
            descriptors: [.init(uuid: BluetoothUUID(short: 0x2902))])
        let peripheral = ScriptedPeripheral(
            key: BridgeRig.key(3), name: "Both", services: [.init(uuid: BluetoothUUID(short: 0x180d), characteristics: [characteristic])])
        let link = rig.link(peripheral)
        // 0x0a service, 0x0b declaration, 0x0c value, 0x0d CCCD.
        _ = rig.request(link.handle, [0x12, 0x0d, 0x00, 0x01, 0x00])
        rig.radio.latency = 50 * BluetoothLimits.nanosecondsPerMillisecond
        // A read the radio has not answered yet; a value of the peer arrives first and is the read's answer.
        rig.sendPDU(link.handle, channel: 4, [0x0a, 0x0c, 0x00])
        rig.radio.notify(link.key, service: 0, characteristic: 0, value: [0x11, 0x22])
        rig.settle()
        #expect(rig.take(link.handle).first == [0x0b, 0x11, 0x22])
        // The radio's own answer (the value it read), when it comes, is a value for no read: a notification.
        rig.advance(milliseconds: 100)
        #expect(rig.take(link.handle) == [[0x1b, 0x0c, 0x00, 0x01]])
    }

    // MARK: Prepared writes

    @Test func preparedWritesAreEchoedAssembledAndWrittenInOrderOnExecute() {
        let (rig, link, peripheral) = box()
        let handle = Box.writable
        #expect(rig.request(link.handle, [0x16] + rig.le(handle) + rig.le(0) + [1, 2, 3]) == [0x17] + rig.le(handle) + rig.le(0) + [1, 2, 3])
        #expect(rig.request(link.handle, [0x16] + rig.le(handle) + rig.le(3) + [4, 5]) == [0x17] + rig.le(handle) + rig.le(3) + [4, 5])
        #expect(peripheral.received.isEmpty)
        #expect(rig.request(link.handle, [0x18, 0x01]) == [0x19])
        #expect(peripheral.received.map(\.value) == [[1, 2, 3, 4, 5]])
        // Executing again writes nothing.
        #expect(rig.request(link.handle, [0x18, 0x01]) == [0x19])
        #expect(peripheral.received.count == 1)
    }

    @Test func preparedWritesOfSeveralAttributesAreWrittenInOrderAndTheFirstFailureIsTheError() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(0) + [1])
        _ = rig.request(link.handle, [0x16] + rig.le(Box.encrypted) + rig.le(0) + [2])
        _ = rig.request(link.handle, [0x16] + rig.le(Box.described) + rig.le(0) + [3])
        // The second attribute fails (and the described one is not writable: refused at prepare).
        #expect(rig.request(link.handle, [0x18, 0x01]) == error(0x18, Box.encrypted, 0x05))
        #expect(peripheral.received.map(\.value) == [[1]])
    }

    @Test func aPreparedWriteWithAGapIsAnInvalidOffsetOnExecuteAndWritesNothing() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(0) + [1, 2])
        _ = rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(5) + [3])
        #expect(rig.request(link.handle, [0x18, 0x01]) == error(0x18, Box.writable, 0x07))
        #expect(peripheral.received.isEmpty)
        // The queue is gone: an execute now writes nothing.
        #expect(rig.request(link.handle, [0x18, 0x01]) == [0x19])
        #expect(peripheral.received.isEmpty)
    }

    @Test func cancellingClearsThePreparedWrites() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(0) + [1, 2])
        #expect(rig.request(link.handle, [0x18, 0x00]) == [0x19])
        #expect(rig.request(link.handle, [0x18, 0x01]) == [0x19])
        #expect(peripheral.received.isEmpty)
        #expect(rig.request(link.handle, [0x18, 0x02]) == error(0x18, 0, 0x04))
        #expect(rig.request(link.handle, [0x18]) == error(0x18, 0, 0x04))
    }

    @Test func aPreparedWriteIsCheckedWhenItIsPrepared() {
        let (rig, link, _) = box(maxWriteWithoutResponse: 514)
        _ = exchangeMTU(rig, link)
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.readable) + rig.le(0) + [1]) == error(0x16, Box.readable, 0x03))
        #expect(rig.request(link.handle, [0x16] + rig.le(0x40) + rig.le(0) + [1]) == error(0x16, 0x40, 0x01))
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(513) + [1]) == error(0x16, Box.writable, 0x07))
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(500) + [UInt8](repeating: 1, count: 13)) == error(0x16, Box.writable, 0x0d))
        // The CCCD is not written in pieces.
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.indicateCCCD) + rig.le(0) + [1, 0]) == error(0x16, Box.indicateCCCD, 0x03))
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable)) == error(0x16, 0, 0x04))
    }

    @Test func thePrepareQueueHolds64EntriesAnd8KiB() {
        var (rig, link, _) = box()
        // 64 entries of one byte.
        for index in 0..<64 {
            #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(UInt16(index)) + [1])?.first == 0x17)
        }
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(64) + [1]) == error(0x16, Box.writable, 0x09))
        _ = rig.request(link.handle, [0x18, 0x00])
        // 8 KiB of data: sixteen of 512 bytes with the biggest MTU.
        (rig, link, _) = box(maxWriteWithoutResponse: 514)
        _ = exchangeMTU(rig, link)
        for _ in 0..<16 {
            #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(0) + [UInt8](repeating: 1, count: 512))?.first == 0x17)
        }
        #expect(rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(0) + [1]) == error(0x16, Box.writable, 0x09))
        #expect(rig.bridge.counters.preparedWritesRefused == 1)
    }

    // MARK: Deadlines

    @Test func aDiscoveryThatCompletesAfter20SecondsIsATimeoutEvenWhenItsAnswerComesBeforeTheTick() {
        let (rig, link, _) = box()
        rig.radio.latency = 21 * BluetoothLimits.nanosecondsPerSecond
        rig.sendPDU(link.handle, channel: 4, [0x04, 1, 0, 1, 0])
        // The radio's answer is delivered first in this step, at 21 s, before the bridge's timer is looked at.
        rig.advance(milliseconds: 21_000)
        #expect(rig.take(link.handle) == [error(0x04, 0, 0x0e)])
        #expect(rig.bridge.counters.discoveryFailures == 1)
        // The late answer built nothing: the next request discovers again.
        rig.sendPDU(link.handle, channel: 4, [0x04, 1, 0, 1, 0])
        #expect(rig.radio.calls.filter { $0 == .discover(link.key) }.count == 2)
    }

    @Test func aGuestRequestHasOneDeadlineHoweverManyRadioOperationsServeIt() {
        let rig = BridgeRig()
        let peripheral = ScriptedPeripheral.box(key: BridgeRig.key(1), name: "Box")
        peripheral.services[0].characteristics[0].properties = 0x0a
        let link = rig.link(peripheral)
        discover(rig, link)
        // Two attributes are prepared and executed together; the radio takes 20 seconds for each write.
        _ = rig.request(link.handle, [0x16] + rig.le(0x0c) + rig.le(0) + [1])
        _ = rig.request(link.handle, [0x16] + rig.le(Box.writable) + rig.le(0) + [2])
        rig.radio.latency = 20 * BluetoothLimits.nanosecondsPerSecond
        rig.sendPDU(link.handle, channel: 4, [0x18, 0x01])
        rig.advance(milliseconds: 25_000)
        #expect(rig.bridge.linkCount == 1)
        // The first write completed at 20 s; the request's 30 seconds are over before the second does.
        rig.advance(milliseconds: 6_000)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.take(link.handle).isEmpty)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aRequestsThirtySecondsRunFromItsReceiptWhileItWaitsBehindAnother() {
        let (rig, link, _) = box()
        discover(rig, link)
        let second = BluetoothLimits.nanosecondsPerSecond
        rig.radio.latency = 29 * second
        rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
        rig.advance(milliseconds: 1_000)
        // Received at 1 s, behind a read the radio answers at 29 s; its own read would take 40 s.
        rig.sendPDU(link.handle, channel: 4, [0x0a] + rig.le(Box.readable))
        rig.radio.latency = 40 * second
        for _ in 0..<29 { rig.advance(milliseconds: 1_000) }
        #expect(rig.take(link.handle).count == 1)
        #expect(rig.bridge.linkCount == 1)
        // Thirty seconds after its receipt the link ends, not thirty after the first answer.
        rig.advance(milliseconds: 2_000)
        #expect(rig.bridge.linkCount == 0)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aDiscoveryThatExpiresWithTheGuestsDeadlineDoesNotClearIt() {
        let (rig, link, _) = box()
        rig.radio.latency = 3600 * BluetoothLimits.nanosecondsPerSecond
        rig.sendPDU(link.handle, channel: 4, [0x04, 1, 0, 1, 0])
        // The first look at the timers is at 31 s: the discovery's 20 and the request's 30 are both over, and the one
        // that ends the link is judged first, so the discovery's failure does not answer the request.
        rig.advance(milliseconds: 31_000)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.take(link.handle).isEmpty)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func aConfirmationAfterItsDeadlineIsNoConfirmation() {
        let (rig, link, peripheral) = box()
        _ = rig.request(link.handle, [0x12] + rig.le(Box.indicateCCCD) + [0x02, 0x00])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [1])
        rig.radio.notify(peripheral.key, service: 0, characteristic: 3, value: [2])
        rig.settle()
        #expect(rig.take(link.handle).count == 1)
        // The guest's confirmation arrives at 31 s, before any timer was looked at.
        rig.now += 31 * BluetoothLimits.nanosecondsPerSecond
        rig.send(.acl(handleAndFlags: link.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x1e])))
        rig.settle()
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.take(link.handle).isEmpty)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
    }

    @Test func writesWithoutResponseHeldFor30SecondsEndTheLinkAndReturnTheirCredits() {
        let rig = BridgeRig()
        let stalled = ScriptedPeripheral.box(key: BridgeRig.key(1))
        let a = rig.link(stalled)
        let b = rig.link(ScriptedPeripheral.heartRate(key: BridgeRig.key(3)))
        discover(rig, a)
        _ = rig.request(b.handle, [0x04, 0x01, 0x00, 0x01, 0x00])
        // A radio that never becomes ready for another write: every write waits, holding its credit.
        stalled.writeBurst = 0
        for number in 0..<16 {
            rig.send(.acl(handleAndFlags: a.handle | 0x2000, data: L2capChannel.frame(channel: 4, payload: [0x52] + rig.le(Box.noResponse) + [UInt8(number)])))
        }
        rig.advance(milliseconds: 20)
        #expect(rig.controller.state.creditsInUse == BluetoothLimits.leCredits)
        // The other link's request is refused while the credits are held.
        #expect(rig.att(b.handle, [0x0a, 0x03, 0x00]).isEmpty)
        rig.advance(milliseconds: 29_000)
        #expect(rig.bridge.linkCount == 2)
        rig.advance(milliseconds: 2_000)
        #expect(rig.bridge.linkCount == 1)
        #expect(BridgeRig.disconnections(rig.takeEvents()).map(\.1) == [0x08])
        #expect(rig.controller.state.creditsInUse == 0)
        #expect(rig.request(b.handle, [0x0a, 0x03, 0x00]) == [0x0b] + Array("Heart".utf8))
    }

    @Test func aLinkEndedByTwoDeadlinesInOneTickIsCountedOnce() {
        let (rig, link, _) = box()
        rig.radio.latency = 3600 * BluetoothLimits.nanosecondsPerSecond
        // A first discovery fails; the guest's next request starts a second, and both its deadlines pass in one step.
        rig.sendPDU(link.handle, channel: 4, [0x04, 1, 0, 1, 0])
        rig.advance(milliseconds: 20_100)
        #expect(rig.take(link.handle) == [error(0x04, 0, 0x0e)])
        rig.sendPDU(link.handle, channel: 4, [0x04, 1, 0, 1, 0])
        rig.advance(milliseconds: 60_000)
        #expect(rig.bridge.linkCount == 0)
        #expect(rig.bridge.counters.linksEndedByViolation == 1)
    }
}

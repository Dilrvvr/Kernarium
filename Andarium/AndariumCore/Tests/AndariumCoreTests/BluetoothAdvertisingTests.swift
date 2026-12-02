// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// Core Bluetooth gives no raw advertising bytes: the bridge builds legacy AD structures from the keys.
struct BluetoothAdvertisingTests {
    private static let peer = PeerKey(bytes: [1])

    private func synthesize(
        connectable: Bool = true, name: String? = nil, manufacturer: [UInt8]? = nil, serviceData: [Advertisement.ServiceData] = [],
        services: [BluetoothUUID] = [], overflow: [BluetoothUUID] = [], solicited: [BluetoothUUID] = [], power: Int8? = nil
    ) -> SynthesizedAdvertising {
        Advertising.synthesize(
            Advertisement(
                peer: BluetoothAdvertisingTests.peer, connectable: connectable, localName: name, manufacturerData: manufacturer,
                serviceData: serviceData, serviceUUIDs: services, overflowServiceUUIDs: overflow, solicitedServiceUUIDs: solicited,
                txPower: power))
    }

    @Test func aConnectableAdvertisementHasFlags06AndANonConnectableOneHasFlags04() {
        #expect(synthesize().data == [2, 0x01, 0x06])
        #expect(synthesize(connectable: false).data == [2, 0x01, 0x04])
        #expect(synthesize().scanResponse.isEmpty)
    }

    @Test func aHeartRatePeripheralIsFlagsAServiceListAndTheName() {
        let ad = synthesize(name: "Heart", services: [BluetoothUUID(short: 0x180d)])
        #expect(ad.data == [2, 0x01, 0x06, 3, 0x03, 0x0d, 0x18, 6, 0x09] + Array("Heart".utf8))
        #expect(ad.scanResponse.isEmpty)
        #expect(ad.dropped == 0)
    }

    @Test func theFieldsComeInTheOrderOfTheDesign() {
        let ad = synthesize(
            name: "N", manufacturer: [0x4c, 0x00, 1], serviceData: [.init(uuid: BluetoothUUID(short: 0xfeaa), data: [9])],
            services: [BluetoothUUID(short: 0x1234)], overflow: [BluetoothUUID(short: 0x5678)], solicited: [BluetoothUUID(short: 0x9abc)],
            power: -12)
        #expect(
            ad.data == [
                2, 0x01, 0x06,  // flags
                3, 0x03, 0x34, 0x12,  // a complete list of 16 bit UUIDs
                3, 0x02, 0x78, 0x56,  // the overflow UUIDs: an incomplete list
                2, 0x0a, 0xf4,  // tx power -12
                4, 0x16, 0xaa, 0xfe, 9,  // service data
                4, 0xff, 0x4c, 0x00, 1,  // manufacturer data
                3, 0x14, 0xbc, 0x9a,  // a solicited UUID
                2, 0x09, 0x4e,  // the name
            ])
        #expect(ad.data.count == 31)
        #expect(ad.scanResponse.isEmpty)
        #expect(ad.dropped == 0)
    }

    @Test func whatTheAdvertisingDataHasNoRoomForGoesToTheScanResponseInTheSameOrder() {
        let ad = synthesize(
            name: "Name", manufacturer: [UInt8](repeating: 1, count: 20), serviceData: [.init(uuid: BluetoothUUID(short: 0xfeaa), data: [9, 9, 9])],
            power: 4)
        // Flags, power and service data take 13 bytes: the manufacturer data (22) fits the 18 left of the
        // advertising data no more, so it goes to the scan response; the name (6) still fits where it was.
        #expect(ad.data == [2, 0x01, 0x06, 2, 0x0a, 4, 6, 0x16, 0xaa, 0xfe, 9, 9, 9, 5, 0x09] + Array("Name".utf8))
        #expect(ad.scanResponse == [21, 0xff] + [UInt8](repeating: 1, count: 20))
    }

    @Test func the32And128BitUUIDsHaveTheirOwnLists() {
        let custom = BluetoothUUID(bytes16: Array(0x10...0x1f))
        let ad = synthesize(services: [BluetoothUUID(short32: 0x1234_5678), custom])
        #expect(ad.data == [2, 0x01, 0x06, 5, 0x05, 0x78, 0x56, 0x34, 0x12, 17, 0x07] + Array(0x10...0x1f).reversed())
        #expect(ad.scanResponse.isEmpty)
    }

    @Test func serviceDataKeepsTheUUIDFormAndManufacturerDataIsAsGiven() {
        let ad = synthesize(
            manufacturer: [1, 2],
            serviceData: [.init(uuid: BluetoothUUID(short32: 0x0102_0304), data: [1]), .init(uuid: BluetoothUUID(bytes16: Array(1...16)), data: [])])
        #expect(ad.data == [2, 0x01, 0x06, 6, 0x20, 4, 3, 2, 1, 1, 17, 0x21] + Array(1...16).reversed())
        #expect(ad.scanResponse == [3, 0xff, 1, 2])
    }

    @Test func aLongNameIsShortenedWhereItFitsAndAFieldThatFitsNowhereIsDroppedAndCounted() {
        let ad = synthesize(name: String(repeating: "A", count: 40))
        #expect(ad.data.count + ad.scanResponse.count <= 62)
        // The advertising data holds the flags (3 bytes) and 28 more; the scan response is empty with 31 free,
        // so the name goes there, shortened to 29 bytes.
        #expect(ad.scanResponse == [30, 0x08] + [UInt8](repeating: 0x41, count: 29))
        #expect(ad.dropped == 0)
        let huge = synthesize(manufacturer: [UInt8](repeating: 1, count: 40))
        #expect(huge.data == [2, 0x01, 0x06])
        #expect(huge.dropped == 1)
    }

    @Test func aNameIsCutAtACharacterBoundary() {
        // 14 two-byte characters need 28 bytes; the buffer with the most room has 29 free after the field header.
        let ad = synthesize(name: String(repeating: "é", count: 20))
        #expect(ad.scanResponse.count == 2 + 28)
        let payload = Array(ad.scanResponse.dropFirst(2))
        #expect(String(decoding: payload, as: UTF8.self).allSatisfy { $0 == "é" })
        #expect(payload.count % 2 == 0)
        #expect(ad.scanResponse[1] == 0x08)
    }

    @Test func theNameGoesWholeIntoTheScanResponseWhenTheAdvertisingDataIsFull() {
        let ad = synthesize(name: "Name", manufacturer: [UInt8](repeating: 1, count: 25))
        #expect(ad.data == [2, 0x01, 0x06, 26, 0xff] + [UInt8](repeating: 1, count: 25))
        #expect(ad.scanResponse == [5, 0x09] + Array("Name".utf8))
    }

    @Test func aListThatDoesNotFitIsSplitAndWhatWasKeptOfACompleteListIsMarkedIncomplete() {
        // 40 sixteen bit UUIDs: 14 to a structure, 3 structures; the advertising data has room for none
        // (flags 3 + 30), the scan response for one: two structures are dropped.
        let uuids = (0..<40).map { BluetoothUUID(short: UInt16(0x1000 + $0)) }
        let ad = synthesize(services: uuids)
        #expect(ad.dropped == 1)
        // What was kept is an incomplete list (0x02), as the rest was lost.
        #expect(ad.data[4] == 0x02)
        #expect(ad.scanResponse[1] == 0x02)
    }

    @Test func aHostileAdvertisementIsBoundedWhateverItsSize() {
        let uuids = (0..<10_000).map { BluetoothUUID(short: UInt16($0 & 0xffff)) }
        let ad = synthesize(
            name: String(repeating: "x", count: 100_000), manufacturer: [UInt8](repeating: 1, count: 100_000),
            serviceData: (0..<1000).map { .init(uuid: BluetoothUUID(short: UInt16($0)), data: [UInt8](repeating: 2, count: 1000)) },
            services: uuids, overflow: uuids, solicited: uuids)
        #expect(ad.data.count <= 31)
        #expect(ad.scanResponse.count <= 31)
    }

    @Test func theUUIDTypeKeepsTheBaseUUIDAndItsShortForms() {
        #expect(BluetoothUUID(short: 0x180d).short == 0x180d)
        #expect(BluetoothUUID(short32: 0x0001_0000).short == nil)
        #expect(BluetoothUUID(short32: 0x0001_0000).short32 == 0x0001_0000)
        #expect(BluetoothUUID(data: [0x18, 0x0d]) == BluetoothUUID(short: 0x180d))
        #expect(BluetoothUUID(data: [0, 0, 0x18, 0x0d]) == BluetoothUUID(short: 0x180d))
        #expect(BluetoothUUID(data: [1, 2, 3]) == nil)
        #expect(BluetoothUUID(short: 0x180d).attBytes == [0x0d, 0x18])
        #expect(BluetoothUUID(short32: 0x0001_0000).attBytes.count == 16)
        #expect(BluetoothUUID(att: [0x0d, 0x18]) == BluetoothUUID(short: 0x180d))
        #expect(BluetoothUUID(att: [1, 2, 3]) == nil)
        let custom = BluetoothUUID(bytes16: Array(0x10...0x1f))
        #expect(custom.bytes16 == Array(0x10...0x1f))
        #expect(BluetoothUUID(att: custom.attBytes) == custom)
    }
}

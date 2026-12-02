// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The attribute table the bridge builds for the guest from what the radio discovered.
struct BluetoothAttTableTests {
    private var nextID: UInt32 = 1

    private mutating func id() -> AttributeID {
        defer { nextID += 1 }
        return AttributeID(raw: nextID)
    }

    private mutating func characteristic(
        _ uuid: UInt16, _ properties: UInt8, descriptors: [UInt16] = []
    ) -> AttributeTree.Characteristic {
        AttributeTree.Characteristic(
            id: id(), uuid: BluetoothUUID(short: uuid), properties: properties,
            descriptors: descriptors.map { AttributeTree.Descriptor(id: id(), uuid: BluetoothUUID(short: $0)) })
    }

    @Test func theTwoSyntheticServicesComeFirstWithTheHandlesOfTheDesign() {
        let table = AttTable(tree: AttributeTree(peerName: "Heart"))
        #expect(table.lastHandle == 9)
        let expected: [(UInt16, UInt16, [UInt8]?)] = [
            (0x2800, 0, [0x00, 0x18]), (0x2803, 0, [0x02, 0x03, 0x00, 0x00, 0x2a]), (0x2a00, 0, Array("Heart".utf8)),
            (0x2803, 0, [0x02, 0x05, 0x00, 0x01, 0x2a]), (0x2a01, 0, [0, 0]), (0x2800, 0, [0x01, 0x18]),
            (0x2803, 0, [0x20, 0x08, 0x00, 0x05, 0x2a]), (0x2a05, 0, []), (0x2902, 0, nil),
        ]
        for (index, want) in expected.enumerated() {
            let entry = table.entry(UInt16(index + 1))!
            #expect(entry.type == BluetoothUUID(short: want.0))
            #expect(entry.value == want.2)
        }
        #expect(table.entry(1)?.endGroup == 5)
        #expect(table.entry(6)?.endGroup == 9)
        // Service Changed is not readable; Device Name is; the descriptor is the bridge's own.
        #expect(table.entry(8)?.readable == false)
        #expect(table.entry(3)?.readable == true)
        #expect(table.entry(9)?.special == .serviceChangedCCCD)
        #expect(table.entry(0) == nil)
        #expect(table.entry(10) == nil)
    }

    @Test func thePeersServicesFollowFromHandle0x0aWithADeclarationAndAValuePerCharacteristic() {
        var builder = self
        let heartRate = builder.characteristic(0x2a37, 0x10)
        let location = builder.characteristic(0x2a38, 0x02, descriptors: [0x2901])
        let custom = BluetoothUUID(bytes16: Array(0x20...0x2f))
        let secondaryUUID = BluetoothUUID(bytes16: Array(0x30...0x3f))
        let customCharacteristic = AttributeTree.Characteristic(id: builder.id(), uuid: secondaryUUID, properties: 0x0a)
        let tree = AttributeTree(
            peerName: nil,
            services: [
                .init(uuid: BluetoothUUID(short: 0x180d), characteristics: [heartRate, location]),
                .init(uuid: custom, primary: false, includes: [0], characteristics: [customCharacteristic]),
            ])
        let table = AttTable(tree: tree)
        // 0x0a service, 0x0b decl, 0x0c value, 0x0d CCCD of the bridge, 0x0e decl, 0x0f value, 0x10 descriptor
        #expect(table.entry(0x0a)?.kind == .service(primary: true))
        #expect(table.entry(0x0a)?.value == [0x0d, 0x18])
        #expect(table.entry(0x0a)?.endGroup == 0x10)
        #expect(table.entry(0x0b)?.value == [0x10, 0x0c, 0x00, 0x37, 0x2a])
        #expect(table.entry(0x0c)?.type == BluetoothUUID(short: 0x2a37))
        #expect(table.entry(0x0c)?.radio == heartRate.id)
        #expect(table.entry(0x0c)?.readable == false)
        #expect(table.entry(0x0d)?.special == .cccd(characteristic: 0x0c))
        #expect(table.entry(0x0d)?.radio == nil)
        #expect(table.entry(0x0e)?.value == [0x02, 0x0f, 0x00, 0x38, 0x2a])
        #expect(table.entry(0x0f)?.readable == true)
        #expect(table.entry(0x10)?.type == BluetoothUUID(short: 0x2901))
        #expect(table.entry(0x10)?.radio == location.descriptors[0].id)
        // A secondary service with an include of the first, and a characteristic with a 128 bit UUID.
        #expect(table.entry(0x11)?.kind == .service(primary: false))
        #expect(table.entry(0x11)?.type == BluetoothUUID(short: 0x2801))
        #expect(table.entry(0x11)?.value == custom.attBytes)
        #expect(table.entry(0x12)?.kind == .include)
        #expect(table.entry(0x12)?.value == [0x0a, 0x00, 0x10, 0x00, 0x0d, 0x18])
        #expect(table.entry(0x13)?.value == [0x0a, 0x14, 0x00] + secondaryUUID.attBytes)
        #expect(table.entry(0x14)?.type == secondaryUUID)
        #expect(table.entry(0x11)?.endGroup == 0x14)
        #expect(table.lastHandle == 0x14)
        #expect(table.omitted == 0)
        // The lookups the server uses.
        #expect(table.valueHandle(of: heartRate.id) == 0x0c)
        #expect(table.cccdHandle(ofValue: 0x0c) == 0x0d)
        #expect(table.cccdHandle(ofValue: 0x0f) == nil)
        #expect(table.peerCCCDs.map(\.handle) == [0x0d])
        #expect(table.peerCCCDs.map(\.characteristic) == [heartRate.id])
    }

    @Test func anIncludeOf128BitServiceCarriesNoUUIDAndAnIncludeOfItselfOrAMissingServiceIsLeftOut() {
        let wide = BluetoothUUID(bytes16: Array(0x20...0x2f))
        let tree = AttributeTree(
            services: [
                .init(uuid: wide),
                .init(uuid: BluetoothUUID(short: 0x1234), includes: [0, 1, 7, -1]),
            ])
        let table = AttTable(tree: tree)
        // The second service includes the first (no UUID in the declaration) and nothing else.
        #expect(table.entry(0x0b)?.kind == .service(primary: true))
        #expect(table.entry(0x0c)?.kind == .include)
        #expect(table.entry(0x0c)?.value == [0x0a, 0x00, 0x0a, 0x00])
        #expect(table.lastHandle == 0x0c)
    }

    @Test func theRadiosOwnGenericAccessAndAttributeServicesAreReplacedByTheSyntheticOnes() {
        var builder = self
        let tree = AttributeTree(
            services: [
                .init(uuid: BluetoothUUID(short: 0x1800), characteristics: [builder.characteristic(0x2a00, 0x02)]),
                .init(uuid: BluetoothUUID(short: 0x1801), characteristics: [builder.characteristic(0x2a05, 0x20)]),
                .init(uuid: BluetoothUUID(short: 0x180f), characteristics: [builder.characteristic(0x2a19, 0x02)]),
            ])
        let table = AttTable(tree: tree)
        #expect(table.lastHandle == 0x0c)
        #expect(table.entry(0x0a)?.value == [0x0f, 0x18])
        #expect(table.entries.filter { $0.type == BluetoothUUID(short: 0x2a00) }.count == 1)
    }

    @Test func aCCCDTheRadioListsIsInterceptedAndNoneIsAddedBesideIt() {
        var builder = self
        let characteristic = builder.characteristic(0x2a37, 0x30, descriptors: [0x2902, 0x2901])
        let table = AttTable(tree: AttributeTree(services: [.init(uuid: BluetoothUUID(short: 0x180d), characteristics: [characteristic])]))
        #expect(table.lastHandle == 0x0a + 4)
        #expect(table.entry(0x0d)?.special == .cccd(characteristic: 0x0c))
        #expect(table.entry(0x0d)?.radio == nil)
        #expect(table.entry(0x0e)?.special == nil)
        #expect(table.cccdHandle(ofValue: 0x0c) == 0x0d)
    }

    @Test func aCharacteristicKeepsEightDescriptorsAndAnAddedCCCDTakesTheEighthPlace() {
        var builder = self
        let many = builder.characteristic(0x2a00 + 1, 0x02, descriptors: Array(0x2910..<(0x2910 + 20)))
        let notifying = builder.characteristic(0x2a02, 0x10, descriptors: Array(0x2920..<(0x2920 + 20)))
        let table = AttTable(
            tree: AttributeTree(services: [.init(uuid: BluetoothUUID(short: 0x180d), characteristics: [many, notifying])]))
        // service 1 + (2 + 8) + (2 + 8)
        #expect(table.lastHandle == 0x09 + 1 + 10 + 10)
        #expect(table.omitted == 12 + 13)
        let cccds = table.entries.filter { $0.special != nil && $0.special != .serviceChangedCCCD }
        #expect(cccds.count == 1)
        #expect(table.entries.last?.special == .cccd(characteristic: 0x0a + 10 + 2))
    }

    @Test func theTableHoldsAtMost1024HandlesAndCountsWhatItLeavesOut() {
        var builder = self
        let characteristics = (0..<600).map { builder.characteristic(UInt16(0x3000 + $0), 0x02, descriptors: [0x2901]) }
        let table = AttTable(
            tree: AttributeTree(
                services: [
                    .init(uuid: BluetoothUUID(short: 0x180d), characteristics: characteristics),
                    .init(uuid: BluetoothUUID(short: 0x180e), characteristics: [builder.characteristic(0x2a38, 0x02)]),
                ]))
        #expect(table.lastHandle <= UInt16(BluetoothLimits.attributeHandles))
        // 9 synthetic + 1 service + 3 per characteristic: 1014 left for 338 characteristics.
        #expect(table.lastHandle == 9 + 1 + 3 * 338)
        #expect(table.omitted == (600 - 338) + 1)
        #expect(table.entry(table.lastHandle)?.type == BluetoothUUID(short: 0x2901))
        #expect(table.entries.filter(\.isService).count == 3)
    }

    @Test func theTableTakesAtMost64ServicesOfThePeer() {
        let services = (0..<100).map { AttributeTree.Service(uuid: BluetoothUUID(short: UInt16(0x4000 + $0))) }
        let table = AttTable(tree: AttributeTree(services: services))
        #expect(table.entries.filter(\.isService).count == 64 + 2)
        #expect(table.omitted == 36)
        #expect(table.lastHandle == 9 + 64)
    }

    @Test func anIncludeOfAServiceThatWasLeftOutGoesWithIt() {
        let services = (0..<70).map { AttributeTree.Service(uuid: BluetoothUUID(short: UInt16(0x4000 + $0)), includes: $0 == 0 ? [69] : []) }
        let table = AttTable(tree: AttributeTree(services: services))
        #expect(table.entries.filter { $0.kind == .include }.isEmpty)
        #expect(table.entries.filter(\.isService).count == 66)
    }

    @Test func theSameDatabaseInTheSameOrderGivesTheSameHandles() {
        var builder = self
        let tree = AttributeTree(
            peerName: "X",
            services: [.init(uuid: BluetoothUUID(short: 0x180d), characteristics: [builder.characteristic(0x2a37, 0x12, descriptors: [0x2901])])])
        #expect(AttTable(tree: tree).entries == AttTable(tree: tree).entries)
        // Another discovery of the same database: new radio names, the same handles and types.
        var other = builder
        other.nextID = 500
        let again = AttributeTree(
            peerName: "X",
            services: [.init(uuid: BluetoothUUID(short: 0x180d), characteristics: [other.characteristic(0x2a37, 0x12, descriptors: [0x2901])])])
        #expect(AttTable(tree: tree).entries.map(\.type) == AttTable(tree: again).entries.map(\.type))
        #expect(AttTable(tree: tree).entries.map(\.value) == AttTable(tree: again).entries.map(\.value))
    }

    @Test func theDeviceNameIsCutTo248Bytes() {
        let table = AttTable(tree: AttributeTree(peerName: String(repeating: "n", count: 1000)))
        #expect(table.entry(3)?.value?.count == BluetoothLimits.deviceNameBytes)
    }

    @Test func aHostileTreeIsBoundedWhateverItsSize() {
        var builder = self
        let services = (0..<5000).map { index in
            AttributeTree.Service(
                uuid: BluetoothUUID(short: UInt16(truncatingIfNeeded: index)), includes: Array(0..<200),
                characteristics: (0..<20).map { _ in builder.characteristic(0x2a00, 0xff, descriptors: Array(0x2900..<0x2920)) })
        }
        let table = AttTable(tree: AttributeTree(peerName: String(repeating: "é", count: 5000), services: services))
        #expect(table.lastHandle <= UInt16(BluetoothLimits.attributeHandles))
        #expect(table.omitted > 0)
    }
}

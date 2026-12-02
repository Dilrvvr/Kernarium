// SPDX-License-Identifier: GPL-2.0-or-later
#if ANDARIUM_BLUETOOTH

import AndariumCore
import CoreBluetooth
import Foundation
import Testing
@testable import Andarium

/// Core Bluetooth's values as the seam's, with real `CBUUID`, `NSError` and advertisement dictionaries. None of it
/// makes a central manager.
struct BluetoothMappingTests {
    // MARK: Identifiers

    @Test func uuidsOfEveryLengthMapToTheSameUuidTheSeamKnows() throws {
        #expect(RadioMapping.uuid(CBUUID(string: "180D")) == BluetoothUUID(short: 0x180d))
        #expect(RadioMapping.uuid(CBUUID(string: "0000180D-0000-1000-8000-00805F9B34FB")) == BluetoothUUID(short: 0x180d))
        #expect(RadioMapping.uuid(CBUUID(string: "12345678")) == BluetoothUUID(short32: 0x1234_5678))
        let custom = "6B6F7800-0001-0000-8000-00805F9B34FB"
        let mapped = try #require(RadioMapping.uuid(CBUUID(string: custom)))
        #expect(mapped.short == nil)
        #expect(mapped.bytes16 == [0x6b, 0x6f, 0x78, 0x00, 0x00, 0x01, 0x00, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb])
    }

    @Test func aPeripheralsIdentifierIsItsKeyAndBack() {
        let identifier = UUID(uuidString: "01234567-89AB-CDEF-0123-456789ABCDEF")!
        let key = RadioMapping.peerKey(identifier)
        #expect(key.bytes == [0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef])
        #expect(RadioMapping.identifier(of: key) == identifier)
    }

    // MARK: Errors

    @Test func errorsMapByTheirDomainAndCode() {
        #expect(RadioMapping.error(nil) == nil)
        #expect(RadioMapping.error(NSError(domain: CBATTErrorDomain, code: 0x05)) == .att(0x05))
        #expect(RadioMapping.error(NSError(domain: CBATTErrorDomain, code: 0x0f)) == .att(0x0f))
        #expect(RadioMapping.error(NSError(domain: CBATTErrorDomain, code: 0x7f)) == .att(0x7f))
        // A code that is no ATT code is nothing the guest could be told.
        #expect(RadioMapping.error(NSError(domain: CBATTErrorDomain, code: 300)) == .other)
        #expect(RadioMapping.error(NSError(domain: CBErrorDomain, code: CBError.connectionTimeout.rawValue)) == .connectionTimeout)
        #expect(RadioMapping.error(NSError(domain: CBErrorDomain, code: CBError.peripheralDisconnected.rawValue)) == .peripheralDisconnected)
        #expect(RadioMapping.error(NSError(domain: CBErrorDomain, code: CBError.connectionFailed.rawValue)) == .connectionFailed)
        #expect(RadioMapping.error(NSError(domain: CBErrorDomain, code: CBError.unknown.rawValue)) == .other)
        #expect(RadioMapping.error(NSError(domain: CBErrorDomain, code: CBError.encryptionTimedOut.rawValue)) == .other)
        // The same number in another domain is not Core Bluetooth's.
        #expect(RadioMapping.error(NSError(domain: NSPOSIXErrorDomain, code: 6)) == .other)
        #expect(RadioMapping.error(NSError(domain: NSCocoaErrorDomain, code: 5)) == .other)
    }

    @Test func anAttErrorCodeIsReadOnlyFromTheAttDomain() {
        #expect(RadioMapping.attCode(NSError(domain: CBATTErrorDomain, code: 0x05)) == 0x05)
        #expect(RadioMapping.attCode(NSError(domain: CBErrorDomain, code: 0x05)) == nil)
        #expect(RadioMapping.attCode(nil) == nil)
    }

    // MARK: States

    @Test func aManagersStateIsThePowerTheBridgeKnows() {
        #expect(RadioMapping.power(.poweredOn) == .on)
        #expect(RadioMapping.power(.poweredOff) == .off)
        #expect(RadioMapping.power(.resetting) == .off)
        #expect(RadioMapping.power(.unauthorized) == .unauthorized)
        #expect(RadioMapping.power(.unsupported) == .unsupported)
        #expect(RadioMapping.power(.unknown) == nil)
    }

    @Test func everyStateBelowPoweredOffInvalidatesThePeripheralObjects() {
        for state in [CBManagerState.unknown, .resetting, .unsupported, .unauthorized] {
            #expect(RadioMapping.invalidatesPeripherals(state), "\(state.rawValue)")
        }
        for state in [CBManagerState.poweredOff, .poweredOn] {
            #expect(!RadioMapping.invalidatesPeripherals(state), "\(state.rawValue)")
        }
    }

    @Test func iOSsAuthorizationIsMirrored() {
        #expect(RadioMapping.authorization(.allowedAlways) == .allowedAlways)
        #expect(RadioMapping.authorization(.denied) == .denied)
        #expect(RadioMapping.authorization(.restricted) == .restricted)
        #expect(RadioMapping.authorization(.notDetermined) == .notDetermined)
    }

    @Test func aPeripheralsStateIsMirrored() {
        #expect(RadioMapping.peripheralState(.disconnected) == .disconnected)
        #expect(RadioMapping.peripheralState(.connecting) == .connecting)
        #expect(RadioMapping.peripheralState(.connected) == .connected)
        #expect(RadioMapping.peripheralState(.disconnecting) == .disconnecting)
    }

    @Test func characteristicPropertiesAreTheLowByte() {
        #expect(RadioMapping.properties([.read, .notify, .indicate]) == 0x32)
        #expect(RadioMapping.properties([.write, .writeWithoutResponse]) == 0x0c)
        #expect(RadioMapping.properties(CBCharacteristicProperties(rawValue: 0x1ff)) == 0xff)
        #expect(RadioMapping.properties(CBCharacteristicProperties(rawValue: 0x100)) == 0x00)
    }

    // MARK: Values

    @Test func aValueIsCutAtTheAttributeBound() {
        #expect(RadioMapping.bytes(nil).isEmpty)
        #expect(RadioMapping.bytes(Data([1, 2, 3])) == [1, 2, 3])
        #expect(RadioMapping.bytes(Data(repeating: 7, count: 600)).count == BluetoothLimits.attributeValue)
    }

    @Test func aDescriptorValueIsReadByTheTypeItCameAs() {
        let text = RadioMapping.descriptorValue("Label")
        #expect(text.bytes == Array("Label".utf8) && text.kind == .string)
        let number = RadioMapping.descriptorValue(NSNumber(value: 0x0102 as UInt16))
        #expect(number.bytes == [0x02, 0x01] && number.kind == .number)
        let data = RadioMapping.descriptorValue(Data([9, 8, 7]))
        #expect(data.bytes == [9, 8, 7] && data.kind == .data)
        let other = RadioMapping.descriptorValue(Date())
        #expect(other.bytes.isEmpty && other.kind == .other)
        let missing = RadioMapping.descriptorValue(nil)
        #expect(missing.bytes.isEmpty && missing.kind == .other)
        // Long text and data are cut at the bound, text on a whole character.
        let long = RadioMapping.descriptorValue(String(repeating: "é", count: 400))
        #expect(long.bytes.count == BluetoothLimits.attributeValue)
        #expect(String(bytes: long.bytes, encoding: .utf8) != nil)
        // A descriptor's text is cut at the attribute's bound, not at a device name's (248 bytes).
        let between = RadioMapping.descriptorValue(String(repeating: "a", count: 300))
        #expect(between.bytes.count == 300)
        #expect(RadioMapping.descriptorValue(String(repeating: "a", count: 700)).bytes.count == BluetoothLimits.attributeValue)
        #expect(RadioMapping.descriptorValue(Data(repeating: 1, count: 900)).bytes.count == BluetoothLimits.attributeValue)
    }

    // MARK: Advertisements

    private let peer = PeerKey(bytes: [1, 2, 3])

    @Test func anAdvertisementWithTheEightKeysIsMappedWhole() throws {
        let data: [String: Any] = [
            CBAdvertisementDataLocalNameKey: "Scale",
            CBAdvertisementDataManufacturerDataKey: Data([0x4c, 0x00, 0x01]),
            CBAdvertisementDataServiceDataKey: [CBUUID(string: "FEAA"): Data([0x10, 0x00])],
            CBAdvertisementDataServiceUUIDsKey: [CBUUID(string: "180D"), CBUUID(string: "180F")],
            CBAdvertisementDataOverflowServiceUUIDsKey: [CBUUID(string: "1812")],
            CBAdvertisementDataTxPowerLevelKey: NSNumber(value: -12),
            CBAdvertisementDataIsConnectable: NSNumber(value: false),
            CBAdvertisementDataSolicitedServiceUUIDsKey: [CBUUID(string: "1805")],
        ]
        let (advertisement, omitted) = RadioMapping.advertisement(peer: peer, data: data, rssi: NSNumber(value: -61))
        #expect(omitted == 0)
        #expect(advertisement.peer == peer)
        #expect(advertisement.rssi == -61)
        #expect(!advertisement.connectable)
        #expect(advertisement.localName == "Scale")
        #expect(advertisement.manufacturerData == [0x4c, 0x00, 0x01])
        #expect(advertisement.serviceData == [.init(uuid: BluetoothUUID(short: 0xfeaa), data: [0x10, 0x00])])
        #expect(advertisement.serviceUUIDs == [BluetoothUUID(short: 0x180d), BluetoothUUID(short: 0x180f)])
        #expect(advertisement.overflowServiceUUIDs == [BluetoothUUID(short: 0x1812)])
        #expect(advertisement.solicitedServiceUUIDs == [BluetoothUUID(short: 0x1805)])
        #expect(advertisement.txPower == -12)
    }

    @Test func anEmptyAdvertisementKeepsTheDefaultsAndAnUnknownSignalIs127() {
        let (advertisement, omitted) = RadioMapping.advertisement(peer: peer, data: [:], rssi: NSNumber(value: 127))
        #expect(omitted == 0)
        #expect(advertisement.rssi == 127)
        #expect(advertisement.connectable)
        #expect(advertisement.localName == nil && advertisement.manufacturerData == nil && advertisement.txPower == nil)
        #expect(advertisement.serviceData.isEmpty && advertisement.serviceUUIDs.isEmpty)
        // A signal outside the byte is clamped, not wrapped.
        #expect(RadioMapping.advertisement(peer: peer, data: [:], rssi: NSNumber(value: -300)).advertisement.rssi == -128)
        #expect(RadioMapping.advertisement(peer: peer, data: [:], rssi: NSNumber(value: 300)).advertisement.rssi == 127)
    }

    @Test func listsAndFieldsAreBoundedBeforeTheyAreCopied() throws {
        let many = (0..<100).map { CBUUID(string: String(format: "%04X", 0x1000 + $0)) }
        var services: [CBUUID: Data] = [:]
        for index in 0..<70 { services[CBUUID(string: String(format: "%04X", 0x2000 + index))] = Data([UInt8(index)]) }
        services[CBUUID(string: "FFFF")] = Data(repeating: 1, count: 40)
        let data: [String: Any] = [
            CBAdvertisementDataLocalNameKey: String(repeating: "x", count: 400),
            CBAdvertisementDataManufacturerDataKey: Data(repeating: 2, count: BluetoothLimits.advertisingData + 1),
            CBAdvertisementDataServiceUUIDsKey: many,
            CBAdvertisementDataServiceDataKey: services,
        ]
        let (advertisement, omitted) = RadioMapping.advertisement(peer: peer, data: data, rssi: NSNumber(value: -50))
        #expect(advertisement.serviceUUIDs.count == BluetoothLimits.advertisementListEntries)
        #expect(advertisement.serviceUUIDs.first == BluetoothUUID(short: 0x1000))
        #expect(advertisement.serviceData.count <= BluetoothLimits.advertisementListEntries)
        #expect(advertisement.manufacturerData == nil)
        #expect((advertisement.localName?.utf8.count ?? 0) <= BluetoothLimits.deviceNameBytes)
        // 36 UUIDs, 7 service data entries over the list's bound and the over-long manufacturer field, at least.
        #expect(omitted >= 36 + 7 + 1)
        // A field of exactly the bound is kept.
        let exact = Data(repeating: 3, count: BluetoothLimits.advertisingData)
        let kept = RadioMapping.advertisement(
            peer: peer, data: [CBAdvertisementDataManufacturerDataKey: exact], rssi: NSNumber(value: 0))
        #expect(kept.advertisement.manufacturerData == Array(exact) && kept.omitted == 0)
    }

    @Test func serviceDataIsKeptInTheSameOrderEveryTime() {
        var services: [CBUUID: Data] = [:]
        for index in 0..<80 { services[CBUUID(string: String(format: "%04X", 0x3000 + index))] = Data([UInt8(index)]) }
        let first = RadioMapping.advertisement(
            peer: peer, data: [CBAdvertisementDataServiceDataKey: services], rssi: NSNumber(value: 0)).advertisement
        let second = RadioMapping.advertisement(
            peer: peer, data: [CBAdvertisementDataServiceDataKey: services], rssi: NSNumber(value: 0)).advertisement
        #expect(first.serviceData == second.serviceData)
        #expect(first.serviceData.count == BluetoothLimits.advertisementListEntries)
    }

    @Test func theSmallestServiceDataEntriesAreKeptOfAListOfAThousand() {
        var services: [CBUUID: Data] = [:]
        for index in 0..<1000 { services[CBUUID(string: String(format: "%04X", 0x1000 + index))] = Data([UInt8(index & 0xff)]) }
        let (advertisement, omitted) = RadioMapping.advertisement(
            peer: peer, data: [CBAdvertisementDataServiceDataKey: services], rssi: NSNumber(value: 0))
        let expected = (0..<BluetoothLimits.advertisementListEntries).map { BluetoothUUID(short: UInt16(0x1000 + $0)) }
        #expect(advertisement.serviceData.map(\.uuid) == expected)
        #expect(omitted == 1000 - BluetoothLimits.advertisementListEntries)
        // Entries that are not a UUID and its data are no service data, and are counted as left out.
        let strange: NSDictionary = ["not a uuid": Data([1]), CBUUID(string: "180D"): "not data"]
        let mapped = RadioMapping.advertisement(
            peer: peer, data: [CBAdvertisementDataServiceDataKey: strange], rssi: NSNumber(value: 0))
        #expect(mapped.advertisement.serviceData.isEmpty)
        #expect(mapped.omitted >= 2)
    }

    // MARK: The start

    @Test func aRunAsksForBluetoothOnlyWithTheSwitchOnTheReleaseAndAnAllowedDevice() {
        let run = BluetoothRun(
            identityFile: { URL(fileURLWithPath: "/nonexistent/identity.json") }, availability: { .on })
        // Nothing here is allowed by iOS yet in a test process, and the Simulator has no radio.
        #expect(!run.begin(switchOn: false, releaseOffers: true))
        #expect(!run.begin(switchOn: true, releaseOffers: false))
        #expect(!run.begin(switchOn: true, releaseOffers: true))
        #expect(!run.requested)
    }

    #if targetEnvironment(simulator)
    @Test func theRadioMakesNoManagerInTheSimulatorAndSaysItIsNotSupported() async {
        let queue = DispatchQueue(label: "andarium-test-radio")
        let radio = CoreBluetoothRadio(queue: queue, clock: { 0 })
        final class Listener: BluetoothRadioEvents {
            var powers: [RadioPower] = []
            func radioPower(_ power: RadioPower) { powers.append(power) }
            func radioAdvertisement(_ advertisement: Advertisement) {}
            func radioConnected(_ peer: PeerKey, _ operation: RadioOperation) {}
            func radioConnectFailed(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError) {}
            func radioDisconnected(_ peer: PeerKey, _ operation: RadioOperation, _ error: RadioError?) {}
            func radioDiscovered(_ peer: PeerKey, _ operation: RadioOperation, _ result: Result<AttributeTree, RadioError>) {}
            func radioServicesChanged(_ peer: PeerKey) {}
            func radioValue(_ peer: PeerKey, _ attribute: AttributeID, _ result: Result<[UInt8], RadioError>) {}
            func radioWrote(_ peer: PeerKey, _ attribute: AttributeID, _ error: RadioError?) {}
            func radioNotifyState(_ peer: PeerKey, _ characteristic: AttributeID, _ error: RadioError?) {}
            func radioReadyToWriteWithoutResponse(_ peer: PeerKey) {}
            func radioRSSI(_ peer: PeerKey, _ rssi: Int8) {}
        }
        let listener = Listener()
        queue.sync {
            radio.events = listener
            radio.radioNeeded()
            radio.radioNeeded()
            #expect(!radio.hasManager)
        }
        queue.sync {}
        queue.sync {
            #expect(listener.powers == [.unsupported])
            #expect(!radio.statistics.facts.managerCreated)
            radio.releaseRadio()
            radio.releaseRadio()
            #expect(radio.nextDeadline == nil)
        }
    }
    #endif
}

#endif

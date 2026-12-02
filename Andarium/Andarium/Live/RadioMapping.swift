// SPDX-License-Identifier: GPL-2.0-or-later

#if ANDARIUM_BLUETOOTH

import AndariumCore
import CoreBluetooth
import Foundation

/// Core Bluetooth's values as the seam's: pure functions of Foundation and Core Bluetooth value types, which create
/// no manager. A peer's data is not trusted: every list and field is bounded before a copy of it is made, and what is
/// left out is counted.
nonisolated enum RadioMapping {
    // MARK: Identifiers

    static func uuid(_ uuid: CBUUID) -> BluetoothUUID? { BluetoothUUID(data: uuid.data) }

    /// The key of a peripheral: its identifier's 16 bytes.
    static func peerKey(_ identifier: UUID) -> PeerKey {
        PeerKey(bytes: withUnsafeBytes(of: identifier.uuid) { Array($0) })
    }

    static func identifier(of key: PeerKey) -> UUID {
        let bytes = key.bytes
        return UUID(
            uuid: (
                bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7], bytes[8], bytes[9],
                bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]
            ))
    }

    // MARK: Errors

    /// The ATT error code of an error of `CBATTErrorDomain` (its codes are the ATT codes), else nil.
    static func attCode(_ error: Error?) -> UInt8? {
        guard let error = error as NSError?, error.domain == CBATTErrorDomain, (0...0xff).contains(error.code) else { return nil }
        return UInt8(error.code)
    }

    static func error(_ error: Error?) -> RadioError? {
        guard let error = error as NSError? else { return nil }
        if let code = attCode(error) { return .att(code) }
        guard error.domain == CBErrorDomain else { return .other }
        switch CBError.Code(rawValue: error.code) {
        case .connectionTimeout: return .connectionTimeout
        case .peripheralDisconnected: return .peripheralDisconnected
        case .connectionFailed: return .connectionFailed
        default: return .other
        }
    }

    // MARK: States

    /// `unknown` says nothing yet; `resetting` is an `off` that comes back.
    static func power(_ state: CBManagerState) -> RadioPower? {
        switch state {
        case .poweredOn: .on
        case .poweredOff, .resetting: .off
        case .unauthorized: .unauthorized
        case .unsupported: .unsupported
        case .unknown: nil
        @unknown default: nil
        }
    }

    /// Every peripheral object is invalid once the manager's state is below powered off (unknown, resetting,
    /// unsupported or unauthorized): the system makes new ones, and an old one is never used again.
    static func invalidatesPeripherals(_ state: CBManagerState) -> Bool {
        state.rawValue < CBManagerState.poweredOff.rawValue
    }

    /// What iOS says now of Bluetooth's authorization, which reading never asks about.
    static var currentAuthorization: BluetoothAuthorization { authorization(CBManager.authorization) }

    static func authorization(_ authorization: CBManagerAuthorization) -> BluetoothAuthorization {
        switch authorization {
        case .allowedAlways: .allowedAlways
        case .denied: .denied
        case .restricted: .restricted
        case .notDetermined: .notDetermined
        @unknown default: .denied
        }
    }

    static func peripheralState(_ state: CBPeripheralState) -> RadioPeripheralState {
        switch state {
        case .disconnected: .disconnected
        case .connecting: .connecting
        case .connected: .connected
        case .disconnecting: .disconnecting
        @unknown default: .disconnected
        }
    }

    /// The low byte of `CBCharacteristicProperties`, which is the ATT properties byte.
    static func properties(_ properties: CBCharacteristicProperties) -> UInt8 {
        UInt8(truncatingIfNeeded: properties.rawValue)
    }

    // MARK: Values

    /// A value cut at the attribute's bound.
    static func bytes(_ data: Data?) -> [UInt8] {
        guard let data else { return [] }
        return Array(data.prefix(BluetoothLimits.attributeValue))
    }

    /// What Core Bluetooth hands over for a descriptor's value, by the type it came as.
    enum DescriptorValueKind { case string, number, data, other }

    /// A string as its UTF-8, a number as a 16 bit value, little endian, data as it is; anything else is empty.
    static func descriptorValue(_ value: Any?) -> (bytes: [UInt8], kind: DescriptorValueKind) {
        switch value {
        case let text as String:
            // A descriptor's text is bounded as any attribute value is, not as a device name is.
            let kept = DiscoveryChain<Int>.cut(text, limit: BluetoothLimits.attributeValue) ?? ""
            return (Array(kept.utf8.prefix(BluetoothLimits.attributeValue)), .string)
        case let data as Data:
            return (bytes(data), .data)
        case let number as NSNumber:
            let raw = UInt16(truncatingIfNeeded: number.intValue)
            return ([UInt8(raw & 0xff), UInt8(raw >> 8)], .number)
        default:
            return ([], .other)
        }
    }

    // MARK: Advertisements

    /// One advertisement: its eight keys and the signal strength (127 when Core Bluetooth has none). `omitted` is how
    /// many fields or entries were left out for the bounds.
    static func advertisement(
        peer: PeerKey, data: [String: Any], rssi: NSNumber
    ) -> (advertisement: Advertisement, omitted: Int) {
        var omitted = 0
        let limit = BluetoothLimits.advertisementListEntries

        func uuids(_ key: String) -> [BluetoothUUID] {
            guard let list = data[key] as? [CBUUID] else { return [] }
            omitted += max(0, list.count - limit)
            return list.prefix(limit).compactMap(uuid)
        }
        func field(_ data: Data) -> [UInt8]? {
            guard data.count <= BluetoothLimits.advertisingData else {
                omitted += 1
                return nil
            }
            return Array(data)
        }

        var advertisement = Advertisement(peer: peer)
        advertisement.rssi = Int8(clamping: rssi.intValue)
        if let connectable = data[CBAdvertisementDataIsConnectable] as? NSNumber {
            advertisement.connectable = connectable.boolValue
        }
        if let name = data[CBAdvertisementDataLocalNameKey] as? String { advertisement.localName = DiscoveryChain<Int>.cut(name) }
        if let manufacturer = data[CBAdvertisementDataManufacturerDataKey] as? Data {
            advertisement.manufacturerData = field(manufacturer)
        }
        if let services = data[CBAdvertisementDataServiceDataKey] as? NSDictionary {
            // The dictionary has no order; the entries are taken by UUID so that what is kept is the same each time,
            // and the smallest are picked as the remote dictionary is walked: it is neither copied nor sorted whole.
            var keeper = BoundedSmallest<ByteOrder, (key: CBUUID, value: Data)>(limit: limit)
            services.enumerateKeysAndObjects { key, value, _ in
                guard let key = key as? CBUUID, let value = value as? Data else {
                    omitted += 1
                    return
                }
                keeper.offer(ByteOrder(Array(key.data)), (key, value))
            }
            omitted += keeper.omitted
            for entry in keeper.smallest {
                guard let uuid = uuid(entry.value.key), let bytes = field(entry.value.value) else { continue }
                advertisement.serviceData.append(.init(uuid: uuid, data: bytes))
            }
        }
        advertisement.serviceUUIDs = uuids(CBAdvertisementDataServiceUUIDsKey)
        advertisement.overflowServiceUUIDs = uuids(CBAdvertisementDataOverflowServiceUUIDsKey)
        advertisement.solicitedServiceUUIDs = uuids(CBAdvertisementDataSolicitedServiceUUIDsKey)
        if let power = data[CBAdvertisementDataTxPowerLevelKey] as? NSNumber { advertisement.txPower = Int8(clamping: power.intValue) }
        return (advertisement, omitted)
    }
}

#endif

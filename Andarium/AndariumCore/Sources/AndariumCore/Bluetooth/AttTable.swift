// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// One attribute of the table the bridge shows the guest.
struct AttEntry: Equatable {
    enum Kind: Equatable {
        case service(primary: Bool)
        case include
        case characteristicDeclaration
        case characteristicValue
        case descriptor
    }

    /// An attribute the bridge answers for itself.
    enum Special: Equatable {
        /// A Client Characteristic Configuration descriptor: the guest's last
        /// written value is its value, and a write goes to the radio as a notify change.
        case cccd(characteristic: UInt16)
        /// The Service Changed characteristic's descriptor: the bridge alone keeps it.
        case serviceChangedCCCD
    }

    var kind: Kind
    var type: BluetoothUUID
    /// What the table holds: declarations and the synthetic attributes. Nil
    /// for what the radio reads (a characteristic's value, a descriptor's).
    var value: [UInt8]?
    var radio: AttributeID?
    var readable: Bool
    var writable: Bool
    var writableWithoutResponse: Bool
    var special: Special?
    /// For a service: the last handle of the group.
    var endGroup: UInt16 = 0

    var isService: Bool {
        if case .service = kind { return true }
        return false
    }

    /// Whether a Read By Type of `type` selects this attribute. A declaration type selects the declarations of
    /// that kind and nothing else; another type selects an attribute of that type that is not a declaration.
    func matches(_ requested: BluetoothUUID) -> Bool {
        switch kind {
        case .service(let primary): return requested == (primary ? AttTable.primaryService : AttTable.secondaryService)
        case .include: return requested == AttTable.includeDeclaration
        case .characteristicDeclaration: return requested == AttTable.characteristicDeclaration
        case .characteristicValue, .descriptor: return type == requested && !AttTable.isDeclarationType(requested)
        }
    }
}

/// How a subscription names a characteristic of the peer across a new discovery: the radio's own names do not
/// survive it, and handles move when the database changes shape. The ordinal tells apart characteristics of one UUID
/// in services of one UUID, in the order of the table.
struct CharacteristicKey: Hashable {
    var service: BluetoothUUID
    var characteristic: BluetoothUUID
    var ordinal: Int
}

/// The attribute table of one link, built from what the radio discovered of
/// the peer (Core Bluetooth has no handles): two synthetic services, then the
/// peer's own, with handles assigned in order from 1, so the same database
/// in the same order gives the same handles.
///
/// ```text
/// 0x0001 service 0x1800        0x0002 decl  0x0003 Device Name 0x2A00 = the peer's name
///                              0x0004 decl  0x0005 Appearance 0x2A01 = 0x0000
/// 0x0006 service 0x1801        0x0007 decl  0x0008 Service Changed 0x2A05 (indicate)  0x0009 CCCD
/// 0x000A.. the peer's services in the radio's order: the service declaration, its
///          include declarations, then for each characteristic its declaration,
///          its value and its descriptors in the radio's order, with a CCCD added
///          when the characteristic notifies or indicates and the radio listed none
/// ```
///
/// The peer's own Generic Access and Generic Attribute services are left out
/// (the synthetic ones replace them). The table has at most
/// `BluetoothLimits.attributeHandles` handles, takes at most
/// `tableServices` services of the peer and keeps at most
/// `descriptorsPerCharacteristic` descriptors for a characteristic; what does
/// not fit is left out, whole services and characteristics first-come (an
/// include of a service that is left out goes with it), and counted in `omitted`.
struct AttTable {
    static let deviceNameValueHandle: UInt16 = 0x0003
    static let serviceChangedValueHandle: UInt16 = 0x0008
    static let serviceChangedCCCDHandle: UInt16 = 0x0009
    static let firstPeerHandle: UInt16 = 0x000a
    static let primaryService = BluetoothUUID(short: 0x2800)
    static let secondaryService = BluetoothUUID(short: 0x2801)
    static let includeDeclaration = BluetoothUUID(short: 0x2802)
    static let characteristicDeclaration = BluetoothUUID(short: 0x2803)
    static let cccdType = BluetoothUUID(short: 0x2902)

    /// The UUIDs of the declarations (service, include, characteristic): no peripheral attribute is of them.
    static func isDeclarationType(_ uuid: BluetoothUUID) -> Bool {
        uuid == primaryService || uuid == secondaryService || uuid == includeDeclaration || uuid == characteristicDeclaration
    }

    private(set) var entries: [AttEntry] = []
    /// Services, characteristics, descriptors and includes the limits left out.
    private(set) var omitted = 0
    private var valueHandles: [AttributeID: UInt16] = [:]
    private var cccdHandles: [UInt16: UInt16] = [:]
    private var keys: [UInt16: CharacteristicKey] = [:]

    private struct KeyedUUIDs: Hashable {
        var service: BluetoothUUID
        var characteristic: BluetoothUUID
    }

    private var ordinals: [KeyedUUIDs: Int] = [:]

    var lastHandle: UInt16 { UInt16(entries.count) }

    func entry(_ handle: UInt16) -> AttEntry? {
        handle >= 1 && Int(handle) <= entries.count ? entries[Int(handle) - 1] : nil
    }

    /// The handle of the characteristic value the radio calls `id`.
    func valueHandle(of id: AttributeID) -> UInt16? { valueHandles[id] }

    /// The handle of the Client Characteristic Configuration of a characteristic value.
    func cccdHandle(ofValue handle: UInt16) -> UInt16? { cccdHandles[handle] }

    /// The key of the characteristic value the radio calls `id`.
    func key(of id: AttributeID) -> CharacteristicKey? { valueHandles[id].flatMap { keys[$0] } }

    /// The Client Characteristic Configuration of each of the peer's characteristics that the guest's subscription is
    /// kept on (the first, when the peer lists more than one): its handle, the radio's name for the characteristic,
    /// the characteristic's key and its properties byte.
    var peerCCCDs: [(handle: UInt16, characteristic: AttributeID, key: CharacteristicKey, properties: UInt8)] {
        entries.indices.compactMap { index in
            let handle = UInt16(index + 1)
            guard case .cccd(let valueHandle)? = entries[index].special, cccdHandles[valueHandle] == handle,
                let id = entry(valueHandle)?.radio, let key = keys[valueHandle]
            else { return nil }
            return (handle, id, key, entry(valueHandle - 1)?.value?.first ?? 0)
        }
    }

    /// Bytes the table holds, by its own count.
    var memoryUse: Int {
        entries.count * 96 + keys.count * 96 + entries.reduce(0) { $0 + ($1.value?.count ?? 0) }
    }

    init(tree: AttributeTree) {
        addSyntheticServices(peerName: tree.peerName)
        // The first services the table takes, found without making a list of all the tree has.
        var capped: [(offset: Int, element: AttributeTree.Service)] = []
        var candidates = 0
        for (offset, service) in tree.services.enumerated()
        where service.uuid != BluetoothUUID(short: 0x1800) && service.uuid != BluetoothUUID(short: 0x1801) {
            candidates += 1
            if capped.count < BluetoothLimits.tableServices { capped.append((offset, service)) }
        }
        omitted += candidates - capped.count
        // The services that fit, taking an include as kept while its target is.
        let first = AttTable.layOut(capped, known: AttTable.uuids(of: capped))
        let kept = Array(capped.prefix(first.services.count))
        // An include whose target was left out goes too, so the layout is made again, and only shrinks.
        let final = AttTable.layOut(kept, known: AttTable.uuids(of: kept))
        omitted += capped.count - kept.count + final.omitted
        var ranges: [Int: (start: UInt16, end: UInt16)] = [:]
        for item in final.services { ranges[item.treeIndex] = (item.start, item.end) }
        for item in final.services { append(item, ranges: ranges) }
    }

    // MARK: Building

    private struct PlannedCharacteristic {
        var characteristic: AttributeTree.Characteristic
        var descriptors: [AttributeTree.Descriptor]
        var addsCCCD: Bool
        var omittedDescriptors: Int
        var size: Int { 2 + descriptors.count + (addsCCCD ? 1 : 0) }
    }

    private struct PlannedService {
        var treeIndex: Int
        var service: AttributeTree.Service
        var includes: [(treeIndex: Int, uuid: BluetoothUUID)]
        var characteristics: [PlannedCharacteristic]
        var start: UInt16
        var end: UInt16
    }

    private struct Layout {
        var services: [PlannedService] = []
        var omitted = 0
    }

    private static func uuids(of services: [(offset: Int, element: AttributeTree.Service)]) -> [Int: BluetoothUUID] {
        Dictionary(uniqueKeysWithValues: services.map { ($0.offset, $0.element.uuid) })
    }

    private mutating func addSyntheticServices(peerName: String?) {
        func service(_ uuid: UInt16, end: UInt16) -> AttEntry {
            AttEntry(
                kind: .service(primary: true), type: AttTable.primaryService, value: BluetoothUUID(short: uuid).attBytes,
                radio: nil, readable: true, writable: false, writableWithoutResponse: false, endGroup: end)
        }
        func declaration(properties: UInt8, handle: UInt16, uuid: UInt16) -> AttEntry {
            AttEntry(
                kind: .characteristicDeclaration, type: AttTable.characteristicDeclaration,
                value: [properties, UInt8(handle & 0xff), UInt8(handle >> 8), UInt8(uuid & 0xff), UInt8(uuid >> 8)],
                radio: nil, readable: true, writable: false, writableWithoutResponse: false)
        }
        func value(_ uuid: UInt16, _ bytes: [UInt8]?, readable: Bool) -> AttEntry {
            AttEntry(
                kind: .characteristicValue, type: BluetoothUUID(short: uuid), value: bytes ?? [], radio: nil,
                readable: readable, writable: false, writableWithoutResponse: false)
        }
        let name = Advertising.prefix(of: Array((peerName ?? "").utf8.prefix(BluetoothLimits.deviceNameBytes + 1)), atMost: BluetoothLimits.deviceNameBytes)
        entries = [
            service(0x1800, end: 5),
            declaration(properties: 0x02, handle: 3, uuid: 0x2a00),
            value(0x2a00, name, readable: true),
            declaration(properties: 0x02, handle: 5, uuid: 0x2a01),
            value(0x2a01, [0, 0], readable: true),
            service(0x1801, end: 9),
            declaration(properties: 0x20, handle: 8, uuid: 0x2a05),
            value(0x2a05, nil, readable: false),
            AttEntry(
                kind: .descriptor, type: AttTable.cccdType, value: nil, radio: nil, readable: true, writable: true,
                writableWithoutResponse: false, special: .serviceChangedCCCD),
        ]
    }

    /// The descriptors of a characteristic as the table keeps them: cut to the
    /// bound (to seven with a CCCD of the bridge's own, when the characteristic
    /// notifies or indicates and the radio listed none, else to eight).
    private static func plan(_ characteristic: AttributeTree.Characteristic) -> PlannedCharacteristic {
        let cap = BluetoothLimits.descriptorsPerCharacteristic
        let first = Array(characteristic.descriptors.prefix(cap))
        let notifies = characteristic.properties & 0x30 != 0
        let listed = first.contains { $0.uuid == AttTable.cccdType }
        if notifies, !listed {
            let kept = Array(characteristic.descriptors.prefix(cap - 1))
            return PlannedCharacteristic(
                characteristic: characteristic, descriptors: kept, addsCCCD: true,
                omittedDescriptors: characteristic.descriptors.count - kept.count)
        }
        return PlannedCharacteristic(
            characteristic: characteristic, descriptors: first, addsCCCD: false,
            omittedDescriptors: characteristic.descriptors.count - first.count)
    }

    /// Assigns handles to as many services as fit, whole characteristics at
    /// a time; `known` are the tree positions an include may name.
    private static func layOut(
        _ services: [(offset: Int, element: AttributeTree.Service)], known: [Int: BluetoothUUID]
    ) -> Layout {
        var layout = Layout()
        let limit = BluetoothLimits.attributeHandles
        var next = Int(AttTable.firstPeerHandle)
        for (treeIndex, service) in services {
            guard next <= limit else { break }
            let room = limit - next
            let includes = service.includes.prefix(BluetoothLimits.advertisementListEntries)
                .filter { $0 != treeIndex && known[$0] != nil }.prefix(room).map { (treeIndex: $0, uuid: known[$0]!) }
            let start = next
            next += 1 + includes.count
            var characteristics: [PlannedCharacteristic] = []
            var truncated = false
            for characteristic in service.characteristics.prefix(limit) {
                let unit = plan(characteristic)
                guard next - 1 + unit.size <= limit else {
                    truncated = true
                    break
                }
                characteristics.append(unit)
                layout.omitted += unit.omittedDescriptors
                next += unit.size
            }
            if truncated { layout.omitted += service.characteristics.count - characteristics.count }
            layout.services.append(
                PlannedService(
                    treeIndex: treeIndex, service: service, includes: includes, characteristics: characteristics,
                    start: UInt16(start), end: UInt16(next - 1)))
            // The handles are used up: nothing later fits.
            if truncated { break }
        }
        return layout
    }

    private mutating func append(_ item: PlannedService, ranges: [Int: (start: UInt16, end: UInt16)]) {
        func le(_ value: UInt16) -> [UInt8] { [UInt8(value & 0xff), UInt8(value >> 8)] }
        entries.append(
            AttEntry(
                kind: .service(primary: item.service.primary),
                type: item.service.primary ? AttTable.primaryService : AttTable.secondaryService,
                value: item.service.uuid.attBytes, radio: nil, readable: true, writable: false, writableWithoutResponse: false,
                endGroup: item.end))
        for include in item.includes {
            guard let range = ranges[include.treeIndex] else { continue }
            var value = le(range.start) + le(range.end)
            // An include declaration carries only a 16 bit UUID.
            if let short = include.uuid.short { value += le(short) }
            entries.append(
                AttEntry(
                    kind: .include, type: AttTable.includeDeclaration, value: value, radio: nil, readable: true, writable: false,
                    writableWithoutResponse: false))
        }
        for unit in item.characteristics {
            let valueHandle = UInt16(entries.count + 2)
            let characteristic = unit.characteristic
            entries.append(
                AttEntry(
                    kind: .characteristicDeclaration, type: AttTable.characteristicDeclaration,
                    value: [characteristic.properties] + le(valueHandle) + characteristic.uuid.attBytes, radio: nil,
                    readable: true, writable: false, writableWithoutResponse: false))
            entries.append(
                AttEntry(
                    kind: .characteristicValue, type: characteristic.uuid, value: nil, radio: characteristic.id,
                    readable: characteristic.properties & 0x02 != 0, writable: characteristic.properties & 0x08 != 0,
                    writableWithoutResponse: characteristic.properties & 0x04 != 0))
            valueHandles[characteristic.id] = valueHandle
            let pair = KeyedUUIDs(service: item.service.uuid, characteristic: characteristic.uuid)
            let ordinal = ordinals[pair, default: 0]
            ordinals[pair] = ordinal + 1
            keys[valueHandle] = CharacteristicKey(service: pair.service, characteristic: pair.characteristic, ordinal: ordinal)
            for descriptor in unit.descriptors {
                let isCCCD = descriptor.uuid == AttTable.cccdType
                entries.append(
                    AttEntry(
                        kind: .descriptor, type: descriptor.uuid, value: nil, radio: isCCCD ? nil : descriptor.id, readable: true,
                        writable: true, writableWithoutResponse: false, special: isCCCD ? .cccd(characteristic: valueHandle) : nil))
                if isCCCD, cccdHandles[valueHandle] == nil { cccdHandles[valueHandle] = UInt16(entries.count) }
            }
            if unit.addsCCCD {
                entries.append(
                    AttEntry(
                        kind: .descriptor, type: AttTable.cccdType, value: nil, radio: nil, readable: true, writable: true,
                        writableWithoutResponse: false, special: .cccd(characteristic: valueHandle)))
                cccdHandles[valueHandle] = UInt16(entries.count)
            }
        }
    }
}

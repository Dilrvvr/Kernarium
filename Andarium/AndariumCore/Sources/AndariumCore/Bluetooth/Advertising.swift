// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The legacy advertising data of one advertisement, as the controller's
/// report carries it: the advertising data, the scan response, and the
/// fields that fitted in neither.
public struct SynthesizedAdvertising: Equatable, Sendable {
    public var data: [UInt8]
    public var scanResponse: [UInt8]
    /// AD structures (or UUIDs of a list, or a name) that fitted nowhere.
    public var dropped: Int
}

/// Turns what Core Bluetooth gives of an advertisement (it keeps no raw
/// bytes) into legacy AD structures, in this order: Flags (0x06 for a
/// connectable advertisement, 0x04 for the rest), the complete lists of 16, 32
/// and 128 bit service UUIDs (0x03, 0x05, 0x07; the overflow UUIDs follow as
/// incomplete lists 0x02, 0x04, 0x06), TX power (0x0a), service data (0x16,
/// 0x20, 0x21), manufacturer data (0xff), the solicited UUIDs (0x14, 0x1f,
/// 0x15) and the local name. Each structure goes into the 31 bytes of the
/// advertising data if it fits there, else into the 31 bytes of the scan
/// response, else it is dropped and counted. A service list that is too long
/// for one structure is split; if part of a complete list was dropped, what was
/// kept is marked incomplete. The name is complete (0x09) where the whole of it
/// fits, else a prefix at a character boundary is kept as a shortened name
/// (0x08) in the buffer with more room.
public enum Advertising {
    private static let capacity = BluetoothLimits.advertisingData

    private struct Buffer {
        var fields: [(type: UInt8, payload: [UInt8])] = []
        var size = 0

        var room: Int { capacity - size }

        func fits(_ payload: [UInt8]) -> Bool { 2 + payload.count <= room }

        mutating func add(_ type: UInt8, _ payload: [UInt8]) {
            fields.append((type, payload))
            size += 2 + payload.count
        }

        var bytes: [UInt8] {
            fields.flatMap { [UInt8(1 + $0.payload.count), $0.type] + $0.payload }
        }
    }

    public static func synthesize(_ advertisement: Advertisement) -> SynthesizedAdvertising {
        var advertising = Buffer(), response = Buffer()
        var dropped = 0

        /// The buffer that takes a structure, or nil: the advertising data first.
        @discardableResult
        func place(_ type: UInt8, _ payload: [UInt8]) -> Int? {
            if advertising.fits(payload) {
                advertising.add(type, payload)
                return 0
            }
            if response.fits(payload) {
                response.add(type, payload)
                return 1
            }
            dropped += 1
            return nil
        }

        place(0x01, [advertisement.connectable ? 0x06 : 0x04])

        // Service UUID lists: sixteen, thirty-two and one hundred twenty-eight bit forms.
        let listEntries = BluetoothLimits.advertisementListEntries
        func lists(_ uuids: [BluetoothUUID], types: (UInt8, UInt8, UInt8), complete: Bool) {
            for (index, size) in [2, 4, 16].enumerated() {
                let wire = [types.0, types.1, types.2][index]
                let matching = uuids.prefix(listEntries).filter { $0.advertisingBytes.count == size }.map(\.advertisingBytes)
                guard !matching.isEmpty else { continue }
                var placed: [(buffer: Int, position: Int)] = []
                var lost = false
                let perStructure = (capacity - 2) / size
                var start = 0
                while start < matching.count {
                    let chunk = matching[start..<min(start + perStructure, matching.count)]
                    start += perStructure
                    if let buffer = place(wire, Array(chunk.joined())) {
                        placed.append((buffer, buffer == 0 ? advertising.fields.count - 1 : response.fields.count - 1))
                    } else {
                        lost = true
                    }
                }
                // Part of a complete list is no complete list.
                if complete, lost {
                    for entry in placed {
                        if entry.buffer == 0 { advertising.fields[entry.position].type = wire - 1 }
                        else { response.fields[entry.position].type = wire - 1 }
                    }
                }
            }
        }
        lists(advertisement.serviceUUIDs, types: (0x03, 0x05, 0x07), complete: true)
        lists(advertisement.overflowServiceUUIDs, types: (0x02, 0x04, 0x06), complete: false)

        if let power = advertisement.txPower { place(0x0a, [UInt8(bitPattern: power)]) }

        for entry in advertisement.serviceData.prefix(listEntries) {
            let uuid = entry.uuid.advertisingBytes
            let type: UInt8 = uuid.count == 2 ? 0x16 : (uuid.count == 4 ? 0x20 : 0x21)
            // A value that cannot fit 31 bytes is dropped before a copy of it is made.
            if 2 + uuid.count + entry.data.count > capacity {
                dropped += 1
                continue
            }
            place(type, uuid + entry.data)
        }
        if let manufacturer = advertisement.manufacturerData { place(0xff, manufacturer) }
        for (index, size) in [2, 4, 16].enumerated() {
            let type: UInt8 = [0x14, 0x1f, 0x15][index]
            let matching = advertisement.solicitedServiceUUIDs.prefix(listEntries).filter { $0.advertisingBytes.count == size }
            let perStructure = (capacity - 2) / size
            var start = 0
            while start < matching.count {
                place(type, Array(matching[start..<min(start + perStructure, matching.count)].flatMap(\.advertisingBytes)))
                start += perStructure
            }
        }

        if let name = advertisement.localName, !name.isEmpty {
            let utf8 = Array(name.utf8.prefix(BluetoothLimits.deviceNameBytes))
            if advertising.fits(utf8) {
                advertising.add(0x09, utf8)
            } else if response.fits(utf8) {
                response.add(0x09, utf8)
            } else {
                let roomier = advertising.room >= response.room ? 0 : 1
                let room = (roomier == 0 ? advertising.room : response.room) - 2
                let kept = prefix(of: utf8, atMost: room)
                if kept.isEmpty {
                    dropped += 1
                } else if roomier == 0 {
                    advertising.add(0x08, kept)
                } else {
                    response.add(0x08, kept)
                }
            }
        }
        return SynthesizedAdvertising(data: advertising.bytes, scanResponse: response.bytes, dropped: dropped)
    }

    /// The longest prefix of `utf8` with at most `limit` bytes that ends at a
    /// character boundary.
    static func prefix(of utf8: [UInt8], atMost limit: Int) -> [UInt8] {
        guard limit > 0 else { return [] }
        guard utf8.count > limit else { return utf8 }
        var end = limit
        // A continuation byte (10xxxxxx) belongs to the character before it: cut before the character.
        while end > 0, utf8[end] & 0xc0 == 0x80 { end -= 1 }
        return Array(utf8[0..<end])
    }
}

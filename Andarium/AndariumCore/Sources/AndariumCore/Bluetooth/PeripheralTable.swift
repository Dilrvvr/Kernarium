// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The peripheral objects a radio keeps, by the key the bridge knows them under: a bounded table whose entries are
/// the system's objects (the radio's own `CBPeripheral`), never copies. An object the system made invalid (every one,
/// when the manager's state fell below powered off) leaves with `removeAll`, and an object the radio is shown again
/// under a key it keeps replaces the kept one when nothing uses that one: the radio never passes on an object from
/// before the system made a new one.
public struct PeripheralTable<Object: AnyObject> {
    private struct Entry {
        var object: Object
        var at: UInt64
    }

    private var entries: [PeerKey: Entry] = [:]
    /// How many objects the limit made leave, and how many a newer object replaced.
    public private(set) var evicted = 0
    public private(set) var replaced = 0

    public init() {}

    public var count: Int { entries.count }
    public var keys: [PeerKey] { Array(entries.keys) }
    public var objects: [Object] { entries.values.map(\.object) }

    public func object(for key: PeerKey) -> Object? { entries[key]?.object }

    /// Whether a callback of the system about `object` is the callback of the object the radio kept under `key`. A
    /// callback of another object (one the table replaced when nothing used it, or let go of) is that object's own: it
    /// says nothing of the connection the kept object has, which the radio asked for and the attribution follows.
    public func isKept(_ object: Object, for key: PeerKey) -> Bool { entries[key]?.object === object }

    /// The object a cancel is made on: the one a callback of the system named when there is one (the connection it
    /// reports stands on that object, which a newer object under the same key may have replaced), else the kept one.
    public func cancelTarget(for key: PeerKey, callback: Object?) -> Object? { callback ?? entries[key]?.object }

    /// What `remember` did: whether the key has an object now, and the objects that left the table for it (the radio
    /// lets go of each: its delegate, what it holds under its key).
    public struct Remembered {
        public var kept: Bool
        public var dropped: [(key: PeerKey, object: Object)]
    }

    /// Keeps `object` under `key`, at most `limit` of them. A different object under a key that has one replaces it if
    /// `isIdle` says nothing uses the old one, and is not kept otherwise. A new key beyond the limit takes the place of
    /// the oldest idle entry, and is not kept if none is idle.
    public mutating func remember(
        _ object: Object, for key: PeerKey, at time: UInt64, limit: Int, isIdle: (PeerKey, Object) -> Bool
    ) -> Remembered {
        if let entry = entries[key] {
            if entry.object === object {
                entries[key]?.at = time
                return Remembered(kept: true, dropped: [])
            }
            guard isIdle(key, entry.object) else { return Remembered(kept: false, dropped: []) }
            entries[key] = Entry(object: object, at: time)
            replaced += 1
            return Remembered(kept: true, dropped: [(key, entry.object)])
        }
        var dropped: [(key: PeerKey, object: Object)] = []
        if entries.count >= limit {
            let idle = entries.filter { isIdle($0.key, $0.value.object) }
            guard let victim = idle.min(by: { $0.value.at < $1.value.at }) else { return Remembered(kept: false, dropped: []) }
            entries[victim.key] = nil
            evicted += 1
            dropped.append((victim.key, victim.value.object))
        }
        entries[key] = Entry(object: object, at: time)
        return Remembered(kept: true, dropped: dropped)
    }

    /// Forgets every object, and gives them back (the system made them invalid, or the radio is released).
    public mutating func removeAll() -> [(key: PeerKey, object: Object)] {
        defer { entries.removeAll() }
        return entries.map { ($0.key, $0.value.object) }
    }
}

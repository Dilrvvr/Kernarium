// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The `limit` smallest of a stream of elements, kept in order as they come: the space is the limit, whatever the
/// stream's length, and nothing of the stream is copied or sorted as a whole. Equal keys keep the one that came first.
public struct BoundedSmallest<Key: Comparable, Value> {
    public let limit: Int
    private var entries: [(key: Key, value: Value)] = []
    /// How many elements were offered.
    public private(set) var offered = 0

    public init(limit: Int) {
        self.limit = max(0, limit)
        entries.reserveCapacity(min(self.limit, 64))
    }

    public mutating func offer(_ key: Key, _ value: Value) {
        offered += 1
        guard limit > 0 else { return }
        if entries.count == limit, let last = entries.last, !(key < last.key) { return }
        // The place after the last entry that is not larger.
        var low = 0
        var high = entries.count
        while low < high {
            let middle = (low + high) / 2
            if entries[middle].key <= key { low = middle + 1 } else { high = middle }
        }
        entries.insert((key, value), at: low)
        if entries.count > limit { entries.removeLast() }
    }

    /// The kept elements, smallest first.
    public var smallest: [(key: Key, value: Value)] { entries }

    /// How many offered elements are not kept.
    public var omitted: Int { offered - entries.count }
}

/// Bytes in the order of a UUID's own bytes (the first byte most significant): what makes the kept entries of a list
/// the same each time, though the list has no order of its own.
public struct ByteOrder: Comparable, Sendable {
    public let bytes: [UInt8]

    public init(_ bytes: [UInt8]) { self.bytes = bytes }

    public static func < (left: ByteOrder, right: ByteOrder) -> Bool {
        left.bytes.lexicographicallyPrecedes(right.bytes)
    }
}

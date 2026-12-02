// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The bounds a radio puts on what a remote device lists: the smallest 64 of a long list, and a text cut at the
/// attribute's bound.
struct BluetoothBoundedSmallestTests {
    @Test func theKeptElementsAreTheSmallestInOrderWhateverTheOrderTheyCame() {
        var generator = SystemRandomNumberGenerator()
        let all = (0..<5000).map { _ in Int.random(in: 0..<1_000_000, using: &generator) }
        var keeper = BoundedSmallest<Int, Int>(limit: 64)
        for value in all { keeper.offer(value, value) }
        #expect(keeper.smallest.map(\.key) == Array(all.sorted().prefix(64)))
        #expect(keeper.offered == 5000)
        #expect(keeper.omitted == 5000 - 64)
    }

    @Test func aShortListIsKeptWholeAndAnEmptyLimitKeepsNothing() {
        var keeper = BoundedSmallest<Int, String>(limit: 64)
        for value in [5, 3, 9] { keeper.offer(value, "v\(value)") }
        #expect(keeper.smallest.map(\.value) == ["v3", "v5", "v9"])
        #expect(keeper.omitted == 0)
        var none = BoundedSmallest<Int, Int>(limit: 0)
        none.offer(1, 1)
        #expect(none.smallest.isEmpty && none.omitted == 1)
    }

    @Test func theSpaceIsTheLimitAndEqualKeysKeepTheFirst() {
        var keeper = BoundedSmallest<Int, Int>(limit: 3)
        for index in 0..<10_000 { keeper.offer(index % 2, index) }
        #expect(keeper.smallest.count == 3)
        #expect(keeper.smallest.map(\.value) == [0, 2, 4])
    }

    @Test func bytesAreOrderedByTheirFirstByteMostSignificant() {
        #expect(ByteOrder([0x10, 0xff]) < ByteOrder([0x11, 0x00]))
        #expect(ByteOrder([0x10]) < ByteOrder([0x10, 0x00]))
        #expect(!(ByteOrder([0x10, 0x00]) < ByteOrder([0x10, 0x00])))
        var keeper = BoundedSmallest<ByteOrder, Int>(limit: 2)
        let lists: [[UInt8]] = [[0x12, 0x34], [0x10, 0x00], [0x10], [0x80]]
        for (index, bytes) in lists.enumerated() { keeper.offer(ByteOrder(bytes), index) }
        #expect(keeper.smallest.map(\.value) == [2, 1])
    }

    @Test func aTextIsCutAtTheBoundOfWhatItIsAndOnACharacterBoundary() {
        let descriptor = BluetoothLimits.attributeValue
        let name = BluetoothLimits.deviceNameBytes
        let long = String(repeating: "a", count: 600)
        #expect(DiscoveryChain<Int>.cut(long)?.utf8.count == name)
        #expect(DiscoveryChain<Int>.cut(long, limit: descriptor)?.utf8.count == descriptor)
        // A text between the two bounds is a descriptor's whole, and a name's cut.
        let middle = String(repeating: "b", count: 300)
        #expect(DiscoveryChain<Int>.cut(middle, limit: descriptor) == middle)
        #expect(DiscoveryChain<Int>.cut(middle)?.utf8.count == name)
        // Two-byte characters are not split.
        let accents = String(repeating: "\u{e9}", count: 400)
        let cut = DiscoveryChain<Int>.cut(accents, limit: descriptor)
        #expect(cut?.utf8.count == descriptor && cut?.count == descriptor / 2)
        #expect(DiscoveryChain<Int>.cut(nil, limit: descriptor) == nil)
    }
}

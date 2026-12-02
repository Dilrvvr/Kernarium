// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The addresses of peers, which the guest sees in place of Core Bluetooth's identifiers, and the table
/// that keeps the keys.
struct BluetoothPeerAddressTests {
    static let salt = [UInt8](repeating: 0x5a, count: 32)
    static let key = PeerKey(bytes: Array(1...16))

    @Test func anAddressIsTheFirstSixBytesOfTheHmacWithTheTopTwoBitsSet() {
        // HMAC-SHA256(salt of 32 x 0x5a, key 01...10) begins 1b 17 15 e7 bc 75: the top two bits of the
        // first byte are set (0xdb) and the wire carries the least significant byte first.
        let address = PeerAddress.derive(salt: BluetoothPeerAddressTests.salt, key: BluetoothPeerAddressTests.key)
        #expect(address.type == 1)
        #expect(address.bytes == [0x75, 0xbc, 0xe7, 0x15, 0x17, 0xdb])
        #expect(address == HciAddress(type: 1, text: "DB:17:15:E7:BC:75"))
        // Two more vectors: the all-zero key and the all-ones key.
        #expect(
            PeerAddress.derive(salt: BluetoothPeerAddressTests.salt, key: PeerKey(bytes: [UInt8](repeating: 0, count: 16)))
                == HciAddress(type: 1, text: "FC:46:5C:13:05:41"))
        #expect(
            PeerAddress.derive(salt: BluetoothPeerAddressTests.salt, key: PeerKey(bytes: [UInt8](repeating: 0xff, count: 16)))
                == HciAddress(type: 1, text: "D2:6F:42:ED:1F:2D"))
    }

    @Test func anAddressIsStableForOneSaltAndDifferentForAnother() {
        let key = BluetoothPeerAddressTests.key
        let first = PeerAddress.derive(salt: BluetoothPeerAddressTests.salt, key: key)
        #expect(PeerAddress.derive(salt: BluetoothPeerAddressTests.salt, key: key) == first)
        #expect(PeerAddress.derive(salt: [UInt8](repeating: 0x5b, count: 32), key: key) != first)
        #expect(PeerAddress.derive(salt: BluetoothPeerAddressTests.salt, key: PeerKey(bytes: Array(2...17))) != first)
    }

    @Test func aKeyThatIsNotSixteenBytesIsPaddedOrCut() {
        #expect(PeerKey(bytes: [1, 2]).bytes.count == 16)
        #expect(PeerKey(bytes: [UInt8](repeating: 7, count: 100)).bytes.count == 16)
    }

    @Test func aResultWhoseRandomBitsAreAllZeroOrAllOneIsDerivedAgainWithACounterByte() {
        // The first two results are the invalid ones: the 46 bits below the top two all 0, then all 1.
        var messages: [[UInt8]] = []
        let key = BluetoothPeerAddressTests.key
        let address = PeerAddress.derive(salt: BluetoothPeerAddressTests.salt, key: key) { _, message in
            messages.append(message)
            switch messages.count {
            case 1: return [0xc0, 0, 0, 0, 0, 0]
            case 2: return [0xff, 0xff, 0xff, 0xff, 0xff, 0xff]
            default: return [0x01, 0x02, 0x03, 0x04, 0x05, 0x06]
            }
        }
        #expect(messages == [key.bytes, key.bytes + [1], key.bytes + [2]])
        #expect(address == HciAddress(type: 1, text: "C1:02:03:04:05:06"))
        #expect(PeerAddress.isValidStaticRandom([0xc0, 0, 0, 0, 0, 0]) == false)
        #expect(PeerAddress.isValidStaticRandom([0xff, 0xff, 0xff, 0xff, 0xff, 0xff]) == false)
        #expect(PeerAddress.isValidStaticRandom([0xc0, 0, 0, 0, 0, 1]))
        #expect(PeerAddress.isValidStaticRandom([0x80, 0x12, 0, 0, 0, 1]) == false)
    }

    @Test func aDerivationThatNeverGivesAValidResultStillGivesAValidAddress() {
        var calls = 0
        let address = PeerAddress.derive(salt: [], key: BluetoothPeerAddressTests.key) { _, _ in
            calls += 1
            return [0xc0, 0, 0, 0, 0, 0]
        }
        #expect(calls == PeerAddress.attempts)
        #expect(PeerAddress.isValidStaticRandom(address.bytes.reversed()))
    }

    // MARK: The table

    private func table(mac: (([UInt8], [UInt8]) -> [UInt8])? = nil) -> PeerTable {
        mac.map { PeerTable(salt: BluetoothPeerAddressTests.salt, mac: $0) } ?? PeerTable(salt: BluetoothPeerAddressTests.salt)
    }

    private func key(_ number: Int) -> PeerKey { PeerKey(bytes: [UInt8(number & 0xff), UInt8(number >> 8)]) }

    @Test func theTableAnswersTheAddressAndTheKeyBack() {
        var peers = table()
        let address = peers.hear(key(1), pinned: { [] })
        #expect(address != nil)
        #expect(peers.key(for: address!) == key(1))
        #expect(peers.address(of: key(1)) == address)
        #expect(peers.hear(key(1), pinned: { [] }) == address)
        #expect(peers.count == 1)
    }

    @Test func theTableKeepsTheFirstOfTwoKeysWithOneAddress() {
        var peers = table { _, _ in [0xc1, 2, 3, 4, 5, 6] }
        let first = peers.hear(key(1), pinned: { [] })
        #expect(first != nil)
        #expect(peers.hear(key(2), pinned: { [] }) == nil)
        #expect(peers.collisions == 1)
        #expect(peers.key(for: first!) == key(1))
        #expect(peers.count == 1)
    }

    @Test func theTableHoldsAtMost256KeysAndForgetsTheLeastRecentlyHeard() {
        var peers = table()
        let addresses = (0..<BluetoothLimits.peerKeys).map { peers.hear(key($0), pinned: { [] })! }
        #expect(peers.count == BluetoothLimits.peerKeys)
        // The first was heard again, so the second is the oldest.
        _ = peers.hear(key(0), pinned: { [] })
        let newest = peers.hear(key(1000), pinned: { [] })
        #expect(newest != nil)
        #expect(peers.count == BluetoothLimits.peerKeys)
        #expect(peers.evictions == 1)
        #expect(peers.key(for: addresses[1]) == nil)
        #expect(peers.key(for: addresses[0]) == key(0))
    }

    @Test func aPinnedKeyIsNeverEvictedAndAFullTableOfPinnedKeysTakesNoMore() {
        var peers = table()
        var pinned: Set<PeerKey> = []
        for number in 0..<BluetoothLimits.peerKeys { _ = peers.hear(key(number), pinned: { [] }) }
        pinned = [key(0), key(1)]
        for number in 1000..<1100 { _ = peers.hear(key(number), pinned: { pinned }) }
        #expect(peers.address(of: key(0)) != nil)
        #expect(peers.address(of: key(1)) != nil)
        #expect(peers.count == BluetoothLimits.peerKeys)
        // Everything pinned: the newcomer is not kept.
        pinned = Set((0..<BluetoothLimits.peerKeys).map(key)).union((1000..<1100).map(key))
        let before = peers.count
        #expect(peers.hear(key(5000), pinned: { pinned }) == nil)
        #expect(peers.count == before)
    }
}

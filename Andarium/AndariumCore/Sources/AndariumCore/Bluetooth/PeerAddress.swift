// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

/// The address the guest sees for a peer the radio knows by a key (Core
/// Bluetooth's peripheral identifier, which never leaves the host).
///
/// The address is the first six bytes of HMAC-SHA256 under the installation's
/// salt of the key's 16 bytes, read as the usual text form (the most
/// significant byte first), with the top two bits set: a static random
/// address. A result whose 46 random bits are all 0 or all 1 is not a valid
/// static random address: the HMAC is taken again with a counter byte (1, 2, ...)
/// appended to the key, a bounded number of times. The address is stable for
/// one peer on one installation and different after the salt changes.
public enum PeerAddress {
    /// The most counter bytes tried; the bits of a result that is never all 0
    /// or all 1 are certain long before it.
    static let attempts = 8

    public static func derive(salt: [UInt8], key: PeerKey) -> HciAddress {
        derive(salt: salt, key: key, mac: hmacSHA256)
    }

    /// `mac` is HMAC-SHA256 (a test replaces it to reach the rejected results).
    static func derive(salt: [UInt8], key: PeerKey, mac: ([UInt8], [UInt8]) -> [UInt8]) -> HciAddress {
        var message = key.bytes
        var textOrder: [UInt8] = []
        for counter in 0..<attempts {
            if counter > 0 { message = key.bytes + [UInt8(counter)] }
            textOrder = Array(mac(salt, message).prefix(6))
            while textOrder.count < 6 { textOrder.append(0) }
            textOrder[0] |= 0xc0
            if isValidStaticRandom(textOrder) { break }
        }
        // Past the attempts, a result that is still not valid takes a bit that makes it so.
        if !isValidStaticRandom(textOrder) { textOrder[5] ^= 1 }
        return HciAddress(type: 1, bytes: textOrder.reversed())
    }

    /// A static random address has its two top bits set and the 46 bits below
    /// them neither all 0 nor all 1.
    static func isValidStaticRandom(_ textOrder: [UInt8]) -> Bool {
        guard textOrder.count == 6, textOrder[0] & 0xc0 == 0xc0 else { return false }
        let rest = [textOrder[0] & 0x3f] + textOrder[1...]
        let allZero = rest.allSatisfy { $0 == 0 }
        let allOne = rest[0] == 0x3f && rest.dropFirst().allSatisfy { $0 == 0xff }
        return !allZero && !allOne
    }

    static func hmacSHA256(_ salt: [UInt8], _ message: [UInt8]) -> [UInt8] {
        let code = HMAC<SHA256>.authenticationCode(for: Data(message), using: SymmetricKey(data: Data(salt)))
        return Array(code)
    }
}

/// The bridge's table of peers: key to address and back, for at most
/// `BluetoothLimits.peerKeys` of them. The least recently heard goes first; a
/// pinned peer (linked, or wanted by an open connect) is never evicted. Keys
/// live here and nowhere else.
///
/// The table resolves the wanted addresses itself: a pin callback that read the
/// table while it is being changed would overlap its own access.
struct PeerTable {
    private let salt: [UInt8]
    private let mac: ([UInt8], [UInt8]) -> [UInt8]
    private var addresses: [PeerKey: HciAddress] = [:]
    private var keys: [HciAddress: PeerKey] = [:]
    private var heard: [PeerKey: UInt64] = [:]
    private var sequence: UInt64 = 0
    /// Keys that were ignored because another key already had their address.
    private(set) var collisions = 0
    private(set) var evictions = 0

    init(salt: [UInt8], mac: @escaping ([UInt8], [UInt8]) -> [UInt8] = PeerAddress.hmacSHA256) {
        self.salt = salt
        self.mac = mac
    }

    var count: Int { addresses.count }

    func key(for address: HciAddress) -> PeerKey? { keys[address] }

    func address(of key: PeerKey) -> HciAddress? { addresses[key] }

    /// The address a key has, or the one it is given when it is heard.
    func address(resolving key: PeerKey) -> HciAddress {
        addresses[key] ?? PeerAddress.derive(salt: salt, key: key, mac: mac)
    }

    /// The address of a peer that was just heard, learning it if it is new.
    /// Nil when the peer's address is another key's (the second is ignored,
    /// counted). `pinned` says which peers must stay (it must not read this
    /// table); so do the peers of the `wanted` addresses, which the table resolves.
    mutating func hear(_ key: PeerKey, pinned: () -> Set<PeerKey>, wanted: [HciAddress] = []) -> HciAddress? {
        sequence &+= 1
        if let known = addresses[key] {
            heard[key] = sequence
            return known
        }
        let address = PeerAddress.derive(salt: salt, key: key, mac: mac)
        if keys[address] != nil {
            collisions += 1
            return nil
        }
        if addresses.count >= BluetoothLimits.peerKeys, !evictOldest(except: pinned(), wanted: wanted) {
            // Every peer is pinned (more than a table's worth cannot be): this one is not kept.
            return nil
        }
        addresses[key] = address
        keys[address] = key
        heard[key] = sequence
        return address
    }

    private mutating func evictOldest(except pinned: Set<PeerKey>, wanted: [HciAddress]) -> Bool {
        var stays = pinned
        for address in wanted { if let key = keys[address] { stays.insert(key) } }
        guard let oldest = heard.filter({ !stays.contains($0.key) }).min(by: { $0.value < $1.value })?.key else { return false }
        if let address = addresses.removeValue(forKey: oldest) { keys[address] = nil }
        heard[oldest] = nil
        evictions += 1
        return true
    }

    mutating func removeAll() {
        addresses.removeAll()
        keys.removeAll()
        heard.removeAll()
        sequence = 0
    }
}

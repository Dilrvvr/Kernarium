// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

/// The Weaver record, version 1: what the host makes and the Weaver HAL keeps
/// in the guest (the fixture's `recordlayout weaver_record v1` line). Numbers are
/// little endian. The guest reads only the clear header (`Header`); the host
/// checks the MAC, with a key it derives from K_weaver that is not on the wire,
/// and opens the rest.
public struct KeyStoreWeaverRecord: Equatable, Sendable {
    public static let magic: [UInt8] = Array("KNKS-WVR".utf8)
    public static let version: UInt8 = 1
    public static let macSize = 32
    public static let valueSize = 17 ... 271
    public static let escrowSize = 1 ... 4096
    /// The whole record, the MAC included: the limit of the frame fields that carry it (the
    /// limits of its own fields do not add up to it).
    public static let maximumSize = 4096

    /// What the guest reads: the magic, the version, and the fields that say
    /// which store, generation, `pin` key and slot the record is for.
    public struct Header: Equatable, Sendable {
        /// Magic, version, store tag, generation, `pin` key id, slot.
        public static let size = 8 + 1 + 8 + 4 + 16 + 4

        public var storeTag: [UInt8]
        public var generation: UInt32
        public var pinKeyID: [UInt8]
        public var slot: UInt32

        public init(storeTag: [UInt8], generation: UInt32, pinKeyID: [UInt8], slot: UInt32) {
            self.storeTag = storeTag
            self.generation = generation
            self.pinKeyID = pinKeyID
            self.slot = slot
        }

        /// The header at the start of a record's bytes, or nil when they are
        /// not a version 1 record's start. Nothing after the header is read.
        public static func read(_ bytes: [UInt8]) -> Header? {
            guard bytes.count >= size, Array(bytes[0 ..< 8]) == KeyStoreWeaverRecord.magic,
                  bytes[8] == KeyStoreWeaverRecord.version else { return nil }
            var reader = KeyStoreReader(Array(bytes[9 ..< size]))
            guard let tag = try? reader.fixed(8, "tag"), let generation = try? reader.u32("generation"),
                  let pin = try? reader.fixed(16, "pin"), let slot = try? reader.u32("slot") else { return nil }
            return Header(storeTag: tag, generation: generation, pinKeyID: pin, slot: slot)
        }
    }

    public var header: Header
    /// The chained rounds of the PIN hash (at least 1).
    public var rounds: UInt16
    public var nonce: [UInt8]
    /// The AES-GCM IV of the value.
    public var iv: [UInt8]
    /// The value's ciphertext and its 16-byte tag.
    public var sealedValue: [UInt8]
    /// ECIES to the escrow key E of slot, key and value.
    public var escrow: [UInt8]

    public init(
        header: Header, rounds: UInt16, nonce: [UInt8], iv: [UInt8], sealedValue: [UInt8], escrow: [UInt8]
    ) {
        self.header = header
        self.rounds = rounds
        self.nonce = nonce
        self.iv = iv
        self.sealedValue = sealedValue
        self.escrow = escrow
    }

    /// Every byte before the MAC. A field that does not fit its layout is an error.
    public func macInput() throws -> [UInt8] {
        var w = KeyStoreWriter()
        try w.fixed(Self.magic, 8, "magic")
        w.u8(Self.version)
        try w.fixed(header.storeTag, 8, "tag")
        w.u32(header.generation)
        try w.fixed(header.pinKeyID, 16, "pin")
        w.u32(header.slot)
        guard rounds >= 1 else { throw KeyStoreWireError.badField("rounds") }
        w.u16(rounds)
        try w.fixed(nonce, 16, "nonce")
        try w.fixed(iv, 12, "iv")
        try w.bytes16(sealedValue, Self.valueSize, "value")
        try w.bytes16(escrow, Self.escrowSize, "escrow")
        guard w.bytes.count + Self.macSize <= Self.maximumSize else { throw KeyStoreWireError.badField("record") }
        return w.bytes
    }

    /// The record's bytes, the MAC last.
    public func encoded(macKey: [UInt8]) throws -> [UInt8] {
        let input = try macInput()
        return input + Self.mac(of: input, key: macKey)
    }

    /// HMAC-SHA256(K_mac, input).
    public static func mac(of input: [UInt8], key: [UInt8]) -> [UInt8] {
        Array(HMAC<SHA256>.authenticationCode(for: input, using: SymmetricKey(data: key)))
    }

    /// The record's layout, whatever its MAC: the bytes, and the MAC they end in.
    public static func parse(_ bytes: [UInt8]) throws -> (record: KeyStoreWeaverRecord, mac: [UInt8]) {
        guard bytes.count <= maximumSize else { throw KeyStoreWireError.badField("record") }
        var r = KeyStoreReader(bytes)
        guard try r.fixed(8, "magic") == magic else { throw KeyStoreWireError.badField("magic") }
        guard try r.u8("version") == version else { throw KeyStoreWireError.badField("version") }
        let header = Header(
            storeTag: try r.fixed(8, "tag"), generation: try r.u32("generation"),
            pinKeyID: try r.fixed(16, "pin"), slot: try r.u32("slot"))
        let rounds = try r.u16("rounds")
        guard rounds >= 1 else { throw KeyStoreWireError.badField("rounds") }
        let record = KeyStoreWeaverRecord(
            header: header, rounds: rounds, nonce: try r.fixed(16, "nonce"), iv: try r.fixed(12, "iv"),
            sealedValue: try r.bytes16(valueSize, "value"), escrow: try r.bytes16(escrowSize, "escrow"))
        let mac = try r.fixed(macSize, "mac")
        try r.finish()
        return (record, mac)
    }

    /// Whether the bytes end in the MAC of everything before it under `macKey`.
    /// The comparison takes the same time whatever the bytes are.
    public static func isAuthentic(_ bytes: [UInt8], macKey: [UInt8]) -> Bool {
        guard bytes.count > macSize else { return false }
        let input = Array(bytes[..<(bytes.count - macSize)])
        return HMAC<SHA256>.isValidAuthenticationCode(
            Array(bytes[(bytes.count - macSize)...]), authenticating: input, using: SymmetricKey(data: macKey))
    }
}

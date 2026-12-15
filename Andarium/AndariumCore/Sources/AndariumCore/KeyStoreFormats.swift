// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

/// The names of the key store's files and keys, and the bytes of the files'
/// headers. The fixed layouts are little-endian, with no JSON.
/// Only the host reads these files; the guest's wire is the golden file.
enum KeyStoreName {
    static let indexFile = InstanceFiles.keyStoreIndexFile
    static let journalFile = "keystore-journal.json"
    static let triesFile = "keystore-tries.json"

    static func isStoreID(_ text: String) -> Bool {
        text.range(of: "^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$", options: .regularExpression) != nil
    }

    /// A new store's identity: a random UUID, in lower case.
    static func newStoreID(_ entropy: KeyStoreEntropy) -> String {
        var bytes = [UInt8](entropy.bytes(16))
        bytes[6] = bytes[6] & 0x0f | 0x40
        bytes[8] = bytes[8] & 0x3f | 0x80
        return UUID(uuid: (
            bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
            bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]
        )).uuidString.lowercased()
    }

    /// The store's 16 bytes, as the headers carry it.
    static func storeBytes(_ id: String) -> Data? {
        guard isStoreID(id), let uuid = UUID(uuidString: id) else { return nil }
        return withUnsafeBytes(of: uuid.uuid) { Data($0) }
    }

    static func storeID(_ bytes: Data) -> String? {
        guard bytes.count == 16 else { return nil }
        let value = [UInt8](bytes)
        return UUID(uuid: (
            value[0], value[1], value[2], value[3], value[4], value[5], value[6], value[7],
            value[8], value[9], value[10], value[11], value[12], value[13], value[14], value[15]
        )).uuidString.lowercased()
    }

    /// The first 8 bytes of SHA-256 of the store's 16 bytes: the tag in file
    /// names (as 16 hex digits) and in the guest's keys and frames.
    static func storeTag(_ id: String) -> Data? {
        storeBytes(id).map { Data(SHA256.hash(data: $0).prefix(8)) }
    }

    static func storeTagHex(_ id: String) -> String? {
        storeTag(id).map { KeyStoreHex.encode($0) }
    }

    static func sealedFile(storeTag: String, generation: Int, keyID: String, fileID: String) -> String {
        "keystore-\(storeTag)-g\(generation)-\(keyID)-\(fileID).sealed"
    }

    static func codeFile(storeTag: String, generation: Int, keyID: String, fileID: String) -> String {
        "keystore-\(storeTag)-g\(generation)-\(keyID)-\(fileID).code"
    }

    static func recoveryFile(storeTag: String, generation: Int) -> String {
        "keystore-\(storeTag)-g\(generation).recovery"
    }

    /// The tag of a generation's chip key.
    static func chipTag(bundleID: String, store: String, generation: Int, role: ChipRole, keyID: String) -> String {
        "\(bundleID).keystore.\(store).g\(generation).\(role.rawValue).\(keyID)"
    }

    /// What every chip key of this app's key stores starts with.
    static func chipPrefix(bundleID: String) -> String {
        "\(bundleID).keystore."
    }

    /// What every chip key of a store starts with, and so what an erase lists.
    static func chipPrefix(bundleID: String, store: String) -> String {
        "\(chipPrefix(bundleID: bundleID))\(store)."
    }

    /// What a key file's name says: the store's tag (16 hex digits), the
    /// generation and, for a sealed or code file, the id of its chip key and
    /// its own id.
    struct FileIdentity: Equatable {
        var storeTag: String
        var generation: Int
        var kind: KeyFileKind
        var keyID: String?
        var fileID: String?
    }

    /// These patterns end in `\z`: `NSRegularExpression`'s `$` also matches
    /// before a final line break, and a name that ends in one is no name the
    /// writer made. (`String.range(of:options:)` ends at the end already.)
    private static let fileNamePattern = try! NSRegularExpression(
        pattern: "^keystore-([0-9a-f]{16})-g([1-9][0-9]{0,8})(?:-([0-9a-f]{32})-([0-9a-f]{8})\\.(sealed|code)|\\.(recovery))\\z"
    )

    static func identity(ofFileNamed name: String) -> FileIdentity? {
        let whole = NSRange(name.startIndex..., in: name)
        guard let match = fileNamePattern.firstMatch(in: name, range: whole) else { return nil }
        func group(_ index: Int) -> String? {
            Range(match.range(at: index), in: name).map { String(name[$0]) }
        }
        guard let tag = group(1), let generation = group(2).flatMap({ Int($0) }),
            let kind = (group(5) ?? group(6)).flatMap(KeyFileKind.init(rawValue:))
        else { return nil }
        return FileIdentity(storeTag: tag, generation: generation, kind: kind, keyID: group(3), fileID: group(4))
    }

    /// What a chip key's tag says, as `chipTag` writes it. Only this app's
    /// tags are read: the bundle id is part of the match.
    struct ChipTagIdentity: Equatable {
        var store: String
        var generation: Int
        var role: ChipRole
        var keyID: String
    }

    static func identity(ofChipTag tag: String, bundleID: String) -> ChipTagIdentity? {
        let prefix = NSRegularExpression.escapedPattern(for: bundleID)
        let roles = ChipRole.allCases.map(\.rawValue).joined(separator: "|")
        guard let pattern = try? NSRegularExpression(
            pattern: "^\(prefix)\\.keystore\\.([0-9a-f-]{36})\\.g([1-9][0-9]{0,8})\\.(\(roles))\\.([0-9a-f]{32})\\z"),
            let match = pattern.firstMatch(in: tag, range: NSRange(tag.startIndex..., in: tag))
        else { return nil }
        func group(_ index: Int) -> String? {
            Range(match.range(at: index), in: tag).map { String(tag[$0]) }
        }
        guard let store = group(1), isStoreID(store), let generation = group(2).flatMap({ Int($0) }),
            let role = group(3).flatMap(ChipRole.init(rawValue:)), let keyID = group(4)
        else { return nil }
        return ChipTagIdentity(store: store, generation: generation, role: role, keyID: keyID)
    }

    /// The app a chip tag is of, when the tag is one a key store writer makes
    /// for `store`: the bundle id is a reverse-DNS name, and nothing else may
    /// stand where it does. This app's own tags are read with
    /// `identity(ofChipTag:bundleID:)`; this reads another app's, for the one
    /// question of whose keys an index names.
    static func bundleID(ofChipTag tag: String, store: String) -> String? {
        let roles = ChipRole.allCases.map(\.rawValue).joined(separator: "|")
        let suffix = "\\.keystore\\.\(NSRegularExpression.escapedPattern(for: store))\\.g[1-9][0-9]{0,8}\\.(?:\(roles))\\.[0-9a-f]{32}\\z"
        guard let pattern = try? NSRegularExpression(
            pattern: "^([A-Za-z0-9-]+(?:\\.[A-Za-z0-9-]+)*)\(suffix)"),
            let match = pattern.firstMatch(in: tag, range: NSRange(tag.startIndex..., in: tag)),
            let range = Range(match.range(at: 1), in: tag)
        else { return nil }
        return String(tag[range])
    }

    /// Between a file's name and the id of the write that makes it.
    static let temporaryInfix = ".tmp-"

    /// Every file the key store or the record's writer puts a write's bytes in
    /// first: the files whose names those writers make.
    static func isWrittenFile(_ name: String) -> Bool {
        name == indexFile || name == journalFile || name == triesFile || name == InstanceFiles.stateFile
            || identity(ofFileNamed: name) != nil
    }

    /// A write cut short: `<file>.tmp-<16 hex digits>` of a file that is written
    /// that way. Nothing else with such a name is one: a copy a person kept is not.
    static func isTemporary(_ name: String) -> Bool {
        guard let end = name.range(of: "\\.tmp-[0-9a-f]{16}$", options: .regularExpression) else { return false }
        return isWrittenFile(String(name[..<end.lowerBound]))
    }

    /// The most JSON metadata a file of this name holds, and the most a sealed,
    /// a code or a recovery file does: a longer file is not one.
    static let metadataLimit = 1 << 20
    static let keyFileLimit = 512

    static func readLimit(ofFileNamed name: String) -> Int {
        switch identity(ofFileNamed: name)?.kind {
        case .recovery: KeyStoreRecoveryFile.fileLength
        case .sealed, .code: keyFileLimit
        case nil: metadataLimit
        }
    }
}

enum KeyStoreHex {
    static func encode(_ data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    static func decode(_ text: String) -> Data? {
        guard text.utf8.count % 2 == 0, text.utf8.allSatisfy({ ($0 >= 48 && $0 <= 57) || ($0 >= 97 && $0 <= 102) }) else { return nil }
        var result = Data()
        var index = text.startIndex
        while index < text.endIndex {
            let next = text.index(index, offsetBy: 2)
            result.append(UInt8(text[index..<next], radix: 16)!)
            index = next
        }
        return result
    }
}

/// Randomness the store draws, which a test replaces.
struct KeyStoreEntropy: Sendable {
    var bytes: @Sendable (_ count: Int) -> Data

    static let system = KeyStoreEntropy { count in
        var generator = SystemRandomNumberGenerator()
        return Data((0..<count).map { _ in UInt8.random(in: 0...255, using: &generator) })
    }
}

enum KeyFileKind: String, CaseIterable, Sendable {
    case sealed, code, recovery

    /// ASCII, nine bytes.
    var magic: Data {
        switch self {
        case .sealed: Data("KNKS-SEAL".utf8)
        case .code: Data("KNKS-CODE".utf8)
        case .recovery: Data("KNKS-RCVR".utf8)
        }
    }
}

/// The header of a key file. Every kind starts the same way, which is all a
/// rollback reads to know whose file it is:
///
///     magic 9 | version 1 | store 16 | generation 4 (LE)
///
/// A sealed or code file goes on with the chip key's id (16) and the SHA-256 of
/// its public key (32); a recovery file's header ends there.
struct KeyFileHeader: Equatable, Sendable {
    static let version: UInt8 = 1
    static let prefixLength = 9 + 1 + 16 + 4

    var kind: KeyFileKind
    var store: Data
    var generation: UInt32
    var keyID: Data?
    var publicKeyDigest: Data?

    static func sealedOrCode(
        _ kind: KeyFileKind, store: Data, generation: UInt32, keyID: Data, publicKey: Data
    ) -> KeyFileHeader {
        KeyFileHeader(
            kind: kind, store: store, generation: generation, keyID: keyID,
            publicKeyDigest: Data(SHA256.hash(data: publicKey))
        )
    }

    var length: Int { Self.prefixLength + (kind == .recovery ? 0 : 16 + 32) }

    func encoded() -> Data {
        var data = kind.magic
        data.append(Self.version)
        data.append(store)
        withUnsafeBytes(of: generation.littleEndian) { data.append(contentsOf: $0) }
        if kind != .recovery {
            data.append(keyID ?? Data(count: 16))
            data.append(publicKeyDigest ?? Data(count: 32))
        }
        return data
    }

    /// Whose file this is, from the first bytes alone.
    struct Identity: Equatable, Sendable {
        var kind: KeyFileKind
        var store: String
        var generation: Int
    }

    static func identity(of bytes: Data) -> Identity? {
        let bytes = Data(bytes)
        guard bytes.count >= prefixLength else { return nil }
        guard let kind = KeyFileKind.allCases.first(where: { bytes.prefix(9) == $0.magic }),
            bytes[9] == version, let store = KeyStoreName.storeID(bytes.subdata(in: 10..<26))
        else { return nil }
        let generation = bytes.subdata(in: 26..<30).withUnsafeBytes { $0.loadUnaligned(as: UInt32.self) }.littleEndian
        return Identity(kind: kind, store: store, generation: Int(generation))
    }

    static func parse(_ bytes: Data) -> KeyFileHeader? {
        let bytes = Data(bytes)
        guard let identity = identity(of: bytes), let store = KeyStoreName.storeBytes(identity.store) else { return nil }
        if identity.kind == .recovery {
            return KeyFileHeader(kind: .recovery, store: store, generation: UInt32(identity.generation))
        }
        guard bytes.count >= prefixLength + 16 + 32 else { return nil }
        return KeyFileHeader(
            kind: identity.kind, store: store, generation: UInt32(identity.generation),
            keyID: bytes.subdata(in: 30..<46), publicKeyDigest: bytes.subdata(in: 46..<78)
        )
    }
}

/// The recovery file: the master key under a key made from the code, and
/// the escrow key pair made from the same code.
enum KeyStoreRecoveryFile {
    static let codeLength = 15
    static let nonceLength = 12
    /// A recovery file is exactly this long: the 30-byte header, the nonce, the
    /// 32-byte master key's ciphertext and the 16-byte tag.
    static let fileLength = KeyFileHeader.prefixLength + nonceLength + 32 + 16
    static let recoveryInfo = Data("kernarium keystore recovery v1".utf8)
    static let escrowInfo = Data("kernarium keystore escrow v1".utf8)

    /// The salt of both derivations: the store's 16 bytes, then the generation (u32 LE).
    static func salt(store: Data, generation: UInt32) -> Data {
        var salt = store
        withUnsafeBytes(of: generation.littleEndian) { salt.append(contentsOf: $0) }
        return salt
    }

    static func recoveryKey(code: Data, store: Data, generation: UInt32) -> SymmetricKey {
        HKDF<SHA256>.deriveKey(
            inputKeyMaterial: SymmetricKey(data: code), salt: salt(store: store, generation: generation),
            info: recoveryInfo, outputByteCount: 32
        )
    }

    /// The whole file: header, a 96-bit nonce, and AES-GCM-256 of the master
    /// key with the header as its additional data (ciphertext, then the tag).
    static func file(master: Data, code: Data, store: Data, generation: UInt32, nonce: Data) throws -> Data {
        let header = KeyFileHeader(kind: .recovery, store: store, generation: generation).encoded()
        let box = try AES.GCM.seal(
            master, using: recoveryKey(code: code, store: store, generation: generation),
            nonce: AES.GCM.Nonce(data: nonce), authenticating: header
        )
        return header + nonce + box.ciphertext + box.tag
    }

    /// The master key a recovery file holds, or nil when the code, the header
    /// or the bytes are not the ones it was made with.
    static func open(file: Data, code: Data) -> Data? {
        let file = Data(file)
        guard file.count == fileLength, let header = KeyFileHeader.parse(file), header.kind == .recovery else { return nil }
        let nonce = file.subdata(in: header.length..<header.length + nonceLength)
        let body = file.suffix(from: header.length + nonceLength)
        let tag = body.suffix(16)
        let ciphertext = body.dropLast(16)
        guard let box = try? AES.GCM.SealedBox(nonce: AES.GCM.Nonce(data: nonce), ciphertext: ciphertext, tag: tag),
            let master = try? AES.GCM.open(
                box, using: recoveryKey(code: code, store: header.store, generation: header.generation),
                authenticating: file.prefix(header.length))
        else { return nil }
        return master
    }

    /// The order of the P-256 group, big-endian.
    static let order = Data([
        0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51,
    ])

    /// Whether 32 bytes, read big-endian, lie in [1, order - 1].
    static func isValidScalar(_ scalar: Data) -> Bool {
        guard scalar.count == 32, scalar.contains(where: { $0 != 0 }) else { return false }
        return scalar.lexicographicallyPrecedes(order)
    }

    /// The first candidate that is a scalar, with the counter that made it.
    static func firstScalar(_ candidate: (UInt8) -> Data) -> (counter: UInt8, scalar: Data)? {
        for counter in UInt8.min...UInt8.max {
            let scalar = candidate(counter)
            if isValidScalar(scalar) { return (counter, scalar) }
        }
        return nil
    }

    /// The escrow private key d of a code: HKDF-SHA256 with the counter
    /// appended to the info, the first output that is a scalar.
    static func escrowScalar(code: Data, store: Data, generation: UInt32) -> (counter: UInt8, scalar: Data)? {
        firstScalar { counter in
            let key = HKDF<SHA256>.deriveKey(
                inputKeyMaterial: SymmetricKey(data: code), salt: salt(store: store, generation: generation),
                info: escrowInfo + Data([counter]), outputByteCount: 32
            )
            return key.withUnsafeBytes { Data($0) }
        }
    }

    /// The escrow public key E = d·G, as 65 bytes (X9.63).
    static func escrowPublicKey(code: Data, store: Data, generation: UInt32) -> Data? {
        guard let derived = escrowScalar(code: code, store: store, generation: generation),
            let key = try? P256.KeyAgreement.PrivateKey(rawRepresentation: derived.scalar)
        else { return nil }
        return key.publicKey.x963Representation
    }
}

/// The keys the guest is given, from the master key: HKDF-SHA256 with the salt
/// `kernarium-keystore-v1` and the info label ‖ generation (u32 LE) ‖ store tag.
enum KeyStoreGuestKeys {
    static let salt = Data("kernarium-keystore-v1".utf8)

    enum Label: String {
        case keymintRoot = "keymint-root"
        case biometricAssert = "biometric-assert"
        case weaver
    }

    static func derive(_ label: Label, master: Data, generation: UInt32, storeTag: Data) -> Data {
        var info = Data(label.rawValue.utf8)
        withUnsafeBytes(of: generation.littleEndian) { info.append(contentsOf: $0) }
        info.append(storeTag)
        return HKDF<SHA256>.deriveKey(
            inputKeyMaterial: SymmetricKey(data: master), salt: salt, info: info, outputByteCount: 32
        ).withUnsafeBytes { Data($0) }
    }
}

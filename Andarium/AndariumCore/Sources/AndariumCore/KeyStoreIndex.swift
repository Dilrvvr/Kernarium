// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// `keystore.json`: the store, the next generation to hand out,
/// and what each generation names. There is no "current" field: the disk's
/// record says which generation its blobs use. Replaced atomically and
/// durably; every other key file is created once and never overwritten.
struct KeyStoreIndex: Codable, Equatable, Sendable {
    static let version = 1

    /// A chip key the generation names: its tag and the SHA-256 of its public key.
    struct Role: Codable, Equatable, Sendable {
        var tag: String
        var publicKeySHA256: String
    }

    /// One generation. A role or a file is nil when the index was rebuilt
    /// from the recovery file and no key has been made for it yet.
    struct Generation: Codable, Equatable, Sendable {
        var generation: Int
        var seal: Role?
        var pin: Role?
        var code: Role?
        var sealedFile: String?
        var codeFile: String?
        var recoveryFile: String
        /// The escrow public key E, 65 bytes in hex.
        var escrowPublicKey: String

        func role(_ role: ChipRole) -> Role? {
            switch role {
            case .seal: seal
            case .pin: pin
            case .code: code
            }
        }

        /// Whether this entry names the same tags and files as `other`: what a
        /// re-seal's commit test compares.
        func hasNames(of other: Generation) -> Bool {
            generation == other.generation && seal?.tag == other.seal?.tag && pin?.tag == other.pin?.tag
                && code?.tag == other.code?.tag && sealedFile == other.sealedFile && codeFile == other.codeFile
                && recoveryFile == other.recoveryFile
        }

        /// Every object this entry names: its files and its chip keys.
        var objects: Set<KeyStoreJournal.Object> {
            var objects: Set<KeyStoreJournal.Object> = [.file(recoveryFile)]
            if let sealedFile { objects.insert(.file(sealedFile)) }
            if let codeFile { objects.insert(.file(codeFile)) }
            for role in ChipRole.allCases { if let held = self.role(role) { objects.insert(.chipKey(held.tag)) } }
            return objects
        }

        /// The names are the ones the writer makes, of this store and this
        /// generation: files by the store's tag, chip keys by the store's id,
        /// a sealed or code file by the id of the key it is for. A journal's
        /// target has no public key digests yet.
        func isCanonical(store: String, bundleID: String, digestsMayBeEmpty: Bool = false) -> Bool {
            guard let tag = KeyStoreName.storeTagHex(store), generation >= 1,
                KeyStoreHex.decode(escrowPublicKey)?.count == 65,
                let recovery = KeyStoreName.identity(ofFileNamed: recoveryFile), recovery.kind == .recovery,
                recovery.storeTag == tag, recovery.generation == generation
            else { return false }
            var fileKeyIDs: [KeyFileKind: String] = [:]
            for (name, kind) in [(sealedFile, KeyFileKind.sealed), (codeFile, KeyFileKind.code)] {
                guard let name else { continue }
                guard let identity = KeyStoreName.identity(ofFileNamed: name), identity.kind == kind,
                    identity.storeTag == tag, identity.generation == generation
                else { return false }
                fileKeyIDs[kind] = identity.keyID
            }
            for role in ChipRole.allCases {
                guard let held = self.role(role) else { continue }
                guard let named = KeyStoreName.identity(ofChipTag: held.tag, bundleID: bundleID), named.store == store,
                    named.generation == generation, named.role == role
                else { return false }
                guard (digestsMayBeEmpty && held.publicKeySHA256.isEmpty) || KeyStoreHex.decode(held.publicKeySHA256)?.count == 32
                else { return false }
                if role == .seal, let id = fileKeyIDs[.sealed], id != named.keyID { return false }
                if role == .code, let id = fileKeyIDs[.code], id != named.keyID { return false }
            }
            return true
        }

        mutating func set(_ role: ChipRole, _ value: Role?) {
            switch role {
            case .seal: seal = value
            case .pin: pin = value
            case .code: code = value
            }
        }
    }

    var version = Self.version
    var store: String
    var nextGeneration: Int
    var generations: [Generation]

    func entry(_ generation: Int) -> Generation? {
        generations.first { $0.generation == generation }
    }

    /// A new store with nothing yet in it: the first generation is handed out.
    static func born(store: String) -> KeyStoreIndex {
        KeyStoreIndex(store: store, nextGeneration: 2, generations: [])
    }

    func encoded() throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        return try encoder.encode(self)
    }

    /// The index in `data`, or nil when it is not one of this version.
    static func decode(_ data: Data) -> KeyStoreIndex? {
        guard let index = try? JSONDecoder().decode(KeyStoreIndex.self, from: data),
            index.version == Self.version, KeyStoreName.isStoreID(index.store), index.nextGeneration >= 1,
            Set(index.generations.map(\.generation)).count == index.generations.count,
            index.generations.allSatisfy({ $0.generation >= 1 && $0.generation < index.nextGeneration })
        else { return nil }
        return index
    }

    /// The index in `data` that is also this app's own: every name and tag in
    /// it is the writer's, of its store. Anything else is unreadable, and
    /// nothing is deleted on its word.
    static func decode(_ data: Data, bundleID: String) -> KeyStoreIndex? {
        guard case .own(let index) = read(data, bundleID: bundleID) else { return nil }
        return index
    }

    /// What `keystore.json` is to an app.
    enum Reading: Equatable, Sendable {
        /// Every name and tag in it is the writer's, of its store and this app.
        case own(KeyStoreIndex)
        /// An index that is whole, and whose chip keys all belong to one other app: a
        /// reinstall under another bundle id, or another signing (T8). This app
        /// holds none of those keys, and none of them is used or deleted on this
        /// word; the recovery code opens the generation here.
        case elsewhere(KeyStoreIndex, bundleID: String)
        /// Not an index of this version, or one that names things no writer of
        /// ours makes, or keys of more than one app.
        case unreadable

        var index: KeyStoreIndex? {
            switch self {
            case .own(let index), .elsewhere(let index, _): index
            case .unreadable: nil
            }
        }
    }

    /// The index in `data`, and whose it is.
    static func read(_ data: Data, bundleID: String) -> Reading {
        guard let index = decode(data) else { return .unreadable }
        if index.generations.allSatisfy({ $0.isCanonical(store: index.store, bundleID: bundleID) }) { return .own(index) }
        // The first chip tag says which app the index is of; every name and tag
        // in it then has to be that app's own writer's. (When that app is this
        // one the check above has failed already, and so does this.)
        guard let tag = index.generations.lazy.flatMap({ entry in ChipRole.allCases.compactMap { entry.role($0)?.tag } }).first,
            let other = KeyStoreName.bundleID(ofChipTag: tag, store: index.store),
            index.generations.allSatisfy({ $0.isCanonical(store: index.store, bundleID: other) })
        else { return .unreadable }
        return .elsewhere(index, bundleID: other)
    }
}

/// `keystore-journal.json`: the one operation under way.
///
/// `owned` is every object this attempt creates, written before the object
/// exists, in the order they are made; `refs` is what it uses and did not
/// create, which no recovery step ever deletes; `retire` is what becomes unused
/// once the commit holds, deleted only after it.
struct KeyStoreJournal: Codable, Equatable, Sendable {
    enum Operation: String, Codable, Sendable {
        case lock, reseal, erase
    }

    struct Object: Codable, Hashable, Sendable {
        enum Kind: String, Codable, Sendable {
            /// `keystore.json`.
            case index
            /// A key file, by name.
            case file
            /// A chip key, by tag.
            case chipKey
            /// A snapshot, by id.
            case snapshot
        }

        var kind: Kind
        var name: String

        static let index = Object(kind: .index, name: KeyStoreName.indexFile)
        static func file(_ name: String) -> Object { Object(kind: .file, name: name) }
        static func chipKey(_ tag: String) -> Object { Object(kind: .chipKey, name: tag) }
        static func snapshot(_ id: String) -> Object { Object(kind: .snapshot, name: id) }
    }

    /// The snapshot a lock takes first, named before the journal is written.
    struct SnapshotPlan: Codable, Equatable, Sendable {
        var id: String
        var name: String
    }

    var schema = 1
    var op: Operation
    /// A random id: the suffix of the temporary files this attempt writes.
    var id: String
    /// The store and generation the attempt is about. An erase names every
    /// store it deletes the chip keys of, in `stores`, and generation 0.
    var store: String?
    var generation: Int
    var owned: [Object]
    var refs: [Object]
    var retire: [Object]
    var snapshot: SnapshotPlan?
    /// A re-seal's commit test: the generation entry `keystore.json` holds
    /// once the attempt took effect.
    var target: KeyStoreIndex.Generation?
    var stores: [String]

    init(
        op: Operation, id: String, store: String?, generation: Int, owned: [Object] = [], refs: [Object] = [],
        retire: [Object] = [], snapshot: SnapshotPlan? = nil, target: KeyStoreIndex.Generation? = nil,
        stores: [String] = []
    ) {
        self.op = op
        self.id = id
        self.store = store
        self.generation = generation
        self.owned = owned
        self.refs = refs
        self.retire = retire
        self.snapshot = snapshot
        self.target = target
        self.stores = stores
    }

    func encoded() throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        return try encoder.encode(self)
    }

    /// Nothing is listed twice, and nothing the attempt creates is also
    /// something it uses or gives up, or is used and given up at once.
    var objectsAreDisjoint: Bool {
        let owned = Set(self.owned), refs = Set(self.refs), retire = Set(self.retire)
        return owned.count == self.owned.count && refs.count == self.refs.count && retire.count == self.retire.count
            && owned.isDisjoint(with: refs) && owned.isDisjoint(with: retire) && refs.isDisjoint(with: retire)
    }

    static func decode(_ data: Data) -> KeyStoreJournal? {
        guard let journal = try? JSONDecoder().decode(KeyStoreJournal.self, from: data), journal.schema == 1,
            journal.id.range(of: "^[0-9a-f]{16}$", options: .regularExpression) != nil
        else { return nil }
        return journal
    }

    /// The journal in `data` that is also consistent: what recovery deletes on
    /// its word is only what the operation can have made or given up, of its
    /// own store and generation. A journal that is not is unreadable.
    static func decode(_ data: Data, bundleID: String) -> KeyStoreJournal? {
        guard let journal = decode(data), journal.isConsistent(bundleID: bundleID) else { return nil }
        return journal
    }

    /// A lock of a store that has no key files (§7.1, E1): the index, the
    /// snapshot, one chip key of each role and one file of each kind, and
    /// nothing in use. The sealed and the code file are named by the key
    /// each is for. Generation 1 is the first the index hands out.
    private func locksANewStore(bundleID: String) -> Bool {
        let chips = owned.filter { $0.kind == .chipKey }.compactMap {
            KeyStoreName.identity(ofChipTag: $0.name, bundleID: bundleID)
        }
        let files = owned.filter { $0.kind == .file }.compactMap { KeyStoreName.identity(ofFileNamed: $0.name) }
        guard generation == 1, refs.isEmpty, chips.count == 3, files.count == 3,
            Set(chips.map(\.role)) == Set(ChipRole.allCases), Set(files.map(\.kind)) == Set(KeyFileKind.allCases)
        else { return false }
        func keyID(_ role: ChipRole) -> String? { chips.first { $0.role == role }?.keyID }
        func fileKeyID(_ kind: KeyFileKind) -> String? { files.first { $0.kind == kind }?.keyID }
        return fileKeyID(.sealed) == keyID(.seal) && fileKeyID(.code) == keyID(.code)
    }

    /// A lock of a store that has key files (E1): the snapshot is all it owns,
    /// and the index and the generation's recovery file are in use, with
    /// whatever else the generation holds, once each.
    private func locksAnExistingStore(bundleID: String) -> Bool {
        let chips = refs.filter { $0.kind == .chipKey }.compactMap {
            KeyStoreName.identity(ofChipTag: $0.name, bundleID: bundleID)
        }
        let files = refs.filter { $0.kind == .file }.compactMap { KeyStoreName.identity(ofFileNamed: $0.name) }
        func count(_ kind: KeyFileKind) -> Int { files.filter { $0.kind == kind }.count }
        return owned.count == 1 && refs.contains(.index) && count(.recovery) == 1 && count(.sealed) <= 1
            && count(.code) <= 1 && Set(chips.map(\.role)).count == chips.count
    }

    /// The object sets each operation has (§7.1): which kinds it owns, uses and
    /// gives up, every name the writer's and the store's own, the lists apart
    /// from one another, and a re-seal gives up nothing its target names.
    func isConsistent(bundleID: String) -> Bool {
        guard objectsAreDisjoint else { return false }
        if op == .erase {
            return store == nil && generation == 0 && owned.isEmpty && refs.isEmpty && retire.isEmpty && snapshot == nil
                && target == nil && stores.allSatisfy(KeyStoreName.isStoreID) && Set(stores).count == stores.count
        }
        guard let store, KeyStoreName.isStoreID(store), generation >= 1, stores.isEmpty,
            let tag = KeyStoreName.storeTagHex(store)
        else { return false }
        func belong(_ objects: [Object], _ kinds: Set<Object.Kind>) -> Bool {
            objects.allSatisfy { object in
                guard kinds.contains(object.kind) else { return false }
                switch object.kind {
                case .index:
                    return object.name == KeyStoreName.indexFile
                case .file:
                    guard let named = KeyStoreName.identity(ofFileNamed: object.name) else { return false }
                    return named.storeTag == tag && named.generation == generation
                case .chipKey:
                    guard let named = KeyStoreName.identity(ofChipTag: object.name, bundleID: bundleID) else { return false }
                    return named.store == store && named.generation == generation
                case .snapshot:
                    return SnapshotID(object.name) != nil
                }
            }
        }
        switch op {
        case .lock:
            guard let plan = snapshot, SnapshotID(plan.id) != nil, target == nil, retire.isEmpty,
                owned.filter({ $0.kind == .snapshot }) == [.snapshot(plan.id)],
                belong(owned, [.index, .snapshot, .chipKey, .file]), belong(refs, [.index, .chipKey, .file])
            else { return false }
            return owned.contains(.index) ? locksANewStore(bundleID: bundleID) : locksAnExistingStore(bundleID: bundleID)
        case .reseal:
            guard snapshot == nil, let target, target.generation == generation,
                target.isCanonical(store: store, bundleID: bundleID, digestsMayBeEmpty: true),
                Set(retire).isDisjoint(with: target.objects),
                belong(owned, [.index, .chipKey, .file]), belong(refs, [.chipKey, .file]),
                belong(retire, [.chipKey, .file])
            else { return false }
            // What the target names is the attempt's own or in use, and the
            // recovery file, which opens the store, is only ever in use.
            return Set(owned.filter { $0.kind != .index }).union(refs) == target.objects
                && refs.contains(.file(target.recoveryFile))
        case .erase:
            return false
        }
    }
}

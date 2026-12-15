// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

/// Why a key store operation did not take effect, or could not start.
enum KeyStoreError: Error, Equatable, LocalizedError {
    /// A journal is pending: launch recovery has not finished it.
    case journalPending
    /// The journal cannot be read.
    case journalUnreadable
    /// A file is in place under its name, and the flush of its directory failed:
    /// nothing says it survives a power cut. The journal stays.
    case notDurable(String)
    /// A key store file cannot be read as what it should be, or holds a header
    /// that is not the one its name or the journal says.
    case damaged(String)
    /// The disk has no record (`instance.json`).
    case noRecord
    /// The disk's record already names a key store.
    case alreadyLocked
    /// The key store's index is missing and files of a store are in the folder.
    case indexLost
    /// This device lacks the generation's `seal` or `pin` key: the code opens it.
    case needsCode
    /// `keystore.json` names the chip keys of another app (another bundle id or another
    /// signing), which this one cannot use (T8): the code opens the generation here.
    case keysElsewhere
    /// The code does not open any recovery file that applies, or its escrow key is not the generation's (T9).
    case wrongCode
    /// No recovery file applies: no code can open anything here.
    case noRecoveryFile
    /// What was written did not read back as made (T12): nothing was changed.
    case readBackFailed
    /// A key file is already under the name that was to be created.
    case exists(String)
    /// The typed recovery code is not one: its length, a symbol or its check symbol is wrong. Nothing was read.
    case codeMistyped
    /// The disk is not locked: no recovery code is kept for it.
    case notLocked

    var errorDescription: String? {
        switch self {
        case .journalPending, .journalUnreadable, .notDurable: KeyStoreWords.operationUnfinished
        case .damaged, .noRecord: KeyStoreWords.keyStoreDamaged
        case .alreadyLocked: nil
        case .indexLost: KeyStoreWords.keyFilesWithoutIndex
        case .needsCode, .keysElsewhere: KeyStoreWords.needsCode
        case .wrongCode, .noRecoveryFile, .codeMistyped: KeyStoreWords.wrongCode
        case .notLocked: nil
        case .readBackFailed, .exists: KeyStoreWords.keysNotChecked
        }
    }
}

/// How a lock will go, from the files and keys on this device.
enum KeyStoreLockCase: Equatable {
    /// No index and no key files: a new store and its first generation (table L).
    case newStore
    /// A store whose generation this device opens: the generation is reused (table RL).
    case reuse(generation: Int)
    /// The generation's `seal` or `pin` key is absent here: a re-seal comes first (case 3).
    case needsCode(generation: Int)
    /// No index, and key files of some store: locking is refused (T22d).
    case indexLost
}

/// What an operation did, and what it left for the next launch.
struct KeyStoreOutcome: Equatable {
    var store: String
    var generation: Int
    /// The snapshot "Before locking keys", for a lock.
    var snapshot: SnapshotID?
    /// The commit holds, but a step after it failed: the journal stays and the
    /// next launch finishes the clean-up.
    var cleanupPending = false
}

/// What a re-seal did.
struct KeyStoreResealOutcome: Equatable {
    var store: String
    var generation: Int
    var replaced: [ChipRole]
    var repairedSealedFile: Bool
    /// The escrow private key d of the code, for the re-key stream. It exists
    /// only here, in memory; no file holds it.
    var escrowScalar: Data
    var cleanupPending = false
    /// The device has no passcode and no `code` key is here (T26): the roles that
    /// need none are replaced, the code is not kept, and Home shows its card at
    /// each start until a passcode is set and the code is entered again.
    var codeNeedsPasscode = false
}

struct KeyStoreResealOptions: Equatable {
    /// Three starts in a row gave `failed`.
    var replaceSeal = false
    /// The start's answer was `sealedFileBad` and `seal` is present: the file alone is replaced.
    var repairSealedFile = false
    /// The `code` key's file cannot be opened.
    var codeFileUnreadable = false
    /// The device has a passcode; without one the `code` key cannot be made (R14).
    var passcodeSet = true
}

/// What launch recovery did with the journal it found.
struct KeyStoreRecoveryReport: Equatable {
    enum Outcome: Equatable {
        case nothing, rolledBack, rolledForward, erased
    }

    var outcome: Outcome
    /// Files left in place because their header names another store or
    /// generation than the journal's: logged, never deleted.
    var left: [String] = []
}

/// The key store's records, journals and recovery, behind
/// the chip seam and the file seam. One operation runs at a time: the storage
/// lane serializes the callers.
struct GuestKeyStore: Sendable {
    var locations: GuestLocations
    var release: ReleaseIdentity
    var bundleID: String
    var chip: any ChipKeys
    var io: SnapshotFileOperations = .live
    var entropy: KeyStoreEntropy = .system

    private var directory: URL { locations.directory }
    var files: InstanceFiles { InstanceFiles(directory: directory, io: io) }
    private var snapshots: SnapshotStore { SnapshotStore(locations: locations, release: release, io: io) }

    private func url(_ name: String) -> URL { directory.appendingPathComponent(name) }

    // MARK: Reading

    /// A whole file, within the bound its format has: nil when it is not
    /// there, and `damaged` when it is longer than a file of its name can be.
    func read(_ name: String) throws -> Data? {
        let limit = KeyStoreName.readLimit(ofFileNamed: name)
        do {
            let data = try io.read(url(name), limit + 1)
            guard data.count <= limit else { throw KeyStoreError.damaged(name) }
            return data
        } catch {
            if InstanceFiles.isNoSuchFile(error) { return nil }
            throw error
        }
    }

    /// The start of a key file, which says whose it is, however long the file is.
    private func readHeader(_ name: String) throws -> Data? {
        do {
            return try io.read(url(name), KeyFileHeader.prefixLength)
        } catch {
            if InstanceFiles.isNoSuchFile(error) { return nil }
            throw error
        }
    }

    /// The index, whoever's it is: nil when there is none, and `damaged` when it is
    /// not one a key store writer makes, of one app.
    func readIndexReading() throws -> KeyStoreIndex.Reading? {
        guard let data = try read(KeyStoreName.indexFile) else { return nil }
        let reading = KeyStoreIndex.read(data, bundleID: bundleID)
        if case .unreadable = reading { throw KeyStoreError.damaged(KeyStoreName.indexFile) }
        return reading
    }

    /// This app's own index: nil when there is none. The index of another app is
    /// `keysElsewhere`, not damage.
    func readIndex() throws -> KeyStoreIndex? {
        switch try readIndexReading() {
        case nil: return nil
        case .own(let index)?: return index
        default: throw KeyStoreError.keysElsewhere
        }
    }

    func readJournal() throws -> KeyStoreJournal? {
        guard let data = try read(KeyStoreName.journalFile) else { return nil }
        guard let journal = KeyStoreJournal.decode(data, bundleID: bundleID) else { throw KeyStoreError.journalUnreadable }
        return journal
    }

    func readRecord() throws -> InstanceState {
        guard let state = try files.readState() else { throw KeyStoreError.noRecord }
        return state
    }

    // MARK: Durable writes

    /// A file replaced whole: a temporary file `<name>.tmp-<op id>`, flushed,
    /// renamed over the name, and the directory flushed. A directory that
    /// does not flush is an error of its own: the rename is in place and
    /// nothing says it lasts, so the attempt stops with its journal.
    private func replace(_ data: Data, _ name: String, op: String) throws {
        let temporary = url(name + KeyStoreName.temporaryInfix + op)
        do {
            try io.write(data, temporary)
            try io.flush(temporary)
            try io.rename(temporary, url(name))
        } catch {
            try? io.remove(temporary)
            throw error
        }
        try flushDirectory(after: name)
    }

    /// A file that appears whole under a name nothing holds, and is never
    /// overwritten: written under a temporary name and renamed exclusively.
    private func create(_ data: Data, _ name: String, op: String) throws {
        let temporary = url(name + KeyStoreName.temporaryInfix + op)
        do {
            try io.write(data, temporary)
            try io.flush(temporary)
            try io.renameExclusive(temporary, url(name))
        } catch {
            try? io.remove(temporary)
            if let posix = error as? POSIXError, posix.code == .EEXIST { throw KeyStoreError.exists(name) }
            throw error
        }
        try flushDirectory(after: name)
    }

    private func flushDirectory(after name: String) throws {
        do {
            try io.flush(directory)
        } catch {
            throw KeyStoreError.notDurable(name)
        }
    }

    private func removeIfPresent(_ target: URL) throws {
        do {
            try io.remove(target)
        } catch {
            if !InstanceFiles.isNoSuchFile(error) { throw error }
        }
    }

    /// A journal that recovery would not read, or that owns something it also
    /// refers to or retires, would have recovery delete a live object or leave
    /// the attempt's own: it is never published.
    func writeJournal(_ journal: KeyStoreJournal) throws {
        guard journal.isConsistent(bundleID: bundleID) else { throw KeyStoreError.damaged(KeyStoreName.journalFile) }
        try replace(journal.encoded(), KeyStoreName.journalFile, op: journal.id)
    }

    private func removeJournal() throws {
        try removeIfPresent(url(KeyStoreName.journalFile))
        try flushDirectory(after: KeyStoreName.journalFile)
    }

    // MARK: Names and keys

    private func randomHex(_ bytes: Int) -> String { KeyStoreHex.encode(entropy.bytes(bytes)) }

    /// A file name that nothing holds: not in `taken`, which is the folder's
    /// files and every name the generation refers to. A draw that is taken is
    /// drawn again, so the names a journal owns are never ones it refers to or
    /// retires. The chosen name joins `taken`.
    private func freshFileName(taken: inout Set<String>, _ name: (String) -> String) throws -> String {
        var last = ""
        for _ in 0..<16 {
            last = name(randomHex(4))
            if taken.insert(last).inserted { return last }
        }
        throw KeyStoreError.exists(last)
    }

    func publicKeyDigest(_ publicKey: Data) -> String {
        KeyStoreHex.encode(Data(SHA256.hash(data: publicKey)))
    }

    /// A role is present when the chip holds a key under its tag whose public
    /// key is the one the index recorded. Another key under the tag is absence.
    func present(_ role: KeyStoreIndex.Role?) throws -> Bool {
        guard let role else { return false }
        do {
            guard let publicKey = try chip.publicKey(tag: role.tag) else { return false }
            return publicKeyDigest(publicKey) == role.publicKeySHA256
        } catch ChipKeyError.absent {
            return false
        }
    }

    static func keyID(ofTag tag: String) -> String {
        String(tag.split(separator: ".").last ?? "")
    }

    // MARK: Which kind of lock

    func lockCase() throws -> KeyStoreLockCase {
        guard let reading = try readIndexReading() else {
            let names = try io.list(directory)
            return names.contains { KeyStoreName.identity(ofFileNamed: $0) != nil } ? .indexLost : .newStore
        }
        guard let index = reading.index, let entry = index.generations.first else {
            throw KeyStoreError.damaged(KeyStoreName.indexFile)
        }
        // The keys of another app are not in this app's chip, whatever the chip answers.
        guard case .own = reading else { return .needsCode(generation: entry.generation) }
        let here = try present(entry.seal) && present(entry.pin)
        return here ? .reuse(generation: entry.generation) : .needsCode(generation: entry.generation)
    }

    // MARK: Locking (tables L and RL)

    /// Turns locking on for the disk. The preconditions of the person's
    /// side (the release, the chip, a passcode, the guest stopped) are the
    /// caller's; the files' side is checked here, before anything is written.
    @discardableResult
    func lock(now: Date = Date()) throws -> KeyStoreOutcome {
        if try readJournal() != nil { throw KeyStoreError.journalPending }
        let record = try readRecord()
        guard record.keyStore == nil else { throw KeyStoreError.alreadyLocked }
        if let refusal = snapshots.createRefusal() { throw refusal }
        switch try lockCase() {
        case .indexLost: throw KeyStoreError.indexLost
        case .needsCode: throw KeyStoreError.needsCode
        case .newStore: return try lockNewStore(now: now)
        case .reuse(let generation): return try lockReused(generation: generation, now: now)
        }
    }

    private struct NewKey {
        var role: ChipRole
        var keyID: String
        var tag: String
    }

    private func lockNewStore(now: Date) throws -> KeyStoreOutcome {
        let op = randomHex(8)
        let store = KeyStoreName.newStoreID(entropy)
        guard let storeBytes = KeyStoreName.storeBytes(store), let tag = KeyStoreName.storeTagHex(store) else {
            throw KeyStoreError.damaged(store)
        }
        let generation = 1
        let keys = ChipRole.allCases.map { role -> NewKey in
            let keyID = randomHex(16)
            return NewKey(
                role: role, keyID: keyID,
                tag: KeyStoreName.chipTag(bundleID: bundleID, store: store, generation: generation, role: role, keyID: keyID)
            )
        }
        let sealedName = KeyStoreName.sealedFile(
            storeTag: tag, generation: generation, keyID: keys[0].keyID, fileID: randomHex(4))
        let codeName = KeyStoreName.codeFile(
            storeTag: tag, generation: generation, keyID: keys[2].keyID, fileID: randomHex(4))
        let recoveryName = KeyStoreName.recoveryFile(storeTag: tag, generation: generation)
        let snapshotID = SnapshotID()
        // E1: the journal names everything the attempt will make, before it makes any.
        let journal = KeyStoreJournal(
            op: .lock, id: op, store: store, generation: generation,
            owned: [.index, .snapshot(snapshotID.rawValue)] + keys.map { .chipKey($0.tag) }
                + [.file(sealedName), .file(codeName), .file(recoveryName)],
            snapshot: .init(id: snapshotID.rawValue, name: KeyStoreWords.snapshotBeforeLocking)
        )
        try writeJournal(journal)
        var master = Data()
        var code = Data()
        do {
            // E2: the index, with the generation handed out before any object of it exists.
            var index = KeyStoreIndex.born(store: store)
            try replace(index.encoded(), KeyStoreName.indexFile, op: op)
            // E3: the snapshot, by the journaled id.
            try snapshots.create(id: snapshotID, name: KeyStoreWords.snapshotBeforeLocking, now: now)
            // E4: the three chip keys.
            var publicKeys: [Data] = []
            for key in keys { publicKeys.append(try chip.makeKey(tag: key.tag, role: key.role)) }
            // E5: the master key, the code, the escrow key, and the three files, created exclusively.
            master = entropy.bytes(32)
            code = entropy.bytes(KeyStoreRecoveryFile.codeLength)
            guard let escrow = KeyStoreRecoveryFile.escrowPublicKey(
                code: code, store: storeBytes, generation: UInt32(generation))
            else { throw KeyStoreError.readBackFailed }
            let sealedBytes = try sealedOrCodeFile(
                .sealed, plaintext: master, storeBytes: storeBytes, generation: generation, keyID: keys[0].keyID,
                publicKey: publicKeys[0])
            let codeBytes = try sealedOrCodeFile(
                .code, plaintext: code, storeBytes: storeBytes, generation: generation, keyID: keys[2].keyID,
                publicKey: publicKeys[2])
            let recoveryBytes = try KeyStoreRecoveryFile.file(
                master: master, code: code, store: storeBytes, generation: UInt32(generation),
                nonce: entropy.bytes(KeyStoreRecoveryFile.nonceLength))
            try create(sealedBytes, sealedName, op: op)
            try create(codeBytes, codeName, op: op)
            try create(recoveryBytes, recoveryName, op: op)
            // E6: read back, before anything depends on the files.
            try verifySealed(sealedName, tag: keys[0].tag, master: master)
            guard let recovery = try read(recoveryName), KeyStoreRecoveryFile.open(file: recovery, code: code) == master,
                try read(codeName) == codeBytes
            else { throw KeyStoreError.readBackFailed }
            // E7: the index lists the generation.
            index.generations = [
                KeyStoreIndex.Generation(
                    generation: generation,
                    seal: .init(tag: keys[0].tag, publicKeySHA256: publicKeyDigest(publicKeys[0])),
                    pin: .init(tag: keys[1].tag, publicKeySHA256: publicKeyDigest(publicKeys[1])),
                    code: .init(tag: keys[2].tag, publicKeySHA256: publicKeyDigest(publicKeys[2])),
                    sealedFile: sealedName, codeFile: codeName, recoveryFile: recoveryName,
                    escrowPublicKey: KeyStoreHex.encode(escrow))
            ]
            try replace(index.encoded(), KeyStoreName.indexFile, op: op)
            // E8: the commit.
            try commitLock(store: store, generation: generation, op: op)
        } catch {
            rollBackAfter(error, journal)
            throw error
        }
        // E9: the journal goes; the code and the master key are not kept.
        master = Data()
        code = Data()
        return KeyStoreOutcome(
            store: store, generation: generation, snapshot: snapshotID, cleanupPending: (try? removeJournal()) == nil)
    }

    private func lockReused(generation: Int, now: Date) throws -> KeyStoreOutcome {
        guard let index = try readIndex(), let entry = index.entry(generation) else {
            throw KeyStoreError.damaged(KeyStoreName.indexFile)
        }
        let op = randomHex(8)
        let snapshotID = SnapshotID()
        // E1: the journal owns the snapshot only; the generation is a ref.
        let refs = [KeyStoreJournal.Object.index]
            + ChipRole.allCases.compactMap { entry.role($0).map { KeyStoreJournal.Object.chipKey($0.tag) } }
            + [entry.sealedFile, entry.codeFile, entry.recoveryFile].compactMap { $0.map { KeyStoreJournal.Object.file($0) } }
        let journal = KeyStoreJournal(
            op: .lock, id: op, store: index.store, generation: generation, owned: [.snapshot(snapshotID.rawValue)],
            refs: refs, snapshot: .init(id: snapshotID.rawValue, name: KeyStoreWords.snapshotBeforeLocking)
        )
        try writeJournal(journal)
        do {
            // E3: the snapshot, by id.
            try snapshots.create(id: snapshotID, name: KeyStoreWords.snapshotBeforeLocking, now: now)
            // E6: checks without writing. A `code` key that is absent is not a failure.
            guard let sealed = entry.sealedFile, let seal = entry.seal, try present(entry.pin),
                let recovery = try read(entry.recoveryFile),
                recovery.count == KeyStoreRecoveryFile.fileLength,
                let header = KeyFileHeader.identity(of: recovery), header.kind == .recovery,
                header.store == index.store, header.generation == generation
            else { throw KeyStoreError.readBackFailed }
            try verifySealed(sealed, tag: seal.tag, master: nil)
            // E8: the commit.
            try commitLock(store: index.store, generation: generation, op: op)
        } catch {
            rollBackAfter(error, journal)
            throw error
        }
        return KeyStoreOutcome(
            store: index.store, generation: generation, snapshot: snapshotID,
            cleanupPending: (try? removeJournal()) == nil)
    }

    /// E8: `instance.json` names the store and generation, as schema 3.
    private func commitLock(store: String, generation: Int, op: String) throws {
        var next = try readRecord()
        next.keyStore = InstanceState.KeyStoreRecord(store: store, generation: generation)
        try replace(InstanceFiles.encoded(next), InstanceFiles.stateFile, op: op)
    }

    // MARK: Files

    /// Header, then the ECIES of SHA-256(header) followed by `plaintext`.
    private func sealedOrCodeFile(
        _ kind: KeyFileKind, plaintext: Data, storeBytes: Data, generation: Int, keyID: String, publicKey: Data
    ) throws -> Data {
        guard let keyIDBytes = KeyStoreHex.decode(keyID) else { throw KeyStoreError.damaged(keyID) }
        let header = KeyFileHeader.sealedOrCode(
            kind, store: storeBytes, generation: UInt32(generation), keyID: keyIDBytes, publicKey: publicKey
        ).encoded()
        return try header + chip.encrypt(Data(SHA256.hash(data: header)) + plaintext, to: publicKey)
    }

    /// The sealed file opened through the `seal` key: its plaintext is the
    /// header's hash and the master key. `master` is nil where it is not known
    /// (a start, a reused generation): the file is then checked against itself.
    private func verifySealed(_ name: String, tag: String, master: Data?) throws {
        guard let data = try read(name), let header = KeyFileHeader.parse(data), header.kind == .sealed else {
            throw KeyStoreError.readBackFailed
        }
        // Whatever keeps the key from opening the file, the read-back has failed (T12): nothing is kept.
        let plaintext: Data
        do {
            plaintext = try chip.decrypt(Data(data.dropFirst(header.length)), tag: tag)
        } catch {
            throw KeyStoreError.readBackFailed
        }
        let digest = Data(SHA256.hash(data: data.prefix(header.length)))
        guard plaintext.count == 32 + 32, plaintext.prefix(32) == digest else { throw KeyStoreError.readBackFailed }
        if let master, plaintext.suffix(32) != master { throw KeyStoreError.readBackFailed }
    }

    // MARK: Re-seal (table K)

    /// Enters the recovery code: opens the recovery file, and replaces
    /// the roles this device lacks, so the master key opens here. Returns d for
    /// the re-key stream, which holds it in memory.
    func reseal(code: Data, options: KeyStoreResealOptions = KeyStoreResealOptions()) throws -> KeyStoreResealOutcome {
        do {
            return try resealOnce(code: code, options: options)
        } catch KeyStoreError.readBackFailed where options.repairSealedFile && !options.replaceSeal {
            // The repaired file did not open: the new file is gone and the old one stays;
            // the code entry runs again at once with `seal` replaced as well.
            var again = options
            again.repairSealedFile = false
            again.replaceSeal = true
            return try resealOnce(code: code, options: again)
        }
    }

    private func resealOnce(code: Data, options: KeyStoreResealOptions) throws -> KeyStoreResealOutcome {
        if try readJournal() != nil { throw KeyStoreError.journalPending }
        guard code.count == KeyStoreRecoveryFile.codeLength else { throw KeyStoreError.wrongCode }
        let reading = try readIndexReading()
        let index = reading?.index
        // The keys of an index that is another app's are not here, and none of
        // them is asked for or deleted (T8): every role of it is absent.
        let elsewhere: Bool
        if case .elsewhere? = reading { elsewhere = true } else { elsewhere = false }
        // K1: which recovery file the code opens. Nothing is written.
        var candidates: [String] = []
        // The disk's record says which store and generation apply: an unlocked one (a re-lock
        // on a device that does not hold the keys) says nothing, and a locked one is the only
        // disk this code entry can recover.
        let lockedBy = try readRecord().keyStore
        if let index {
            guard let entry = index.generations.first else { throw KeyStoreError.damaged(KeyStoreName.indexFile) }
            // T8b: a record that names another store or generation than the index has no recovery
            // file here: the code of that index recovers another copy, and nothing is changed.
            if let locked = lockedBy, locked.store != index.store || locked.generation != entry.generation {
                throw KeyStoreError.noRecoveryFile
            }
            candidates = [entry.recoveryFile]
        } else {
            // The index is missing: the record says which files apply.
            if let locked = lockedBy {
                // A locked record: only its own store and generation.
                if let tag = KeyStoreName.storeTagHex(locked.store) {
                    candidates = [KeyStoreName.recoveryFile(storeTag: tag, generation: locked.generation)]
                }
            } else {
                candidates = try io.list(directory).filter { KeyStoreName.identity(ofFileNamed: $0)?.kind == .recovery }.sorted()
            }
        }
        var opened: (name: String, header: KeyFileHeader, master: Data)?
        var anyFile = false
        for name in candidates {
            guard let file = try read(name) else { continue }
            anyFile = true
            if let master = KeyStoreRecoveryFile.open(file: file, code: code), let header = KeyFileHeader.parse(file) {
                // Whatever the name says, the file that opens has to be the record's own,
                // and the name has to say what the header does: the journal and the
                // index that follow are written from the one and read back by the other.
                if let locked = lockedBy,
                    KeyStoreName.storeID(header.store) != locked.store || Int(header.generation) != locked.generation {
                    continue
                }
                guard let headerStore = KeyStoreName.storeID(header.store),
                    let named = KeyStoreName.identity(ofFileNamed: name), named.storeTag == KeyStoreName.storeTagHex(headerStore), named.generation == Int(header.generation)
                else { continue }
                opened = (name, header, master)
                break
            }
        }
        guard let opened else { throw anyFile ? KeyStoreError.wrongCode : KeyStoreError.noRecoveryFile }
        guard let store = KeyStoreName.storeID(opened.header.store), let tag = KeyStoreName.storeTagHex(store) else {
            throw KeyStoreError.damaged(opened.name)
        }
        let generation = Int(opened.header.generation)
        guard let scalar = KeyStoreRecoveryFile.escrowScalar(code: code, store: opened.header.store, generation: opened.header.generation),
            let escrow = KeyStoreRecoveryFile.escrowPublicKey(code: code, store: opened.header.store, generation: opened.header.generation)
        else { throw KeyStoreError.wrongCode }
        let existing: KeyStoreIndex.Generation?
        if let index {
            guard index.store == store, var entry = index.entry(generation), entry.recoveryFile == opened.name,
                entry.escrowPublicKey == KeyStoreHex.encode(escrow)
            else { throw KeyStoreError.wrongCode }
            if elsewhere { for role in ChipRole.allCases { entry.set(role, nil) } }
            existing = entry
        } else {
            existing = nil
        }
        // Which roles are replaced (S4): only what is absent here, or asked for.
        var replaced: [ChipRole] = []
        var codeHere = false
        if existing == nil {
            replaced = [.seal, .pin] + (options.passcodeSet ? [.code] : [])
        } else {
            codeHere = try present(existing?.code)
            if try !present(existing?.seal) || options.replaceSeal { replaced.append(.seal) }
            if try !present(existing?.pin) { replaced.append(.pin) }
            if options.passcodeSet, !codeHere || options.codeFileUnreadable { replaced.append(.code) }
        }
        // T26: a device without a passcode makes no `code` key; the role needs repair when the
        // key is absent here or its file cannot be opened, and only a passcode makes it.
        let codeNeedsPasscode = !options.passcodeSet && (!codeHere || options.codeFileUnreadable)
        let repair = options.repairSealedFile && !replaced.contains(.seal) && existing?.seal != nil
        if replaced.isEmpty && !repair {
            return KeyStoreResealOutcome(
                store: store, generation: generation, replaced: [], repairedSealedFile: false, escrowScalar: scalar.scalar,
                codeNeedsPasscode: codeNeedsPasscode)
        }
        // K2: the journal.
        let op = randomHex(8)
        let base = existing ?? KeyStoreIndex.Generation(
            generation: generation, seal: nil, pin: nil, code: nil, sealedFile: nil, codeFile: nil,
            recoveryFile: opened.name, escrowPublicKey: KeyStoreHex.encode(escrow))
        var target = base
        var newKeys: [NewKey] = []
        for role in replaced {
            let keyID = randomHex(16)
            newKeys.append(NewKey(
                role: role, keyID: keyID,
                tag: KeyStoreName.chipTag(bundleID: bundleID, store: store, generation: generation, role: role, keyID: keyID)))
        }
        func newKey(_ role: ChipRole) -> NewKey? { newKeys.first { $0.role == role } }
        // The sealed file's key id is the id of the `seal` key it is for, kept or new.
        let sealKeyID = newKey(.seal)?.keyID ?? base.seal.map { Self.keyID(ofTag: $0.tag) }
        var newSealedName: String?
        var newCodeName: String?
        var taken = Set(try listedFolder())
        taken.formUnion([opened.name, base.sealedFile, base.codeFile, base.recoveryFile].compactMap { $0 })
        if replaced.contains(.seal) || repair, let sealKeyID {
            newSealedName = try freshFileName(taken: &taken) {
                KeyStoreName.sealedFile(storeTag: tag, generation: generation, keyID: sealKeyID, fileID: $0)
            }
        }
        if let codeKey = newKey(.code) {
            newCodeName = try freshFileName(taken: &taken) {
                KeyStoreName.codeFile(storeTag: tag, generation: generation, keyID: codeKey.keyID, fileID: $0)
            }
        }
        var retire: [KeyStoreJournal.Object] = []
        if newSealedName != nil, let old = base.sealedFile { retire.append(.file(old)) }
        if newCodeName != nil, let old = base.codeFile { retire.append(.file(old)) }
        for role in replaced { if let old = base.role(role) { retire.append(.chipKey(old.tag)) } }
        // The code file of keys that are elsewhere opens with none of ours: with no new
        // one it goes, and the index names none.
        let droppedCodeFile = elsewhere && newCodeName == nil ? base.codeFile : nil
        if let droppedCodeFile { retire.append(.file(droppedCodeFile)) }
        var refs: [KeyStoreJournal.Object] = [.file(opened.name)]
        for role in ChipRole.allCases where !replaced.contains(role) {
            if let kept = base.role(role) { refs.append(.chipKey(kept.tag)) }
        }
        if newSealedName == nil, let kept = base.sealedFile { refs.append(.file(kept)) }
        if newCodeName == nil, droppedCodeFile == nil, let kept = base.codeFile { refs.append(.file(kept)) }
        let owned: [KeyStoreJournal.Object] = (index == nil ? [.index] : []) + newKeys.map { .chipKey($0.tag) }
            + [newSealedName, newCodeName].compactMap { $0.map { .file($0) } }
        // The journal names the new tags and files; the commit test compares names, so
        // the public keys' digests are not in it.
        if let newSealedName { target.sealedFile = newSealedName }
        if let newCodeName { target.codeFile = newCodeName }
        if droppedCodeFile != nil { target.codeFile = nil }
        for key in newKeys { target.set(key.role, .init(tag: key.tag, publicKeySHA256: "")) }
        let journal = KeyStoreJournal(
            op: .reseal, id: op, store: store, generation: generation, owned: owned, refs: refs, retire: retire,
            target: target)
        try writeJournal(journal)
        do {
            if index == nil {
                // K2b: the index rebuilt from the recovery file; no role names yet.
                try replace(
                    KeyStoreIndex(store: store, nextGeneration: generation + 1, generations: [base]).encoded(),
                    KeyStoreName.indexFile, op: op)
            }
            // K3: the new chip keys; their public keys complete the target.
            var made: [ChipRole: Data] = [:]
            for key in newKeys {
                let publicKey = try chip.makeKey(tag: key.tag, role: key.role)
                made[key.role] = publicKey
                target.set(key.role, .init(tag: key.tag, publicKeySHA256: publicKeyDigest(publicKey)))
            }
            // K4: the new files, exclusively; read back before the commit.
            guard let storeBytes = KeyStoreName.storeBytes(store) else { throw KeyStoreError.damaged(store) }
            if let newSealedName, let sealKeyID {
                guard let sealTag = target.seal?.tag else { throw KeyStoreError.readBackFailed }
                guard let publicKey = try made[.seal] ?? chip.publicKey(tag: sealTag) else {
                    throw KeyStoreError.readBackFailed
                }
                try create(
                    sealedOrCodeFile(
                        .sealed, plaintext: opened.master, storeBytes: storeBytes, generation: generation,
                        keyID: sealKeyID, publicKey: publicKey),
                    newSealedName, op: op)
                try verifySealed(newSealedName, tag: sealTag, master: opened.master)
            }
            if let newCodeName, let codeKey = newKey(.code), let publicKey = made[.code] {
                let bytes = try sealedOrCodeFile(
                    .code, plaintext: code, storeBytes: storeBytes, generation: generation, keyID: codeKey.keyID,
                    publicKey: publicKey)
                try create(bytes, newCodeName, op: op)
                guard try read(newCodeName) == bytes else { throw KeyStoreError.readBackFailed }
            }
            // K5: the commit: the index's generation names the new tags and files.
            var next = index ?? KeyStoreIndex(store: store, nextGeneration: generation + 1, generations: [base])
            // An index of this app names none of another's keys: the other generations'
            // are dropped, their files stay.
            if elsewhere {
                for at in next.generations.indices { for role in ChipRole.allCases { next.generations[at].set(role, nil) } }
            }
            if let at = next.generations.firstIndex(where: { $0.generation == generation }) {
                next.generations[at] = target
            } else {
                next.generations.append(target)
            }
            try replace(next.encoded(), KeyStoreName.indexFile, op: op)
        } catch {
            rollBackAfter(error, journal)
            throw error
        }
        // K6, K7: the retired objects, then the journal.
        let pending = (try? rollForward(journal, commitIsDurable: true)) == nil
        return KeyStoreResealOutcome(
            store: store, generation: generation, replaced: replaced, repairedSealedFile: repair,
            escrowScalar: scalar.scalar, cleanupPending: pending, codeNeedsPasscode: codeNeedsPasscode)
    }

    // MARK: Erase (table X)

    /// Erase: the journal, the folder's files, the chip's keys of the
    /// store, the journal's deletion. It never rolls back: a kill, or an error,
    /// leaves the journal and the next launch goes on.
    ///
    /// The journal is read first: an erase journal that is pending is resumed,
    /// not replaced, as it holds the inventory, and nothing else is read for it.
    /// Everything else that names a store is read before a journal is written,
    /// and only absence reads as nothing: a read or a listing that fails stops
    /// the erase while it has changed nothing, since an inventory that is short
    /// leaves keys behind that nothing names any more.
    func erase() throws {
        var stores = Set<String>()
        var unrecognized = false
        if let data = try read(KeyStoreName.journalFile) {
            if let journal = KeyStoreJournal.decode(data, bundleID: bundleID) {
                if journal.op == .erase { return try finishErase(journal, resumed: true) }
                if let store = journal.store { stores.insert(store) }
                stores.formUnion(journal.stores)
            } else {
                unrecognized = true
            }
        }
        if let index = try readLeniently(KeyStoreName.indexFile, as: { KeyStoreIndex.decode($0, bundleID: bundleID) }) {
            stores.insert(index.store)
        }
        if let data = try files.readStateData(), let locked = (try? JSONDecoder().decode(InstanceState.self, from: data))?.keyStore {
            stores.insert(locked.store)
        }
        // A lost index leaves the stores' ids in the headers of their files.
        for name in try listedFolder() where KeyStoreName.identity(ofFileNamed: name) != nil {
            if let data = try readHeader(name), let identity = KeyFileHeader.identity(of: data) { stores.insert(identity.store) }
        }
        // A journal this build cannot read may hold an inventory this one lacks,
        // since the files that name a store are gone once an erase has begun. It
        // is replaced only where the chip holds no key of a store that is not
        // in this one; otherwise it stays, and nothing is changed.
        if unrecognized, try !inventoryCoversTheChip(stores) { throw KeyStoreError.journalUnreadable }
        let journal = KeyStoreJournal(
            op: .erase, id: randomHex(8), store: nil, generation: 0, stores: stores.sorted())
        try writeJournal(journal)
        try finishErase(journal, resumed: false)
    }

    /// Whether every key this app's key store keeps in the chip is of a store in
    /// `stores`: the one proof that an inventory made from what is left is whole.
    private func inventoryCoversTheChip(_ stores: Set<String>) throws -> Bool {
        let prefix = KeyStoreName.chipPrefix(bundleID: bundleID)
        for tag in try chip.tags(withPrefix: prefix) where tag.hasPrefix(prefix) {
            let rest = tag.dropFirst(prefix.count)
            let store = String(rest.prefix(36))
            guard KeyStoreName.isStoreID(store), rest.dropFirst(36).first == "." else { continue }
            if !stores.contains(store) { return false }
        }
        return true
    }

    /// A file's content as `decode` reads it: nil when the file is not there or
    /// holds nothing `decode` accepts (it names no store), and an error when it
    /// cannot be read.
    private func readLeniently<T>(_ name: String, as decode: (Data) -> T?) throws -> T? {
        try read(name).flatMap(decode)
    }

    /// The folder's entries; a folder that is not there has none, and any other
    /// failure is thrown.
    private func listedFolder() throws -> [String] {
        do {
            return try io.list(directory)
        } catch where InstanceFiles.isNoSuchFile(error) {
            return []
        }
    }

    /// A journal that was there before this run may have been put in place by a
    /// write whose directory flush failed: it is flushed before anything it
    /// names is deleted, and a flush that fails again leaves the journal and
    /// every key alone.
    private func finishErase(_ journal: KeyStoreJournal, resumed: Bool) throws {
        if resumed { try flushDirectory(after: KeyStoreName.journalFile) }
        // X2: every file but the journal; deleting is idempotent.
        try files.removeAll(keepingKeyStoreJournal: true)
        // X3: every chip key of each store, whatever its generation or role.
        for store in journal.stores {
            let prefix = KeyStoreName.chipPrefix(bundleID: bundleID, store: store)
            for tag in try chip.tags(withPrefix: prefix) where tag.hasPrefix(prefix) { try chip.deleteKey(tag: tag) }
        }
        // X4.
        try removeJournal()
    }

    // MARK: Launch recovery

    /// Finishes or rolls back the journal a kill left, before any start, Set Up
    /// or snapshot work. An error leaves the journal for the next launch. A
    /// folder that is not there is a first run, and nothing is pending.
    @discardableResult
    func recover() throws -> KeyStoreRecoveryReport {
        for name in try listedFolder() where KeyStoreName.isTemporary(name) { try removeIfPresent(url(name)) }
        guard let journal = try readJournal() else { return KeyStoreRecoveryReport(outcome: .nothing) }
        return try finish(journal)
    }

    private func finish(_ journal: KeyStoreJournal) throws -> KeyStoreRecoveryReport {
        if journal.op == .erase {
            try finishErase(journal, resumed: true)
            return KeyStoreRecoveryReport(outcome: .erased)
        }
        if try committed(journal) {
            try rollForward(journal)
            return KeyStoreRecoveryReport(outcome: .rolledForward)
        }
        return KeyStoreRecoveryReport(outcome: .rolledBack, left: try rollBack(journal))
    }

    /// The commit test of each operation.
    private func committed(_ journal: KeyStoreJournal) throws -> Bool {
        switch journal.op {
        case .lock:
            guard let locked = try files.readState()?.keyStore else { return false }
            return locked.store == journal.store && locked.generation == journal.generation
        case .reseal:
            // An index that is still another app's has not taken the attempt.
            guard case .own(let index)? = try readIndexReading(), let entry = index.entry(journal.generation) else {
                return false
            }
            return journal.target.map { entry.hasNames(of: $0) } ?? false
        case .erase:
            return true
        }
    }

    /// The commit holds: the retired objects go, then the journal. A commit that
    /// a launch finds in place may be one whose directory flush failed, and what
    /// it retires would be lost with it: unless the caller has just flushed it,
    /// the directory is flushed first, and a flush that fails again leaves the
    /// journal and every object alone.
    private func rollForward(_ journal: KeyStoreJournal, commitIsDurable: Bool = false) throws {
        if !commitIsDurable {
            try flushDirectory(after: journal.op == .reseal ? KeyStoreName.indexFile : InstanceFiles.stateFile)
        }
        for object in journal.retire {
            switch object.kind {
            case .file: try removeIfPresent(url(object.name))
            case .chipKey: try chip.deleteKey(tag: object.name)
            case .index, .snapshot: break
            }
        }
        try removeJournal()
    }

    /// The commit does not hold: the owned objects that exist go, newest first,
    /// each a file only when its header names this journal's store and
    /// generation; the journal goes last. Returns the names left in place.
    private func rollBack(_ journal: KeyStoreJournal) throws -> [String] {
        var left: [String] = []
        for object in journal.owned.reversed() {
            switch object.kind {
            case .file:
                guard let data = try readHeader(object.name) else { continue }
                guard let identity = KeyFileHeader.identity(of: data) else { throw KeyStoreError.damaged(object.name) }
                if identity.store == journal.store, identity.generation == journal.generation {
                    try removeIfPresent(url(object.name))
                } else {
                    left.append(object.name)
                }
            case .index:
                guard let data = try read(object.name) else { continue }
                guard let index = KeyStoreIndex.decode(data, bundleID: bundleID) else { throw KeyStoreError.damaged(object.name) }
                if index.store == journal.store { try removeIfPresent(url(object.name)) } else { left.append(object.name) }
            case .chipKey:
                try chip.deleteKey(tag: object.name)
            case .snapshot:
                guard let id = SnapshotID(object.name) else { throw KeyStoreError.damaged(object.name) }
                try snapshots.discard(id)
            }
        }
        try removeJournal()
        return left
    }

    /// After a step of an operation failed: what the next launch would do, now.
    /// An error of its own leaves the journal, which the next launch finishes.
    /// A step that is in place and not known to last is not finished either
    /// way: the journal stays, and the next launch decides.
    private func rollBackAfter(_ failure: Error, _ journal: KeyStoreJournal) {
        if case KeyStoreError.notDurable = failure { return }
        _ = try? finish(journal)
    }
}

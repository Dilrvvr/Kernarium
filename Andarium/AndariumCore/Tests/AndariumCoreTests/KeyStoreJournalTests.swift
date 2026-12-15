// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Darwin
import Foundation
import Testing
@testable import AndariumCore

// MARK: What a locked disk consists of, read the way a test reads it

private func readIndex(_ directory: URL, bundleID: String = KeyStoreWorld.bundleID) -> KeyStoreIndex? {
    (try? Data(contentsOf: directory.appendingPathComponent(KeyStoreName.indexFile)))
        .flatMap { KeyStoreIndex.decode($0, bundleID: bundleID) }
}

private func readRecord(_ directory: URL) throws -> InstanceState? {
    try InstanceFiles(directory: directory).readState()
}

private func names(_ directory: URL) -> [String] {
    ((try? FileManager.default.contentsOfDirectory(atPath: directory.path)) ?? []).sorted()
}

/// The recovery code, opened through the `code` key the way a view would.
private func recoveryCode(_ directory: URL, _ chip: SoftChipKeys, bundleID: String = KeyStoreWorld.bundleID) throws -> Data {
    let index = try #require(readIndex(directory, bundleID: bundleID))
    let entry = try #require(index.generations.first)
    let file = try Data(contentsOf: directory.appendingPathComponent(try #require(entry.codeFile)))
    let header = try #require(KeyFileHeader.parse(file))
    let plain = try chip.decryptAfterOwnerCheck(Data(file.dropFirst(header.length)), tag: try #require(entry.code).tag)
    #expect(plain.prefix(32) == Data(SHA256.hash(data: file.prefix(header.length))))
    return Data(plain.suffix(KeyStoreRecoveryFile.codeLength))
}

/// The master key, opened through the `seal` key the way a start does.
private func masterKey(_ directory: URL, _ chip: SoftChipKeys, bundleID: String = KeyStoreWorld.bundleID) throws -> Data {
    let index = try #require(readIndex(directory, bundleID: bundleID))
    let entry = try #require(index.generations.first)
    let file = try Data(contentsOf: directory.appendingPathComponent(try #require(entry.sealedFile)))
    let header = try #require(KeyFileHeader.parse(file))
    let plain = try chip.decrypt(Data(file.dropFirst(header.length)), tag: try #require(entry.seal).tag)
    #expect(plain.prefix(32) == Data(SHA256.hash(data: file.prefix(header.length))))
    return Data(plain.suffix(32))
}

private func snapshotNames(_ directory: URL) -> [String] {
    let root = directory.appendingPathComponent("Snapshots")
    return names(root).compactMap { entry in
        (try? Data(contentsOf: root.appendingPathComponent(entry).appendingPathComponent("snapshot.json")))
            .flatMap { try? JSONDecoder().decode(SnapshotRecord.self, from: $0) }?.name
    }
}

/// Everything that has to hold of a locked disk whose journal is settled: the
/// record names the store, the index names files and keys that exist and
/// agree, the master key opens through `seal`, and the recovery file and the
/// code file hold the same code and key. Returns the master key and the code.
@discardableResult
private func expectLocked(
    _ directory: URL, _ chip: SoftChipKeys, snapshots: Int = 1, sourceLocation: SourceLocation = #_sourceLocation
) throws -> (master: Data, code: Data) {
    let raw = try JSONSerialization.jsonObject(
        with: Data(contentsOf: directory.appendingPathComponent(InstanceFiles.stateFile))) as? [String: Any]
    #expect(raw?["schema"] as? Int == 3, sourceLocation: sourceLocation)
    let locked = try #require(try readRecord(directory)?.keyStore, sourceLocation: sourceLocation)
    #expect(locked.level == 1 && locked.phase == .committed, sourceLocation: sourceLocation)
    let index = try #require(readIndex(directory), sourceLocation: sourceLocation)
    #expect(index.store == locked.store, sourceLocation: sourceLocation)
    let entry = try #require(index.entry(locked.generation), sourceLocation: sourceLocation)
    for role in ChipRole.allCases {
        let ref = try #require(entry.role(role), sourceLocation: sourceLocation)
        let publicKey = try #require(try chip.publicKey(tag: ref.tag), sourceLocation: sourceLocation)
        #expect(KeyStoreHex.encode(Data(SHA256.hash(data: publicKey))) == ref.publicKeySHA256, sourceLocation: sourceLocation)
    }
    for (name, kind) in [(entry.sealedFile, KeyFileKind.sealed), (entry.codeFile, .code), (entry.recoveryFile, .recovery)] {
        let file = try Data(contentsOf: directory.appendingPathComponent(try #require(name, sourceLocation: sourceLocation)))
        let identity = try #require(KeyFileHeader.identity(of: file), sourceLocation: sourceLocation)
        #expect(identity == KeyFileHeader.Identity(kind: kind, store: locked.store, generation: locked.generation), sourceLocation: sourceLocation)
        #expect(KeyStoreName.identity(ofFileNamed: try #require(name))?.kind == kind, sourceLocation: sourceLocation)
    }
    let master = try masterKey(directory, chip)
    let code = try recoveryCode(directory, chip)
    let recovery = try Data(contentsOf: directory.appendingPathComponent(entry.recoveryFile))
    #expect(KeyStoreRecoveryFile.open(file: recovery, code: code) == master, sourceLocation: sourceLocation)
    let storeBytes = try #require(KeyStoreName.storeBytes(locked.store))
    #expect(
        KeyStoreRecoveryFile.escrowPublicKey(code: code, store: storeBytes, generation: UInt32(locked.generation))
            == KeyStoreHex.decode(entry.escrowPublicKey), sourceLocation: sourceLocation)
    let listing = names(directory)
    #expect(!listing.contains(KeyStoreName.journalFile), sourceLocation: sourceLocation)
    #expect(!listing.contains { KeyStoreName.isTemporary($0) }, sourceLocation: sourceLocation)
    #expect(snapshotNames(directory).filter { $0 == KeyStoreWords.snapshotBeforeLocking }.count == snapshots, sourceLocation: sourceLocation)
    return (master, code)
}

/// A world with a stopped guest, locked once.
private func lockedWorld(seed: UInt8 = 1) async throws -> (world: KeyStoreWorld, outcome: KeyStoreOutcome) {
    let world = try await KeyStoreWorld.make(seed: seed)
    let outcome = try world.store.lock()
    return (world, outcome)
}

/// Runs `run` once with every call numbered and captured, then for each state
/// before a call, and the state after the last, restores a world in that state,
/// runs launch recovery, and checks the answer: the old state, byte for byte,
/// when the commit had not happened, or `committed` when it had. Recovery
/// runs twice: the second is a no-op. Returns each row's outcome.
@discardableResult
private func exerciseEveryKill(
    in world: KeyStoreWorld, old: KeyStoreSnapshotState,
    isCommit: (KeyStoreKills.Call) -> Bool, row: ([KeyStoreKills.Call]) -> String,
    committed check: (URL, SoftChipKeys) throws -> Void, run: (GuestKeyStore) throws -> Void,
    sourceLocation: SourceLocation = #_sourceLocation
) throws -> [String: Bool] {
    try run(world.store)
    world.kills.captureNow()
    let calls = world.kills.calls
    let captures = world.kills.captures
    guard let commit = calls.lastIndex(where: { isCommit($0) }) else {
        Issue.record("no commit call was made", sourceLocation: sourceLocation)
        return [:]
    }
    var rows: [String: Bool] = [:]
    for (index, capture) in captures.enumerated() {
        let restored = try world.crashed(at: capture, name: "\(index)")
        let report = try restored.store.recover()
        let label = row(Array(calls.prefix(index)))
        let done = index > commit
        if let before = rows[label], before != done {
            Issue.record("row \(label) is both old and committed", sourceLocation: sourceLocation)
        }
        rows[label] = done
        if done {
            try check(restored.directory, restored.chip)
        } else {
            let state = KeyStoreSnapshotState(directory: restored.directory, chip: restored.chip)
            #expect(
                state == old,
                "\(label) after call \(index): \(GuestDirectory.difference(state.files, old.files)) \(state.chip == old.chip ? "" : "keys differ")",
                sourceLocation: sourceLocation)
        }
        #expect(report.left.isEmpty, sourceLocation: sourceLocation)
        let again = try restored.store.recover()
        #expect(again.outcome == .nothing, sourceLocation: sourceLocation)
        try? FileManager.default.removeItem(at: restored.directory)
    }
    return rows
}

private func isRename(_ call: KeyStoreKills.Call, to name: String) -> Bool {
    call.name == "rename" && call.path.hasSuffix("/" + name)
}

/// The row of table L a kill after these calls lands in.
private func lockRow(_ done: [KeyStoreKills.Call]) -> String {
    var row = "L0"
    var keys = 0
    var files = 0
    var indexWrites = 0
    for call in done {
        if isRename(call, to: KeyStoreName.journalFile) {
            row = "L1"
        } else if isRename(call, to: KeyStoreName.indexFile) {
            indexWrites += 1
            row = indexWrites == 1 ? "L2" : "L7"
        } else if call.name == "rename", call.path.contains("/Snapshots/"), !call.path.contains(".new-") {
            row = "L3"
        } else if call.name == "makeKey" {
            keys += 1
            row = keys == 3 ? "L4" : "L4a"
        } else if call.name == "renameExclusive" {
            files += 1
            row = files == 3 ? "L5" : "L5a"
        } else if isRename(call, to: InstanceFiles.stateFile) {
            row = "L8"
        } else if call.name == "remove", call.path.hasSuffix("/" + KeyStoreName.journalFile) {
            row = "L9"
        }
    }
    return row
}

@Suite struct KeyStoreLockTests {
    @Test func aNewStoreLocksTheDiskAndLeavesNoJournal() async throws {
        let (world, outcome) = try await lockedWorld()
        defer { world.cleanUp() }
        let (master, code) = try expectLocked(world.directory, world.chip)
        #expect(master.count == 32 && code.count == 15)
        let record = try #require(try readRecord(world.directory))
        #expect(record.keyStore?.store == outcome.store && record.keyStore?.generation == 1)
        #expect(world.chip.tags.count == 3)
        #expect(world.chip.tags.allSatisfy { $0.hasPrefix("\(KeyStoreWorld.bundleID).keystore.\(outcome.store).g1.") })
        let index = try #require(readIndex(world.directory))
        #expect(index.nextGeneration == 2 && index.generations.count == 1)
        // Every key file's name carries the store tag, and only the files it names exist.
        let tag = try #require(KeyStoreName.storeTagHex(outcome.store))
        let keyFiles = names(world.directory).filter { $0.hasPrefix("keystore-") }
        #expect(keyFiles.count == 3 && keyFiles.allSatisfy { $0.hasPrefix("keystore-\(tag)-g1") })
        #expect(!outcome.cleanupPending)
    }

    @Test func theSnapshotBeforeLockingRestoresAsUnlocked() async throws {
        let (world, outcome) = try await lockedWorld()
        defer { world.cleanUp() }
        let id = try #require(outcome.snapshot)
        let entry = try #require(SnapshotStore(locations: world.locations, release: world.fixture.storage.release).entry(id))
        #expect(entry.isComplete && entry.record?.name == KeyStoreWords.snapshotBeforeLocking)
        #expect(entry.state?.keyStore == nil)
        let raw = try #require(entry.instanceBytes)
        let schema = (try JSONSerialization.jsonObject(with: raw) as? [String: Any])?["schema"] as? Int
        #expect(schema == 1)
    }

    @Test func aSnapshotOfALockedDiskKeepsTheLockInItsCopyOfTheRecord() async throws {
        let (world, outcome) = try await lockedWorld()
        defer { world.cleanUp() }
        let store = SnapshotStore(locations: world.locations, release: world.fixture.storage.release)
        let id = try store.create(name: "Locked")
        let entry = try #require(store.entry(id))
        #expect(entry.state?.keyStore == .init(store: outcome.store, generation: 1))
        let schema = (try JSONSerialization.jsonObject(with: try #require(entry.instanceBytes)) as? [String: Any])?["schema"] as? Int
        #expect(schema == 3)
    }

    /// SU10 with a real lock: the start of a guest whose data disk was lost replaces the
    /// record and leaves the store's files, its index and the snapshots as they were.
    @Test func aStartWhoseDiskIsGoneLeavesARealStoresFilesAndSnapshotsAlone() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        func kept() throws -> [String: Data] {
            var result: [String: Data] = [:]
            let manager = FileManager.default
            for name in names(world.directory) where name.hasPrefix("keystore") {
                result[name] = try Data(contentsOf: world.directory.appendingPathComponent(name))
            }
            let root = world.directory.appendingPathComponent("Snapshots")
            for entry in names(root) {
                for file in (try? manager.contentsOfDirectory(atPath: root.appendingPathComponent(entry).path)) ?? []
                where file == "snapshot.json" || file == "instance.json" {
                    result["Snapshots/\(entry)/\(file)"] = try Data(contentsOf: root.appendingPathComponent("\(entry)/\(file)"))
                }
            }
            return result
        }
        let before = try kept()
        #expect(before.count >= 6)
        try FileManager.default.removeItem(at: world.fixture.data)
        try await world.fixture.storage.prepareStart(world.fixture.guest)
        #expect(try kept() == before)
        // The record is a new, unlocked one: the lock went with the disk it described.
        #expect(try readRecord(world.directory)?.keyStore == nil)
        // The files and the keys are still a store a later lock finds again (K1).
        #expect(try world.store.lockCase() == .reuse(generation: 1))
    }

    @Test func everyKillOfANewStoreLockLeavesTheOldDiskOrTheCommittedOne() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let rows = try exerciseEveryKill(
            in: world, old: old, isCommit: { isRename($0, to: InstanceFiles.stateFile) }, row: lockRow,
            committed: { directory, chip in try expectLocked(directory, chip) }, run: { try $0.lock() })
        // L1-L9 and the two rows between writes (L4a between keys, L5a between files): old before E8.
        for label in ["L0", "L1", "L2", "L3", "L4a", "L4", "L5a", "L5", "L7"] { #expect(rows[label] == false, "\(label)") }
        for label in ["L8", "L9"] { #expect(rows[label] == true, "\(label)") }
    }

    @Test func aKillDuringTheSnapshotsCloneRollsBackThePartialClone() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        try world.store.lock()
        world.kills.captureNow()
        let calls = world.kills.calls
        let clone = try #require(calls.firstIndex { $0.name == "clone" })
        let restored = try world.crashed(at: world.kills.captures[clone], name: "L3a")
        // The clone began: a partial data disk sits in the staging directory.
        let staging = try #require(
            names(restored.directory.appendingPathComponent("Snapshots")).first { $0.hasPrefix(".new-") })
        try Data(count: 1 << 20).write(
            to: restored.directory.appendingPathComponent("Snapshots/\(staging)/data.img"))
        try restored.store.recover()
        #expect(KeyStoreSnapshotState(directory: restored.directory, chip: restored.chip) == old)
        #expect(GuestDirectory.leftovers(restored.directory).isEmpty)
    }

    @Test func aFailureAtAnyCallEndsOldOrCommittedAndLaunchRecoveryAgrees() async throws {
        // How many counted calls a lock makes.
        let count: Int
        do {
            let probe = try await KeyStoreWorld.make()
            defer { probe.cleanUp() }
            try probe.store.lock()
            count = probe.kills.calls.count
        }
        for call in 1...count {
            let world = try await KeyStoreWorld.make()
            defer { world.cleanUp() }
            let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
            world.kills.fail(call: call, with: POSIXError(.ENOSPC))
            let result = Result { try world.store.lock() }
            // After a commit a failed clean-up is not the lock's failure.
            try world.plainStore().recover()
            if case .success = result {
                try expectLocked(world.directory, world.chip)
            } else if (try readRecord(world.directory))?.keyStore != nil {
                try expectLocked(world.directory, world.chip)
            } else {
                #expect(
                    KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old, "failure at call \(call)")
            }
        }
    }

    @Test func aChipKeyErrorAtReadBackRollsBackAtOnce() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        world.chip.fail("decrypt", with: ChipKeyError.failed(-25293))
        #expect(throws: KeyStoreError.readBackFailed) { try world.store.lock() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
    }

    @Test func aKeyThatOpensTheSealedFileToAnotherMasterKeyIsNotTrusted() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        world.chip.corruptDecrypts()
        #expect(throws: KeyStoreError.readBackFailed) { try world.store.lock() }
        world.chip.corruptDecrypts(false)
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func aFileThatDoesNotReadBackAsMadeRollsBackAtOnce() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        // The volume gives back a different recovery file than the one written.
        let plain = world.kills.operations
        var io = plain
        io.read = { url, count in
            let data = try plain.read(url, count)
            // The read-back reads the whole file; a rollback reads only the start of it.
            let whole = count > KeyFileHeader.prefixLength
            return whole && url.lastPathComponent.hasSuffix(".recovery") ? Data(data.dropLast()) + Data([data.last! ^ 1]) : data
        }
        var store = world.store
        store.io = io
        #expect(throws: KeyStoreError.readBackFailed) { try store.lock() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func anExistingFileAtANewNameIsNeverOverwrittenAndTheLockEndsOld() async throws {
        // A first world shows which names a lock will draw; the second finds one taken.
        let probe = try await KeyStoreWorld.make()
        defer { probe.cleanUp() }
        try probe.store.lock()
        let taken = try #require(names(probe.directory).first { $0.hasSuffix(".sealed") })
        let storeID = try #require(readIndex(probe.directory)?.store)

        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        // Another store's file under that very name, with a header that says so.
        let other = try KeyStoreRecoveryFile.file(
            master: Data(count: 32), code: Data(count: 15), store: Data(repeating: 7, count: 16), generation: 1,
            nonce: Data(count: 12))
        try other.write(to: world.directory.appendingPathComponent(taken))
        // With a key file of another store present and no index, the lock is refused (T22d).
        #expect(throws: KeyStoreError.indexLost) { try world.store.lock() }
        #expect(try Data(contentsOf: world.directory.appendingPathComponent(taken)) == other)
        _ = storeID
    }

    @Test func aCollisionInTheExclusiveCreateAbortsAndLeavesTheFileAlone() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        world.kills.fail(when: { $0.name == "renameExclusive" && $0.path.hasSuffix(".code") }, with: POSIXError(.EEXIST))
        #expect(throws: KeyStoreError.self) { try world.store.lock() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func theLiveExclusiveRenameRefusesAnExistingNameAndKeepsBothFiles() throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent("excl-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let a = directory.appendingPathComponent("a")
        let b = directory.appendingPathComponent("b")
        try Data("new".utf8).write(to: a)
        try Data("old".utf8).write(to: b)
        #expect(throws: POSIXError.self) { try SnapshotFileOperations.live.renameExclusive(a, b) }
        #expect(try Data(contentsOf: a) == Data("new".utf8) && Data(contentsOf: b) == Data("old".utf8))
        let c = directory.appendingPathComponent("c")
        try SnapshotFileOperations.live.renameExclusive(a, c)
        #expect(try Data(contentsOf: c) == Data("new".utf8) && !FileManager.default.fileExists(atPath: a.path))
    }

    @Test func aLockIsRefusedWhileAJournalIsPendingAndOnALockedDisk() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        #expect(throws: KeyStoreError.alreadyLocked) { try world.store.lock() }
        try Data("{}".utf8).write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        #expect(throws: KeyStoreError.journalUnreadable) { try world.store.lock() }
    }

    @Test func twoStoresFilesCoexistByTheirNames() async throws {
        let (world, first) = try await lockedWorld(seed: 1)
        defer { world.cleanUp() }
        let before = names(world.directory).filter { $0.hasPrefix("keystore-") }
        // A second store's files, as if its snapshots were restored beside this one.
        let other = try await lockedWorld(seed: 2)
        defer { other.world.cleanUp() }
        #expect(other.outcome.store != first.store)
        let theirs = names(other.world.directory).filter { $0.hasPrefix("keystore-") }
        #expect(Set(before).isDisjoint(with: theirs))
        #expect(Set(before.compactMap { KeyStoreName.identity(ofFileNamed: $0)?.storeTag }).count == 1)
    }
}

// MARK: Table RL

@Suite struct KeyStoreRelockTests {
    /// The disk after "Go Back": unlocked, with the store's files and keys still here.
    private func goneBack() async throws -> (world: KeyStoreWorld, store: String) {
        let (world, outcome) = try await lockedWorld()
        var record = try #require(try readRecord(world.directory))
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        return (world, outcome.store)
    }

    @Test func aStoreWhoseKeysAreHereIsReusedWithoutANewGenerationOrCode() async throws {
        let (world, store) = try await goneBack()
        defer { world.cleanUp() }
        let master = try masterKey(world.directory, world.chip)
        let code = try recoveryCode(world.directory, world.chip)
        let indexBefore = try Data(contentsOf: world.directory.appendingPathComponent(KeyStoreName.indexFile))
        #expect(try world.store.lockCase() == .reuse(generation: 1))
        let outcome = try world.store.lock()
        #expect(outcome.store == store && outcome.generation == 1)
        let reused = try expectLocked(world.directory, world.chip, snapshots: 2)
        #expect(reused.master == master && reused.code == code)
        #expect(try Data(contentsOf: world.directory.appendingPathComponent(KeyStoreName.indexFile)) == indexBefore)
        #expect(world.chip.tags.count == 3)
    }

    @Test func everyKillOfAReLockLeavesTheOldDiskWithTheGenerationUntouchedOrTheCommittedOne() async throws {
        let (world, _) = try await goneBack()
        defer { world.cleanUp() }
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let rows = try exerciseEveryKill(
            in: world, old: old, isCommit: { isRename($0, to: InstanceFiles.stateFile) },
            row: { done in
                var row = "RL0"
                for call in done {
                    if isRename(call, to: KeyStoreName.journalFile) { row = "RL1" }
                    else if call.name == "rename", call.path.contains("/Snapshots/"), !call.path.contains(".new-") { row = "RL2" }
                    else if isRename(call, to: InstanceFiles.stateFile) { row = "RL4" }
                    else if call.name == "remove", call.path.hasSuffix("/" + KeyStoreName.journalFile) { row = "RL5" }
                }
                return row
            },
            committed: { directory, chip in try expectLocked(directory, chip, snapshots: 2) },
            run: { try $0.lock() })
        for label in ["RL0", "RL1", "RL2"] { #expect(rows[label] == false, "\(label)") }
        for label in ["RL4", "RL5"] { #expect(rows[label] == true, "\(label)") }
    }

    @Test func aRollbackDeletesTheSnapshotByIdAndLeavesAnotherOfTheSameName() async throws {
        let (world, _) = try await goneBack()
        defer { world.cleanUp() }
        world.kills.reset()
        try world.store.lock()
        world.kills.captureNow()
        let calls = world.kills.calls
        // Just after the snapshot's rename into place, before the commit.
        let renamed = try #require(calls.firstIndex { $0.name == "rename" && $0.path.contains("/Snapshots/") && !$0.path.contains(".new-") })
        let restored = try world.crashed(at: world.kills.captures[renamed + 1], name: "byid")
        let root = restored.directory.appendingPathComponent("Snapshots")
        let ids = names(root).filter { !$0.hasPrefix(".") }
        #expect(ids.count == 2)
        // The person renamed the new one before the next launch; the older keeps the name.
        let journal = try #require(try restored.store.readJournal())
        let plan = try #require(journal.snapshot)
        let mine = try #require(SnapshotID(plan.id))
        try SnapshotStore(locations: GuestLocations(directory: restored.directory), release: world.fixture.storage.release)
            .rename(mine, to: "Renamed by the person")
        try restored.store.recover()
        let remaining = snapshotNames(restored.directory)
        #expect(remaining == [KeyStoreWords.snapshotBeforeLocking])
        #expect(names(root).filter { !$0.hasPrefix(".") }.count == 1)
    }

    @Test func aKeyThatIsNotHereMakesTheLockAskForTheCodeFirst() async throws {
        let (world, _) = try await goneBack()
        defer { world.cleanUp() }
        let index = try #require(readIndex(world.directory))
        try world.chip.deleteKey(tag: try #require(index.generations.first?.seal).tag)
        #expect(try world.store.lockCase() == .needsCode(generation: 1))
        #expect(throws: KeyStoreError.needsCode) { try world.store.lock() }
        // A key under the tag that is not the recorded one counts as absent.
        let (second, _) = try await goneBack()
        defer { second.cleanUp() }
        let pin = try #require(readIndex(second.directory)?.generations.first?.pin)
        try second.chip.deleteKey(tag: pin.tag)
        _ = try second.chip.makeKey(tag: pin.tag, role: .pin)
        #expect(try second.store.lockCase() == .needsCode(generation: 1))
    }

    @Test func aSealedFileWhoseHeaderWasChangedIsNotTrustedEvenIfItsKeyOpensIt() async throws {
        let (world, _) = try await goneBack()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let entry = try #require(readIndex(world.directory)?.generations.first)
        // The header's key id bytes differ; the ECIES body, which the chip key opens, is untouched.
        let url = world.directory.appendingPathComponent(try #require(entry.sealedFile))
        var bytes = try Data(contentsOf: url)
        bytes[40] ^= 1
        try bytes.write(to: url)
        let changed = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.readBackFailed) { try world.store.lock() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == changed)
        _ = old
    }

    /// A recovery file is 90 bytes; its 30-byte header alone is not one.
    @Test func aReLockThatFindsTheRecoveryFileCutToItsHeaderRollsBackAtOnce() async throws {
        let (world, _) = try await goneBack()
        defer { world.cleanUp() }
        let name = try #require(readIndex(world.directory)?.generations.first?.recoveryFile)
        let file = world.directory.appendingPathComponent(name)
        try Data(contentsOf: file).prefix(KeyFileHeader.prefixLength).write(to: file)
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.readBackFailed) { try world.store.lock() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func aReLockThatFindsTheSealedFileUnreadableRollsBackAtOnce() async throws {
        let (world, _) = try await goneBack()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        world.chip.fail("decrypt", with: ChipKeyError.failed(-1))
        #expect(throws: KeyStoreError.readBackFailed) { try world.store.lock() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }
}

// MARK: Table K

/// The row of table K a kill after these calls lands in.
private func resealRow(_ done: [KeyStoreKills.Call]) -> String {
    var row = "K0"
    var keys = 0
    var indexWrites = 0
    for call in done {
        if isRename(call, to: KeyStoreName.journalFile) { row = "K2" }
        else if isRename(call, to: KeyStoreName.indexFile) { indexWrites += 1; row = "K5" }
        else if call.name == "makeKey" { keys += 1; row = "K3" }
        else if call.name == "renameExclusive" { row = "K4" }
        else if call.name == "remove", call.path.hasSuffix("/" + KeyStoreName.journalFile) { row = "K7" }
        else if call.name == "remove" || call.name == "deleteKey" { row = "K6" }
    }
    return row
}

@Suite struct KeyStoreResealTests: HandJournals {
    /// A locked disk moved to a device that has none of its keys.
    private func movedDisk() async throws -> (world: KeyStoreWorld, code: Data, master: Data, oldIndex: KeyStoreIndex) {
        let (world, _) = try await lockedWorld()
        let (master, code) = try expectLocked(world.directory, world.chip)
        let index = try #require(readIndex(world.directory))
        for tag in world.chip.tags { try world.chip.deleteKey(tag: tag) }
        // The unlocked snapshot was restored there: the record is unlocked.
        var record = try #require(try readRecord(world.directory))
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        return (world, code, master, index)
    }

    @Test func theCodeReplacesEveryRoleAbsentOnANewDeviceAndTheMasterKeyOpensThere() async throws {
        let (world, code, master, oldIndex) = try await movedDisk()
        defer { world.cleanUp() }
        let outcome = try world.store.reseal(code: code)
        #expect(outcome.replaced == [.seal, .pin, .code] && !outcome.repairedSealedFile)
        #expect(outcome.escrowScalar.count == 32)
        let index = try #require(readIndex(world.directory))
        let entry = try #require(index.generations.first)
        let before = try #require(oldIndex.generations.first)
        #expect(entry.generation == 1 && index.store == oldIndex.store && index.nextGeneration == oldIndex.nextGeneration)
        #expect(entry.escrowPublicKey == before.escrowPublicKey && entry.recoveryFile == before.recoveryFile)
        for role in ChipRole.allCases { #expect(entry.role(role)?.tag != before.role(role)?.tag) }
        #expect(entry.sealedFile != before.sealedFile && entry.codeFile != before.codeFile)
        // The same master key and code, under the new keys; the retired files are gone.
        #expect(try masterKey(world.directory, world.chip) == master)
        #expect(try recoveryCode(world.directory, world.chip) == code)
        #expect(!names(world.directory).contains(try #require(before.sealedFile)))
        #expect(!names(world.directory).contains(try #require(before.codeFile)))
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(world.chip.tags.count == 3)
        // RS2: the re-seal is done and the disk is unlocked: locking takes the reuse case without the code.
        #expect(try world.store.lockCase() == .reuse(generation: 1))
    }

    @Test func aWrongCodeChangesNothing() async throws {
        let (world, code, _, _) = try await movedDisk()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        var wrong = code
        wrong[0] ^= 1
        #expect(throws: KeyStoreError.wrongCode) { try world.store.reseal(code: wrong) }
        #expect(throws: KeyStoreError.wrongCode) { try world.store.reseal(code: Data(code.dropLast())) }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func everyKillOfTheReSealLeavesTheOldDiskOrTheCommittedOne() async throws {
        let (world, code, master, _) = try await movedDisk()
        defer { world.cleanUp() }
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let rows = try exerciseEveryKill(
            in: world, old: old, isCommit: { isRename($0, to: KeyStoreName.indexFile) }, row: resealRow,
            committed: { directory, chip in
                let opened = try masterKey(directory, chip)
                let shown = try recoveryCode(directory, chip)
                #expect(opened == master)
                #expect(shown == code)
                #expect(chip.tags.count == 3)
                #expect(!names(directory).contains { KeyStoreName.isTemporary($0) })
            },
            run: { _ = try $0.reseal(code: code) })
        for label in ["K0", "K2", "K3", "K4"] { #expect(rows[label] == false, "\(label)") }
        for label in ["K5", "K6", "K7"] { #expect(rows[label] == true, "\(label)") }
    }

    /// RS1, RS2: a re-lock on another device is the re-seal, then the lock. A kill anywhere in
    /// the pair leaves the disk unlocked until the lock's own commit, and finishing the pair
    /// afterwards reaches the locked disk of the first lock.
    @Test func aKillAnywhereInTheReSealThenTheLockLeavesTheDiskUnlockedUntilTheLocksCommit() async throws {
        let (world, code, master, _) = try await movedDisk()
        defer { world.cleanUp() }
        world.kills.reset()
        _ = try world.store.reseal(code: code)
        try world.store.lock()
        world.kills.captureNow()
        let calls = world.kills.calls
        let captures = world.kills.captures
        let commit = try #require(calls.lastIndex { isRename($0, to: InstanceFiles.stateFile) })
        var outcomes: Set<Bool> = []
        for (index, capture) in captures.enumerated() {
            let restored = try world.crashed(at: capture, name: "rs\(index)")
            defer { try? FileManager.default.removeItem(at: restored.directory) }
            try restored.store.recover()
            let locked = try readRecord(restored.directory)?.keyStore != nil
            #expect(locked == (index > commit), "after call \(index)")
            outcomes.insert(locked)
            if !locked {
                #expect(!names(restored.directory).contains(KeyStoreName.journalFile))
                // The person tries again: the re-seal (nothing to do once it committed), then the lock.
                _ = try restored.store.reseal(code: code)
                try restored.store.lock()
            }
            let (opened, shown) = try expectLocked(restored.directory, restored.chip, snapshots: 2)
            #expect(opened == master && shown == code)
        }
        #expect(outcomes == [true, false])
    }

    @Test func aRetiredObjectThatIsGoneAlreadyDoesNotStopTheRollForward() async throws {
        let (world, code, master, oldIndex) = try await movedDisk()
        defer { world.cleanUp() }
        world.kills.reset()
        _ = try world.store.reseal(code: code)
        world.kills.captureNow()
        // After the commit, before any retired file is deleted: the person's disk cleaner took one.
        let commit = try #require(world.kills.calls.lastIndex { isRename($0, to: KeyStoreName.indexFile) })
        let restored = try world.crashed(at: world.kills.captures[commit + 1], name: "gone")
        let sealed = try #require(oldIndex.generations.first?.sealedFile)
        try? FileManager.default.removeItem(at: restored.directory.appendingPathComponent(sealed))
        try restored.store.recover()
        #expect(try masterKey(restored.directory, restored.chip) == master)
        #expect(!names(restored.directory).contains(KeyStoreName.journalFile))
    }

    @Test func aDeviceWithoutAPasscodeReSealsSealAndPinAndLeavesTheCodeAbsent() async throws {
        let (world, code, master, oldIndex) = try await movedDisk()
        defer { world.cleanUp() }
        let outcome = try world.store.reseal(code: code, options: KeyStoreResealOptions(passcodeSet: false))
        #expect(outcome.replaced == [.seal, .pin])
        let entry = try #require(readIndex(world.directory)?.generations.first)
        let before = try #require(oldIndex.generations.first)
        #expect(entry.code == before.code && entry.codeFile == before.codeFile)
        #expect(try masterKey(world.directory, world.chip) == master)
        #expect(world.chip.tags.count == 2)
    }

    @Test func roleThatWorksStaysAndOnlyTheAbsentOneIsReplaced() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let (master, code) = try expectLocked(world.directory, world.chip)
        let before = try #require(readIndex(world.directory)?.generations.first)
        // Only `pin` is gone from this device.
        try world.chip.deleteKey(tag: try #require(before.pin).tag)
        let outcome = try world.store.reseal(code: code)
        #expect(outcome.replaced == [.pin])
        let entry = try #require(readIndex(world.directory)?.generations.first)
        #expect(entry.seal == before.seal && entry.code == before.code)
        #expect(entry.sealedFile == before.sealedFile && entry.codeFile == before.codeFile)
        #expect(entry.pin?.tag != before.pin?.tag)
        #expect(try masterKey(world.directory, world.chip) == master)
    }

    @Test func nothingToReplaceMakesNoJournalAndNoWrites() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let (_, code) = try expectLocked(world.directory, world.chip)
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let outcome = try world.store.reseal(code: code)
        #expect(outcome.replaced.isEmpty && outcome.escrowScalar.count == 32)
        #expect(world.kills.calls.isEmpty)
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func anIndexLostOnALockedDiskIsRebuiltFromItsOwnRecoveryFileWithTheCode() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let (master, code) = try expectLocked(world.directory, world.chip)
        try FileManager.default.removeItem(at: world.directory.appendingPathComponent(KeyStoreName.indexFile))
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let rows = try exerciseEveryKill(
            in: world, old: old,
            isCommit: { isRename($0, to: KeyStoreName.indexFile) },
            row: { done in
                done.filter { isRename($0, to: KeyStoreName.indexFile) }.count == 0
                    ? (done.contains { isRename($0, to: KeyStoreName.journalFile) } ? "K2" : "K0")
                    : (done.filter { isRename($0, to: KeyStoreName.indexFile) }.count == 1 ? "K2b" : "K5")
            },
            committed: { directory, chip in
                let opened = try masterKey(directory, chip)
                let shown = try recoveryCode(directory, chip)
                #expect(opened == master)
                #expect(shown == code)
            },
            run: { _ = try $0.reseal(code: code) })
        // K2b: the rebuilt index alone is not the commit: it is rolled back (T8 again).
        #expect(rows["K2b"] == false && rows["K5"] == true)
    }

    @Test func aLostIndexBesideAnUnlockedRecordTriesEachRecoveryFileAndTheOneThatOpensNamesTheStore() async throws {
        let (first, firstOutcome) = try await lockedWorld(seed: 1)
        defer { first.cleanUp() }
        let (firstMaster, firstCode) = try expectLocked(first.directory, first.chip)
        let (second, secondOutcome) = try await lockedWorld(seed: 2)
        defer { second.cleanUp() }
        let (secondMaster, secondCode) = try expectLocked(second.directory, second.chip)
        // The second store's recovery file lands in the first's folder; its index is lost and the disk unlocked.
        let theirs = try #require(readIndex(second.directory)?.generations.first?.recoveryFile)
        try FileManager.default.copyItem(
            at: second.directory.appendingPathComponent(theirs), to: first.directory.appendingPathComponent(theirs))
        try FileManager.default.removeItem(at: first.directory.appendingPathComponent(KeyStoreName.indexFile))
        var record = try #require(try readRecord(first.directory))
        record.keyStore = nil
        try InstanceFiles(directory: first.directory).write(record)
        // T22d: locking is refused and changes nothing.
        let old = KeyStoreSnapshotState(directory: first.directory, chip: first.chip)
        #expect(throws: KeyStoreError.indexLost) { try first.store.lock() }
        #expect(KeyStoreSnapshotState(directory: first.directory, chip: first.chip) == old)
        // The second store's code opens its recovery file and names that store; the first's, the first.
        for key in first.chip.tags { try first.chip.deleteKey(tag: key) }
        let outcome = try first.store.reseal(code: secondCode)
        #expect(outcome.store == secondOutcome.store)
        #expect(outcome.store != firstOutcome.store)
        // The rebuilt index and the new keys: the lock then takes the reuse case (case 2).
        #expect(try first.store.lockCase() == .reuse(generation: 1))
        #expect(readIndex(first.directory)?.store == secondOutcome.store)
        _ = (firstCode, firstMaster, secondMaster)
    }

    /// A second store whose recovery file is in the first store's folder.
    private func withForeignRecoveryFile() async throws -> (
        first: KeyStoreWorld, second: KeyStoreWorld, theirs: String, theirCode: Data
    ) {
        let (first, _) = try await lockedWorld(seed: 1)
        let (second, _) = try await lockedWorld(seed: 2)
        let (_, theirCode) = try expectLocked(second.directory, second.chip)
        let theirs = try #require(readIndex(second.directory)?.generations.first?.recoveryFile)
        return (first, second, theirs, theirCode)
    }

    /// With the index lost, a record that cannot be read does not widen the
    /// search to every recovery file in the folder.
    @Test func aLostIndexWithTheRecordUnreadableDoesNotTryTheFoldersRecoveryFiles() async throws {
        let (first, second, theirs, theirCode) = try await withForeignRecoveryFile()
        defer { first.cleanUp(); second.cleanUp() }
        try FileManager.default.copyItem(
            at: second.directory.appendingPathComponent(theirs), to: first.directory.appendingPathComponent(theirs))
        try FileManager.default.removeItem(at: first.directory.appendingPathComponent(KeyStoreName.indexFile))
        for tag in first.chip.tags { try first.chip.deleteKey(tag: tag) }
        let old = KeyStoreSnapshotState(directory: first.directory, chip: first.chip)
        let record = first.directory.appendingPathComponent(InstanceFiles.stateFile)
        try FileManager.default.setAttributes([.posixPermissions: 0], ofItemAtPath: record.path)
        #expect(throws: (any Error).self) { try first.store.reseal(code: theirCode) }
        try FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: record.path)
        #expect(KeyStoreSnapshotState(directory: first.directory, chip: first.chip) == old)
        #expect(!names(first.directory).contains(KeyStoreName.journalFile))
    }

    /// A recovery file of another store under the name of the locked one opens
    /// with its own code, and is still not the record's: nothing is rebuilt from it.
    @Test func aRecoveryFileOfAnotherStoreUnderTheLockedNamesIsNotOpened() async throws {
        let (first, second, theirs, theirCode) = try await withForeignRecoveryFile()
        defer { first.cleanUp(); second.cleanUp() }
        let ownName = try #require(readIndex(first.directory)?.generations.first?.recoveryFile)
        try FileManager.default.removeItem(at: first.directory.appendingPathComponent(KeyStoreName.indexFile))
        try FileManager.default.removeItem(at: first.directory.appendingPathComponent(ownName))
        try FileManager.default.copyItem(
            at: second.directory.appendingPathComponent(theirs), to: first.directory.appendingPathComponent(ownName))
        let old = KeyStoreSnapshotState(directory: first.directory, chip: first.chip)
        #expect(throws: KeyStoreError.wrongCode) { try first.store.reseal(code: theirCode) }
        #expect(KeyStoreSnapshotState(directory: first.directory, chip: first.chip) == old)
        #expect(readIndex(first.directory) == nil)
    }

    /// With the disk unlocked, the folder's recovery files are tried by name. One that
    /// opens is also named for what its header says: the journal and the rebuilt index
    /// that follow are written from the header and read back by its name.
    @Test func anUnlockedLostIndexDoesNotOpenARecoveryFileUnderAnotherStoresName() async throws {
        let (first, second, theirs, theirCode) = try await withForeignRecoveryFile()
        defer { first.cleanUp(); second.cleanUp() }
        let ownName = try #require(readIndex(first.directory)?.generations.first?.recoveryFile)
        try FileManager.default.removeItem(at: first.directory.appendingPathComponent(KeyStoreName.indexFile))
        try FileManager.default.removeItem(at: first.directory.appendingPathComponent(ownName))
        try FileManager.default.copyItem(
            at: second.directory.appendingPathComponent(theirs), to: first.directory.appendingPathComponent(ownName))
        var record = try #require(try readRecord(first.directory))
        record.keyStore = nil
        try InstanceFiles(directory: first.directory).write(record)
        for tag in first.chip.tags { try first.chip.deleteKey(tag: tag) }
        let old = KeyStoreSnapshotState(directory: first.directory, chip: first.chip)
        #expect(throws: KeyStoreError.wrongCode) { try first.store.reseal(code: theirCode) }
        #expect(KeyStoreSnapshotState(directory: first.directory, chip: first.chip) == old)
        #expect(readIndex(first.directory) == nil)
        #expect(!names(first.directory).contains(KeyStoreName.journalFile))
    }

    @Test(arguments: ["store", "generation"])
    func anUnlockedLostIndexDoesNotOpenARecoveryFileWhoseHeaderDisagreesWithItsName(_ field: String) async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let store = field == "store" ? "22222222-2222-4222-8222-222222222222" : Self.hand
        let file = try KeyStoreRecoveryFile.file(
            master: Data(count: 32), code: Data(count: 15), store: try #require(KeyStoreName.storeBytes(store)),
            generation: field == "generation" ? 2 : 1, nonce: Data(count: 12))
        try file.write(to: world.directory.appendingPathComponent(recoveryName(Self.hand)))
        #expect(throws: KeyStoreError.wrongCode) { try world.plainStore().reseal(code: Data(count: 15)) }
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(!names(world.directory).contains(KeyStoreName.indexFile))
    }

    @Test func aWrongCodeAtALostIndexWithNoRecoveryFileIsRefusedAsHavingNoFile() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        #expect(throws: KeyStoreError.noRecoveryFile) { try world.store.reseal(code: Data(count: 15)) }
    }
}

// MARK: Repair of the sealed file alone

@Suite struct KeyStoreRepairTests {
    private func damaged() async throws -> (world: KeyStoreWorld, code: Data, master: Data, before: KeyStoreIndex.Generation) {
        let (world, _) = try await lockedWorld()
        let (master, code) = try expectLocked(world.directory, world.chip)
        let before = try #require(readIndex(world.directory)?.generations.first)
        // The sealed file's bytes are damaged; the `seal` key is fine.
        let url = world.directory.appendingPathComponent(try #require(before.sealedFile))
        var bytes = try Data(contentsOf: url)
        bytes[bytes.count - 1] ^= 0xff
        try bytes.write(to: url)
        return (world, code, master, before)
    }

    @Test func aBadSealedFileIsRepairedUnderANewNameWithTheSameSealKey() async throws {
        let (world, code, master, before) = try await damaged()
        defer { world.cleanUp() }
        let outcome = try world.store.reseal(code: code, options: KeyStoreResealOptions(repairSealedFile: true))
        #expect(outcome.replaced.isEmpty && outcome.repairedSealedFile)
        let entry = try #require(readIndex(world.directory)?.generations.first)
        #expect(entry.seal == before.seal && entry.pin == before.pin && entry.code == before.code)
        #expect(entry.sealedFile != before.sealedFile)
        #expect(!names(world.directory).contains(try #require(before.sealedFile)))
        #expect(try masterKey(world.directory, world.chip) == master)
        #expect(world.chip.tags.count == 3)
        // The sealed file's name still carries the seal key's id.
        let keyID = String(try #require(before.seal).tag.split(separator: ".").last!)
        #expect(try #require(entry.sealedFile).contains("-\(keyID)-"))
    }

    /// The eight hex digits of a key file's name before its extension.
    private func fileID(of name: String) throws -> Data {
        let digits = try #require(name.split(separator: ".").first?.split(separator: "-").last)
        return try #require(KeyStoreHex.decode(String(digits)))
    }

    /// A repair keeps the seal key's id, so the name differs from the old one
    /// by the file id alone: a draw that is the current id draws again.
    @Test func aRepairWhoseDrawnFileIDIsTheCurrentOneDrawsAgain() async throws {
        let (world, code, master, before) = try await damaged()
        defer { world.cleanUp() }
        let current = try fileID(of: try #require(before.sealedFile))
        var store = world.plainStore()
        store.entropy = ScriptedEntropy(length: 4, answers: [current]).entropy
        let outcome = try store.reseal(code: code, options: KeyStoreResealOptions(repairSealedFile: true))
        #expect(outcome.repairedSealedFile && outcome.cleanupPending == false)
        let entry = try #require(readIndex(world.directory)?.generations.first)
        #expect(entry.sealedFile != before.sealedFile)
        #expect(names(world.directory).contains(try #require(entry.sealedFile)))
        #expect(!names(world.directory).contains(try #require(before.sealedFile)))
        #expect(try masterKey(world.directory, world.chip) == master)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
    }

    /// A file already in the folder under the drawn name is not made over, and
    /// not deleted by the rollback of an attempt that never owned it.
    @Test func aRepairWhoseDrawnNameIsAFileInTheFolderLeavesThatFileAlone() async throws {
        let (world, code, _, before) = try await damaged()
        defer { world.cleanUp() }
        let sealed = try #require(before.sealedFile)
        let stray = String(sealed.dropLast("00000000.sealed".count)) + "0badf00d.sealed"
        let strayURL = world.directory.appendingPathComponent(stray)
        try Data("not ours".utf8).write(to: strayURL)
        var store = world.plainStore()
        store.entropy = ScriptedEntropy(length: 4, answers: [try #require(KeyStoreHex.decode("0badf00d"))]).entropy
        let outcome = try store.reseal(code: code, options: KeyStoreResealOptions(repairSealedFile: true))
        #expect(outcome.repairedSealedFile)
        #expect(try Data(contentsOf: strayURL) == Data("not ours".utf8))
        #expect(readIndex(world.directory)?.generations.first?.sealedFile != stray)
    }

    /// Where every draw is taken the repair stops before it writes anything.
    @Test func aRepairThatCanOnlyDrawTheCurrentNameChangesNothing() async throws {
        let (world, code, _, before) = try await damaged()
        defer { world.cleanUp() }
        let current = try fileID(of: try #require(before.sealedFile))
        var store = world.plainStore()
        store.entropy = ScriptedEntropy(length: 4, answers: [current], repeating: true).entropy
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.exists(try #require(before.sealedFile))) {
            try store.reseal(code: code, options: KeyStoreResealOptions(repairSealedFile: true))
        }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    /// The index's name is taken even where its file is gone from the folder.
    @Test func aRepairOfAMissingSealedFileDoesNotDrawTheNameTheIndexStillHolds() async throws {
        let (world, code, master, before) = try await damaged()
        defer { world.cleanUp() }
        let missing = try #require(before.sealedFile)
        try FileManager.default.removeItem(at: world.directory.appendingPathComponent(missing))
        var store = world.plainStore()
        store.entropy = ScriptedEntropy(length: 4, answers: [try fileID(of: missing)]).entropy
        let outcome = try store.reseal(code: code, options: KeyStoreResealOptions(repairSealedFile: true))
        #expect(outcome.repairedSealedFile)
        let entry = try #require(readIndex(world.directory)?.generations.first)
        #expect(entry.sealedFile != missing)
        #expect(names(world.directory).contains(try #require(entry.sealedFile)))
        #expect(try masterKey(world.directory, world.chip) == master)
    }

    /// A journal that owns what it refers to or retires is never published.
    @Test func aJournalThatOwnsWhatItRefersToOrRetiresIsNotPublished() async throws {
        let (world, _, _, before) = try await damaged()
        defer { world.cleanUp() }
        let live = KeyStoreJournal.Object.file(try #require(before.sealedFile))
        let store = try #require(KeyStoreName.storeID(Data(count: 16)))
        func journal(owned: [KeyStoreJournal.Object], refs: [KeyStoreJournal.Object], retire: [KeyStoreJournal.Object])
            -> KeyStoreJournal
        {
            KeyStoreJournal(
                op: .reseal, id: "0123456789abcdef", store: store, generation: 1, owned: owned, refs: refs, retire: retire)
        }
        let other = KeyStoreJournal.Object.file("keystore-0000000000000000-g1-other.sealed")
        #expect(journal(owned: [other], refs: [live], retire: [.chipKey("a")]).objectsAreDisjoint)
        #expect(!journal(owned: [live], refs: [live], retire: []).objectsAreDisjoint)
        #expect(!journal(owned: [live], refs: [], retire: [live]).objectsAreDisjoint)
        #expect(!journal(owned: [], refs: [live], retire: [live]).objectsAreDisjoint)
        #expect(!journal(owned: [other, other], refs: [], retire: []).objectsAreDisjoint)
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.journalFile)) {
            try world.plainStore().writeJournal(journal(owned: [live], refs: [live], retire: []))
        }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func everyKillOfTheRepairLeavesTheOldDiskOrTheRepairedOne() async throws {
        let (world, code, master, _) = try await damaged()
        defer { world.cleanUp() }
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let rows = try exerciseEveryKill(
            in: world, old: old, isCommit: { isRename($0, to: KeyStoreName.indexFile) },
            row: { done in
                var row = "K0"
                for call in done {
                    if isRename(call, to: KeyStoreName.journalFile) { row = "K2" }
                    else if call.name == "renameExclusive" { row = "K4" }
                    else if isRename(call, to: KeyStoreName.indexFile) { row = "K5" }
                    else if call.name == "remove", call.path.hasSuffix("/" + KeyStoreName.journalFile) { row = "K7" }
                    else if call.name == "remove" { row = "K6" }
                }
                return row
            },
            committed: { directory, chip in
                let opened = try masterKey(directory, chip)
                #expect(opened == master)
                #expect(chip.tags.count == 3)
            },
            run: { _ = try $0.reseal(code: code, options: KeyStoreResealOptions(repairSealedFile: true)) })
        for label in ["K0", "K2", "K4"] { #expect(rows[label] == false, "\(label)") }
        for label in ["K5", "K6", "K7"] { #expect(rows[label] == true, "\(label)") }
    }

    @Test func aRepairThatDoesNotReadBackRollsBackAndRunsAgainWithSealReplaced() async throws {
        let (world, code, master, before) = try await damaged()
        defer { world.cleanUp() }
        // The first open of the new file fails: the repair is rolled back, then `seal` is replaced too.
        world.chip.fail("decrypt", with: ChipKeyError.failed(-1))
        let outcome = try world.store.reseal(code: code, options: KeyStoreResealOptions(repairSealedFile: true))
        #expect(outcome.replaced == [.seal] && !outcome.repairedSealedFile)
        let entry = try #require(readIndex(world.directory)?.generations.first)
        #expect(entry.seal?.tag != before.seal?.tag && entry.pin == before.pin)
        #expect(try masterKey(world.directory, world.chip) == master)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        // The first attempt's new file is gone; the damaged old one is gone with the retirement.
        #expect(names(world.directory).filter { $0.hasSuffix(".sealed") }.count == 1)
    }

    @Test func threeFailedStartsReplaceSealAlone() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let (master, code) = try expectLocked(world.directory, world.chip)
        let before = try #require(readIndex(world.directory)?.generations.first)
        let outcome = try world.store.reseal(code: code, options: KeyStoreResealOptions(replaceSeal: true))
        #expect(outcome.replaced == [.seal])
        let entry = try #require(readIndex(world.directory)?.generations.first)
        #expect(entry.pin == before.pin && entry.code == before.code && entry.seal?.tag != before.seal?.tag)
        #expect(try masterKey(world.directory, world.chip) == master)
        // The retired seal key is deleted from the chip.
        #expect(try world.chip.publicKey(tag: try #require(before.seal).tag) == nil)
    }
}

// MARK: Table X

@Suite struct KeyStoreEraseTests {
    /// A locked guest with chip keys of its store that a run makes (face bindings, an app key),
    /// and keys of another store and another app that must stay.
    private func busyWorld() async throws -> (world: KeyStoreWorld, store: String, mine: [String], others: [String]) {
        let (world, outcome) = try await lockedWorld()
        let prefix = "\(KeyStoreWorld.bundleID).keystore.\(outcome.store)."
        var mine: [String] = []
        for tag in [prefix + "faceb.aa", prefix + "facea.bb", prefix + "chip.cc"] {
            _ = try world.chip.makeKey(tag: tag, role: .seal)
            mine.append(tag)
        }
        mine += world.chip.tags.filter { $0.hasPrefix(prefix) && !mine.contains($0) }
        var others: [String] = []
        for tag in [
            "\(KeyStoreWorld.bundleID).keystore.00000000-0000-4000-8000-000000000000.g1.seal.dd",
            "other.app.keystore.\(outcome.store).g1.seal.ee",
            "\(KeyStoreWorld.bundleID).adb.key",
        ] {
            _ = try world.chip.makeKey(tag: tag, role: .seal)
            others.append(tag)
        }
        return (world, outcome.store, mine, others)
    }

    @Test func eraseLeavesAnUnlockedEmptyFolderAndNoKeyOfTheStore() async throws {
        let (world, _, mine, others) = try await busyWorld()
        defer { world.cleanUp() }
        try world.store.erase()
        #expect(names(world.directory).filter { $0.hasPrefix("keystore") || $0 == "instance.json" || $0 == "data.img" || $0 == "Snapshots" }.isEmpty)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(Set(world.chip.tags) == Set(others))
        #expect(mine.count == 6)
        // Set Up goes on (positive absence holds), and a start creates an unlocked record.
        #expect(InstanceFiles(directory: world.directory).setUpAbsence() == .absent)
    }

    @Test func everyKillOfEraseGoesForward() async throws {
        let (world, _, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let rows = try exerciseEveryKill(
            in: world, old: old, isCommit: { isRename($0, to: KeyStoreName.journalFile) },
            row: { done in
                var row = "X0"
                for call in done {
                    if isRename(call, to: KeyStoreName.journalFile) { row = "X1" }
                    else if call.name == "remove", call.path.hasSuffix("/" + KeyStoreName.journalFile) { row = "X4" }
                    else if call.name == "deleteKey" { row = "X3" }
                    else if call.name == "remove", row == "X1" || row == "X2" { row = "X2" }
                }
                return row
            },
            committed: { directory, chip in
                #expect(names(directory).filter { $0.hasPrefix("keystore") || $0 == "instance.json" || $0 == "data.img" || $0 == "Snapshots" }.isEmpty)
                #expect(Set(chip.tags) == Set(others))
            },
            run: { try $0.erase() })
        #expect(rows["X0"] == false)
        for label in ["X1", "X2", "X3", "X4"] { #expect(rows[label] == true, "\(label)") }
    }

    @Test func aChipListingErrorStopsAtX3WithTheJournalKeptAndTheNextLaunchFinishes() async throws {
        let (world, _, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        world.chip.fail("tags", with: ChipKeyError.failed(-25300))
        #expect(throws: ChipKeyError.failed(-25300)) { try world.store.erase() }
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
        // Locking and Set Up are refused while the journal is pending.
        #expect(throws: KeyStoreError.journalPending) { try world.store.lock() }
        try world.plainStore().recover()
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(Set(world.chip.tags) == Set(others))
    }

    @Test func aDeletionErrorKeepsTheJournalAndAnotherEraseFinishes() async throws {
        let (world, _, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        world.chip.fail("deleteKey", with: ChipKeyError.failed(-1))
        #expect(throws: ChipKeyError.failed(-1)) { try world.store.erase() }
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
        try world.store.erase()
        #expect(Set(world.chip.tags) == Set(others) && !names(world.directory).contains(KeyStoreName.journalFile))
    }

    @Test func aLostIndexStillErasesTheKeysOfEveryStoreNamedByAFileHeader() async throws {
        let (world, store, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        try FileManager.default.removeItem(at: world.directory.appendingPathComponent(KeyStoreName.indexFile))
        var record = try #require(try readRecord(world.directory))
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        try world.store.erase()
        #expect(Set(world.chip.tags) == Set(others))
        #expect(!world.chip.tags.contains { $0.contains(store) && $0.hasPrefix(KeyStoreWorld.bundleID) })
    }

    /// Erase reads everything that names a store before it writes its journal,
    /// and a read or a listing that fails stops it with nothing changed.
    @Test func aListingThatFailsBeforeTheJournalStopsEraseWithNothingChanged() async throws {
        let (world, _, _, _) = try await busyWorld()
        defer { world.cleanUp() }
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        world.kills.fail(when: { $0.name == "list" }, with: POSIXError(.EIO))
        do {
            try world.store.erase()
            Issue.record("the erase went on without its listing")
        } catch {
            #expect((error as? POSIXError)?.code == .EIO)
        }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test(arguments: [KeyStoreName.indexFile, InstanceFiles.stateFile, KeyStoreName.journalFile])
    func aReadThatFailsBeforeTheJournalStopsEraseWithNothingChanged(_ name: String) async throws {
        let (world, _, _, _) = try await busyWorld()
        defer { world.cleanUp() }
        // A journal that is pending is read first, and is resumed whatever else cannot be read.
        if name == KeyStoreName.journalFile {
            let pendingJournal = KeyStoreJournal(op: .erase, id: "0123456789abcdef", store: nil, generation: 0, stores: [])
            try pendingJournal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        var store = world.plainStore()
        store.io.read = { url, count in
            if url.lastPathComponent == name { throw POSIXError(.EIO) }
            return try SnapshotFileOperations.live.read(url, count)
        }
        do {
            try store.erase()
            Issue.record("the erase went on without reading \(name)")
        } catch {
            #expect((error as? POSIXError)?.code == .EIO || error is InstanceError)
        }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }

    @Test func aListingThatFailsAtX2KeepsTheJournalAndEveryKeyAndTheNextLaunchFinishes() async throws {
        let (world, _, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        let journal = world.directory.appendingPathComponent(KeyStoreName.journalFile).path
        let keys = world.chip.tags
        world.kills.fail(
            when: { $0.name == "list" && FileManager.default.fileExists(atPath: journal) }, with: POSIXError(.EIO))
        #expect(throws: (any Error).self) { try world.store.erase() }
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
        #expect(names(world.directory).contains(InstanceFiles.stateFile))
        #expect(world.chip.tags == keys)
        try world.plainStore().recover()
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(Set(world.chip.tags) == Set(others))
    }

    @Test func aFileThatCannotBeRemovedKeepsTheJournalAndEveryKey() async throws {
        let (world, _, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        let keys = world.chip.tags
        world.kills.fail(
            when: { $0.name == "remove" && $0.path.hasSuffix("/" + KeyStoreName.indexFile) }, with: POSIXError(.EIO))
        #expect(throws: (any Error).self) { try world.store.erase() }
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
        #expect(world.chip.tags == keys)
        try world.store.erase()
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(Set(world.chip.tags) == Set(others))
    }

    /// A pending erase is read before anything else, so nothing that cannot be
    /// read keeps it from going on: it holds the whole inventory.
    @Test func aPendingEraseIsResumedWhateverElseCannotBeRead() async throws {
        let (world, store, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        let pending = KeyStoreJournal(op: .erase, id: "0123456789abcdef", store: nil, generation: 0, stores: [store])
        try pending.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        var unreadable = world.plainStore()
        unreadable.io.read = { url, count in
            if [KeyStoreName.indexFile, InstanceFiles.stateFile].contains(url.lastPathComponent) { throw POSIXError(.EIO) }
            return try SnapshotFileOperations.live.read(url, count)
        }
        try unreadable.erase()
        #expect(Set(world.chip.tags) == Set(others))
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(!names(world.directory).contains(KeyStoreName.indexFile))
        #expect(!names(world.directory).contains(InstanceFiles.stateFile))
    }

    /// What is left once an erase has deleted the folder's files and not yet the keys:
    /// the journal, which says whose keys, and nothing else.
    private func leaving(onlyTheJournal world: KeyStoreWorld, text: String) throws -> URL {
        let journal = world.directory.appendingPathComponent(KeyStoreName.journalFile)
        for name in names(world.directory) { try FileManager.default.removeItem(at: world.directory.appendingPathComponent(name)) }
        try Data(text.utf8).write(to: journal)
        return journal
    }

    /// A journal that cannot be read may be the only record of whose keys are left. It is
    /// not replaced by an inventory made of what remains unless that inventory covers
    /// every key the chip holds for this app's key stores.
    @Test func anUnrecognizedJournalStaysWhenTheChipHoldsKeysThatNothingNamesAnyMore() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let journal = try leaving(onlyTheJournal: world, text: "{ not a journal")
        #expect(!world.chip.tags.isEmpty)
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.journalUnreadable) { try world.plainStore().erase() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
        #expect(try Data(contentsOf: journal) == Data("{ not a journal".utf8))
    }

    @Test func anUnrecognizedJournalOverAFolderThatStillNamesTheStoreIsReplacedAndTheEraseGoesOn() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        try Data("{ not a journal".utf8).write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        try world.plainStore().erase()
        #expect(world.chip.tags.isEmpty)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(!names(world.directory).contains { $0.hasPrefix("keystore") })
    }

    @Test func anUnrecognizedJournalWithNothingLeftForItToNameIsRemoved() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        for tag in world.chip.tags { try world.chip.deleteKey(tag: tag) }
        _ = try leaving(onlyTheJournal: world, text: "{ not a journal")
        try world.plainStore().erase()
        #expect(names(world.directory).isEmpty)
    }

    /// A resumed erase deletes only what the directory says lasts: a journal put in
    /// place by a write whose flush failed is flushed first, and a flush that fails
    /// again leaves the folder and the keys as they are.
    @Test func aResumedEraseWhoseDirectoryFlushFailsKeepsEveryFileAndKey() async throws {
        let (world, store, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        let pending = KeyStoreJournal(op: .erase, id: "0123456789abcdef", store: nil, generation: 0, stores: [store])
        try pending.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        var failing = world.plainStore()
        failing.io.flush = { _ in throw POSIXError(.EIO) }
        #expect(throws: KeyStoreError.notDurable(KeyStoreName.journalFile)) { try failing.erase() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
        #expect(throws: KeyStoreError.notDurable(KeyStoreName.journalFile)) { try failing.recover() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
        try world.plainStore().erase()
        #expect(Set(world.chip.tags) == Set(others))
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
    }

    /// The pending journal holds the inventory: a second erase goes on from it
    /// and writes no journal of its own.
    @Test func aPendingEraseJournalIsResumedNotRewritten() async throws {
        let (world, _, _, others) = try await busyWorld()
        defer { world.cleanUp() }
        world.chip.fail("deleteKey", with: ChipKeyError.failed(-1))
        #expect(throws: ChipKeyError.failed(-1)) { try world.store.erase() }
        let pending = try Data(contentsOf: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        world.kills.reset()
        try world.store.erase()
        #expect(!world.kills.calls.contains { $0.name == "write" && $0.path.contains(KeyStoreName.journalFile) })
        #expect(!world.kills.calls.contains { $0.name == "rename" && $0.path.hasSuffix(KeyStoreName.journalFile) })
        #expect(!pending.isEmpty)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(Set(world.chip.tags) == Set(others))
    }

    @Test func eraseOfAnUnlockedGuestWithNoKeyStoreTouchesNoKey() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        _ = try world.chip.makeKey(tag: "\(KeyStoreWorld.bundleID).adb.key", role: .seal)
        try world.store.erase()
        #expect(world.chip.tags == ["\(KeyStoreWorld.bundleID).adb.key"])
        #expect(!names(world.directory).contains("instance.json"))
    }
}

// MARK: Recovery details

/// The names and journals of a hand-made store, as the writer makes them.
private protocol HandJournals {}

extension HandJournals {
    static var hand: String { "11111111-1111-4111-8111-111111111111" }

    /// The names of a hand-made store's files: the ones the writer makes.
    func tag(of store: String) -> String { KeyStoreName.storeTagHex(store)! }

    func recoveryName(_ store: String, generation: Int = 1) -> String {
        KeyStoreName.recoveryFile(storeTag: tag(of: store), generation: generation)
    }

    func sealedName(_ store: String, generation: Int = 1) -> String {
        KeyStoreName.sealedFile(
            storeTag: tag(of: store), generation: generation, keyID: String(repeating: "b", count: 32), fileID: "cccccccc")
    }

    func codeName(_ store: String, generation: Int = 1) -> String {
        KeyStoreName.codeFile(
            storeTag: tag(of: store), generation: generation, keyID: String(repeating: "d", count: 32), fileID: "eeeeeeee")
    }

    /// A lock journal as the writer makes one for a new store (E1): the index,
    /// the snapshot, a key of each role and a file of each kind, nothing in use.
    func handLock(_ store: String = Self.hand) -> KeyStoreJournal {
        let snapshot = UUID().uuidString.lowercased()
        func key(_ role: ChipRole, _ digit: String) -> KeyStoreJournal.Object {
            .chipKey(
                KeyStoreName.chipTag(
                    bundleID: KeyStoreWorld.bundleID, store: store, generation: 1, role: role,
                    keyID: String(repeating: digit, count: 32)))
        }
        return KeyStoreJournal(
            op: .lock, id: "0123456789abcdef", store: store, generation: 1,
            owned: [.index, .snapshot(snapshot), key(.seal, "b"), key(.pin, "c"), key(.code, "d")]
                + [.file(sealedName(store)), .file(codeName(store)), .file(recoveryName(store))],
            snapshot: .init(id: snapshot, name: "x"))
    }

    /// A re-seal journal as the writer makes one for the repair of the sealed
    /// file: the target names the new file, which the attempt owns, and the
    /// recovery file, which it uses.
    func handReseal(_ store: String = Self.hand, generation: Int = 1, owned sealed: String) -> KeyStoreJournal {
        let target = KeyStoreIndex.Generation(
            generation: generation, seal: nil, pin: nil, code: nil, sealedFile: sealed, codeFile: nil,
            recoveryFile: recoveryName(store, generation: generation), escrowPublicKey: String(repeating: "04", count: 65))
        return KeyStoreJournal(
            op: .reseal, id: "0123456789abcdef", store: store, generation: generation, owned: [.file(sealed)],
            refs: [.file(target.recoveryFile)], target: target)
    }
}

@Suite struct KeyStoreRecoveryTests: HandJournals {
    @Test func temporaryFilesOfAnInterruptedWriteAreDeletedFirst() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        for name in ["keystore.json.tmp-0123456789abcdef", "keystore-journal.json.tmp-0123456789abcdef", "instance.json.tmp-0123456789abcdef"] {
            try Data("x".utf8).write(to: world.directory.appendingPathComponent(name))
        }
        let report = try world.plainStore().recover()
        #expect(report.outcome == .nothing)
        #expect(!names(world.directory).contains { KeyStoreName.isTemporary($0) })
        #expect(names(world.directory).contains("instance.json"))
    }

    @Test func aFolderThatIsNotThereIsACleanFirstRunAndAnotherListingErrorIsNot() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let missing = world.fixture.root.appendingPathComponent("not-created", isDirectory: true)
        #expect(try world.plainStore(directory: missing).recover().outcome == .nothing)
        var store = world.plainStore()
        store.io.list = { _ in throw POSIXError(.EIO) }
        #expect(throws: (any Error).self) { try store.recover() }
    }

    /// A lock journal killed after the snapshot and the keys, with a file at an owned name.
    private func staged(fileHeader store: String) async throws -> (world: KeyStoreWorld, name: String, bytes: Data) {
        let world = try await KeyStoreWorld.make()
        let own = sealedName(Self.hand)
        let journal = handLock()
        try journal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        let bytes = try KeyStoreRecoveryFile.file(
            master: Data(count: 32), code: Data(count: 15), store: try #require(KeyStoreName.storeBytes(store)),
            generation: 1, nonce: Data(count: 12))
        try bytes.write(to: world.directory.appendingPathComponent(own))
        return (world, own, bytes)
    }

    @Test func aRollbackLeavesAFileWhoseHeaderNamesAnotherStoreAndReportsIt() async throws {
        let (world, name, bytes) = try await staged(fileHeader: "22222222-2222-4222-8222-222222222222")
        defer { world.cleanUp() }
        let report = try world.plainStore().recover()
        #expect(report.outcome == .rolledBack && report.left == [name])
        #expect(try Data(contentsOf: world.directory.appendingPathComponent(name)) == bytes)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
    }

    @Test func aRollbackDeletesAFileWhoseHeaderNamesTheJournalsStoreAndGeneration() async throws {
        let (world, name, _) = try await staged(fileHeader: "11111111-1111-4111-8111-111111111111")
        defer { world.cleanUp() }
        let report = try world.plainStore().recover()
        #expect(report.outcome == .rolledBack && report.left.isEmpty)
        #expect(!names(world.directory).contains(name))
    }

    @Test func aRollbackOfAnotherGenerationsFileLeavesIt() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let own = sealedName(Self.hand, generation: 2)
        let journal = handReseal(generation: 2, owned: own)
        try journal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        // Same store, generation 1.
        try KeyStoreRecoveryFile.file(
            master: Data(count: 32), code: Data(count: 15), store: try #require(KeyStoreName.storeBytes("11111111-1111-4111-8111-111111111111")),
            generation: 1, nonce: Data(count: 12)).write(to: world.directory.appendingPathComponent(own))
        let report = try world.plainStore().recover()
        #expect(report.left == [own])
    }

    @Test func aHeaderThatCannotBeReadKeepsTheJournalAndSaysSo() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let own = sealedName(Self.hand)
        let journal = handReseal(owned: own)
        try journal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        try Data("not a key file".utf8).write(to: world.directory.appendingPathComponent(own))
        #expect(throws: KeyStoreError.damaged(own)) { try world.plainStore().recover() }
        #expect(names(world.directory).contains(KeyStoreName.journalFile) && names(world.directory).contains(own))
    }

    @Test func aKeychainErrorDuringARollbackKeepsTheJournalAndTheNextLaunchFinishes() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        try world.store.lock()
        world.kills.captureNow()
        // Killed after the keys were made, before the files.
        let calls = world.kills.calls
        let firstFile = try #require(calls.firstIndex { $0.name == "renameExclusive" })
        let restored = try world.crashed(at: world.kills.captures[firstFile], name: "keychain")
        restored.chip.fail("deleteKey", with: ChipKeyError.failed(-25308))
        #expect(throws: ChipKeyError.failed(-25308)) { try restored.store.recover() }
        #expect(names(restored.directory).contains(KeyStoreName.journalFile))
        let report = try restored.store.recover()
        #expect(report.outcome == .rolledBack)
        #expect(KeyStoreSnapshotState(directory: restored.directory, chip: restored.chip) == old)
    }

    @Test func aMissingOwnedObjectCountsAsDeleted() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let journal = handLock()
        try journal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        let report = try world.plainStore().recover()
        #expect(report.outcome == .rolledBack && report.left.isEmpty)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
    }

    @Test func aJournalOfTheNewStoreDoesNotDeleteAnotherStoresIndex() async throws {
        let (world, other) = try await lockedWorld()
        defer { world.cleanUp() }
        let journal = handLock()
        try journal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        var record = try #require(try readRecord(world.directory))
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        let report = try world.plainStore().recover()
        #expect(report.left == [KeyStoreName.indexFile])
        #expect(readIndex(world.directory)?.store == other.store)
    }

    @Test func aRollForwardOfALockKeepsEverythingTheCommitNames() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        try world.store.lock()
        world.kills.captureNow()
        // After the commit, before the journal's deletion.
        let calls = world.kills.calls
        let removal = try #require(calls.lastIndex { $0.name == "remove" && $0.path.hasSuffix("/" + KeyStoreName.journalFile) })
        let restored = try world.crashed(at: world.kills.captures[removal], name: "forward")
        #expect(names(restored.directory).contains(KeyStoreName.journalFile))
        let report = try restored.store.recover()
        #expect(report.outcome == .rolledForward)
        try expectLocked(restored.directory, restored.chip)
    }
}

// MARK: Durability (R11)

/// The calls of a run, as the order the instrumented file seam saw them.
private final class CallLog: @unchecked Sendable {
    private let lock = NSLock()
    private var recorded: [String] = []

    func add(_ entry: String) {
        lock.lock()
        defer { lock.unlock() }
        recorded.append(entry)
    }

    var entries: [String] {
        lock.lock()
        defer { lock.unlock() }
        return recorded
    }
}

@Suite struct KeyStoreDurabilityTests {
    /// The number (from 1) of each call that flushes the folder right after a
    /// file was put in place in it, with the call that put it there.
    private func directoryFlushes(_ calls: [KeyStoreKills.Call], in directory: URL) -> [(number: Int, put: KeyStoreKills.Call)] {
        var result: [(number: Int, put: KeyStoreKills.Call)] = []
        for (index, call) in calls.enumerated() where call.name == "rename" || call.name == "renameExclusive" {
            guard index + 1 < calls.count, calls[index + 1].name == "flush", calls[index + 1].path == directory.path else {
                continue
            }
            result.append((index + 2, call))
        }
        return result
    }

    @Test func aFolderThatDoesNotFlushAfterAnyStepOfALockKeepsTheJournalAndTheNextLaunchFinishesIt() async throws {
        let probe = try await KeyStoreWorld.make()
        defer { probe.cleanUp() }
        try probe.store.lock()
        let flushes = directoryFlushes(probe.kills.calls, in: probe.directory)
        // The journal, the index, three key files, the index again and the record.
        #expect(flushes.count == 7)
        for flush in flushes {
            let world = try await KeyStoreWorld.make()
            defer { world.cleanUp() }
            let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
            let name = URL(fileURLWithPath: flush.put.path).lastPathComponent
            world.kills.fail(call: flush.number)
            #expect(throws: KeyStoreError.notDurable(name), "\(name)") { try world.store.lock() }
            #expect(names(world.directory).contains(KeyStoreName.journalFile), "\(name)")
            let report = try world.plainStore().recover()
            if name == InstanceFiles.stateFile {
                #expect(report.outcome == .rolledForward)
                try expectLocked(world.directory, world.chip)
            } else {
                #expect(report.outcome == .rolledBack, "\(name)")
                #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old, "\(name)")
            }
        }
    }

    /// The retired objects are deleted only once the commit is known to last.
    @Test func aFolderThatDoesNotFlushAfterTheResealCommitKeepsTheRetiredObjects() async throws {
        let options = KeyStoreResealOptions(replaceSeal: true)
        func prepared() async throws -> (world: KeyStoreWorld, code: Data, before: KeyStoreIndex.Generation) {
            let (world, _) = try await lockedWorld()
            let (_, code) = try expectLocked(world.directory, world.chip)
            let before = try #require(readIndex(world.directory)?.generations.first)
            world.kills.reset()
            return (world, code, before)
        }
        let probe = try await prepared()
        defer { probe.world.cleanUp() }
        _ = try probe.world.store.reseal(code: probe.code, options: options)
        let commit = try #require(
            directoryFlushes(probe.world.kills.calls, in: probe.world.directory)
                .last { $0.put.path.hasSuffix("/" + KeyStoreName.indexFile) })

        let (world, code, before) = try await prepared()
        defer { world.cleanUp() }
        let oldSealed = try #require(before.sealedFile)
        let oldSeal = try #require(before.seal).tag
        world.kills.fail(call: commit.number)
        #expect(throws: KeyStoreError.notDurable(KeyStoreName.indexFile)) { try world.store.reseal(code: code, options: options) }
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
        #expect(names(world.directory).contains(oldSealed))
        #expect(world.chip.tags.contains(oldSeal))
        #expect(readIndex(world.directory)?.generations.first?.seal?.tag != oldSeal)
        let report = try world.plainStore().recover()
        #expect(report.outcome == .rolledForward)
        #expect(!names(world.directory).contains(oldSealed))
        #expect(!world.chip.tags.contains(oldSeal))
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
    }

    /// A retry finds the commit in place, and deletes what it retires only when its
    /// directory flush now succeeds: the commit may not have lasted, and the old
    /// objects are what the old index would still name.
    @Test func aRetryWhoseDirectoryFlushFailsAgainKeepsTheRetiredObjectsAndTheJournal() async throws {
        let options = KeyStoreResealOptions(replaceSeal: true)
        func prepared() async throws -> (world: KeyStoreWorld, code: Data, before: KeyStoreIndex.Generation) {
            let (world, _) = try await lockedWorld()
            let (_, code) = try expectLocked(world.directory, world.chip)
            let before = try #require(readIndex(world.directory)?.generations.first)
            world.kills.reset()
            return (world, code, before)
        }
        let probe = try await prepared()
        defer { probe.world.cleanUp() }
        _ = try probe.world.store.reseal(code: probe.code, options: options)
        let commit = try #require(
            directoryFlushes(probe.world.kills.calls, in: probe.world.directory)
                .last { $0.put.path.hasSuffix("/" + KeyStoreName.indexFile) })

        let (world, code, before) = try await prepared()
        defer { world.cleanUp() }
        let oldSealed = try #require(before.sealedFile)
        let oldSeal = try #require(before.seal).tag
        world.kills.fail(call: commit.number)
        #expect(throws: KeyStoreError.notDurable(KeyStoreName.indexFile)) { try world.store.reseal(code: code, options: options) }
        var failing = world.plainStore()
        failing.io.flush = { _ in throw POSIXError(.EIO) }
        #expect(throws: KeyStoreError.notDurable(KeyStoreName.indexFile)) { try failing.recover() }
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
        #expect(names(world.directory).contains(oldSealed))
        #expect(world.chip.tags.contains(oldSeal))
        #expect(try world.plainStore().recover().outcome == .rolledForward)
        #expect(!names(world.directory).contains(oldSealed))
        #expect(!world.chip.tags.contains(oldSeal))
    }

    /// A re-seal that has just flushed its commit goes on to delete at once: the
    /// flush a retry makes is for a commit it did not write.
    @Test func aResealThatFlushedItsCommitDeletesWhatItRetiresWithoutFlushingAgain() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let (_, code) = try expectLocked(world.directory, world.chip)
        world.kills.reset()
        _ = try world.store.reseal(code: code, options: KeyStoreResealOptions(replaceSeal: true))
        let calls = world.kills.calls
        let commit = try #require(
            directoryFlushes(calls, in: world.directory).last { $0.put.path.hasSuffix("/" + KeyStoreName.indexFile) })
        #expect(calls[commit.number].name == "remove")
    }

    /// The same for a lock whose record flush failed: the journal is not deleted on
    /// a commit that may not last.
    @Test func aRetryWhoseDirectoryFlushFailsAgainKeepsALocksJournal() async throws {
        let probe = try await KeyStoreWorld.make()
        defer { probe.cleanUp() }
        try probe.store.lock()
        let record = try #require(
            directoryFlushes(probe.kills.calls, in: probe.directory).last { $0.put.path.hasSuffix("/" + InstanceFiles.stateFile) })
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        world.kills.fail(call: record.number)
        #expect(throws: KeyStoreError.notDurable(InstanceFiles.stateFile)) { try world.store.lock() }
        var failing = world.plainStore()
        failing.io.flush = { _ in throw POSIXError(.EIO) }
        #expect(throws: KeyStoreError.notDurable(InstanceFiles.stateFile)) { try failing.recover() }
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
        #expect(try world.plainStore().recover().outcome == .rolledForward)
        try expectLocked(world.directory, world.chip)
    }

    /// A journal whose deletion may not last is reported as pending, not as gone.
    @Test func aFolderThatDoesNotFlushAfterTheJournalsDeletionLeavesTheCleanupPending() async throws {
        let probe = try await KeyStoreWorld.make()
        defer { probe.cleanUp() }
        try probe.store.lock()
        let calls = probe.kills.calls
        let removal = try #require(calls.lastIndex { $0.name == "remove" && $0.path.hasSuffix("/" + KeyStoreName.journalFile) })
        #expect(calls[removal + 1] == KeyStoreKills.Call(name: "flush", path: probe.directory.path))

        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        world.kills.fail(call: removal + 2)
        let outcome = try world.store.lock()
        #expect(outcome.cleanupPending)
        #expect(try world.plainStore().recover().outcome == .nothing)
    }

    // MARK: The record's own write

    private func recordWorld() async throws -> (world: KeyStoreWorld, record: InstanceState) {
        let world = try await KeyStoreWorld.make()
        let record = try #require(try readRecord(world.directory))
        return (world, record)
    }

    private func logged(_ log: CallLog, failing fails: (@Sendable (String) -> Bool)? = nil) -> SnapshotFileOperations {
        let live = SnapshotFileOperations.live
        var io = live
        io.write = { data, url in
            log.add("write " + url.lastPathComponent)
            try live.write(data, url)
        }
        io.flush = { url in
            log.add("flush " + url.lastPathComponent)
            if fails?(url.lastPathComponent) == true { throw POSIXError(.EIO) }
            try live.flush(url)
        }
        io.rename = { source, destination in
            log.add("rename " + destination.lastPathComponent)
            try live.rename(source, destination)
        }
        return io
    }

    @Test func theRecordIsFlushedUnderItsTemporaryNameBeforeItIsPublished() async throws {
        let (world, record) = try await recordWorld()
        defer { world.cleanUp() }
        let log = CallLog()
        try InstanceFiles(directory: world.directory, io: logged(log)).write(record)
        let entries = log.entries
        #expect(entries.count == 4)
        let temporary = try #require(entries.first.flatMap { $0.hasPrefix("write ") ? String($0.dropFirst(6)) : nil })
        #expect(KeyStoreName.isTemporary(temporary) && temporary.hasPrefix(InstanceFiles.stateFile + "."))
        #expect(entries == [
            "write " + temporary, "flush " + temporary, "rename " + InstanceFiles.stateFile,
            "flush " + world.directory.lastPathComponent,
        ])
        #expect(!names(world.directory).contains(temporary))
    }

    @Test func aRecordWhoseTemporaryFileDoesNotFlushIsNotPublishedAndLeavesNothingBehind() async throws {
        let (world, record) = try await recordWorld()
        defer { world.cleanUp() }
        var changed = record
        changed.releaseID = "another-release"
        let before = try Data(contentsOf: world.directory.appendingPathComponent(InstanceFiles.stateFile))
        let io = logged(CallLog(), failing: { KeyStoreName.isTemporary($0) })
        #expect(throws: POSIXError.self) { try InstanceFiles(directory: world.directory, io: io).write(changed) }
        #expect(try Data(contentsOf: world.directory.appendingPathComponent(InstanceFiles.stateFile)) == before)
        #expect(!names(world.directory).contains { KeyStoreName.isTemporary($0) })
    }

    @Test func aRecordWhoseFolderDoesNotFlushIsAnErrorNotASuccess() async throws {
        let (world, record) = try await recordWorld()
        defer { world.cleanUp() }
        let folder = world.directory.lastPathComponent
        let io = logged(CallLog(), failing: { $0 == folder })
        #expect(throws: POSIXError.self) { try InstanceFiles(directory: world.directory, io: io).write(record) }
    }

    // MARK: Reading the record

    /// A launch that cannot tell whether the record names the store does not
    /// take that for "it does not": the journal stays.
    @Test func aRecordThatCannotBeReadAtRecoveryKeepsTheJournalOfACommittedLock() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        try world.store.lock()
        world.kills.captureNow()
        let commit = try #require(world.kills.calls.lastIndex { isRename($0, to: InstanceFiles.stateFile) })
        let restored = try world.crashed(at: world.kills.captures[commit + 1], name: "committed")
        var store = restored.store
        store.io.read = { url, count in
            if url.lastPathComponent == InstanceFiles.stateFile { throw POSIXError(.EIO) }
            return try SnapshotFileOperations.live.read(url, count)
        }
        #expect(throws: (any Error).self) { try store.recover() }
        #expect(names(restored.directory).contains(KeyStoreName.journalFile))
        let report = try restored.store.recover()
        #expect(report.outcome == .rolledForward)
        try expectLocked(restored.directory, restored.chip)
    }

    @Test func aRecordThatIsNotThereIsAbsentAndOnlyThat() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let files = InstanceFiles(directory: world.directory)
        #expect(try files.readState() != nil)
        try FileManager.default.removeItem(at: files.state)
        #expect(try files.readState() == nil)
        try Data("{".utf8).write(to: files.state)
        #expect(throws: InstanceError.self) { try files.readState() }
        var failing = SnapshotFileOperations.live
        failing.read = { _, _ in throw POSIXError(.EIO) }
        #expect(throws: InstanceError.self) { try InstanceFiles(directory: world.directory, io: failing).readState() }
    }
}

// MARK: Bounds and names (R14)

@Suite struct KeyStoreBoundsTests: HandJournals {
    /// A file of `size` bytes that takes no room: a hole, then its first bytes.
    private func hole(_ url: URL, size: UInt64, start: Data = Data()) throws {
        try start.write(to: url)
        let handle = try FileHandle(forWritingTo: url)
        defer { try? handle.close() }
        try handle.truncate(atOffset: size)
    }

    /// The store, and the log of what each read asked for: "<name> <count>".
    private func reading(_ store: GuestKeyStore, into log: CallLog) -> GuestKeyStore {
        var store = store
        let live = store.io.read
        store.io.read = { url, count in
            log.add("\(url.lastPathComponent) \(count)")
            return try live(url, count)
        }
        return store
    }

    private func asked(_ log: CallLog, of name: String) -> [Int] {
        log.entries.compactMap { entry in
            let parts = entry.split(separator: " ")
            return parts.count == 2 && parts[0] == name ? Int(parts[1]) : nil
        }
    }

    @Test func anIndexAndAJournalAreReadWithinTheLimitOfJSONMetadata() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        try hole(world.directory.appendingPathComponent(KeyStoreName.indexFile), size: 64 << 20)
        let log = CallLog()
        let store = reading(world.plainStore(), into: log)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try store.readIndex() }
        #expect(asked(log, of: KeyStoreName.indexFile) == [KeyStoreName.metadataLimit + 1])
        try hole(world.directory.appendingPathComponent(KeyStoreName.journalFile), size: 64 << 20)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.journalFile)) { try store.recover() }
        #expect(asked(log, of: KeyStoreName.journalFile) == [KeyStoreName.metadataLimit + 1])
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
    }

    @Test func theRecordIsReadWithinTheLimitOfJSONMetadata() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        try hole(world.directory.appendingPathComponent(InstanceFiles.stateFile), size: 64 << 20)
        let log = CallLog()
        var io = SnapshotFileOperations.live
        let live = io.read
        io.read = { url, count in
            log.add("\(url.lastPathComponent) \(count)")
            return try live(url, count)
        }
        #expect(throws: InstanceError.self) { try InstanceFiles(directory: world.directory, io: io).readState() }
        #expect(asked(log, of: InstanceFiles.stateFile) == [InstanceFiles.stateLimit + 1])
    }

    @Test func aRecoveryFileIsReadAtMostOneByteBeyondItsLength() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let (_, code) = try expectLocked(world.directory, world.chip)
        let name = try #require(readIndex(world.directory)?.generations.first?.recoveryFile)
        try hole(world.directory.appendingPathComponent(name), size: 64 << 20, start: Data("KNKS-RCVR".utf8))
        let log = CallLog()
        let store = reading(world.plainStore(), into: log)
        #expect(throws: KeyStoreError.damaged(name)) { try store.reseal(code: code) }
        #expect(asked(log, of: name) == [KeyStoreRecoveryFile.fileLength + 1])
    }

    @Test func aSealedFileIsReadWithinTheBoundOfAKeyFile() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let name = try #require(readIndex(world.directory)?.generations.first?.sealedFile)
        let file = world.directory.appendingPathComponent(name)
        let real = try Data(contentsOf: file)
        #expect(real.count <= KeyStoreName.keyFileLimit)
        try hole(file, size: 64 << 20, start: real)
        // A disk that went back to unlocked, and locks again: the sealed file is checked.
        var record = try #require(try readRecord(world.directory))
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        let log = CallLog()
        let store = reading(world.plainStore(), into: log)
        #expect(throws: KeyStoreError.damaged(name)) { try store.lock() }
        #expect(asked(log, of: name).allSatisfy { $0 <= KeyStoreName.keyFileLimit + 1 })
        #expect(!asked(log, of: name).isEmpty)
    }

    /// Whose a key file is, is in its first bytes: Erase and a rollback read no more.
    @Test func eraseReadsOnlyTheStartOfEachKeyFileHoweverLongItIs() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let name = try #require(readIndex(world.directory)?.generations.first?.sealedFile)
        let file = world.directory.appendingPathComponent(name)
        try hole(file, size: 64 << 20, start: try Data(contentsOf: file))
        try FileManager.default.removeItem(at: world.directory.appendingPathComponent(KeyStoreName.indexFile))
        let log = CallLog()
        try reading(world.plainStore(), into: log).erase()
        let keyFiles = log.entries.compactMap { entry -> Int? in
            let parts = entry.split(separator: " ")
            return parts.count == 2 && KeyStoreName.identity(ofFileNamed: String(parts[0])) != nil ? Int(parts[1]) : nil
        }
        #expect(!keyFiles.isEmpty && keyFiles.allSatisfy { $0 == KeyFileHeader.prefixLength })
        #expect(!names(world.directory).contains(name))
        #expect(world.chip.tags.isEmpty)
    }

    @Test func aRollbackOfALongFileAtAnOwnedNameReadsItsStartAndDeletesIt() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        let store = "11111111-1111-4111-8111-111111111111"
        let own = KeyStoreName.sealedFile(
            storeTag: KeyStoreName.storeTagHex(store)!, generation: 1, keyID: String(repeating: "b", count: 32), fileID: "cccccccc")
        let journal = handLock(store)
        try journal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        let header = try KeyStoreRecoveryFile.file(
            master: Data(count: 32), code: Data(count: 15), store: try #require(KeyStoreName.storeBytes(store)),
            generation: 1, nonce: Data(count: 12)).prefix(KeyFileHeader.prefixLength)
        try hole(world.directory.appendingPathComponent(own), size: 8 << 20, start: Data(header))
        let report = try world.plainStore().recover()
        #expect(report.outcome == .rolledBack && report.left.isEmpty)
        #expect(!names(world.directory).contains(own))
    }

    // MARK: Names

    @Test func theFilesOfAWriteInProgressAreRemovedAndNothingThatOnlyLooksLikeOneIs() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let id = "0123456789abcdef"
        let sealed = try #require(readIndex(world.directory)?.generations.first?.sealedFile)
        let doomed = [
            KeyStoreName.indexFile + ".tmp-" + id, KeyStoreName.triesFile + ".tmp-" + id, "instance.json.tmp-" + id,
            sealed + ".tmp-" + id,
        ]
        let kept = [
            "keystore-notes.tmp-" + id, "keystore.json.tmp-old", "instance.json.tmp-copy", "data.img.tmp-" + id,
            "keystore.json.tmp-" + id + ".bak", "keystore-saved-copy.json.tmp-" + id,
            // A line break ends a name no writer made: it is not covered by the last pattern.
            sealed + "\n.tmp-" + id, sealed + ".tmp-" + id + "\n", "instance.json\n.tmp-" + id,
        ]
        for name in doomed + kept { try Data("x".utf8).write(to: world.directory.appendingPathComponent(name)) }
        try world.plainStore().recover()
        let left = names(world.directory)
        #expect(doomed.allSatisfy { !left.contains($0) })
        #expect(kept.allSatisfy { left.contains($0) })
    }

    /// The store reads its own index against its own app: a chip tag of another
    /// app, or of another store, is damage and not a key to use or delete.
    @Test func anIndexNamingAnotherAppsKeyIsDamagedWhenTheStoreReadsIt() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        _ = try expectLocked(world.directory, world.chip)
        let indexURL = world.directory.appendingPathComponent(KeyStoreName.indexFile)
        let genuine = try Data(contentsOf: indexURL)
        var index = try #require(readIndex(world.directory))
        let tag = try #require(index.generations[0].seal?.tag)
        index.generations[0].seal?.tag = tag.replacingOccurrences(of: KeyStoreWorld.bundleID, with: "other.app")
        try index.encoded().write(to: indexURL)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try world.plainStore().lockCase() }
        try genuine.write(to: indexURL)
        _ = try world.plainStore().lockCase()
    }

    /// A lock of a store that has its keys owns the snapshot and nothing else: a
    /// journal that also owns the generation's recovery file is not one the writer
    /// made, and rolling it back would delete the recovery file.
    @Test func aRelockJournalThatOwnsTheLiveRecoveryFileIsUnreadableAndDeletesNothing() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let entry = try #require(readIndex(world.directory)?.generations.first)
        var record = try #require(try readRecord(world.directory))
        let store = try #require(record.keyStore?.store)
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        let snapshot = UUID().uuidString.lowercased()
        let journal = KeyStoreJournal(
            op: .lock, id: "0123456789abcdef", store: store, generation: entry.generation,
            owned: [.snapshot(snapshot), .file(entry.recoveryFile)], refs: [.index],
            snapshot: .init(id: snapshot, name: "x"))
        try journal.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.journalFile))
        let before = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.journalUnreadable) { try world.plainStore().recover() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == before)
        #expect(names(world.directory).contains(entry.recoveryFile))
    }

    /// What recovery would refuse to read is not published either.
    @Test func aJournalThatRecoveryWouldNotReadIsNotPublished() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        var journal = handLock()
        let plan = try #require(journal.snapshot)
        journal.owned = [.snapshot(plan.id), .file(recoveryName(Self.hand))]
        journal.refs = [.index]
        #expect(throws: KeyStoreError.damaged(KeyStoreName.journalFile)) { try world.plainStore().writeJournal(journal) }
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        try world.plainStore().writeJournal(handLock())
        #expect(names(world.directory).contains(KeyStoreName.journalFile))
    }

    /// A restored journal that gives up what the committed state names is not
    /// believed: nothing is deleted, and the journal stays.
    @Test func aRestoredJournalThatRetiresALiveNameIsUnreadableAndDeletesNothing() async throws {
        let (world, _) = try await lockedWorld()
        defer { world.cleanUp() }
        let (_, code) = try expectLocked(world.directory, world.chip)
        world.kills.reset()
        _ = try world.store.reseal(code: code, options: KeyStoreResealOptions(replaceSeal: true))
        let calls = world.kills.calls
        let commit = try #require(calls.lastIndex { $0.name == "rename" && $0.path.hasSuffix("/" + KeyStoreName.indexFile) })
        world.kills.captureNow()
        let restored = try world.crashed(at: world.kills.captures[commit + 1], name: "forged")
        defer { try? FileManager.default.removeItem(at: restored.directory) }
        let journalURL = restored.directory.appendingPathComponent(KeyStoreName.journalFile)
        var journal = try #require(KeyStoreJournal.decode(try Data(contentsOf: journalURL), bundleID: KeyStoreWorld.bundleID))
        let live = try #require(readIndex(restored.directory)?.generations.first?.sealedFile)
        journal.retire.append(.file(live))
        try journal.encoded().write(to: journalURL)
        let before = KeyStoreSnapshotState(directory: restored.directory, chip: restored.chip)
        #expect(throws: KeyStoreError.journalUnreadable) { try restored.store.recover() }
        #expect(KeyStoreSnapshotState(directory: restored.directory, chip: restored.chip) == before)
        #expect(names(restored.directory).contains(live))
    }
}

// MARK: The kill points the tests rely on are all kept

@Suite struct KeyStoreKillCaptureTests {
    private func issue(containing text: String) -> @Sendable (Issue) -> Bool {
        { issue in issue.comments.contains { $0.rawValue.contains(text) } }
    }

    /// A clone that cannot be made is a failed test: a crash point that is
    /// not kept is not tested, and a shorter list would pass every row.
    @Test func aCaptureThatCannotBeKeptFailsTheTest() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        world.kills.reset()
        try FileManager.default.removeItem(at: world.fixture.root.appendingPathComponent("captures"))
        try withKnownIssue("the clone has nowhere to go", {
            try world.kills.operations.flush(world.directory)
        }, matching: issue(containing: "was not kept"))
    }

    /// One capture before each instrumented call and one after the last.
    @Test func aRunKeepsOneCapturePerCallAndOneForTheEnd() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        world.kills.reset()
        try world.kills.operations.flush(world.directory)
        try world.kills.operations.flush(world.directory)
        world.kills.captureNow()
        #expect(world.kills.calls.count == 2)
        #expect(world.kills.captures.count == 3)
        withKnownIssue("a second end state is one capture too many", {
            world.kills.captureNow()
        }, matching: issue(containing: "captures for"))
    }

    /// The chip's calls are numbered and kept like the file calls.
    @Test func everyChipCallIsAKillPointToo() async throws {
        let world = try await KeyStoreWorld.make()
        defer { world.cleanUp() }
        world.kills.reset()
        let tag = "\(KeyStoreWorld.bundleID).keystore.0123456789abcdef.g1.seal.\(String(repeating: "a", count: 32))"
        _ = try world.kills.chipKeys.makeKey(tag: tag, role: .seal)
        try world.kills.chipKeys.deleteKey(tag: tag)
        world.kills.captureNow()
        #expect(world.kills.calls.map(\.name) == ["makeKey", "deleteKey"])
        #expect(world.kills.captures.count == 3)
    }
}

// MARK: Table K, from another app's keys (T8)

/// A disk that was locked by another app (another bundle id, or another signing)
/// and has come to this one: its index names keys that are not here, and the code
/// opens it. The other app's keys are never asked for, used or deleted.
@Suite struct KeyStoreElsewhereResealTests {
    static let original = "test.original"

    /// The disk as the first app left it, locked, and this app's empty chip over it.
    private func elsewhereDisk(seed: UInt8 = 1, originalSeed: UInt8 = 7) async throws -> (
        world: KeyStoreWorld, originalChip: SoftChipKeys, code: Data, master: Data, oldIndex: KeyStoreIndex
    ) {
        let world = try await KeyStoreWorld.make(seed: seed)
        let originalChip = SoftChipKeys()
        let original = GuestKeyStore(
            locations: world.locations, release: world.fixture.storage.release, bundleID: Self.original,
            chip: originalChip, entropy: CountingEntropy(seed: originalSeed).entropy)
        try original.lock()
        let index = try #require(readIndex(world.directory, bundleID: Self.original))
        let code = try recoveryCode(world.directory, originalChip, bundleID: Self.original)
        let master = try masterKey(world.directory, originalChip, bundleID: Self.original)
        return (world, originalChip, code, master, index)
    }

    /// The first generation's keys, as another app's tags that this app's chip holds by chance.
    private func plantTheOtherAppsTags(_ index: KeyStoreIndex, in chip: SoftChipKeys) throws -> [String] {
        let entry = try #require(index.generations.first)
        let tags = ChipRole.allCases.compactMap { entry.role($0)?.tag }
        for (tag, role) in zip(tags, ChipRole.allCases) { _ = try chip.makeKey(tag: tag, role: role) }
        return tags
    }

    @Test func theCodeOpensAnotherAppsDiskAndReplacesEveryRoleWithoutUsingTheOthersKeys() async throws {
        let (world, originalChip, code, master, oldIndex) = try await elsewhereDisk()
        defer { world.cleanUp() }
        let foreign = try plantTheOtherAppsTags(oldIndex, in: world.chip)
        let planted = world.chip.tagCalls.count
        let before = try #require(oldIndex.generations.first)
        let outcome = try world.store.reseal(code: code)
        #expect(outcome.replaced == [.seal, .pin, .code] && !outcome.repairedSealedFile && !outcome.codeNeedsPasscode)
        #expect(outcome.escrowScalar.count == 32 && !outcome.cleanupPending)
        // The index is this app's now, whole, with the same store, generation and recovery file.
        guard case .own(let index)? = try world.plainStore().readIndexReading() else {
            Issue.record("the index is not this app's after the re-seal")
            return
        }
        let entry = try #require(index.generations.first)
        #expect(index.store == oldIndex.store && index.nextGeneration == oldIndex.nextGeneration && entry.generation == 1)
        #expect(entry.recoveryFile == before.recoveryFile && entry.escrowPublicKey == before.escrowPublicKey)
        for role in ChipRole.allCases { #expect(entry.role(role)?.tag.hasPrefix(KeyStoreWorld.bundleID + ".") == true) }
        // The same master key and code, under this app's keys; the other app's files are gone.
        #expect(try masterKey(world.directory, world.chip) == master)
        #expect(try recoveryCode(world.directory, world.chip) == code)
        #expect(!names(world.directory).contains(try #require(before.sealedFile)))
        #expect(!names(world.directory).contains(try #require(before.codeFile)))
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        try expectLocked(world.directory, world.chip)
        // The other app's tags: not asked for, not deleted, and not retired.
        #expect(Array(world.chip.tagCalls.dropFirst(planted)).allSatisfy { call in !foreign.contains { call.hasSuffix($0) } })
        #expect(foreign.allSatisfy { world.chip.tags.contains($0) })
        #expect(originalChip.tags.count == 3)
        #expect(world.chip.tags.count == 6)
        #expect(try world.plainStore().lockCase() == .reuse(generation: 1))
    }

    @Test func theViewThenShowsTheCodeThroughTheNewCodeKey() async throws {
        let (world, _, code, _, _) = try await elsewhereDisk()
        defer { world.cleanUp() }
        // T8 first: the keys are another app's, so nothing is kept here, and a view shows none.
        #expect(try world.plainStore().viewCode() == .cannotShow(.keyAbsent))
        #expect(try world.plainStore().codeKeyState() == .notStored(.keyAbsent))
        #expect(world.chip.ownerChecksAsked == 0 && world.chip.calls.isEmpty)
        _ = try world.store.reseal(code: code)
        #expect(try world.plainStore().codeKeyState() == .stored)
        #expect(try world.plainStore().viewCode() == .code(code))
    }

    @Test func aDeviceWithoutAPasscodeReplacesSealAndPinOfAnotherAppsDiskAndKeepsNoCode() async throws {
        let (world, originalChip, code, master, oldIndex) = try await elsewhereDisk()
        defer { world.cleanUp() }
        let before = try #require(oldIndex.generations.first)
        let outcome = try world.store.reseal(code: code, options: KeyStoreResealOptions(passcodeSet: false))
        #expect(outcome.replaced == [.seal, .pin] && outcome.codeNeedsPasscode)
        let entry = try #require(readIndex(world.directory)?.generations.first)
        #expect(entry.code == nil && entry.codeFile == nil && entry.seal != nil && entry.pin != nil)
        // The other app's code file opens with none of this app's keys: it is gone, not named.
        #expect(!names(world.directory).contains(try #require(before.codeFile)))
        #expect(try masterKey(world.directory, world.chip) == master)
        #expect(world.chip.tags.count == 2 && originalChip.tags.count == 3)
        #expect(try world.plainStore().codeKeyState() == .notStored(.keyAbsent))
        // The passcode set and the code entered again: the code key is made, the rest stays.
        let again = try world.store.reseal(code: code)
        #expect(again.replaced == [.code] && !again.codeNeedsPasscode)
        #expect(try world.plainStore().viewCode() == .code(code))
        #expect(try masterKey(world.directory, world.chip) == master)
    }

    @Test func everyKillOfTheReSealFromAnotherAppsKeysLeavesTheOldDiskOrTheCommittedOne() async throws {
        let (world, originalChip, code, master, _) = try await elsewhereDisk()
        defer { world.cleanUp() }
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let rows = try exerciseEveryKill(
            in: world, old: old, isCommit: { isRename($0, to: KeyStoreName.indexFile) }, row: resealRow,
            committed: { directory, chip in
                let opened = try masterKey(directory, chip)
                let shown = try recoveryCode(directory, chip)
                #expect(opened == master)
                #expect(shown == code)
                #expect(chip.tags.count == 3)
                #expect(!names(directory).contains { KeyStoreName.isTemporary($0) })
            },
            run: { _ = try $0.reseal(code: code) })
        for label in ["K0", "K2", "K3", "K4"] { #expect(rows[label] == false, "\(label)") }
        for label in ["K5", "K6", "K7"] { #expect(rows[label] == true, "\(label)") }
        #expect(originalChip.tags.count == 3)
    }

    @Test func aKillAfterTheNewKeysAndBeforeTheCommitRollsBackWhileTheIndexIsStillAnotherAppsAndRecoveryDoesNotThrow() async throws {
        let (world, _, code, _, oldIndex) = try await elsewhereDisk()
        defer { world.cleanUp() }
        world.kills.reset()
        _ = try world.store.reseal(code: code)
        world.kills.captureNow()
        let calls = world.kills.calls
        let commit = try #require(calls.lastIndex { isRename($0, to: KeyStoreName.indexFile) })
        // Just before the commit: the journal, three new keys and two new files, the old index in place.
        let restored = try world.crashed(at: world.kills.captures[commit], name: "elsewhere")
        defer { try? FileManager.default.removeItem(at: restored.directory) }
        #expect(restored.chip.tags.count == 3)
        #expect(names(restored.directory).contains(KeyStoreName.journalFile))
        #expect(try restored.store.readIndexReading() == .elsewhere(oldIndex, bundleID: Self.original))
        let report = try restored.store.recover()
        #expect(report.outcome == .rolledBack && report.left.isEmpty)
        #expect(restored.chip.tags.isEmpty)
        #expect(!names(restored.directory).contains(KeyStoreName.journalFile))
        #expect(try restored.store.readIndexReading() == .elsewhere(oldIndex, bundleID: Self.original))
    }

    /// RS1, RS2 from another app's keys: the unlocked record over that app's index, then the
    /// re-seal and the lock. A kill anywhere leaves the disk unlocked until the lock's commit.
    @Test func aKillAnywhereInTheReSealFromAnotherAppsKeysThenTheLockLeavesTheDiskUnlockedUntilTheLocksCommit() async throws {
        let (world, _, code, master, _) = try await elsewhereDisk()
        defer { world.cleanUp() }
        var record = try #require(try readRecord(world.directory))
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        world.kills.reset()
        _ = try world.store.reseal(code: code)
        try world.store.lock()
        world.kills.captureNow()
        let calls = world.kills.calls
        let captures = world.kills.captures
        let commit = try #require(calls.lastIndex { isRename($0, to: InstanceFiles.stateFile) })
        var outcomes: Set<Bool> = []
        for (index, capture) in captures.enumerated() {
            let restored = try world.crashed(at: capture, name: "ers\(index)")
            defer { try? FileManager.default.removeItem(at: restored.directory) }
            try restored.store.recover()
            let locked = try readRecord(restored.directory)?.keyStore != nil
            #expect(locked == (index > commit), "after call \(index)")
            outcomes.insert(locked)
            if !locked {
                #expect(!names(restored.directory).contains(KeyStoreName.journalFile))
                // The person tries again: the re-seal (nothing to do once it committed), then the lock.
                _ = try restored.store.reseal(code: code)
                try restored.store.lock()
            }
            let (opened, shown) = try expectLocked(restored.directory, restored.chip, snapshots: 2)
            #expect(opened == master && shown == code)
        }
        #expect(outcomes == [true, false])
    }

    /// T8b: the disk's record is locked to one store and the key files of another store are in the
    /// folder. The other store's code recovers another copy, not this disk: nothing is read past
    /// the record, written or asked of the chip, whether that index is another app's or this one's.
    @Test(arguments: [true, false]) func aCodeOfAnotherStoreThanTheLockedRecordsRecoversNothing(otherIsAnotherApps: Bool) async throws {
        let (world, _, _, _, _) = try await elsewhereDisk()
        defer { world.cleanUp() }
        let other: KeyStoreWorld
        let otherCode: Data
        if otherIsAnotherApps {
            let disk = try await elsewhereDisk(seed: 2, originalSeed: 8)
            (other, otherCode) = (disk.world, disk.code)
        } else {
            let disk = try await lockedWorld(seed: 2)
            other = disk.world
            otherCode = try recoveryCode(other.directory, other.chip)
        }
        defer { other.cleanUp() }
        let mine = try #require(readIndex(world.directory, bundleID: Self.original))
        let theirs = try #require(readIndex(other.directory, bundleID: otherIsAnotherApps ? Self.original : KeyStoreWorld.bundleID))
        #expect(theirs.store != mine.store)
        // The other copy's key files and index come over the folder; the record stays this disk's.
        for name in names(other.directory) where name == KeyStoreName.indexFile || KeyStoreName.identity(ofFileNamed: name) != nil {
            let target = world.directory.appendingPathComponent(name)
            try? FileManager.default.removeItem(at: target)
            try FileManager.default.copyItem(at: other.directory.appendingPathComponent(name), to: target)
        }
        world.kills.reset()
        let before = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.noRecoveryFile) { try world.store.reseal(code: otherCode) }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == before)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
        #expect(world.chip.calls.isEmpty && world.chip.tagCalls.isEmpty && world.kills.calls.isEmpty)
    }

    /// The same for the generation: the record names a generation the index's first entry is not.
    @Test func aCodeForAGenerationOtherThanTheLockedRecordsRecoversNothing() async throws {
        let (world, _, code, _, _) = try await elsewhereDisk()
        defer { world.cleanUp() }
        var record = try #require(try readRecord(world.directory))
        record.keyStore?.generation += 1
        try InstanceFiles(directory: world.directory).write(record)
        world.kills.reset()
        let before = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.noRecoveryFile) { try world.store.reseal(code: code) }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == before)
        #expect(world.chip.calls.isEmpty && world.chip.tagCalls.isEmpty && world.kills.calls.isEmpty)
        #expect(!names(world.directory).contains(KeyStoreName.journalFile))
    }

    @Test func aWrongCodeOrAnEscrowKeyThatIsNotTheGenerationsChangesNothingAndAsksTheChipForNothing() async throws {
        let (world, _, code, _, oldIndex) = try await elsewhereDisk()
        defer { world.cleanUp() }
        world.kills.reset()
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        var wrong = code
        wrong[3] ^= 1
        #expect(throws: KeyStoreError.wrongCode) { try world.store.reseal(code: wrong) }
        // The index names another escrow key than the code derives: the recovery file opens, and is not accepted.
        var other = oldIndex
        let first = try #require(other.generations.first)
        let store = try #require(KeyStoreName.storeBytes(oldIndex.store))
        let escrow = try #require(KeyStoreRecoveryFile.escrowPublicKey(code: wrong, store: store, generation: 1))
        other.generations[0].escrowPublicKey = KeyStoreHex.encode(escrow)
        #expect(other.generations[0].escrowPublicKey != first.escrowPublicKey)
        try other.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.indexFile))
        let changed = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        #expect(throws: KeyStoreError.wrongCode) { try world.store.reseal(code: code) }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == changed)
        #expect(world.chip.calls.isEmpty && world.kills.calls.isEmpty)
        _ = old
    }

    /// The generations of an index of one app are that app's as a whole: once the first
    /// is this app's, the others name none of the other app's keys, and keep their files.
    @Test func theOtherGenerationsOfAnotherAppsIndexNameNoKeyOfItsAfterwards() async throws {
        let (world, _, code, _, oldIndex) = try await elsewhereDisk()
        defer { world.cleanUp() }
        var second = try #require(oldIndex.generations.first)
        second.generation = 2
        second.sealedFile = nil
        second.codeFile = nil
        second.recoveryFile = KeyStoreName.recoveryFile(storeTag: try #require(KeyStoreName.storeTagHex(oldIndex.store)), generation: 2)
        for role in ChipRole.allCases {
            guard var held = second.role(role) else { continue }
            held.tag = held.tag.replacingOccurrences(of: ".g1.", with: ".g2.")
            second.set(role, held)
        }
        var two = oldIndex
        two.nextGeneration = 3
        two.generations.append(second)
        try two.encoded().write(to: world.directory.appendingPathComponent(KeyStoreName.indexFile))
        guard case .elsewhere? = try world.plainStore().readIndexReading() else {
            Issue.record("the two-generation index is not another app's")
            return
        }
        _ = try world.store.reseal(code: code)
        guard case .own(let index)? = try world.plainStore().readIndexReading() else {
            Issue.record("the index is not this app's after the re-seal")
            return
        }
        #expect(index.generations.count == 2)
        let kept = try #require(index.entry(2))
        #expect(kept.seal == nil && kept.pin == nil && kept.code == nil && kept.recoveryFile == second.recoveryFile)
        #expect(try #require(index.entry(1)).seal != nil)
    }

    @Test func aCodeFileThatDoesNotReadBackAsMadeEndsTheReSealOldFromAnotherAppsKeys() async throws {
        let (world, _, code, _, _) = try await elsewhereDisk()
        defer { world.cleanUp() }
        let old = KeyStoreSnapshotState(directory: world.directory, chip: world.chip)
        let plain = world.kills.operations
        var io = plain
        io.read = { url, count in
            let data = try plain.read(url, count)
            // The read-back reads the whole file; a rollback reads only the start of it.
            let whole = count > KeyFileHeader.prefixLength
            return whole && url.lastPathComponent.hasSuffix(".code") && !data.isEmpty
                ? Data(data.dropLast()) + Data([data.last! ^ 1]) : data
        }
        var store = world.store
        store.io = io
        #expect(throws: KeyStoreError.readBackFailed) { try store.reseal(code: code) }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: world.chip) == old)
    }
}

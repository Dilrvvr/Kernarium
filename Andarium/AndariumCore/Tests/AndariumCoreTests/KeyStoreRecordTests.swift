// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

private let storeA = "01234567-89ab-4cde-8f01-23456789abcd"
private let storeB = "11111111-1111-4111-8111-111111111111"

private func release(_ id: String = "rel-a", build: Int = 100, sha: String = String(repeating: "a", count: 64)) -> ReleaseIdentity {
    ReleaseIdentity(
        releaseID: id, buildFingerprint: "fp-\(id)", buildNumber: build, securityPatch: "2026-10-01",
        systemDiskSHA256: sha, dataLayout: 1, minimumGiB: 4, defaultGiB: 8, maximumGiB: 64, isUnsignedProof: false
    )
}

private func root() throws -> URL {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent("andarium-keystore-record-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
    return url
}

/// A started guest, locked with `store`, generation 1.
private func lockedGuest(phase: InstanceState.KeyStoreRecord.Phase = .committed) throws -> (InstanceFiles, URL, ReleaseIdentity) {
    let base = try root()
    let files = InstanceFiles(directory: base.appendingPathComponent("Guest"))
    let first = release()
    try files.apply(try files.decide(for: first), release: first)
    try Data("android data".utf8).write(to: files.data)
    var state = try #require(try files.readState())
    state.keyStore = .init(store: storeA, generation: 1, phase: phase)
    try files.write(state)
    return (files, base, first)
}

private func raw(_ files: InstanceFiles) throws -> [String: Any] {
    try #require(try JSONSerialization.jsonObject(with: Data(contentsOf: files.state)) as? [String: Any])
}

struct KeyStoreRecordTests {
    @Test func aLockedRecordIsSchema3AndRoundTripsWithItsLockAndItsMilestone() throws {
        let (files, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        var state = try #require(try files.readState())
        state.keyStore?.milestones.swept = .init(store: storeA, generation: 1, version: 2)
        state.keyStore?.phase = .started
        try files.write(state)
        let object = try raw(files)
        #expect(object["schema"] as? Int == 3)
        #expect(Set(object.keys) == InstanceState.keys.union(["key_store"]))
        let lock = try #require(object["key_store"] as? [String: Any])
        #expect(lock["store"] as? String == storeA && lock["generation"] as? Int == 1 && lock["level"] as? Int == 1)
        #expect(lock["phase"] as? String == "started")
        let again = try #require(try files.readState())
        #expect(again == state)
        #expect(again.keyStore?.milestones.swept?.version == 2)
    }

    @Test func aRecordWithoutALockKeepsItsSchemaAndHasNoKeyStoreKey() throws {
        let base = try root()
        defer { try? FileManager.default.removeItem(at: base) }
        let files = InstanceFiles(directory: base.appendingPathComponent("Guest"))
        let first = release()
        try files.apply(try files.decide(for: first), release: first)
        var object = try raw(files)
        #expect(object["schema"] as? Int == 1 && object["key_store"] == nil)
        #expect(Set(object.keys) == InstanceState.keys)
        // An unsigned proof stays schema 2.
        var state = try #require(try files.readState())
        state.isUnsignedProof = true
        try files.write(state)
        object = try raw(files)
        #expect(object["schema"] as? Int == 2 && object["key_store"] == nil)
    }

    @Test func aReaderRefusesWhatTheSchemaAndTheLockDoNotAgreeOn() throws {
        let (files, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let good = try Data(contentsOf: files.state)
        func attempt(_ change: (inout [String: Any]) -> Void) throws -> Bool {
            var object = try #require(try JSONSerialization.jsonObject(with: good) as? [String: Any])
            change(&object)
            try JSONSerialization.data(withJSONObject: object).write(to: files.state)
            defer { try? good.write(to: files.state) }
            return (try? files.readState()) != nil
        }
        #expect(try attempt { _ in })
        #expect(try !attempt { $0["schema"] = 1 }, "a lock in a schema 1 record")
        #expect(try !attempt { $0["schema"] = 2; $0["unsigned_proof"] = true }, "a lock in a schema 2 record")
        #expect(try !attempt { $0.removeValue(forKey: "key_store") }, "schema 3 with no lock")
        #expect(try !attempt { $0["schema"] = 4 })
        func lock(_ change: @escaping (inout [String: Any]) -> Void) -> (inout [String: Any]) -> Void {
            { object in
                var inner = object["key_store"] as? [String: Any] ?? [:]
                change(&inner)
                object["key_store"] = inner
            }
        }
        #expect(try !attempt(lock { $0["level"] = 2 }), "a level this reader does not know")
        #expect(try !attempt(lock { $0["level"] = 0 }))
        #expect(try !attempt(lock { $0["generation"] = 0 }))
        #expect(try !attempt(lock { $0["store"] = "not a store" }))
        #expect(try !attempt(lock { $0["store"] = storeA.uppercased() }))
        #expect(try !attempt(lock { $0["phase"] = "later" }))
        #expect(try !attempt(lock { $0.removeValue(forKey: "level") }))
        #expect(try attempt(lock { $0.removeValue(forKey: "milestones") }), "milestones are optional")
    }

    /// A lock of a kind this version does not know is said in the key store's
    /// words, which live in one place.
    @Test func aLockOfAnUnknownKindIsSaidInTheKeyStoreWords() throws {
        let (files, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        var object = try #require(try JSONSerialization.jsonObject(with: Data(contentsOf: files.state)) as? [String: Any])
        var lock = try #require(object["key_store"] as? [String: Any])
        lock["level"] = 2
        object["key_store"] = lock
        try JSONSerialization.data(withJSONObject: object).write(to: files.state)
        #expect(throws: InstanceError.state(KeyStoreWords.keyStoreOfUnknownKind)) { try files.readState() }
    }

    @Test func theLockSurvivesAnUpdateARetryABootAndACompletion() throws {
        let (files, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let second = release("rel-b", build: 200, sha: String(repeating: "b", count: 64))
        let updated = try files.apply(try files.decide(for: second), release: second)
        #expect(updated.keyStore == .init(store: storeA, generation: 1))
        #expect(updated.pendingUpdate?.from.keyStore == .init(store: storeA, generation: 1))
        let origin = try #require(try raw(files)["pending_update"] as? [String: Any])
        #expect(((origin["from"] as? [String: Any])?["key_store"] as? [String: Any])?["store"] as? String == storeA)

        let retry = try files.decide(for: second, flags: InstanceFlags(retry: true))
        let retried = try files.apply(retry, release: second)
        #expect(retried.keyStore == updated.keyStore && retried.pendingUpdate?.from.keyStore == updated.keyStore)

        // The first good start moves `committed` to `started`, and ends the update.
        let booted = try files.booted(release: second)
        #expect(booted.keyStore?.phase == .started && booted.pendingUpdate == nil)
        #expect(try files.readState()?.keyStore?.phase == .started)
        // A second boot of the same record writes nothing.
        let before = try Data(contentsOf: files.state)
        try files.booted(release: second)
        #expect(try Data(contentsOf: files.state) == before)

        let done = try files.complete(release: second)
        #expect(done.keyStore?.phase == .started && done.lastCompleted?.releaseID == "rel-b")

        // The plain boot of the same release goes on with the lock.
        let boot = try files.decide(for: second)
        #expect(boot.action == .boot)
        #expect(try files.apply(boot, release: second).keyStore?.phase == .started)
    }

    @Test func aRestoreOfAnUpdatePutsBackTheLockTheUpdateBeganWith() throws {
        let (files, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let second = release("rel-b", build: 200, sha: String(repeating: "b", count: 64))
        try files.apply(try files.decide(for: second), release: second)
        // The update's start changed the lock (a re-lock to another store) before the restore.
        var during = try #require(try files.readState())
        during.keyStore = .init(store: storeB, generation: 4, phase: .started)
        try files.write(during)
        let restore = try files.decide(for: second, flags: InstanceFlags(restoreSnapshot: true))
        let restored = try files.apply(restore, release: second)
        #expect(restored.keyStore == .init(store: storeA, generation: 1))
        #expect(try files.readState()?.keyStore == .init(store: storeA, generation: 1))
        #expect(restored.releaseID == "rel-a" && restored.pendingUpdate == nil)
        // A guest that was unlocked when the update began comes back unlocked.
        let (other, otherBase, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: otherBase) }
        var unlocked = try #require(try other.readState())
        unlocked.keyStore = nil
        try other.write(unlocked)
        try other.apply(try other.decide(for: second), release: second)
        var locked = try #require(try other.readState())
        locked.keyStore = .init(store: storeB, generation: 1)
        try other.write(locked)
        let back = try other.apply(try other.decide(for: second, flags: InstanceFlags(restoreSnapshot: true)), release: second)
        #expect(back.keyStore == nil)
        #expect(try raw(other)["schema"] as? Int == 1)
    }

    @Test func theSweptMilestoneIsKeptOnlyForTheDisksStoreAndGeneration() throws {
        let (files, base, first) = try lockedGuest(phase: .started)
        defer { try? FileManager.default.removeItem(at: base) }
        var done = try files.complete(release: first, swept: .init(store: storeB, generation: 1, version: 1))
        #expect(done.keyStore?.milestones.swept == nil)
        done = try files.complete(release: first, swept: .init(store: storeA, generation: 2, version: 1))
        #expect(done.keyStore?.milestones.swept == nil)
        done = try files.complete(release: first, swept: .init(store: storeA, generation: 1, version: 3))
        #expect(done.keyStore?.milestones.swept == .init(store: storeA, generation: 1, version: 3))
        // A later completion that learnt nothing keeps it.
        done = try files.complete(release: first)
        #expect(done.keyStore?.milestones.swept?.version == 3)
        // An unlocked record keeps none.
        let (other, otherBase, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: otherBase) }
        var unlocked = try #require(try other.readState())
        unlocked.keyStore = nil
        try other.write(unlocked)
        let result = try other.complete(release: first, swept: .init(store: storeA, generation: 1, version: 1))
        #expect(result.keyStore == nil)
    }

    @Test func aResetCreatesAnUnlockedRecordAndRemovesEveryKeyStoreFile() throws {
        let (files, base, first) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let directory = files.directory
        for name in [
            "keystore.json", "keystore-tries.json", "keystore-journal.json",
            "keystore-01c5ae875d885885-g1.recovery",
        ] {
            try Data("x".utf8).write(to: directory.appendingPathComponent(name))
        }
        let reset = try files.decide(for: first, flags: InstanceFlags(reset: true))
        let created = try files.apply(reset, release: first)
        #expect(created.keyStore == nil)
        let left = try FileManager.default.contentsOfDirectory(atPath: directory.path).filter { $0.hasPrefix("keystore") }
        #expect(left.isEmpty)
    }

    @Test func removeAllKeepsTheKeyStoresJournalOnlyWhenTheEraseAsksForIt() throws {
        let (files, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let directory = files.directory
        for name in ["keystore.json", "keystore-journal.json", "keystore-01c5ae875d885885-g1.recovery"] {
            try Data("x".utf8).write(to: directory.appendingPathComponent(name))
        }
        try files.removeAll(keepingKeyStoreJournal: true)
        #expect(try FileManager.default.contentsOfDirectory(atPath: directory.path) == ["keystore-journal.json"])
        try files.removeAll()
        #expect(try FileManager.default.contentsOfDirectory(atPath: directory.path).isEmpty)
    }

    // MARK: The journal's own entry

    /// Every call of a closure that cannot be told apart from another: what an erase removes.
    private final class Removals: @unchecked Sendable {
        private let lock = NSLock()
        private var names: [String] = []
        func add(_ name: String) { lock.lock(); names.append(name); lock.unlock() }
        var all: [String] { lock.lock(); defer { lock.unlock() }; return names }
    }

    private func listing(
        _ entries: [String], in base: URL, removals: Removals,
        inspect: (@Sendable (URL) throws -> FileFacts)? = nil
    ) -> InstanceFiles {
        var io = SnapshotFileOperations.live
        io.list = { _ in entries }
        if let inspect { io.inspect = inspect }
        io.remove = { removals.add($0.lastPathComponent) }
        return InstanceFiles(directory: base, io: io)
    }

    @Test func anEraseThatKeepsItsJournalRemovesAnotherSpellingOfItsName() throws {
        let (_, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let removals = Removals()
        let files = listing(["keystore-journal.json", "KeyStore-Journal.json", "instance.json"], in: base, removals: removals)
        try files.removeAll(keepingKeyStoreJournal: true)
        #expect(removals.all.contains("KeyStore-Journal.json"))
        #expect(removals.all.contains("instance.json"))
        #expect(!removals.all.contains("keystore-journal.json"))
    }

    /// A volume that does not tell letter cases apart lists the one spelling the path reaches.
    @Test func anEraseThatKeepsItsJournalKeepsTheOneSpellingItsPathReaches() throws {
        let (_, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let removals = Removals()
        try Data("x".utf8).write(to: base.appendingPathComponent("keystore-journal.json"))
        let files = listing(["Keystore-Journal.json"], in: base, removals: removals)
        try files.removeAll(keepingKeyStoreJournal: true)
        #expect(!removals.all.contains("Keystore-Journal.json"))
    }

    @Test func anEraseThatKeepsItsJournalRemovesASpellingTheJournalsPathDoesNotReach() throws {
        let (_, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let removals = Removals()
        let files = listing(["Keystore-Journal.json"], in: base, removals: removals)
        try files.removeAll(keepingKeyStoreJournal: true)
        #expect(removals.all.contains("Keystore-Journal.json"))
    }

    /// An entry whose path cannot be looked up is not known to be another file: nothing is removed.
    @Test func anEraseThatCannotLookUpItsJournalsPathRemovesNothing() throws {
        let (_, base, _) = try lockedGuest()
        defer { try? FileManager.default.removeItem(at: base) }
        let removals = Removals()
        let files = listing(["Keystore-Journal.json", "instance.json"], in: base, removals: removals) { _ in
            throw POSIXError(.EIO)
        }
        #expect(throws: POSIXError.self) { try files.removeAll(keepingKeyStoreJournal: true) }
        #expect(removals.all.isEmpty)
    }

    /// The device's volume lists both spellings as two files.
    @Test(.enabled(if: caseSensitiveBase != nil))
    func anEraseOnAVolumeThatTellsCasesApartLeavesOnlyTheJournal() throws {
        let base = try #require(Self.caseSensitiveBase).appendingPathComponent("journal-cases-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: base, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: base) }
        for name in ["keystore-journal.json", "KeyStore-Journal.JSON"] {
            try Data("x".utf8).write(to: base.appendingPathComponent(name))
        }
        try InstanceFiles(directory: base).removeAll(keepingKeyStoreJournal: true)
        #expect(try FileManager.default.contentsOfDirectory(atPath: base.path) == ["keystore-journal.json"])
    }

    private static let caseSensitiveBase: URL? = {
        let candidates = [ProcessInfo.processInfo.environment["ANDARIUM_CASE_SENSITIVE_DIRECTORY"]
            .map { URL(fileURLWithPath: $0, isDirectory: true) }, FileManager.default.temporaryDirectory]
        return candidates.compactMap { $0 }.first {
            (try? $0.resourceValues(forKeys: [.volumeSupportsCaseSensitiveNamesKey]))?
                .volumeSupportsCaseSensitiveNames == true
        }
    }()
}

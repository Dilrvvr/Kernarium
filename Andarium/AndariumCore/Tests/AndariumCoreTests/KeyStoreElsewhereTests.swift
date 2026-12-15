// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation
import Testing
@testable import AndariumCore

/// An index whose chip keys belong to another app (a reinstall under another
/// bundle id, or another signing) is T8, "keys elsewhere", and not damage.
@Suite struct KeyStoreElsewhereTests {
    static let other = "test.reinstall"

    private func lockedDisk() async throws -> (world: KeyStoreWorld, store: String, data: Data, index: KeyStoreIndex) {
        let world = try await KeyStoreWorld.make()
        let outcome = try world.store.lock()
        let data = try Data(contentsOf: world.directory.appendingPathComponent(KeyStoreName.indexFile))
        let index = try #require(KeyStoreIndex.decode(data, bundleID: KeyStoreWorld.bundleID))
        return (world, outcome.store, data, index)
    }

    /// The app that was installed again under another bundle id: its own, empty, chip.
    private func reinstalled(_ world: KeyStoreWorld, bundleID: String = other) -> (store: GuestKeyStore, chip: SoftChipKeys) {
        let chip = SoftChipKeys()
        return (
            GuestKeyStore(
                locations: world.locations, release: world.fixture.storage.release, bundleID: bundleID, chip: chip,
                entropy: CountingEntropy(seed: 5).entropy), chip
        )
    }

    private func encoded(_ index: KeyStoreIndex) throws -> Data { try index.encoded() }

    private func renaming(_ index: KeyStoreIndex, _ roles: Set<ChipRole>, to bundleID: String) -> KeyStoreIndex {
        var index = index
        for at in index.generations.indices {
            for role in roles {
                guard var held = index.generations[at].role(role) else { continue }
                held.tag = held.tag.replacingOccurrences(of: KeyStoreWorld.bundleID, with: bundleID)
                index.generations[at].set(role, held)
            }
        }
        return index
    }

    /// `index` with a second generation, of the keys of `bundleID`, named as the writer names it.
    private func withSecondGeneration(_ index: KeyStoreIndex, bundleID: String) throws -> KeyStoreIndex {
        var second = index.generations[0]
        second.generation = 2
        second.sealedFile = nil
        second.codeFile = nil
        second.recoveryFile = KeyStoreName.recoveryFile(
            storeTag: try #require(KeyStoreName.storeTagHex(index.store)), generation: 2)
        for role in ChipRole.allCases {
            guard var held = second.role(role) else { continue }
            held.tag = held.tag.replacingOccurrences(of: ".g1.", with: ".g2.")
                .replacingOccurrences(of: KeyStoreWorld.bundleID, with: bundleID)
            second.set(role, held)
        }
        var two = index
        two.nextGeneration = 3
        two.generations.append(second)
        return two
    }

    // MARK: The decoder

    @Test func anIndexOfAnotherBundleIdIsKeysElsewhereAndNotUnreadable() async throws {
        let (world, _, data, index) = try await lockedDisk()
        defer { world.cleanUp() }
        #expect(KeyStoreIndex.read(data, bundleID: KeyStoreWorld.bundleID) == .own(index))
        #expect(KeyStoreIndex.read(data, bundleID: Self.other) == .elsewhere(index, bundleID: KeyStoreWorld.bundleID))
        // The scoped decoder that deletions and recovery rely on still reads only its own.
        #expect(KeyStoreIndex.decode(data, bundleID: KeyStoreWorld.bundleID) == index)
        #expect(KeyStoreIndex.decode(data, bundleID: Self.other) == nil)
    }

    @Test func anIndexOfAnotherBundleIdIsReadWhateverTheOtherIdIs() async throws {
        let (world, _, _, index) = try await lockedDisk()
        defer { world.cleanUp() }
        // The writer's app has a longer id, or this one is a part of it.
        for written in ["a.b", "x.test.andarium", "test.andarium.extra", "test", "Com.Example-App.v2"] {
            let data = try encoded(renaming(index, Set(ChipRole.allCases), to: written))
            #expect(
                KeyStoreIndex.read(data, bundleID: KeyStoreWorld.bundleID).elsewhereBundle == written, "\(written)")
        }
    }

    @Test func anIndexOfNoOneIsUnreadable() async throws {
        let (world, store, _, index) = try await lockedDisk()
        defer { world.cleanUp() }
        let here = KeyStoreWorld.bundleID
        // Keys of two apps in one index, or of this one and another.
        let seal = try encoded(renaming(index, [.seal], to: "a.app"))
        #expect(KeyStoreIndex.read(seal, bundleID: here) == .unreadable)
        #expect(KeyStoreIndex.read(seal, bundleID: "a.app") == .unreadable)
        var two = renaming(index, [.seal], to: "a.app")
        two = renaming(two, [.pin, .code], to: "b.app")
        #expect(KeyStoreIndex.read(try encoded(two), bundleID: here) == .unreadable)
        #expect(KeyStoreIndex.read(try encoded(two), bundleID: "c.app") == .unreadable)
        // A tag of another app that names another store.
        var stray = renaming(index, Set(ChipRole.allCases), to: Self.other)
        let tag = try #require(stray.generations[0].seal?.tag)
        stray.generations[0].seal?.tag = tag.replacingOccurrences(of: store, with: "00000000-0000-4000-8000-000000000000")
        #expect(KeyStoreIndex.read(try encoded(stray), bundleID: here) == .unreadable)
        // A tag that is not a writer's tag, whoever's app it names.
        for bad in [
            "..keystore.\(store).g1.seal.\(String(repeating: "a", count: 32))",
            "a b.keystore.\(store).g1.seal.\(String(repeating: "a", count: 32))",
            "a_b.keystore.\(store).g1.seal.\(String(repeating: "a", count: 32))",
            ".a.keystore.\(store).g1.seal.\(String(repeating: "a", count: 32))",
            "a..b.keystore.\(store).g1.seal.\(String(repeating: "a", count: 32))",
            "a.keystore.\(store).g1.seal.\(String(repeating: "A", count: 32))",
            "a.keystore.\(store).g0.seal.\(String(repeating: "a", count: 32))",
            "a.keystore.\(store).g1.escrow.\(String(repeating: "a", count: 32))",
            "a.keystore.\(store).g1.seal.\(String(repeating: "a", count: 32))\n",
            "a.keystore.\(store).g1.seal.\(String(repeating: "a", count: 31))",
            "keystore.\(store).g1.seal.\(String(repeating: "a", count: 32))",
        ] {
            var broken = renaming(index, [.pin, .code], to: "a")
            broken.generations[0].seal?.tag = bad
            #expect(KeyStoreIndex.read(try encoded(broken), bundleID: here) == .unreadable, "\(bad.debugDescription)")
        }
        // The generation's names are the writer's, whoever's keys it names.
        var renamed = renaming(index, Set(ChipRole.allCases), to: Self.other)
        renamed.generations[0].recoveryFile = KeyStoreName.recoveryFile(
            storeTag: try #require(KeyStoreName.storeTagHex(store)), generation: 2)
        #expect(KeyStoreIndex.read(try encoded(renamed), bundleID: here) == .unreadable)
        // An index of another version, or one that does not hold together, is nobody's.
        var versioned = renaming(index, Set(ChipRole.allCases), to: Self.other)
        versioned.version = 2
        #expect(KeyStoreIndex.read(try encoded(versioned), bundleID: here) == .unreadable)
        var future = renaming(index, Set(ChipRole.allCases), to: Self.other)
        future.nextGeneration = 1
        #expect(KeyStoreIndex.read(try encoded(future), bundleID: here) == .unreadable)
        #expect(KeyStoreIndex.read(Data("[]".utf8), bundleID: here) == .unreadable)
        #expect(KeyStoreIndex.read(Data(), bundleID: here) == .unreadable)
    }

    @Test func anIndexOfSeveralGenerationsIsOneAppsAsAWhole() async throws {
        let (world, _, _, index) = try await lockedDisk()
        defer { world.cleanUp() }
        let here = KeyStoreWorld.bundleID
        let own = try withSecondGeneration(index, bundleID: here)
        #expect(KeyStoreIndex.read(try encoded(own), bundleID: here) == .own(own))
        #expect(KeyStoreIndex.read(try encoded(own), bundleID: Self.other) == .elsewhere(own, bundleID: here))
        let away = renaming(try withSecondGeneration(index, bundleID: Self.other), Set(ChipRole.allCases), to: Self.other)
        #expect(KeyStoreIndex.read(try encoded(away), bundleID: here) == .elsewhere(away, bundleID: Self.other))
        // One generation of this app's keys and one of another's, in either order.
        let mixed = try withSecondGeneration(index, bundleID: Self.other)
        #expect(KeyStoreIndex.read(try encoded(mixed), bundleID: here) == .unreadable)
        #expect(KeyStoreIndex.read(try encoded(mixed), bundleID: Self.other) == .unreadable)
        var swapped = mixed
        swapped.generations = [mixed.generations[1], mixed.generations[0]]
        #expect(KeyStoreIndex.read(try encoded(swapped), bundleID: here) == .unreadable)
        #expect(KeyStoreIndex.read(try encoded(swapped), bundleID: Self.other) == .unreadable)
        // Keys of two other apps.
        var third = renaming(index, Set(ChipRole.allCases), to: "a.app")
        let second = try withSecondGeneration(renaming(index, Set(ChipRole.allCases), to: "b.app"), bundleID: "b.app")
        third.nextGeneration = 3
        third.generations.append(second.generations[1])
        #expect(KeyStoreIndex.read(try encoded(third), bundleID: here) == .unreadable)
    }

    @Test func anIndexWhoseKeysAreThisAppsButWhoseNamesAreNotTheWritersIsNotKeysElsewhere() async throws {
        let (world, store, _, index) = try await lockedDisk()
        defer { world.cleanUp() }
        var renamed = index
        renamed.generations[0].recoveryFile = KeyStoreName.recoveryFile(
            storeTag: try #require(KeyStoreName.storeTagHex(store)), generation: 2)
        #expect(KeyStoreIndex.read(try encoded(renamed), bundleID: KeyStoreWorld.bundleID) == .unreadable)
    }

    @Test func anIndexWithNoKeyIsThisAppsOwnWhoeverReadsIt() async throws {
        let (world, _, _, index) = try await lockedDisk()
        defer { world.cleanUp() }
        // A rebuilt index (K2b) names no role yet.
        var rebuilt = index
        for role in ChipRole.allCases { rebuilt.generations[0].set(role, nil) }
        #expect(KeyStoreIndex.read(try encoded(rebuilt), bundleID: Self.other) == .own(rebuilt))
        #expect(KeyStoreIndex.read(try encoded(rebuilt), bundleID: KeyStoreWorld.bundleID) == .own(rebuilt))
    }

    @Test func theBundleIdOfATagIsAReverseDNSNameInFrontOfTheWritersTail() {
        let store = "01234567-89ab-4def-8123-456789abcdef"
        let tail = ".keystore.\(store).g7.code.\(String(repeating: "0", count: 32))"
        #expect(KeyStoreName.bundleID(ofChipTag: "com.example.app" + tail, store: store) == "com.example.app")
        #expect(KeyStoreName.bundleID(ofChipTag: "app" + tail, store: store) == "app")
        #expect(KeyStoreName.bundleID(ofChipTag: "my-app.v2" + tail, store: store) == "my-app.v2")
        #expect(KeyStoreName.bundleID(ofChipTag: "com.example.app" + tail, store: "00000000-0000-4000-8000-000000000000") == nil)
        #expect(KeyStoreName.bundleID(ofChipTag: "" + tail, store: store) == nil)
        #expect(KeyStoreName.bundleID(ofChipTag: "com.example.app" + tail + "0", store: store) == nil)
        #expect(KeyStoreName.bundleID(ofChipTag: "com.example.app" + tail + "\n", store: store) == nil)
        // Nothing but a bundle id, a dot and the tail: no stray prefix, empty label or foreign character.
        for bad in ["a b", "_a", "a_b", ".a", "a.", "a..b", "a/b", "é", "a\nb", "x ", " x"] {
            #expect(KeyStoreName.bundleID(ofChipTag: bad + tail, store: store) == nil, "\(bad.debugDescription)")
        }
        // The writer's roles, generations and key ids, and no others.
        let id = String(repeating: "a", count: 32)
        for role in ["seal", "pin", "code"] {
            #expect(KeyStoreName.bundleID(ofChipTag: "a.keystore.\(store).g12.\(role).\(id)", store: store) == "a")
        }
        for generation in ["g0", "g01", "g", "g-1", "g1234567890", "1", "G1"] {
            #expect(
                KeyStoreName.bundleID(ofChipTag: "a.keystore.\(store).\(generation).seal.\(id)", store: store) == nil,
                "\(generation)")
        }
        #expect(KeyStoreName.bundleID(ofChipTag: "a.keystore.\(store).g123456789.seal.\(id)", store: store) == "a")
        for role in ["escrow", "recovery", "Seal", "", "sealpin"] {
            #expect(KeyStoreName.bundleID(ofChipTag: "a.keystore.\(store).g1.\(role).\(id)", store: store) == nil, "\(role)")
        }
        for key in [String(repeating: "a", count: 31), String(repeating: "a", count: 33), String(repeating: "A", count: 32), String(repeating: "g", count: 32)] {
            #expect(KeyStoreName.bundleID(ofChipTag: "a.keystore.\(store).g1.seal.\(key)", store: store) == nil, "\(key)")
        }
        #expect(KeyStoreName.bundleID(ofChipTag: "a.keystore.\(store.uppercased()).g1.seal.\(id)", store: store) == nil)
    }

    // MARK: The store

    @Test func aReinstallUnderAnotherBundleIdIsKeysElsewhereNotDamagedAndChangesNothing() async throws {
        let (world, _, data, index) = try await lockedDisk()
        defer { world.cleanUp() }
        let (store, chip) = reinstalled(world)
        let before = KeyStoreSnapshotState(directory: world.directory, chip: chip)
        #expect(try store.readIndexReading() == .elsewhere(index, bundleID: KeyStoreWorld.bundleID))
        #expect(throws: KeyStoreError.keysElsewhere) { try store.readIndex() }
        #expect(try store.recover().outcome == .nothing)
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: chip) == before)
        #expect(try Data(contentsOf: world.directory.appendingPathComponent(KeyStoreName.indexFile)) == data)
        // The words are the existing ones: no screen text is added for the state.
        #expect(KeyStoreError.keysElsewhere.errorDescription == KeyStoreWords.needsCode)
        // The same folder under the first app's own id is its own.
        #expect(try world.plainStore().readIndexReading() == .own(index))
    }

    @Test func aDiskOfAnotherAppsKeysNeedsTheCodeBeforeALockWhateverTheChipHolds() async throws {
        let (world, _, _, _) = try await lockedDisk()
        defer { world.cleanUp() }
        // The reinstalled app has the first app's keys by a chance of the keychain: the
        // names are of another app, and no key of them is looked up here.
        let (store, chip) = reinstalled(world)
        for tag in world.chip.tags { _ = try chip.makeKey(tag: tag, role: .seal) }
        let locked = KeyStoreSnapshotState(directory: world.directory, chip: chip)
        #expect(try store.lockCase() == .needsCode(generation: 1))
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: chip) == locked)
        #expect(!chip.calls.contains("publicKey"))
        // Unlocked, as after a restore of the snapshot taken before locking.
        var record = try #require(try InstanceFiles(directory: world.directory).readState())
        record.keyStore = nil
        try InstanceFiles(directory: world.directory).write(record)
        let unlocked = KeyStoreSnapshotState(directory: world.directory, chip: chip)
        #expect(try store.lockCase() == .needsCode(generation: 1))
        #expect(throws: KeyStoreError.needsCode) { try store.lock() }
        #expect(KeyStoreSnapshotState(directory: world.directory, chip: chip) == unlocked)
    }

    @Test func aDamagedIndexIsStillDamagedAndNeverKeysElsewhere() async throws {
        let (world, _, data, index) = try await lockedDisk()
        defer { world.cleanUp() }
        let (store, _) = reinstalled(world)
        let url = world.directory.appendingPathComponent(KeyStoreName.indexFile)
        // Keys of two apps.
        try encoded(renaming(index, [.seal], to: "a.app")).write(to: url)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try store.readIndexReading() }
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try store.lockCase() }
        // Not an index at all.
        try Data("not json".utf8).write(to: url)
        #expect(throws: KeyStoreError.damaged(KeyStoreName.indexFile)) { try store.readIndex() }
        try data.write(to: url)
        #expect(throws: KeyStoreError.keysElsewhere) { try store.readIndex() }
    }

    @Test func anEraseOnAnotherAppsDiskRemovesTheFilesAndTouchesNoKeyOfTheOtherApp() async throws {
        let (world, store, _, _) = try await lockedDisk()
        defer { world.cleanUp() }
        let first = world.chip.tags
        let (reinstall, chip) = reinstalled(world)
        // The first app's keys are in the reinstalled app's chip too, as when the keychain follows
        // the device: the erase must leave every one of them where it is.
        for tag in first { _ = try chip.makeKey(tag: tag, role: .seal) }
        try reinstall.erase()
        let left = ((try? FileManager.default.contentsOfDirectory(atPath: world.directory.path)) ?? [])
        #expect(!left.contains { KeyStoreName.identity(ofFileNamed: $0) != nil || $0 == KeyStoreName.indexFile })
        #expect(!left.contains(KeyStoreName.journalFile))
        // The keys of the first app's keychain are another app's: not listed, not deleted.
        #expect(world.chip.tags == first && first.count == 3)
        #expect(first.allSatisfy { $0.contains(store) })
        #expect(chip.tags == first)
    }
}

private extension KeyStoreIndex.Reading {
    /// The bundle id of an index of another app.
    var elsewhereBundle: String? {
        if case .elsewhere(_, let bundleID) = self { return bundleID }
        return nil
    }
}

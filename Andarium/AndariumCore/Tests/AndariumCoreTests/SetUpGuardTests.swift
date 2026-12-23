// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation
import Testing
@testable import AndariumCore

/// Set Up's guard (rows SU1-SU3 and SU6-SU11): it goes
/// on only where a listing that throws shows none of the guarded names, it
/// removes no first-release disk, and every removal it makes goes through one
/// helper that refuses a guarded name.

private func releaseIdentity(_ id: String = "20261031-los24-r4") -> ReleaseIdentity {
    ReleaseIdentity(
        releaseID: id, buildFingerprint: "fp-\(id)", buildNumber: 100, securityPatch: "2026-10-01",
        systemDiskSHA256: String(repeating: "a", count: 64), dataLayout: 1, minimumGiB: 4, defaultGiB: 8,
        maximumGiB: 64, isUnsignedProof: false
    )
}

private let host = HostDevice(
    name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
)

/// A value a hook can change while the storage, which is `Sendable`, holds it.
private final class Box<Value>: @unchecked Sendable {
    private let lock = NSLock()
    private var stored: Value
    init(_ value: Value) { stored = value }
    var value: Value {
        get { lock.withLock { stored } }
        set { lock.withLock { stored = newValue } }
    }
}

private func makeStorage(
    io: SnapshotFileOperations = .live, in base: URL = FileManager.default.temporaryDirectory
) throws -> (TwoDiskStorage, URL) {
    let root = base
        .appendingPathComponent("andarium-setup-guard-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
    let storage = TwoDiskStorage(
        locations: GuestLocations(directory: root.appendingPathComponent("Guest")),
        release: releaseIdentity(), releaseDirectory: root.appendingPathComponent("andarium-system"), snapshotIO: io
    )
    return (storage, root)
}

private func seed(_ storage: TwoDiskStorage, _ relative: String, _ contents: String? = nil) throws {
    let url = storage.locations.directory.appendingPathComponent(relative)
    try FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    try Data((contents ?? "bytes of \(relative)").utf8).write(to: url)
}

/// Whether the backup flag of `url` reads `excluded` within five seconds: macOS
/// applies a cleared flag through the backup service, so it reads back a
/// moment after the call returns. A URL caches what it read, so each read
/// starts from the path.
private func settledBackupFlag(of url: URL, to excluded: Bool) -> Bool {
    let deadline = Date().addingTimeInterval(5)
    repeat {
        let flag = try? URL(fileURLWithPath: url.path).resourceValues(forKeys: [.isExcludedFromBackupKey])
            .isExcludedFromBackup
        if flag == excluded { return true }
        Thread.sleep(forTimeInterval: 0.02)
    } while Date() < deadline
    return false
}

/// Every entry under `directory`, by relative name, with the size and SHA-256
/// of a file.
private func manifest(_ directory: URL) throws -> [String: String] {
    let base = directory.resolvingSymlinksInPath().path
    guard let walker = FileManager.default.enumerator(at: directory, includingPropertiesForKeys: [.isDirectoryKey]) else {
        return [:]
    }
    var result: [String: String] = [:]
    for case let url as URL in walker {
        let name = String(url.resolvingSymlinksInPath().path.dropFirst(base.count + 1))
        if try url.resourceValues(forKeys: [.isDirectoryKey]).isDirectory == true {
            result[name] = "directory"
        } else {
            let data = try Data(contentsOf: url)
            result[name] = "\(data.count) " + SHA256.hash(data: data).map { String(format: "%02x", $0) }.joined()
        }
    }
    return result
}

struct GuardedCase: Sendable, CustomTestStringConvertible {
    var name: String
    var legacy = false
    var testDescription: String { name }
}

let guardedCases: [GuardedCase] = [
    GuardedCase(name: "data.img"),
    GuardedCase(name: "guest.img", legacy: true),
    GuardedCase(name: "guest.img.partial", legacy: true),
    GuardedCase(name: "instance.json"),
    GuardedCase(name: "keystore.json"),
    GuardedCase(name: "keystore-journal.json"),
    GuardedCase(name: "keystore-tries.json"),
    GuardedCase(name: "keystore-ab12-g3-k1-f1.sealed"),
    GuardedCase(name: "keystore-ab12-g3-k1-f1.code"),
    GuardedCase(name: "keystore-ab12-g3.recovery"),
    GuardedCase(name: "Snapshots/0001/data.img"),
    GuardedCase(name: "Data.IMG"),
    GuardedCase(name: "GUEST.IMG", legacy: true),
    GuardedCase(name: "Guest.Img.Partial", legacy: true),
    GuardedCase(name: "Instance.JSON"),
    GuardedCase(name: "KeyStore.json"),
    GuardedCase(name: "KEYSTORE-ab12-g3.recovery"),
    GuardedCase(name: "SNAPSHOTS/0001/note"),
]

struct SetUpGuardTests {
    // MARK: the list

    @Test func theGuardedNamesAreOneListBesideTheLegacyImages() {
        #expect(InstanceFiles.setUpGuardedNames == [
            .file("data.img"), .file("guest.img"), .file("guest.img.partial"), .file("instance.json"),
            .file("keystore.json"), .prefix("keystore-"), .directoryWithEntries("Snapshots"),
        ])
        #expect(InstanceFiles.legacyImageNames == ["guest.img", "guest.img.partial"])
        // The runtime's own list of the first release's images is the same two names.
        let locations = GuestLocations(directory: URL(fileURLWithPath: "/Guest"))
        #expect(locations.legacyImages.map(\.lastPathComponent) == InstanceFiles.legacyImageNames)
    }

    // MARK: SU1, SU8: each guarded name alone

    /// A signed Set Up in a folder with no settings file and one guarded name
    /// refuses, and every file's digest and size and the folder's names are
    /// as they were; T22c for a first-release disk, T22 for the rest.
    @Test(arguments: guardedCases)
    func eachGuardedNameAloneRefusesSetUpAndChangesNothing(_ guarded: GuardedCase) async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, guarded.name)
        let before = try manifest(storage.locations.directory)
        #expect(try storage.load() == nil)

        let expected = SetUpRefusal.of(legacyImage: guarded.legacy)
        await #expect(throws: StorageError.setUpRefused(expected)) { try await storage.create(Guest.fresh(on: host)) }
        #expect(try manifest(storage.locations.directory) == before)
        #expect(try storage.load() == nil)
    }

    @Test func aFirstReleaseDiskBesideAnotherGuardedNameIsStillTheFirstReleases() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "guest.img")
        try seed(storage, "data.img")
        try seed(storage, "instance.json")
        let before = try manifest(storage.locations.directory)
        await #expect(throws: StorageError.setUpRefused(.firstReleaseDisk)) { try await storage.create(Guest.fresh(on: host)) }
        #expect(try manifest(storage.locations.directory) == before)
    }

    @Test func anEmptySnapshotDirectoryDoesNotStopSetUp() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(
            at: storage.locations.directory.appendingPathComponent("Snapshots"), withIntermediateDirectories: true)
        _ = try await storage.create(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
    }

    /// What Set Up may still remove on a folder that passed the guard: the
    /// identity, the text notice, a stale first-boot marker and the walk's
    /// record all describe a disk that is not there.
    @Test func everyNameSetUpMayTouchThatIsNotGuardedGoesOn() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        let unguarded = [
            "identity.json", "identity.json.tmp-1", "text-message-pending",
            "first-boot-pending", "partial-sweep.json", "other-file",
        ]
        for name in unguarded { try seed(storage, name) }
        let created = try await storage.create(Guest.fresh(on: host))
        #expect(try storage.load()?.cores == created.cores)
        let names = Set(try manifest(storage.locations.directory).keys)
        #expect(!names.contains("identity.json") && !names.contains("text-message-pending"))
        #expect(names.contains("instance.json") && names.contains("settings.json") && names.contains("other-file"))
        #expect(storage.firstBootPending())
    }

    @Test func aFolderThatIsNotThereIsAbsent() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        #expect(!FileManager.default.fileExists(atPath: storage.locations.directory.path))
        _ = try await storage.create(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
    }

    // MARK: SU2: the listing that throws

    @Test func aListingThatThrowsRefusesAndChangesNothing() async throws {
        let failing = Box(false)
        var io = SnapshotFileOperations.live
        let live = io.list
        io.list = { url in
            if failing.value { throw POSIXError(.EIO) }
            return try live(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "other-file")
        let before = try manifest(storage.locations.directory)
        failing.value = true
        await #expect(throws: StorageError.setUpRefused(.unreadableFolder)) { try await storage.create(Guest.fresh(on: host)) }
        #expect(try manifest(storage.locations.directory) == before)
        // The way on is the same call once the folder reads again.
        failing.value = false
        _ = try await storage.create(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
    }

    @Test func aSnapshotDirectoryThatCannotBeListedRefusesToo() async throws {
        var io = SnapshotFileOperations.live
        let live = io.list
        io.list = { url in
            if url.lastPathComponent == "Snapshots" { throw POSIXError(.EACCES) }
            return try live(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "Snapshots/0001/data.img")
        let before = try manifest(storage.locations.directory)
        await #expect(throws: StorageError.setUpRefused(.unreadableFolder)) { try await storage.create(Guest.fresh(on: host)) }
        #expect(try manifest(storage.locations.directory) == before)
    }

    // MARK: Repair and SU3

    @Test func repairWritesTheSettingsAndTouchesNothingElse() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img")
        try seed(storage, "instance.json")
        try seed(storage, "keystore.json")
        try seed(storage, "keystore-ab12-g3.recovery")
        try seed(storage, "Snapshots/0001/data.img")
        let before = try manifest(storage.locations.directory)
        await #expect(throws: StorageError.setUpRefused(.incompleteStorage)) { try await storage.create(Guest.fresh(on: host)) }

        var guest = Guest.fresh(on: host)
        guest.usedBytes = 77
        try storage.repairSettings(guest)
        var after = try manifest(storage.locations.directory)
        let written = after.removeValue(forKey: "settings.json")
        #expect(written != nil)
        #expect(after == before)
        let loaded = try #require(try storage.load())
        #expect(loaded.cores == guest.cores)

        // Repairing what is not broken is refused, and the settings stay.
        let settings = try Data(contentsOf: storage.locations.settings)
        #expect(throws: StorageError.settingsExist) { try storage.repairSettings(Guest.fresh(on: host)) }
        #expect(try Data(contentsOf: storage.locations.settings) == settings)
    }

    /// Settings that do not decode leave the launch without a guest and Set Up
    /// with T22; Repair is the way that keeps the data, so it replaces them.
    @Test(arguments: ["", "{", "not json", "{\"cores\": \"many\"}", "[]"])
    func repairReplacesSettingsThatDoNotDecode(_ damaged: String) async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img", "android data")
        try seed(storage, "settings.json", damaged)
        #expect(throws: (any Error).self) { try storage.load() }
        await #expect(throws: StorageError.setUpRefused(.incompleteStorage)) { try await storage.create(Guest.fresh(on: host)) }
        #expect(storage.setUpRefusal() == .incompleteStorage)
        let before = try manifest(storage.locations.directory)
        try storage.repairSettings(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
        let after = try manifest(storage.locations.directory)
        #expect(after["data.img"] == before["data.img"])
        #expect(after["settings.json"] != before["settings.json"])
        #expect(Set(after.keys) == Set(before.keys))
    }

    /// A file that cannot be read says nothing about what replacing it loses.
    @Test func repairLeavesSettingsItCannotReadAlone() throws {
        let (storage, root) = try makeStorage()
        defer {
            try? FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: storage.locations.settings.path)
            try? FileManager.default.removeItem(at: root)
        }
        try seed(storage, "data.img", "android data")
        try seed(storage, "settings.json", "{")
        try FileManager.default.setAttributes([.posixPermissions: 0], ofItemAtPath: storage.locations.settings.path)
        #expect(throws: (any Error).self) { try storage.repairSettings(Guest.fresh(on: host)) }
        try FileManager.default.setAttributes([.posixPermissions: 0o644], ofItemAtPath: storage.locations.settings.path)
        #expect(try Data(contentsOf: storage.locations.settings) == Data("{".utf8))
    }

    /// A disk of `bytes` that takes no room: its size is its logical one.
    private func seedDisk(_ storage: TwoDiskStorage, bytes: UInt64) throws {
        try seed(storage, "data.img", "")
        let handle = try FileHandle(forWritingTo: storage.locations.data)
        defer { try? handle.close() }
        try handle.truncate(atOffset: bytes)
    }

    private struct DiskCase: Sendable {
        let bytes: UInt64
        let expected: Int
    }

    private static let diskCases: [DiskCase] = {
        let gib: UInt64 = 1 << 30
        return [DiskCase(bytes: 64 * gib, expected: 64), DiskCase(bytes: 5 * gib + 1, expected: 6),
                DiskCase(bytes: 1, expected: 4)]
    }()

    @Test(arguments: diskCases)
    private func repairWritesTheCapacityOfTheDiskNotTheDrafts(_ diskCase: DiskCase) throws {
        let bytes = diskCase.bytes
        let expected = diskCase.expected
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seedDisk(storage, bytes: bytes)
        var draft = Guest.fresh(on: host)
        draft.capacityGiB = 8
        draft.pendingCapacityGiB = 16
        let repaired = try storage.repairSettings(draft)
        #expect(repaired.capacityGiB == expected)
        #expect(repaired.pendingCapacityGiB == nil)
        #expect(try storage.load()?.capacityGiB == expected)
    }

    /// A disk that holds nothing says nothing of a size, and a folder that is
    /// not there shows no disk and no flag: the draft stands in for both.
    @Test(arguments: ["an empty disk", "no folder", "a flag read that finds no folder"])
    func repairKeepsTheDraftsChoicesWhereTheFilesSayNothing(_ what: String) throws {
        var io = SnapshotFileOperations.live
        if what.hasPrefix("a flag") { io.isExcludedFromBackup = { _ in throw POSIXError(.ENOENT) } }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        if what == "an empty disk" { try seed(storage, "data.img", "") }
        var draft = Guest.fresh(on: host)
        draft.capacityGiB = 12
        let repaired = try storage.repairSettings(draft)
        #expect(repaired.capacityGiB == 12)
        #expect(try storage.load()?.capacityGiB == 12)
    }

    @Test func repairKeepsTheDraftsCapacityWhereThereIsNoDisk() throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "instance.json")
        var draft = Guest.fresh(on: host)
        draft.capacityGiB = 12
        #expect(try storage.repairSettings(draft).capacityGiB == 12)
    }

    @Test(arguments: [true, false])
    func repairWritesTheBackupChoiceTheFolderCarries(_ included: Bool) throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img")
        var folder = storage.locations.directory
        var flag = URLResourceValues()
        flag.isExcludedFromBackup = !included
        try folder.setResourceValues(flag)
        #expect(settledBackupFlag(of: folder, to: !included))
        var draft = Guest.fresh(on: host)
        draft.includeInBackups = !included
        let repaired = try storage.repairSettings(draft)
        #expect(repaired.includeInBackups == included)
        #expect(try storage.load()?.includeInBackups == included)
        #expect(settledBackupFlag(of: storage.locations.settings, to: !included))
    }

    // MARK: the reserve, once the folder is known to be empty

    private static var reserve: UInt64 { Limits.firstStartReserveBytes }

    /// Create asks for room after the folder has been looked at: a fresh guest
    /// below the reserve is refused with nothing written.
    @Test func aFreshGuestBelowTheReserveIsRefusedAndNothingIsWritten() async throws {
        var io = SnapshotFileOperations.live
        io.freeBytes = { _ in Self.reserve - 1 }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        await #expect(throws: StorageError.notEnoughSpace(neededBytes: Self.reserve)) {
            try await storage.create(Guest.fresh(on: host))
        }
        #expect(!FileManager.default.fileExists(atPath: storage.locations.directory.path))
    }

    @Test func aFreshGuestAtTheReserveIsCreated() async throws {
        var io = SnapshotFileOperations.live
        io.freeBytes = { _ in Self.reserve }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        _ = try await storage.create(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
    }

    /// The sheet enables Create over a refusal at any space. A folder that was
    /// unreadable and reads empty at Try Again is a fresh guest, which the
    /// reserve gates after all.
    @Test func tryAgainOverAFolderThatReadsEmptyNowStillAsksForRoom() async throws {
        let readable = Box(false)
        var io = SnapshotFileOperations.live
        let live = io.list
        io.list = { directory in
            if !readable.value { throw POSIXError(.EIO) }
            return try live(directory)
        }
        io.freeBytes = { _ in Self.reserve - 1 }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        await #expect(throws: StorageError.setUpRefused(.unreadableFolder)) { try await storage.create(Guest.fresh(on: host)) }
        readable.value = true
        await #expect(throws: StorageError.notEnoughSpace(neededBytes: Self.reserve)) {
            try await storage.create(Guest.fresh(on: host))
        }
        #expect(!FileManager.default.fileExists(atPath: storage.locations.directory.path))
    }

    /// What is already there is the refusal with a way on, at any space; Repair
    /// and Erase ask for no room.
    @Test func existingStorageStaysReachableBelowTheReserve() async throws {
        var io = SnapshotFileOperations.live
        io.freeBytes = { _ in 0 }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img", "android data")
        await #expect(throws: StorageError.setUpRefused(.incompleteStorage)) { try await storage.create(Guest.fresh(on: host)) }
        try storage.repairSettings(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
        try await storage.erase { _ in }
        #expect(try storage.load() == nil)
    }

    // MARK: Repair sizes the disk the listing found

    private static let gib: UInt64 = 1 << 30

    /// Where a name's letter case tells files apart: the directory named by
    /// the environment (a case-sensitive volume), else the temporary directory
    /// when it is one.
    private static let caseSensitiveBase: URL? = {
        let candidates = [ProcessInfo.processInfo.environment["ANDARIUM_CASE_SENSITIVE_DIRECTORY"]
            .map { URL(fileURLWithPath: $0, isDirectory: true) }, FileManager.default.temporaryDirectory]
        return candidates.compactMap { $0 }.first {
            (try? $0.resourceValues(forKeys: [.volumeSupportsCaseSensitiveNamesKey]))?
                .volumeSupportsCaseSensitiveNames == true
        }
    }()

    /// The device's volume tells `DATA.IMG` from `data.img`: the guard saw the
    /// first, so Repair sizes it, not a `data.img` that is not there.
    @Test(.enabled(if: caseSensitiveBase != nil))
    func repairSizesTheDiskUnderTheSpellingTheFolderHas() throws {
        let (storage, root) = try makeStorage(in: try #require(Self.caseSensitiveBase))
        defer { try? FileManager.default.removeItem(at: root) }
        let spelled = storage.locations.directory.appendingPathComponent("DATA.IMG")
        try seed(storage, "DATA.IMG", "")
        let handle = try FileHandle(forWritingTo: spelled)
        try handle.truncate(atOffset: 64 * Self.gib)
        try handle.close()
        #expect(!FileManager.default.fileExists(atPath: storage.locations.data.path))
        var draft = Guest.fresh(on: host)
        draft.capacityGiB = 8
        #expect(try storage.repairSettings(draft).capacityGiB == 64)
    }

    /// The same on any volume: the listing says `DATA.IMG`, and that is the
    /// name the size is asked of.
    @Test func repairAsksTheSizeOfTheListedSpellingNotOfTheCanonicalOne() throws {
        let asked = Box<[String]>([])
        var io = SnapshotFileOperations.live
        io.list = { _ in ["DATA.IMG"] }
        io.inspect = { file in
            asked.value.append(file.lastPathComponent)
            guard file.lastPathComponent == "DATA.IMG" else { throw POSIXError(.ENOENT) }
            return FileFacts(isRegular: true, size: 64 * Self.gib)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        var draft = Guest.fresh(on: host)
        draft.capacityGiB = 8
        #expect(try storage.repairSettings(draft).capacityGiB == 64)
        #expect(asked.value == ["DATA.IMG"])
    }

    /// Where the folder lists the disk under two spellings, the larger one
    /// sets the capacity: settings never say less than a disk there is.
    @Test func repairTakesTheLargestOfTheSpellingsTheFolderLists() throws {
        var io = SnapshotFileOperations.live
        io.list = { _ in ["Data.Img", "data.img"] }
        io.inspect = { file in
            FileFacts(isRegular: true, size: (file.lastPathComponent == "Data.Img" ? 32 : 16) * Self.gib)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        #expect(try storage.repairSettings(Guest.fresh(on: host)).capacityGiB == 32)
    }

    /// A data disk that is a link is the file it points at: a 64 GiB disk behind
    /// a link is not a one-byte-per-name-character disk.
    @Test func repairFollowsALinkToTheDisk() throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        let target = root.appendingPathComponent("elsewhere.img")
        try Data().write(to: target)
        let handle = try FileHandle(forWritingTo: target)
        try handle.truncate(atOffset: 64 * Self.gib)
        try handle.close()
        try FileManager.default.createDirectory(at: storage.locations.directory, withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(at: storage.locations.data, withDestinationURL: target)
        var draft = Guest.fresh(on: host)
        draft.capacityGiB = 8
        #expect(try storage.repairSettings(draft).capacityGiB == 64)
    }

    /// A listed disk Repair cannot size is no disk it may write settings over.
    @Test(arguments: ["dangling link", "directory"])
    func repairRefusesAListedDiskThatIsNotARegularFile(_ kind: String) throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: storage.locations.directory, withIntermediateDirectories: true)
        if kind == "directory" {
            try FileManager.default.createDirectory(at: storage.locations.data, withIntermediateDirectories: true)
        } else {
            try FileManager.default.createSymbolicLink(
                at: storage.locations.data, withDestinationURL: root.appendingPathComponent("nothing.img"))
        }
        let before = try FileManager.default.contentsOfDirectory(atPath: storage.locations.directory.path)
        #expect(throws: StorageError.existingFilesUnusable) { try storage.repairSettings(Guest.fresh(on: host)) }
        #expect(try FileManager.default.contentsOfDirectory(atPath: storage.locations.directory.path) == before)
    }

    /// An inspection that fails is the repair's failure, and nothing is written.
    @Test(arguments: ["the disk", "the backup flag"])
    func repairPropagatesAnInspectionThatFailsBeforeWritingSettings(_ what: String) throws {
        let writes = Box(0)
        var io = SnapshotFileOperations.live
        let live = io.write
        io.write = { data, url in
            writes.value += 1
            try live(data, url)
        }
        if what == "the disk" {
            io.inspect = { _ in throw POSIXError(.EIO) }
        } else {
            io.isExcludedFromBackup = { _ in throw POSIXError(.EIO) }
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img", "android data")
        #expect(throws: POSIXError.self) { try storage.repairSettings(Guest.fresh(on: host)) }
        #expect(writes.value == 0)
        #expect(!FileManager.default.fileExists(atPath: storage.locations.settings.path))
    }

    /// A platform that does not say how the folder is backed up says nothing
    /// the draft may stand in for.
    @Test func repairRefusesAFolderWhoseBackupChoiceTheVolumeDoesNotSay() throws {
        var io = SnapshotFileOperations.live
        io.isExcludedFromBackup = { _ in nil }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img")
        #expect(throws: StorageError.existingFilesUnusable) { try storage.repairSettings(Guest.fresh(on: host)) }
        #expect(!FileManager.default.fileExists(atPath: storage.locations.settings.path))
    }

    @Test func aWriteThatFailsInRepairLeavesTheOldStateAndRepairAgainWorks() async throws {
        let failing = Box(true)
        var io = SnapshotFileOperations.live
        let live = io.write
        io.write = { data, url in
            if failing.value { throw POSIXError(.ENOSPC) }
            try live(data, url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img")
        try seed(storage, "instance.json")
        let before = try manifest(storage.locations.directory)
        #expect(throws: POSIXError.self) { try storage.repairSettings(Guest.fresh(on: host)) }
        #expect(try manifest(storage.locations.directory) == before)
        await #expect(throws: StorageError.setUpRefused(.incompleteStorage)) { try await storage.create(Guest.fresh(on: host)) }
        failing.value = false
        try storage.repairSettings(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
    }

    @Test func repairIsNotOfferedForAFirstReleaseDiskOrAnUnreadableFolder() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "guest.img")
        let before = try manifest(storage.locations.directory)
        #expect(throws: StorageError.setUpRefused(.firstReleaseDisk)) { try storage.repairSettings(Guest.fresh(on: host)) }
        #expect(try manifest(storage.locations.directory) == before)

        var io = SnapshotFileOperations.live
        io.list = { _ in throw POSIXError(.EIO) }
        let (unreadable, otherRoot) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: otherRoot) }
        #expect(throws: StorageError.setUpRefused(.unreadableFolder)) { try unreadable.repairSettings(Guest.fresh(on: host)) }
        #expect(!FileManager.default.fileExists(atPath: unreadable.locations.settings.path))
    }

    /// Each refusal's alert has a way out that changes nothing, and only the
    /// refusals that can use them offer Repair, Erase or Try Again.
    @Test func everyRefusalEndsInANotNowAndOffersOnlyWhatItCanUse() {
        #expect(SetUpRefusal.incompleteStorage.actions == [.repair, .erase, .notNow])
        #expect(SetUpRefusal.unreadableFolder.actions == [.tryAgain, .notNow])
        #expect(SetUpRefusal.firstReleaseDisk.actions == [.erase, .notNow])
        #expect(SetUpRefusal.unreadableSettings.actions == [.repair, .erase, .notNow])
        for refusal in [SetUpRefusal.incompleteStorage, .unreadableFolder, .firstReleaseDisk, .unreadableSettings] {
            #expect(refusal.actions.last == .notNow)
        }
    }

    @Test func theRefusalsOfferRepairOnlyForIncompleteStorage() {
        #expect(SetUpRefusal.incompleteStorage.offersRepair)
        #expect(SetUpRefusal.unreadableSettings.offersRepair)
        #expect(!SetUpRefusal.firstReleaseDisk.offersRepair)
        #expect(!SetUpRefusal.unreadableFolder.offersRepair)
    }

    // MARK: SU6, SU7, SU9, SU10: the start path

    @Test func aNewGuestsFirstStartStillGoesOn() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        let guest = try await storage.create(Guest.fresh(on: host))
        // Set Up wrote instance.json and the settings; no disk is there yet.
        try await storage.prepareStart(guest)
        #expect(try InstanceFiles(directory: storage.locations.directory).readState()?.releaseID == "20261031-los24-r4")
        #expect(storage.firstBootPending())
        try Data("android data".utf8).write(to: storage.locations.data)
        try await storage.prepareStart(guest)
        #expect(try Data(contentsOf: storage.locations.data) == Data("android data".utf8))
    }

    @Test func aGuestWhoseSettingsWereLostIsRepairedAndStartsOn() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        let guest = try await storage.create(Guest.fresh(on: host))
        try FileManager.default.removeItem(at: storage.locations.settings)
        let record = try Data(contentsOf: storage.locations.instance)
        await #expect(throws: StorageError.setUpRefused(.incompleteStorage)) { try await storage.create(guest) }
        #expect(try Data(contentsOf: storage.locations.instance) == record)
        try storage.repairSettings(guest)
        try await storage.prepareStart(try #require(try storage.load()))
        #expect(try storage.load() != nil)
    }

    @Test func dataWithNoRecordIsRepairedAndThenStartedAsAConflict() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img", "android data")
        await #expect(throws: StorageError.setUpRefused(.incompleteStorage)) { try await storage.create(Guest.fresh(on: host)) }
        try storage.repairSettings(Guest.fresh(on: host))
        let before = try manifest(storage.locations.directory)
        await #expect(throws: InstanceError.refused(InstanceRules.dataWithoutRecordReason)) {
            try await storage.prepareStart(try #require(try storage.load()))
        }
        #expect(try manifest(storage.locations.directory) == before)
    }

    /// A record of a disk that is gone is replaced by a new one, and the key
    /// files and the snapshots beside it stay as they were.
    @Test func aStartWhoseDiskIsGoneLeavesTheKeyFilesAndSnapshotsAlone() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        let guest = try await storage.create(Guest.fresh(on: host))
        let kept = [
            "keystore.json", "keystore-journal.json", "keystore-ab12-g3-k1-f1.sealed", "keystore-ab12-g3-k1-f1.code",
            "keystore-ab12-g3.recovery", "Snapshots/0001/data.img", "Snapshots/0001/instance.json",
        ]
        for name in kept { try seed(storage, name) }
        let before = try manifest(storage.locations.directory)
        try await storage.prepareStart(guest)
        let after = try manifest(storage.locations.directory)
        for name in kept { #expect(after[name] == before[name], "\(name)") }
        #expect(Set(before.keys).subtracting(after.keys).isEmpty)
    }

    // MARK: the re-list before the start's first removal

    @Test(arguments: ["data.img", "guest.img", "guest.img.partial", "Data.IMG"])
    func aDiskThatAppearsBetweenTheDecisionAndTheCreateIsNotRemoved(_ name: String) async throws {
        let armed = Box(false)
        let fired = Box(false)
        var io = SnapshotFileOperations.live
        let live = io.list
        io.list = { url in
            if armed.value, url.lastPathComponent == "Guest" {
                armed.value = false
                fired.value = true
                try Data("appeared".utf8).write(to: url.appendingPathComponent(name))
            }
            return try live(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        let guest = try await storage.create(Guest.fresh(on: host))
        let before = try manifest(storage.locations.directory)
        armed.value = true
        await #expect(throws: InstanceError.refused(InstanceRules.dataWithoutRecordReason)) {
            try await storage.prepareStart(guest)
        }
        #expect(fired.value)
        var expected = before
        expected[name] = "8 " + SHA256.hash(data: Data("appeared".utf8)).map { String(format: "%02x", $0) }.joined()
        #expect(try manifest(storage.locations.directory) == expected)
    }

    @Test func aStartWhoseFolderCannotBeListedAgainRemovesNothing() async throws {
        let armed = Box(false)
        var io = SnapshotFileOperations.live
        let live = io.list
        io.list = { url in
            if armed.value, url.lastPathComponent == "Guest" { throw POSIXError(.EIO) }
            return try live(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        let guest = try await storage.create(Guest.fresh(on: host))
        try seed(storage, "identity.json")
        let before = try manifest(storage.locations.directory)
        armed.value = true
        await #expect(throws: InstanceError.self) { try await storage.prepareStart(guest) }
        #expect(try manifest(storage.locations.directory) == before)
    }

    // MARK: the refusal can be asked for without a creation

    @Test func theRefusalIsAskedForWithoutChangingAnything() throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        #expect(storage.setUpRefusal() == nil)
        try seed(storage, "data.img")
        #expect(storage.setUpRefusal() == .incompleteStorage)
        try seed(storage, "guest.img")
        #expect(storage.setUpRefusal() == .firstReleaseDisk)
        let before = try manifest(storage.locations.directory)
        _ = storage.setUpRefusal()
        #expect(try manifest(storage.locations.directory) == before)
        var io = SnapshotFileOperations.live
        io.list = { _ in throw POSIXError(.EIO) }
        let (broken, brokenRoot) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: brokenRoot) }
        try seed(broken, "data.img")
        #expect(broken.setUpRefusal() == .unreadableFolder)
    }

    // MARK: no removal of a guarded name, whatever the lookups say

    @Test(arguments: ["data.img", "Data.IMG"])
    func aDiskThatAppearsAfterTheListingIsNeverRemovedByTheCreate(_ name: String) async throws {
        let armed = Box(false)
        let removed = Box<[String]>([])
        var io = SnapshotFileOperations.live
        let live = io.list
        io.list = { url in
            let names = try live(url)
            // After the create's own listing and before its lookup of the disk.
            if armed.value, url.lastPathComponent == "Guest" {
                armed.value = false
                try Data("appeared".utf8).write(to: url.appendingPathComponent(name))
            }
            return names
        }
        let liveRemove = io.remove
        io.remove = { url in
            removed.value.append(url.lastPathComponent)
            try liveRemove(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: storage.locations.directory, withIntermediateDirectories: true)
        armed.value = true
        let files = storage.files
        #expect(throws: InstanceError.refused(KeyStoreWords.removalRefused)) {
            try files.apply(InstanceDecision(.create, "A new guest."), release: releaseIdentity())
        }
        #expect(try manifest(storage.locations.directory).keys.contains(name))
        #expect(!removed.value.contains { $0.lowercased() == "data.img" })
    }

    @Test func aCreateThatFindsNoGuardedNameIssuesNoRemovalOfOne() throws {
        let removed = Box<[String]>([])
        var io = SnapshotFileOperations.live
        let liveRemove = io.remove
        io.remove = { url in
            removed.value.append(url.lastPathComponent)
            try liveRemove(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: storage.locations.directory, withIntermediateDirectories: true)
        let files = storage.files
        try files.apply(InstanceDecision(.create, "A new guest."), release: releaseIdentity())
        #expect(removed.value.filter { InstanceFiles.isSetUpGuarded($0) }.isEmpty)
    }

    @Test func aLookupThatCannotSayIsARefusalAndRemovesNothing() throws {
        let removed = Box<[String]>([])
        var io = SnapshotFileOperations.live
        // The listing says the folder holds nothing; the lookup then fails for
        // another reason than absence (no search permission on the folder).
        io.list = { _ in [] }
        let liveRemove = io.remove
        io.remove = { url in
            removed.value.append(url.lastPathComponent)
            try liveRemove(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img")
        let folder = storage.locations.directory
        try FileManager.default.setAttributes([.posixPermissions: 0o000], ofItemAtPath: folder.path)
        defer { try? FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: folder.path) }
        let files = storage.files
        #expect(throws: InstanceError.refused(KeyStoreWords.unreadableBody)) {
            try files.apply(InstanceDecision(.create, "A new guest."), release: releaseIdentity())
        }
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: folder.path)
        #expect(try manifest(folder).keys.contains("data.img"))
        #expect(removed.value.isEmpty)
    }

    // MARK: SU11: the removal helper

    @Test(arguments: guardedCases)
    func theRemovalHelperRefusesEachGuardedNameThatExists(_ guarded: GuardedCase) throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, guarded.name)
        let files = InstanceFiles(directory: storage.locations.directory)
        // The top-level name is what a removal names: "Snapshots/..." is its directory.
        let top = String(guarded.name.split(separator: "/").first ?? "")
        let before = try manifest(storage.locations.directory)
        #expect(throws: InstanceError.refused(KeyStoreWords.removalRefused)) {
            try files.removeForNewGuest(storage.locations.directory.appendingPathComponent(top))
        }
        #expect(try manifest(storage.locations.directory) == before)
    }

    @Test func theRemovalHelperRemovesWhatIsNotGuardedAndAcceptsAGuardedNameThatIsAbsent() throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "identity.json")
        try seed(storage, "text-message-pending")
        let files = InstanceFiles(directory: storage.locations.directory)
        try files.removeForNewGuest(storage.locations.directory.appendingPathComponent("identity.json"))
        try files.removeForNewGuest(storage.locations.directory.appendingPathComponent("text-message-pending"))
        for name in ["data.img", "guest.img", "instance.json", "keystore.json", "keystore-x.sealed", "Snapshots"] {
            try files.removeForNewGuest(storage.locations.directory.appendingPathComponent(name))
        }
        #expect(try manifest(storage.locations.directory).isEmpty)
    }

    @Test func aDanglingLinkWithAGuardedNameIsThereAndIsRefused() throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        try FileManager.default.createDirectory(at: storage.locations.directory, withIntermediateDirectories: true)
        let link = storage.locations.directory.appendingPathComponent("data.img")
        try FileManager.default.createSymbolicLink(atPath: link.path, withDestinationPath: "/nowhere/at/all")
        #expect(throws: InstanceError.refused(KeyStoreWords.removalRefused)) {
            try InstanceFiles(directory: storage.locations.directory).removeForNewGuest(link)
        }
        #expect((try? FileManager.default.destinationOfSymbolicLink(atPath: link.path)) == "/nowhere/at/all")
    }

    // MARK: Erase is the one way out

    @Test func eraseRemovesEveryGuardedNameAndSetUpThenGoesOn() async throws {
        let (storage, root) = try makeStorage()
        defer { try? FileManager.default.removeItem(at: root) }
        _ = try await storage.create(Guest.fresh(on: host))
        let all = [
            "data.img", "guest.img", "guest.img.partial", "keystore.json", "keystore-journal.json",
            "keystore-ab12-g3-k1-f1.sealed", "keystore-ab12-g3.recovery", "Snapshots/0001/data.img",
        ]
        for name in all { try seed(storage, name) }
        try await storage.erase()
        #expect(try manifest(storage.locations.directory).isEmpty)
        _ = try await storage.create(Guest.fresh(on: host))
        #expect(try storage.load() != nil)
    }

    /// The names the guard refuses in any letter case are erased as the folder
    /// lists them: a volume that tells the cases apart holds no file under the
    /// canonical spelling of a name that is listed in another.
    @Test(arguments: [
        "Data.IMG", "GUEST.IMG", "Guest.Img.Partial", "Instance.JSON", "KeyStore.json", "KEYSTORE-tries.json",
        "SNAPSHOTS",
    ])
    func eraseRemovesEachGuardedNameAsItIsListed(_ name: String) async throws {
        let removed = Box<[String]>([])
        var io = SnapshotFileOperations.live
        let liveRemove = io.remove
        io.remove = { url in
            removed.value.append(url.lastPathComponent)
            try liveRemove(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, name == "SNAPSHOTS" ? "SNAPSHOTS/0001/data.img" : name)
        try await storage.erase()
        #expect(removed.value.contains(name), "removed \(removed.value)")
        #expect(!removed.value.contains(name.lowercased()) || name.lowercased() == name)
        #expect(try manifest(storage.locations.directory).isEmpty)
    }

    @Test(arguments: ["Data.IMG", "Guest.Img.Partial", "Instance.JSON", "KeyStore.json", "SNAPSHOTS"])
    func aFailureToRemoveAListedNameIsReportedAndTheOthersGoOn(_ name: String) async throws {
        let attempted = Box<[String]>([])
        var io = SnapshotFileOperations.live
        let liveRemove = io.remove
        io.remove = { url in
            attempted.value.append(url.lastPathComponent)
            if url.lastPathComponent == name { throw POSIXError(.EIO) }
            try liveRemove(url)
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, name == "SNAPSHOTS" ? "SNAPSHOTS/0001/data.img" : name)
        try seed(storage, "keystore-ab12-g3.recovery")
        await #expect(throws: POSIXError.self) { try await storage.erase() }
        #expect(!FileManager.default.fileExists(atPath: storage.locations.directory.appendingPathComponent("keystore-ab12-g3.recovery").path))
    }

    @Test func aNameThatIsGoneByTheTimeItIsRemovedIsNotAFailure() async throws {
        var io = SnapshotFileOperations.live
        let liveRemove = io.remove
        io.remove = { url in
            try liveRemove(url)
            if url.lastPathComponent == "data.img" { throw POSIXError(.ENOENT) }
        }
        let (storage, root) = try makeStorage(io: io)
        defer { try? FileManager.default.removeItem(at: root) }
        try seed(storage, "data.img")
        try await storage.erase()
        #expect(try manifest(storage.locations.directory).isEmpty)
    }

    // MARK: no removal outside the helper

    /// The text between the braces that follow `marker`.
    private func block(of source: String, after marker: String) throws -> Substring {
        let start = try #require(source.range(of: marker), "\(marker) is gone from the source")
        let open = try #require(source[start.lowerBound...].firstIndex(of: "{"))
        var depth = 0
        var index = open
        while index < source.endIndex {
            if source[index] == "{" { depth += 1 }
            if source[index] == "}" {
                depth -= 1
                if depth == 0 { return source[source.index(after: open)..<index] }
            }
            index = source.index(after: index)
        }
        throw InstanceError.state("unbalanced braces after \(marker)")
    }

    @Test func noRemovalInSetUpOrTheStartsCreateBypassesTheHelper() throws {
        let sources = URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .appendingPathComponent("Sources/AndariumCore")
        let storage = try String(contentsOf: sources.appendingPathComponent("Storage.swift"), encoding: .utf8)
        let instance = try String(contentsOf: sources.appendingPathComponent("Instance.swift"), encoding: .utf8)
        let setUp = try block(of: storage, after: "public func create(_ guest: Guest, progress")
        let create = try block(of: instance, after: "if action == .create {")
        let guardRepair = try block(of: storage, after: "public func repairSettings(_ guest: Guest)")
        for (name, text) in [("Storage.create", setUp), ("apply(.create)", create), ("repairSettings", guardRepair)] {
            #expect(!text.contains("removeItem("), "\(name) removes a file outside removeForNewGuest")
            #expect(!text.contains("io.remove("), "\(name) removes a file outside removeForNewGuest")
            #expect(!text.contains("snapshotIO.remove("), "\(name) removes a file outside removeForNewGuest")
        }
        #expect(create.contains("removeForNewGuest("))
        #expect(create.contains("requireNoDisk()"))
        #expect(setUp.contains("requireSetUpAbsence()"))
        // The guard runs before the first write or removal of Set Up.
        let guardAt = try #require(setUp.range(of: "requireSetUpAbsence()"))
        let firstWrite = try #require(setUp.range(of: "createDirectory"))
        #expect(guardAt.lowerBound < firstWrite.lowerBound)
    }
}

private extension SetUpRefusal {
    static func of(legacyImage: Bool) -> SetUpRefusal { legacyImage ? .firstReleaseDisk : .incompleteStorage }
}

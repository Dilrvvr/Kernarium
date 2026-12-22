// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a guest keeps on disk, and how the application reaches it: an
/// instance directory holding the guest's choices (`settings.json`), its data
/// disk (`data.img`) and the record of the Android that last started on it
/// (`instance.json`, `Instance.swift`). The system disk is Android's, read-only,
/// and stays in the application.
public protocol GuestStorage: Sendable {
    /// Free space the host needs before a guest can be created.
    var createRequirementBytes: UInt64 { get }
    /// The guest's writable data disk, which the runtime creates at the first
    /// start and only grows afterwards.
    var dataDiskPath: String { get }
    /// The guest on disk, with its measured data, or nil if there is none.
    func load() throws -> Guest?
    func create(_ guest: Guest, progress: @escaping @Sendable (Double) -> Void) async throws -> Guest
    /// Deletes everything the guest has: its data, its record, its snapshots
    /// and its choices. Afterwards `load` finds no guest, and the application
    /// is where it was before the first one was set up.
    func erase(progress: @escaping @Sendable (Double) -> Void) async throws
    /// Erase's first step, which `erase` also takes: the Face ID switch of the guest is turned off in its settings
    /// on disk, before anything is deleted, so that no old consent outlasts a cut-short erase. Throws, with
    /// nothing changed, where the settings cannot be read or written; settings that are not there, or do not
    /// decode, have nothing to withdraw.
    func withdrawFaceID() throws
    /// What a start would be, from the instance on disk; nil when its record
    /// cannot be read. A snapshot restore that did not finish is planned as
    /// the start that completes it will find the guest: from the snapshot's
    /// record.
    func startPlan() -> StartPlan?
    /// The data Android has written: what the data disk occupies now, which
    /// the guest changes while it runs and `load` measures once. Zero where
    /// there is no data disk.
    func measuredUsedBytes() -> UInt64
    /// Applies the update rules before a start; a refusal throws. A start
    /// whose update did not finish tries it again.
    func prepareStart(_ guest: Guest, progress: @escaping @Sendable (Double) -> Void) async throws
    /// Puts the data back to what the update that did not finish started
    /// from, and does nothing more: the next start updates again from it.
    func restoreUpdate() throws
    /// Records the guest's choices.
    func save(_ guest: Guest) throws
    /// Incomplete storage's Repair: writes the settings file, with the values
    /// Set Up writes, and touches nothing else. It refuses when the settings
    /// are here and decode; settings that do not are replaced. It returns the
    /// guest it wrote.
    @discardableResult
    func repairSettings(_ guest: Guest) throws -> Guest
    /// What Set Up would be refused over, from a listing of the guest folder
    /// that changes nothing; nil when it would go on.
    func setUpRefusal() -> SetUpRefusal?
}

extension GuestStorage {
    public func create(_ guest: Guest) async throws -> Guest {
        try await create(guest, progress: { _ in })
    }

    public func erase() async throws {
        try await erase(progress: { _ in })
    }

    public func prepareStart(_ guest: Guest) async throws {
        try await prepareStart(guest, progress: { _ in })
    }
}

/// Where a guest keeps its files. The paths of the data disk and of the
/// release become part of a kernel argument (see `DiskPath`), so they must be
/// ones the runtime accepts.
public struct GuestLocations: Equatable, Sendable {
    public var directory: URL

    public init(directory: URL) {
        self.directory = directory
    }

    public var data: URL { directory.appendingPathComponent(InstanceFiles.dataDisk) }
    public var settings: URL { directory.appendingPathComponent("settings.json") }
    public var instance: URL { directory.appendingPathComponent(InstanceFiles.stateFile) }
    /// What the first release kept: the system and the data in one image.
    var legacyImages: [URL] {
        [directory.appendingPathComponent("guest.img"), directory.appendingPathComponent("guest.img.partial")]
    }
}

/// Whether a host file path can name the guest's disk. The runtime passes
/// the path to Linux in a `ubd<n>=` kernel argument, which the kernel splits
/// at whitespace (its Latin-1 table, so also a byte 0xa0) and in which a
/// double quote, a comma or a colon start something else. A path carrying
/// one, or an empty one, is refused by the runtime at start; this is the same
/// rule (`darwin/device/block/ubd_path.hpp`), applied before a disk is
/// written to a place it could never boot from.
public enum DiskPath {
    public static func isUsable(_ path: String) -> Bool {
        guard !path.isEmpty else { return false }
        let refused: Set<UInt8> = [0x20, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0xa0, 0x22, 0x2c, 0x3a]
        return !path.utf8.contains { refused.contains($0) }
    }
}

public enum StorageError: Error, Equatable, LocalizedError {
    case notEnoughSpace(neededBytes: UInt64)
    case missingRelease
    /// The guest's disk or the release would sit at a path Android's kernel
    /// cannot be given.
    case unusableDiskPath(String)
    /// Set Up found a guarded name in the guest folder, or could not list it,
    /// and changed nothing (`InstanceFiles.setUpGuardedNames`).
    case setUpRefused(SetUpRefusal)
    /// Repair has nothing to write: the settings are here.
    case settingsExist
    /// The folder lists a data disk that is not a regular file Repair can size
    /// (a link to nothing, a directory), or the platform does not say how the
    /// folder is backed up: settings written over that could say anything
    /// about the files.
    case existingFilesUnusable

    public var errorDescription: String? {
        switch self {
        case .notEnoughSpace:
            return String(localized: "There is not enough free storage to set up the virtual machine.", bundle: .module)
        case .missingRelease:
            return String(localized: "This copy of Andarium does not carry a system.", bundle: .module)
        case .unusableDiskPath(let path):
            return String(localized: "The virtual machine cannot start from \(path): its name has a space, comma, colon or quotation mark.", bundle: .module)
        case .setUpRefused(let refusal):
            return KeyStoreWords.words(for: refusal).body
        case .settingsExist:
            return KeyStoreWords.settingsExistBody
        case .existingFilesUnusable:
            return KeyStoreWords.existingFilesUnusableBody
        }
    }
}

/// A guest's files for the layout with the system apart from the data: the
/// release the application carries (`guest/system.img`, its layout, the kernel
/// command line, the manifest) and the instance's data disk. Create and Erase
/// write no disk, so they take no time; the runtime creates the data disk,
/// sized by the guest's capacity, at the first start.
public struct TwoDiskStorage: GuestStorage {
    public let locations: GuestLocations
    public let release: ReleaseIdentity
    /// The release directory inside the application.
    public let releaseDirectory: URL
    /// The file calls of the snapshot store, which a test replaces.
    let snapshotIO: SnapshotFileOperations

    public init(locations: GuestLocations, release: ReleaseIdentity, releaseDirectory: URL) {
        self.init(locations: locations, release: release, releaseDirectory: releaseDirectory, snapshotIO: .live)
    }

    init(locations: GuestLocations, release: ReleaseIdentity, releaseDirectory: URL, snapshotIO: SnapshotFileOperations) {
        self.locations = locations
        self.release = release
        self.releaseDirectory = releaseDirectory
        self.snapshotIO = snapshotIO
    }

    var files: InstanceFiles { InstanceFiles(directory: locations.directory, io: snapshotIO) }

    public var createRequirementBytes: UInt64 { Limits.firstStartReserveBytes }

    public var dataDiskPath: String { locations.data.path }

    /// The data disk's size in GiB for the runtime, which creates a disk that
    /// is absent, grows one that is smaller and keeps one that is larger.
    public func dataGiB(for guest: Guest) -> UInt32 {
        UInt32(clamping: guest.effectiveCapacityGiB)
    }

    public func load() throws -> Guest? {
        let manager = FileManager.default
        guard manager.fileExists(atPath: locations.settings.path) else { return nil }
        var guest = try JSONDecoder().decode(Guest.self, from: Data(contentsOf: locations.settings))
        guest.usedBytes = measuredUsedBytes()
        return guest
    }

    /// Refuses a location the runtime could not boot, before anything is
    /// written there.
    private func requireUsablePaths() throws {
        for path in [dataDiskPath, releaseDirectory.path] where !DiskPath.isUsable(path) {
            throw StorageError.unusableDiskPath(path)
        }
    }

    /// Set up writes a new record over whatever is there, so for an unsigned
    /// proof the rules decide first whether files that exist may be replaced:
    /// when the system is a proof, or the record says a proof created the
    /// instance, only a decision to create (no record, or no data behind it)
    /// lets Set up go on, and anything else is the mismatch Home words. The
    /// guest's settings can be missing while its data and record are intact;
    /// erasing that guest stays with the explicit Erase.
    private func requireCreationPermitted() throws {
        let recorded: InstanceState?
        do {
            recorded = try files.readState()
        } catch {
            // A record nobody can read is the rules' to refuse for a proof. Under
            // a signed build, Set up with an unreadable record goes on as it
            // always did, also when that damaged record once belonged to a proof:
            // it cannot be trusted to say what made it, and refusing would leave
            // a signed release's user with no way to set up again.
            if release.isUnsignedProof { throw error }
            return
        }
        guard release.isUnsignedProof || recorded?.isUnsignedProof == true else { return }
        guard try files.decide(for: release).action == .create else {
            throw InstanceError.refused(StartBlock.mismatch.explanation)
        }
    }

    /// Set Up's positive absence: the folder is listed with a call
    /// that throws, before anything is removed or written, and Set Up goes on
    /// only when the listing shows none of the guarded names. A first-release
    /// disk is never removed here; only the confirmed Erase removes it.
    private func requireSetUpAbsence() throws {
        if let refusal = setUpRefusal() { throw StorageError.setUpRefused(refusal) }
    }

    public func setUpRefusal() -> SetUpRefusal? {
        switch files.setUpAbsence() {
        case .absent: return nil
        case .unreadable: return .unreadableFolder
        case .present(let legacyImage): return legacyImage ? .firstReleaseDisk : .incompleteStorage
        }
    }

    @discardableResult
    public func repairSettings(_ guest: Guest) throws -> Guest {
        try requireUsablePaths()
        // A first-release disk is not repaired, only erased, and a folder that
        // cannot be read says nothing about what repairing would sit beside.
        switch files.setUpAbsence() {
        case .unreadable: throw StorageError.setUpRefused(.unreadableFolder)
        case .present(legacyImage: true): throw StorageError.setUpRefused(.firstReleaseDisk)
        case .present, .absent: break
        }
        try requireNoDecodableSettings()
        var repaired = guest.erased
        repaired.usedBytes = 0
        // The settings say what the files are, not what Set Up was asked for: the
        // disk's size (it only grows) and the backup choice the folder carries.
        // Both are read before anything is written, and a read that fails is
        // the repair's failure: the draft stands in only for a folder that
        // shows no disk and no flag.
        if let size = try existingDiskGiB() { repaired.capacityGiB = max(size, release.minimumGiB) }
        if let included = try existingBackupChoice() { repaired.includeInBackups = included }
        try writeSettings(repaired)
        applyBackupPolicy(repaired, to: [locations.settings], snapshots: false)
        return repaired
    }

    /// Repair has nothing to write when the settings decode. A file that does
    /// not is what the launch found no guest in, so Repair replaces it; one
    /// that cannot be read at all is left as it is.
    private func requireNoDecodableSettings() throws {
        let data: Data
        do {
            data = try Data(contentsOf: locations.settings)
        } catch where InstanceFiles.isNoSuchFile(error) {
            return
        }
        if (try? JSONDecoder().decode(Guest.self, from: data)) != nil { throw StorageError.settingsExist }
    }

    /// The logical size, in whole GiB rounded up, of the data disk the folder
    /// lists, as the listing spells it (the volume may tell letter cases
    /// apart); the largest where it lists more than one. nil only where the
    /// listing shows no disk or only empty ones. A listed disk that is not a
    /// regular file, or that cannot be inspected, throws.
    private func existingDiskGiB() throws -> Int? {
        var largest: Int?
        for name in try files.listedDataDisks() {
            let facts: FileFacts
            do {
                facts = try snapshotIO.inspect(locations.directory.appendingPathComponent(name))
            } catch where InstanceFiles.isNoSuchFile(error) {
                // The listing has the name: a link to nothing is there.
                throw StorageError.existingFilesUnusable
            }
            guard facts.isRegular else { throw StorageError.existingFilesUnusable }
            guard facts.size > 0 else { continue }
            let (whole, remainder) = facts.size.quotientAndRemainder(dividingBy: Limits.bytesPerGiB)
            largest = max(largest ?? 0, Int(clamping: whole + (remainder == 0 ? 0 : 1)))
        }
        return largest
    }

    /// Whether the folder is in backups as it stands: the flag sits on the
    /// guest's directory (`applyBackupPolicy`). nil only where the folder is
    /// not there; a read that fails otherwise throws.
    private func existingBackupChoice() throws -> Bool? {
        do {
            guard let excluded = try snapshotIO.isExcludedFromBackup(locations.directory) else {
                throw StorageError.existingFilesUnusable
            }
            return !excluded
        } catch where InstanceFiles.isNoSuchFile(error) {
            return nil
        }
    }

    private func writeSettings(_ guest: Guest) throws {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        try snapshotIO.createDirectory(locations.directory)
        try snapshotIO.write(encoder.encode(guest), locations.settings)
    }

    public func create(_ guest: Guest, progress: @escaping @Sendable (Double) -> Void) async throws -> Guest {
        try requireUsablePaths()
        // What is already there is looked at first: a refusal over it is the
        // one with a way on (Repair, Erase), whatever the proof rules say of a
        // creation that has not been allowed to begin.
        try requireSetUpAbsence()
        try requireCreationPermitted()
        // The reserve is looked at last, over a folder that is known to be
        // empty: what the sheet checked is older than this call, and a
        // refusal over the folder enables Create at any space, so a Try Again
        // that finds the folder empty now is a fresh guest the sheet never
        // measured. Repair and Erase ask for no room.
        guard snapshotIO.freeBytes(locations.directory) >= createRequirementBytes else {
            throw StorageError.notEnoughSpace(neededBytes: createRequirementBytes)
        }
        try FileManager.default.createDirectory(at: locations.directory, withIntermediateDirectories: true)
        try files.apply(InstanceDecision(.create, "A new guest."), release: release)
        var created = guest.erased
        created.usedBytes = 0
        try save(created)
        // Only here: a first start makes the data disk of a guest an earlier
        // version set up by the same decision. A guest that cannot be marked
        // keeps Android's own choice.
        try? files.oweSpeechDefault()
        progress(1)
        return created
    }

    /// The erase of the guest. What the next Android must not inherit goes before the first file does, so that a
    /// cut-short erase leaves no old consent behind: the switch of Face ID is turned off in the settings, which are
    /// removed last.
    public func erase(progress: @escaping @Sendable (Double) -> Void) async throws {
        try requireUsablePaths()
        try withdrawFaceID()
        // The data goes next, with the record and any snapshot: a guest that
        // cannot be read any more (an earlier layout) is erased the same way.
        // The choices go last, so a failure before them leaves the guest in
        // view for another try.
        try files.removeAll()
        try files.removeLegacyImages()
        let manager = FileManager.default
        if manager.fileExists(atPath: locations.settings.path) {
            try manager.removeItem(at: locations.settings)
        }
        progress(1)
    }

    public func withdrawFaceID() throws {
        guard FileManager.default.fileExists(atPath: locations.settings.path) else { return }
        // Settings that cannot be read are an error: consent that cannot be seen is not consent that was withdrawn,
        // and nothing is removed over it.
        let data = try Data(contentsOf: locations.settings)
        // A file that does not decode holds no choice that anything loads (a guest of an earlier layout); the
        // erase removes it.
        guard var guest = try? JSONDecoder().decode(Guest.self, from: data), guest.faceID else { return }
        guest.faceID = false
        try writeSettings(guest)
    }

    public func startPlan() -> StartPlan? {
        // A snapshot restore that put its data in place and did not finish
        // completes before a start reads the files (`prepareStart`): the guest
        // then starts as the snapshot's record says, whatever the record it
        // replaces says, and Start is offered on that.
        if let restored = snapshotStore.recordOfUnfinishedRestore() {
            return InstanceRules.plan(state: restored, dataDiskExists: true, snapshotExists: false, release: release)
        }
        return files.startPlan(for: release)
    }

    public func prepareStart(_ guest: Guest, progress: @escaping @Sendable (Double) -> Void) async throws {
        try requireUsablePaths()
        // A restore that began and did not finish completes before anything
        // reads the files; launch does it, and this catches the one a failure
        // left in this process.
        if snapshotStore.restoreUnderWay { try recoverSnapshots() }
        var decision = try files.decide(for: release)
        if decision.action == .refusePending {
            // Start is Try Again; a release other than the one updating
            // refuses the retry with the reason.
            decision = try files.decide(for: release, flags: InstanceFlags(retry: true))
        }
        try files.apply(decision, release: release)
        progress(1)
    }

    public func restoreUpdate() throws {
        // A snapshot restore that began completes before anything else changes
        // the guest's files; after it there is no update copy, and this then
        // says that no update is pending.
        if snapshotStore.restoreUnderWay { try recoverSnapshots() }
        try files.apply(files.decide(for: release, flags: InstanceFlags(restoreSnapshot: true)), release: release)
    }

    /// Whether the guest's first Android boot has not been seen to complete
    /// (`InstanceFiles.firstBootMarker`): a start of it is long by its nature
    /// even when an earlier one ended, and the data disk exists.
    public func firstBootPending() -> Bool {
        files.firstBootPending
    }

    /// Records that the guest reached `sys.boot_completed`, at the moment the
    /// application first sees it. A pending update counts as applied from then
    /// on: its snapshot is dropped and a newer system updates from the data as
    /// it is.
    public func bootCompleted() throws {
        try files.booted(release: release)
    }

    /// Records that the guest reached `sys.boot_completed` and shut down
    /// cleanly (`lastCompleted`).
    public func completeRun() throws {
        try files.complete(release: release)
    }

    /// Records the guest's choices. A memory of zero is not a choice: it is
    /// what a launch with no room for any size shows for that run alone
    /// (`MemoryPolicy.hasRoom`), so the size already kept stays, and a later
    /// launch with room starts from it. A record that exists and cannot be read
    /// or decoded is not "nothing kept": the save fails with that error and the
    /// record is as it was.
    public func save(_ guest: Guest) throws {
        var guest = guest
        if guest.memoryMiB <= 0, FileManager.default.fileExists(atPath: locations.settings.path) {
            guest.memoryMiB = try JSONDecoder()
                .decode(Guest.self, from: Data(contentsOf: locations.settings)).memoryMiB
        }
        try writeSettings(guest)
        applyBackupPolicy(guest)
    }

    /// The data Android has written: what the data disk occupies. The system
    /// is not in it.
    public func measuredUsedBytes() -> UInt64 {
        // A URL caches the resource values it has read, and the disk changes
        // under it while the guest runs, so each measure starts from the path.
        let values = try? URL(fileURLWithPath: locations.data.path).resourceValues(forKeys: [.fileAllocatedSizeKey])
        return UInt64(values?.fileAllocatedSize ?? 0)
    }

    /// iCloud and computer backups include the guest's files only when the
    /// user chose that for the guest. The flag sits on the guest's directory,
    /// which covers whatever is later put in it (the data disk), and on its
    /// files. The user's snapshots are never backed up, whatever the choice:
    /// a backup would hold each at its full size.
    func applyBackupPolicy(_ guest: Guest) {
        applyBackupPolicy(
            guest, to: [locations.directory, locations.data, locations.instance, locations.settings], snapshots: true)
    }

    /// The same policy on the named files alone; Repair sets it on the settings
    /// file it writes and on nothing else.
    func applyBackupPolicy(_ guest: Guest, to urls: [URL], snapshots: Bool) {
        var excluded = URLResourceValues()
        excluded.isExcludedFromBackup = true
        var included = URLResourceValues()
        included.isExcludedFromBackup = false
        for url in urls {
            var target = url
            try? target.setResourceValues(excluded)
            // On a Mac the backup service keeps the exclusion of a path and
            // restores it on a file that replaced the original, as the
            // atomic write of the settings does. A clear finds no flag on the
            // new file and leaves that record in place, so the flag is set
            // first and the clear then removes both.
            if guest.includeInBackups { try? target.setResourceValues(included) }
        }
        if snapshots, FileManager.default.fileExists(atPath: files.snapshots.path) {
            SnapshotStore.excludeFromBackup(files.snapshots)
        }
    }
}

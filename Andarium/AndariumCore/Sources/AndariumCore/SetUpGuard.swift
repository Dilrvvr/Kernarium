// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Why Set Up did not go on over the guest folder. The refusal changes nothing
/// on disk: the application shows it and offers the way out the case allows.
public enum SetUpRefusal: Equatable, Sendable {
    /// The folder could not be listed, so nothing in it could be ruled out.
    case unreadableFolder
    /// The folder holds the data, the record or the keys of a guest whose
    /// settings are missing.
    case incompleteStorage
    /// The folder holds the disk of the first release, which this version
    /// cannot start: Erase is the only way on.
    case firstReleaseDisk
    /// The settings are there and cannot be read, which the launch found
    /// before any Set Up.
    case unreadableSettings

    /// What the person is offered over this refusal, in the order the screen
    /// shows it. Every case ends in a way out that changes nothing: an alert
    /// that only offered Try Again would loop over a folder that stays unreadable.
    public var actions: [SetUpAction] {
        switch self {
        case .incompleteStorage, .unreadableSettings: [.repair, .erase, .notNow]
        case .unreadableFolder: [.tryAgain, .notNow]
        case .firstReleaseDisk: [.erase, .notNow]
        }
    }

    /// Whether Repair (writing the settings alone) is offered.
    public var offersRepair: Bool { actions.contains(.repair) }
}

/// One way on from a refused Set Up (`SetUpRefusal.actions`).
public enum SetUpAction: Hashable, Sendable {
    /// Writes the settings alone and keeps everything else.
    case repair
    /// The existing Erase, with its confirmation.
    case erase
    /// Asks Set Up again, now that the folder may read.
    case tryAgain
    /// Nothing changes.
    case notNow
}

extension InstanceFiles {
    /// The disk of the first release, a system and a data in one image, and the
    /// partial copy of it (`GuestLocations.legacyImages`).
    public static let legacyImageNames = ["guest.img", "guest.img.partial"]
    /// The key store's index and the prefix of every other file it keeps.
    public static let keyStoreIndexFile = "keystore.json"
    public static let keyStoreFilePrefix = "keystore-"

    /// One thing in the guest folder that Set Up must never remove or replace.
    public enum GuardedName: Equatable, Sendable {
        /// This name, in any letter case: the volume may not tell them apart.
        case file(String)
        /// Every name that starts with this.
        case prefix(String)
        /// A directory (the user's snapshots) that is guarded while it holds
        /// any entry at all, an interrupted create or delete included.
        case directoryWithEntries(String)

        func matches(_ name: String) -> Bool {
            let lowered = name.lowercased()
            switch self {
            case .file(let file): return lowered == file.lowercased()
            case .prefix(let prefix): return lowered.hasPrefix(prefix.lowercased())
            case .directoryWithEntries(let directory): return lowered == directory.lowercased()
            }
        }
    }

    /// Every file Set Up could remove or replace that holds user data, keys or
    /// the record of either: the one list, which Set Up's positive absence and
    /// the removal helper both read. A name is added here before any code
    /// removes it.
    public static let setUpGuardedNames: [GuardedName] =
        [.file(dataDisk)]
        + legacyImageNames.map { .file($0) }
        + [
            .file(stateFile),
            .file(keyStoreIndexFile),
            .prefix(keyStoreFilePrefix),
            .directoryWithEntries(SnapshotStore.directoryName),
        ]

    /// Whether `name` is on the list.
    public static func isSetUpGuarded(_ name: String) -> Bool {
        setUpGuardedNames.contains { $0.matches(name) }
    }

    static func isLegacyImage(_ name: String) -> Bool {
        legacyImageNames.contains { $0.lowercased() == name.lowercased() }
    }

    /// What a folder listing says about Set Up's going on.
    enum SetUpAbsence: Equatable {
        /// The listing succeeded and shows no guarded name (or the folder is not there).
        case absent
        /// A guarded name is there; `legacyImage` when it is the first release's disk.
        case present(legacyImage: Bool)
        /// The listing, or the listing of the snapshots, failed.
        case unreadable
    }

    /// Positive absence: Set Up goes on only when a listing that
    /// throws on failure succeeds and shows none of the guarded names. A folder
    /// that does not exist holds none; every other failure is "cannot say".
    func setUpAbsence() -> SetUpAbsence {
        let names: [String]
        do {
            names = try io.list(directory)
        } catch {
            return Self.isNoSuchFile(error) ? .absent : .unreadable
        }
        var present = false
        var legacy = false
        for name in names {
            guard let rule = Self.setUpGuardedNames.first(where: { $0.matches(name) }) else { continue }
            if case .directoryWithEntries = rule {
                let entries: [String]
                do {
                    entries = try io.list(directory.appendingPathComponent(name, isDirectory: true))
                } catch {
                    return .unreadable
                }
                if entries.isEmpty { continue }
            }
            present = true
            if Self.isLegacyImage(name) { legacy = true }
        }
        return present ? .present(legacyImage: legacy) : .absent
    }

    /// The names the folder lists for the data disk, in any letter case: the
    /// listing Set Up's guard reads, so that what Repair sizes is what the
    /// guard saw. A folder that is not there lists none; any other failure of
    /// the listing throws.
    func listedDataDisks() throws -> [String] {
        do {
            return try io.list(directory).filter { $0.lowercased() == Self.dataDisk }
        } catch where Self.isNoSuchFile(error) {
            return []
        }
    }

    /// The key store's index and every file it keeps beside it.
    static func isKeyStoreFile(_ name: String) -> Bool {
        let lowered = name.lowercased()
        return lowered == keyStoreIndexFile || lowered.hasPrefix(keyStoreFilePrefix)
    }

    /// The journal of the one operation under way (`GuestKeyStore`). An erase
    /// leaves it for last.
    static func isKeyStoreJournal(_ name: String) -> Bool {
        name.lowercased() == KeyStoreName.journalFile
    }

    /// The disks whose appearance stops a start's create: the data disk and
    /// the two images of the first release.
    static func isDisk(_ name: String) -> Bool {
        let lowered = name.lowercased()
        return lowered == dataDisk || isLegacyImage(name)
    }

    /// The start path's own check: `decide` chose to create because no
    /// data disk was there, and a start then removes none. The folder is
    /// listed again just before the first removal, and a disk that has
    /// appeared since, or a listing that fails, refuses with nothing removed.
    func requireNoDisk() throws {
        let names: [String]
        do {
            names = try io.list(directory)
        } catch {
            throw InstanceError.refused(KeyStoreWords.unreadableBody)
        }
        if names.contains(where: Self.isDisk) {
            throw InstanceError.refused(InstanceRules.dataWithoutRecordReason)
        }
    }

    /// The one removal of Set Up and of the create a start applies. A guarded
    /// name is never removed, so a removal added later cannot reach user data
    /// without changing the list: the name returns on confirmed absence, and
    /// presence or a lookup that cannot say throws, with no removal issued.
    /// Anything else goes as it always did, and a failure to remove it is not
    /// Set Up's to stop on. The erase has its own removal (`removeAll`).
    func removeForNewGuest(_ url: URL) throws {
        guard Self.isSetUpGuarded(url.lastPathComponent) else {
            try? io.remove(url)
            return
        }
        // What is there is judged without following a link: a link that points
        // nowhere is there.
        do {
            _ = try FileManager.default.attributesOfItem(atPath: url.path)
        } catch {
            if Self.isNoSuchFile(error) { return }
            throw InstanceError.refused(KeyStoreWords.unreadableBody)
        }
        throw InstanceError.refused(KeyStoreWords.removalRefused)
    }

    /// `ENOENT` as Foundation and the POSIX layer each report it.
    static func isNoSuchFile(_ error: Error) -> Bool {
        let failure = error as NSError
        if failure.domain == NSCocoaErrorDomain, failure.code == NSFileReadNoSuchFileError || failure.code == NSFileNoSuchFileError {
            return true
        }
        if failure.domain == NSPOSIXErrorDomain, failure.code == Int(ENOENT) { return true }
        if let posix = error as? POSIXError, posix.code == .ENOENT { return true }
        return false
    }
}

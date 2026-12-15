// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a guest folder this process does not run says of its snapshots.
public struct SnapshotFolderListing: Equatable, Sendable {
    /// Newest first, a damaged one (no readable record) last. Nothing is
    /// measured, so every figure is zero as a lower bound. `restore` only tells
    /// a damaged record from a readable one: nothing is restored from such a
    /// folder, and what a restore would do takes the copy of `instance.json`,
    /// which is not opened.
    public var items: [SnapshotSummary]
    /// A restore that did not finish is recorded in the folder: it completes
    /// when that guest is next started, and no snapshot is deleted until then.
    public var hasUnfinishedRestore: Bool

    public init(items: [SnapshotSummary] = [], hasUnfinishedRestore: Bool = false) {
        self.items = items
        self.hasUnfinishedRestore = hasUnfinishedRestore
    }
}

/// The snapshots of a guest folder that no guest of this process runs on:
/// another virtual machine's, listed from their records and deleted. It reads
/// no disk and no `instance.json`, and starts no recovery: a half-done step is
/// finished when that guest next runs (`TwoDiskStorage.recoverSnapshots`).
public struct SnapshotFolder: Sendable {
    public let directory: URL
    var io = SnapshotFileOperations.live

    public init(directory: URL) {
        self.directory = directory
    }

    private var root: URL { InstanceFiles(directory: directory).snapshots }

    private var hasRestoreIntent: Bool {
        FileManager.default.fileExists(atPath: root.appendingPathComponent(SnapshotStore.restoreFile).path)
    }

    /// The snapshots, from their records alone. A folder that holds none, and
    /// one that is not there, have none.
    public func listing() -> SnapshotFolderListing {
        let names = (try? io.list(root)) ?? []
        // Only a name that is an identifier is a snapshot, so what a create or
        // a delete left behind (`.new-`, `.gone-`) is none.
        let found: [(id: SnapshotID, record: SnapshotRecord?)] = names.compactMap { name in
            guard let id = SnapshotID(name) else { return nil }
            let folder = root.appendingPathComponent(id.rawValue, isDirectory: true)
            var isDirectory: ObjCBool = false
            guard FileManager.default.fileExists(atPath: folder.path, isDirectory: &isDirectory), isDirectory.boolValue
            else { return nil }
            return (id, SnapshotStore.record(in: folder))
        }
        let unknown = SnapshotFigure(bytes: 0, isLowerBound: true)
        let items = found
            .sorted { SnapshotStore.isListedBefore(($0.id, $0.record?.created), ($1.id, $1.record?.created)) }
            .map { id, record in
                SnapshotSummary(
                    id: id, name: record?.name ?? "", created: record?.created ?? .distantPast,
                    releaseID: record?.releaseID ?? "", buildNumber: record?.buildNumber ?? 0,
                    diskGiB: record?.diskGiB ?? 0, restore: record == nil ? .refused(.incomplete) : .asIs,
                    kept: unknown, freesWhenDeleted: unknown)
            }
        return SnapshotFolderListing(items: items, hasUnfinishedRestore: hasRestoreIntent)
    }

    /// Deletes one snapshot, as `TwoDiskStorage.deleteSnapshot` does: set
    /// aside by one rename and then removed. While a restore is recorded in the
    /// folder nothing is deleted, so that the guest finds what its restore
    /// names when it is next started.
    public func delete(_ id: SnapshotID) throws {
        if hasRestoreIntent { throw SnapshotRefusal.restoreUnfinished }
        try SnapshotStore.remove(id, from: root, io: io)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

private let folderCrashDate = Date(timeIntervalSince1970: 1_795_000_000)

private func exists(_ url: URL) -> Bool { FileManager.default.fileExists(atPath: url.path) }

/// The snapshots of a guest folder this process does not run: another virtual
/// machine's, listed from the records and deleted.
@Suite(.enabled(if: temporaryVolumeClones, "needs a volume that clones files"))
struct SnapshotFolderTests {
    private func folder(of fixture: SnapshotFixture) -> SnapshotFolder {
        SnapshotFolder(directory: fixture.directory)
    }

    private func writeIntent(for id: SnapshotID, in fixture: SnapshotFixture) throws {
        try Data(#"{"schema": 1, "snapshot": "\#(id.rawValue)"}"#.utf8)
            .write(to: fixture.snapshots.appendingPathComponent("restore.json"))
    }

    @Test func aFolderThatIsNotThereOrHoldsNoSnapshotsHasNone() async throws {
        let fixture = try await SnapshotFixture.make()
        defer { fixture.cleanUp() }
        let absent = SnapshotFolder(directory: fixture.scratch("nothing").appendingPathComponent("Guest"))
        #expect(absent.listing() == SnapshotFolderListing())
        // A guest that has run and has no `Snapshots/` folder yet.
        #expect(!exists(fixture.snapshots))
        #expect(folder(of: fixture).listing() == SnapshotFolderListing())
        try FileManager.default.createDirectory(at: fixture.snapshots, withIntermediateDirectories: true)
        #expect(folder(of: fixture).listing() == SnapshotFolderListing())
    }

    @Test func theSnapshotsAreListedNewestFirstFromTheirRecordsAndNothingIsMeasured() async throws {
        let fixture = try await SnapshotFixture.make(gib: 4)
        defer { fixture.cleanUp() }
        let start = folderCrashDate
        let oldest = try fixture.storage.createSnapshot(named: "oldest", now: start)
        let newest = try fixture.storage.createSnapshot(named: "", now: start.addingTimeInterval(200))
        let middle = try fixture.storage.createSnapshot(named: "middle", now: start.addingTimeInterval(100))

        let listing = folder(of: fixture).listing()
        #expect(listing.items.map(\.id) == [newest.id, middle.id, oldest.id])
        #expect(listing.items.map(\.name) == ["", "middle", "oldest"])
        #expect(listing.items.map(\.releaseID) == Array(repeating: "20261031-los24-r4", count: 3))
        #expect(listing.items.map(\.buildNumber) == [100, 100, 100])
        #expect(listing.items.map(\.created) == [newest.created, middle.created, oldest.created])
        #expect(listing.items.allSatisfy { $0.restore == .asIs && !$0.isDamaged })
        #expect(listing.items.allSatisfy { $0.freesWhenDeleted == SnapshotFigure(bytes: 0, isLowerBound: true) })
        #expect(!listing.hasUnfinishedRestore)
        // The same order as the guest's own listing, unmeasured.
        #expect(listing.items.map(\.id) == fixture.storage.snapshotListing(measured: false).items.map(\.id))
    }

    @Test func aRecordThatCannotBeReadIsListedLastAsDamagedAndCanBeDeleted() async throws {
        let fixture = try await SnapshotFixture.make()
        defer { fixture.cleanUp() }
        let damaged = try fixture.storage.createSnapshot(named: "damaged", now: folderCrashDate.addingTimeInterval(100))
        let whole = try fixture.storage.createSnapshot(named: "whole", now: folderCrashDate)
        let record = fixture.snapshots.appendingPathComponent(damaged.id.rawValue).appendingPathComponent("snapshot.json")
        try Data("not a record".utf8).write(to: record)

        let items = folder(of: fixture).listing().items
        #expect(items.map(\.id) == [whole.id, damaged.id])
        #expect(items.map(\.isDamaged) == [false, true])
        #expect(items[1].name == "")
        try folder(of: fixture).delete(damaged.id)
        #expect(folder(of: fixture).listing().items.map(\.id) == [whole.id])
    }

    @Test func whatACreateOrADeleteLeftBehindIsNoSnapshot() async throws {
        let fixture = try await SnapshotFixture.make()
        defer { fixture.cleanUp() }
        let made = try fixture.storage.createSnapshot(named: "kept")
        let record = try Data(contentsOf: fixture.snapshots.appendingPathComponent(made.id.rawValue).appendingPathComponent("snapshot.json"))
        for name in [".new-\(SnapshotID().rawValue)", ".gone-\(SnapshotID().rawValue)", "not-a-snapshot"] {
            let left = fixture.snapshots.appendingPathComponent(name)
            try FileManager.default.createDirectory(at: left, withIntermediateDirectories: true)
            try record.write(to: left.appendingPathComponent("snapshot.json"))
        }
        // A file that has a snapshot's name is none.
        try Data("x".utf8).write(to: fixture.snapshots.appendingPathComponent(SnapshotID().rawValue))
        #expect(folder(of: fixture).listing().items.map(\.id) == [made.id])
    }

    @Test func aNameOfTwentyFourCharactersInAnotherScriptStaysAsItIs() async throws {
        let fixture = try await SnapshotFixture.make()
        defer { fixture.cleanUp() }
        let name = String(repeating: "虛擬機器", count: 6)
        #expect(name.count == 24)
        try _ = fixture.storage.createSnapshot(named: name)
        #expect(folder(of: fixture).listing().items.map(\.name) == [name])
    }

    @Test func aRestoreRecordedInTheFolderIsReportedAndNothingIsDeletedThen() async throws {
        let fixture = try await SnapshotFixture.make()
        defer { fixture.cleanUp() }
        let restored = try fixture.storage.createSnapshot(named: "restored")
        let other = try fixture.storage.createSnapshot(named: "other")
        try writeIntent(for: restored.id, in: fixture)

        #expect(folder(of: fixture).listing().hasUnfinishedRestore)
        // Not even the one the restore does not name.
        for id in [restored.id, other.id] {
            #expect(throws: SnapshotRefusal.restoreUnfinished) { try folder(of: fixture).delete(id) }
        }
        #expect(Set(folder(of: fixture).listing().items.map(\.id)) == [restored.id, other.id])
        // A record of a restore that cannot be read refuses as well.
        try Data("?".utf8).write(to: fixture.snapshots.appendingPathComponent("restore.json"))
        #expect(folder(of: fixture).listing().hasUnfinishedRestore)
        #expect(throws: SnapshotRefusal.restoreUnfinished) { try folder(of: fixture).delete(other.id) }
    }

    @Test func aDeleteRemovesThatSnapshotAloneAndLeavesTheGuestAsItWas() async throws {
        let fixture = try await SnapshotFixture.make(marker: 1)
        defer { fixture.cleanUp() }
        let kept = try fixture.storage.createSnapshot(named: "kept")
        let doomed = try fixture.storage.createSnapshot(named: "doomed")
        let data = TestDisk.fingerprint(fixture.data)
        let record = try Data(contentsOf: fixture.files.state)

        try folder(of: fixture).delete(doomed.id)
        #expect(folder(of: fixture).listing().items.map(\.id) == [kept.id])
        #expect(fixture.names().filter { $0.contains(".gone-") }.isEmpty)
        #expect(TestDisk.fingerprint(fixture.data) == data)
        #expect(try Data(contentsOf: fixture.files.state) == record)
        #expect(throws: SnapshotRefusal.missing) { try folder(of: fixture).delete(doomed.id) }
        #expect(throws: SnapshotRefusal.missing) { try folder(of: fixture).delete(SnapshotID()) }
    }

    @Test func aDeleteCrashedBetweenAnyTwoCallsIsGoneOrWholeAndTheNextRunCleansIt() async throws {
        let fixture = try await SnapshotFixture.make()
        defer { fixture.cleanUp() }
        let kept = try fixture.storage.createSnapshot(named: "kept")
        let doomed = try fixture.storage.createSnapshot(named: "doomed")
        let faults = SnapshotFaults(guestDirectory: fixture.directory, captureTo: fixture.scratch("copies"))
        var other = folder(of: fixture)
        other.io = faults.operations
        try other.delete(doomed.id)
        faults.captureNow()
        let commit = try #require(faults.calls.firstIndex { $0.name == "rename" })

        #expect(faults.captures.count > 3)
        for (index, capture) in faults.captures.enumerated() {
            let gone = index > commit
            #expect(
                Set(SnapshotFolder(directory: capture).listing().items.map(\.id)) == (gone ? [kept.id] : [doomed.id, kept.id]),
                "before call \(index + 1)")
            // What a crash left is removed when that guest next runs.
            try TwoDiskStorage(
                locations: GuestLocations(directory: capture), release: fixture.storage.release,
                releaseDirectory: fixture.storage.releaseDirectory
            ).recoverSnapshots()
            #expect(GuestDirectory.leftovers(capture).isEmpty, "before call \(index + 1)")
        }
    }
}

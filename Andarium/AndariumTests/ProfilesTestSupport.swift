// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import UIKit
@testable import Andarium

/// The snapshots of the profiles not in use, held in memory, with what was
/// deleted from which.
final class FakeProfileSnapshots: ProfileSnapshots, @unchecked Sendable {
    private let lock = NSLock()
    private var listings: [VirtualMachineID?: SnapshotFolderListing] = [:]
    private var removed: [Removal] = []
    private var refusal: SnapshotRefusal?
    private var deletesHeld = false
    private var deletesWaiting: [CheckedContinuation<Void, Never>] = []
    private var calls = 0

    struct Removal: Equatable {
        let snapshot: SnapshotID
        let machine: VirtualMachineID?
    }

    var removals: [Removal] { lock.withLock { removed } }
    /// How many deletes were asked of it, those that are held included.
    var deleteCalls: Int { lock.withLock { calls } }

    /// The deletes asked from now on wait until `releaseDeletes`.
    func holdDeletes() {
        lock.withLock { deletesHeld = true }
    }

    func releaseDeletes() {
        let waiting = lock.withLock { () -> [CheckedContinuation<Void, Never>] in
            deletesHeld = false
            defer { deletesWaiting = [] }
            return deletesWaiting
        }
        waiting.forEach { $0.resume() }
    }

    func hold(_ items: [SnapshotSummary], of machine: VirtualMachineID?, unfinishedRestore: Bool = false) {
        lock.withLock {
            listings[machine] = SnapshotFolderListing(items: items, hasUnfinishedRestore: unfinishedRestore)
        }
    }

    func refuseDeletes(_ reason: SnapshotRefusal) {
        lock.withLock { refusal = reason }
    }

    func listing(of machine: VirtualMachineID?) async -> SnapshotFolderListing {
        lock.withLock { listings[machine] ?? SnapshotFolderListing() }
    }

    func delete(_ snapshot: SnapshotID, of machine: VirtualMachineID?) async throws {
        lock.withLock { calls += 1 }
        await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
            let waits = lock.withLock { () -> Bool in
                if deletesHeld { deletesWaiting.append(continuation) }
                return deletesHeld
            }
            if !waits { continuation.resume() }
        }
        try lock.withLock {
            if let refusal { throw refusal }
            removed.append(Removal(snapshot: snapshot, machine: machine))
            listings[machine]?.items.removeAll { $0.id == snapshot }
        }
    }
}

/// A Home with several profiles: a folder of virtual machines and a defaults
/// database of its own, the snapshots of the one in use from a fake driver and
/// those of the others from `FakeProfileSnapshots`.
@MainActor
final class ProfilesTestHome {
    let root: URL
    private let suite = "andarium-profiles-test-\(UUID().uuidString)"
    let defaults: UserDefaults
    let others = FakeProfileSnapshots()
    let driver: FakeSnapshotDriver
    let model: AppModel
    private(set) var made: [String: VirtualMachine] = [:]

    /// `names` are made besides the ordinary one; `inUse` names the one this
    /// process runs, or nil for the ordinary one.
    init(_ names: [String] = [], inUse: String? = nil, snapshots: [SnapshotSummary] = []) throws {
        root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
            .appendingPathComponent("andarium-profiles-test-\(UUID().uuidString)", isDirectory: true)
        defaults = UserDefaults(suiteName: suite)!
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)
        model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "20261109-los24-r20", kernel: "Linux 6.18", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1 << 30)
        driver = FakeSnapshotDriver(items: snapshots)
        model.snapshotDriver = driver
        model.launchApplied = true
        model.driver = StubDriver(plan: .normal)
        model.phase = .home
        let store = VirtualMachineStore(root: root.appendingPathComponent("Guests"))
        for name in names {
            made[name] = try store.create(name: name)
        }
        // As a launch has it: the one in use is the one chosen.
        let choice = VirtualMachineChoice(defaults: defaults)
        choice.choose(inUse.flatMap { made[$0]?.id })
        model.machines = VirtualMachineSwitcher(
            store: store, choice: choice, inUse: inUse.flatMap { made[$0] }, forget: { _ in true })
        model.profiles.source = others
    }

    var machines: VirtualMachineSwitcher { model.machines! }

    func id(_ name: String) -> VirtualMachineID { made[name]!.id }

    /// Reads what the sheet reads when it opens.
    func read() async {
        await model.snapshots.reload()
        await model.profiles.load()
    }

    func remove() {
        try? FileManager.default.removeItem(at: root)
        defaults.removePersistentDomain(forName: suite)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// A Set Up that refused over files that are already there (`SetUpRefusal`)
/// leaves the model with the refusal and what it was asked to create; Repair,
/// Try Again and Erase are the ways on. The words are drafts and the screens
/// owed, so these tests hold the state, not the alert.
@MainActor
final class IncompleteStorageTests {
    // The model of a test adopts the process's App Intent hub, which the suites
    // of Add to Home Screen replace: these take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model() -> (AppModel, StubDriver) {
        let model = AppModel(
            guest: nil, host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .preview, createRequirementBytes: 1
        )
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        return (model, driver)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    @Test(arguments: [SetUpRefusal.incompleteStorage, .unreadableFolder, .firstReleaseDisk])
    func aRefusedSetUpKeepsTheRefusalAndTheGuestAndSetsNothingUp(_ refusal: SetUpRefusal) async {
        let (model, driver) = model()
        driver.createError = StorageError.setUpRefused(refusal)
        let asked = Guest.fresh(on: host)
        model.create(asked)
        #expect(await eventually { model.busy == nil && model.incompleteStorage != nil })
        #expect(model.incompleteStorage == IncompleteStorage(refusal: refusal, guest: asked))
        #expect(model.guest == nil)
        #expect(model.alert == nil)
    }

    /// Files that are already there are the one thing Create must reach when
    /// the device is short of space: its refusal offers Repair and Erase, which
    /// the space notice would otherwise hide behind a disabled button.
    @Test func filesThatAreThereKeepCreateAvailableWithoutRoomForANewGuest() {
        let full = HostDevice(
            name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 1_000
        )
        let model = AppModel(
            guest: nil, host: full,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .preview, createRequirementBytes: 10_000_000_000
        )
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.refreshExistingStorage()
        #expect(!model.canCreate)
        for refusal in [SetUpRefusal.incompleteStorage, .firstReleaseDisk, .unreadableFolder] {
            driver.existingStorage = refusal
            model.refreshExistingStorage()
            #expect(model.canCreate)
        }
        driver.existingStorage = nil
        model.refreshExistingStorage()
        #expect(!model.canCreate)
    }

    @Test func anotherFailureOfSetUpStaysTheGenericAlert() async {
        let (model, driver) = model()
        driver.createError = StorageError.missingRelease
        model.create(Guest.fresh(on: host))
        #expect(await eventually { model.alert != nil })
        #expect(model.alert?.title == "The virtual machine could not be created")
        #expect(model.incompleteStorage == nil)
    }

    @Test func repairWritesTheSettingsAndShowsTheGuest() async throws {
        let (model, driver) = model()
        driver.createError = StorageError.setUpRefused(.incompleteStorage)
        let asked = Guest.fresh(on: host)
        model.create(asked)
        #expect(await eventually { model.incompleteStorage != nil })
        let pending = try #require(model.incompleteStorage)
        model.repairIncompleteStorage(pending)
        #expect(await eventually { model.busy == nil && model.guest != nil })
        #expect(driver.repaired == [asked])
        #expect(model.incompleteStorage == nil)
        #expect(model.alert == nil)
    }

    @Test func repairIsNotOfferedForAFirstReleaseDisk() async throws {
        let (model, driver) = model()
        model.repairIncompleteStorage(IncompleteStorage(refusal: .firstReleaseDisk, guest: Guest.fresh(on: host)))
        try await Task.sleep(for: .milliseconds(100))
        #expect(driver.repaired.isEmpty)
        #expect(model.busy == nil && model.guest == nil)
    }

    @Test func aFailedRepairSaysSoAndSetsNothingUp() async throws {
        let (model, driver) = model()
        driver.repairError = StorageError.settingsExist
        model.repairIncompleteStorage(IncompleteStorage(refusal: .incompleteStorage, guest: Guest.fresh(on: host)))
        #expect(await eventually { model.alert != nil })
        #expect(model.alert?.title == KeyStoreWords.repairFailure)
        #expect(model.guest == nil)
    }

    @Test func tryAgainAsksSetUpAgainAndSetsUpWhenTheFolderReads() async throws {
        let (model, driver) = model()
        driver.createError = StorageError.setUpRefused(.unreadableFolder)
        let asked = Guest.fresh(on: host)
        model.create(asked)
        #expect(await eventually { model.incompleteStorage != nil })
        let pending = try #require(model.incompleteStorage)
        driver.createError = nil
        model.retrySetUp(pending)
        #expect(await eventually { model.busy == nil && model.guest != nil })
        #expect(model.incompleteStorage == nil)
    }

    /// The virtual machine has files and no guest: Erase asks the existing
    /// confirmation, and the erase it confirms reaches the files.
    @Test func eraseAsksTheExistingConfirmationAndErasesTheFilesOfAGuestlessFolder() async throws {
        let (model, driver) = model()
        driver.createError = StorageError.setUpRefused(.firstReleaseDisk)
        model.create(Guest.fresh(on: host))
        #expect(await eventually { model.incompleteStorage != nil })
        model.eraseIncompleteStorage()
        #expect(model.incompleteStorage == nil)
        #expect(await eventually { model.confirmingErase })
        #expect(driver.erased == 0)
        model.erase()
        #expect(await eventually { driver.erased == 1 && model.busy == nil })
        #expect(model.guest == nil)
    }

    /// A folder that holds snapshots and no guest: Home never listed them, and
    /// Erase deletes them, so the confirmation names them.
    @Test func theEraseConfirmationOfAGuestlessFolderCountsItsSnapshots() async {
        let (model, driver) = model()
        let snapshots = ["Before", "After"].map {
            SnapshotSummary(
                id: SnapshotID(), name: $0, created: Date(), releaseID: "20261109-los24-r20", buildNumber: 1, diskGiB: 16,
                restore: .asIs, kept: SnapshotFigure(bytes: 4096), freesWhenDeleted: SnapshotFigure(bytes: 4096))
        }
        model.snapshotDriver = FakeSnapshotDriver(items: snapshots)
        driver.createError = StorageError.setUpRefused(.incompleteStorage)
        model.create(Guest.fresh(on: host))
        #expect(await eventually { model.incompleteStorage != nil })
        #expect(model.snapshots.count == 0)
        model.eraseIncompleteStorage()
        #expect(await eventually { model.confirmingErase })
        #expect(model.snapshots.count == 2)
    }
}

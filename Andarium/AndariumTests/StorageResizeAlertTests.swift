// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// Home's Resize: the sheet where there is a larger size to choose, and at the
/// largest size an alert that says so and no sheet. The words are the ones
/// the row's note used before (the test action pins English).
@MainActor
struct StorageResizeAlertTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux 6.18",
        architecture: "arm64, 4 KiB pages", appVersion: "1"
    )

    private func home(capacityGiB: Int, releaseMaximumGiB: Int = Limits.capacityRangeGiB.upperBound) -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
            createRequirementBytes: 1
        )
        model.releaseMaximumGiB = releaseMaximumGiB
        model.guest?.capacityGiB = capacityGiB
        return model
    }

    @Test func belowTheLargestSizeResizeOpensTheSheetAndNoAlertShows() {
        let model = home(capacityGiB: 124)
        #expect(!model.guestIsAtLargestStorageSize)
        model.resizeStorage()
        #expect(model.sheet == .resize)
        #expect(!model.largestStorageSizeShowing)
    }

    @Test func atTheLargestSizeResizeShowsTheAlertAndOpensNoSheet() {
        let model = home(capacityGiB: Limits.capacityRangeGiB.upperBound)
        #expect(model.guestIsAtLargestStorageSize)
        model.resizeStorage()
        #expect(model.largestStorageSizeShowing)
        #expect(model.sheet == nil)
    }

    @Test func theAlertNamesTheLastSizeTheRulerOffersWhichCanBeBelowThe128GiBEnd() {
        let full = home(capacityGiB: 128)
        #expect(StorageSizeWords.largest(gib: full.largestStorageGiB) == "128 GiB is the largest size")
        // A device that filled up after a large first choice has fewer sizes to offer.
        let filled = home(capacityGiB: 100, releaseMaximumGiB: 100)
        #expect(filled.capacityStopsGiB.last == 100)
        #expect(filled.guestIsAtLargestStorageSize)
        filled.resizeStorage()
        #expect(filled.largestStorageSizeShowing)
        #expect(filled.sheet == nil)
        #expect(StorageSizeWords.largest(gib: filled.largestStorageGiB) == "100 GiB is the largest size")
    }

    @Test func aGrowthStillPendingToTheLargestSizeLeavesResizeItsSheet() {
        let model = home(capacityGiB: 24)
        model.guest?.pendingCapacityGiB = Limits.capacityRangeGiB.upperBound
        #expect(!model.guestIsAtLargestStorageSize)
        model.resizeStorage()
        #expect(model.sheet == .resize)
        #expect(!model.largestStorageSizeShowing)
    }

    @Test func withNoGuestThereIsNoLargestSizeToReach() {
        let model = home(capacityGiB: 128)
        model.guest = nil
        #expect(!model.guestIsAtLargestStorageSize)
    }
}

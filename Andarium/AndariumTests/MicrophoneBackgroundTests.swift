// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// A guest kept running behind its screen records nothing: iOS would keep
/// recording for a background audio session, so the microphone is closed
/// whatever the switch says and is as the switch says again on the return.
@MainActor
struct MicrophoneBackgroundTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func rig(on: Bool) -> (AppModel, MicrophoneController, GuestMicrophone) {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.guest?.microphone = on
        let told = GuestMicrophone()
        let controller = MicrophoneController(model: model, source: FakeMicrophone(.granted)) { told.tell($0) }
        model.microphone = controller
        return (model, controller, told)
    }

    @Test func aSwitchThatIsOnIsClosedBehindTheScreenAndOpenAgainOnTheReturn() {
        // The controller holds the model weakly: the test keeps it.
        let (model, controller, told) = rig(on: true)
        defer { withExtendedLifetime(model) {} }
        controller.setClosedInBackground(true)
        controller.setClosedInBackground(false)
        #expect(told.told == [false, true])
    }

    @Test func aSwitchThatIsOffStaysOffOnTheReturn() {
        let (model, controller, told) = rig(on: false)
        defer { withExtendedLifetime(model) {} }
        controller.setClosedInBackground(true)
        controller.setClosedInBackground(false)
        #expect(told.told == [false, false])
    }

    @Test func aSwitchTurnedOnBehindTheScreenWaitsForTheReturn() {
        let (model, controller, told) = rig(on: false)
        controller.setClosedInBackground(true)
        model.setMicrophone(true)
        #expect(told.told.allSatisfy { !$0 }, "\(told.told)")
        controller.setClosedInBackground(false)
        #expect(told.told.last == true)
    }
}

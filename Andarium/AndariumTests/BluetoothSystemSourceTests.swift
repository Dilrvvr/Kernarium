// SPDX-License-Identifier: GPL-2.0-or-later
#if ANDARIUM_BLUETOOTH

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// The system's source of the Bluetooth access, and the start that reads what the model holds of it. iOS's own
/// question is never raised here: the Simulator has no Bluetooth manager, so the source answers without one.
@MainActor
struct BluetoothSystemSourceTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    #if targetEnvironment(simulator)
    @Test func theSimulatorHasNoBluetoothAndTheSourceSaysSoWithoutAskingAnything() {
        let source = SystemBluetoothSource()
        #expect(source.access == .unavailable)
        var answers: [BluetoothAccess] = []
        source.request { answers.append($0) }
        // At once, on the caller's turn: nothing waits for a manager that is never made.
        #expect(answers == [.unavailable])
        source.request { answers.append($0) }
        #expect(answers == [.unavailable, .unavailable])
        #expect(source.access == .unavailable)
    }

    @Test func theSimulatorShowsTheRowDisabledAndNeverTakesTheChoiceBackOrAsks() {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.openSettings = {}
        model.bluetoothLE = .on
        model.bluetooth = BluetoothController(model: model, source: SystemBluetoothSource())
        #expect(model.bluetoothAccess == .unavailable && !model.bluetoothAccess.offered)
        model.setBluetooth(true)
        #expect(!model.bluetoothShownOn && model.guest?.bluetooth == false && model.permissionPrompt == nil)
        model.bluetooth?.refresh()
        #expect(model.bluetoothAccess == .unavailable)
    }
    #endif

    /// A model whose Bluetooth row follows `access`, and what a start asks of it through the run.
    private func start(access: BluetoothAccess, switchOn: Bool, offered: Bool = true, simulator: Bool = false) -> Bool {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.bluetoothLE = .on
        let fake = FakeBluetooth(access)
        model.bluetooth = BluetoothController(model: model, source: fake)
        model.guest?.bluetooth = switchOn
        // The start reads the access again through the controller, then asks the run, whose authorization is the
        // model's.
        model.bluetooth?.refresh()
        let run = BluetoothRun(
            identityFile: { URL(fileURLWithPath: "/nonexistent/identity.json") },
            authorization: { model.bluetoothAccess.authorization }, simulator: simulator,
            availability: { model.bluetoothLE })
        return run.begin(switchOn: model.guest?.bluetooth == true, releaseOffers: offered)
    }

    @Test func aStartAsksForBluetoothAsTheModelHoldsTheSwitchAndTheAccess() {
        #expect(start(access: .allowed, switchOn: true))
        #expect(!start(access: .allowed, switchOn: false))
        #expect(!start(access: .denied, switchOn: true), "the choice was taken back with the refusal")
        #expect(!start(access: .restricted, switchOn: true))
        #expect(!start(access: .notDetermined, switchOn: true), "a choice made under access that has ended")
        #expect(!start(access: .unavailable, switchOn: true))
        #expect(!start(access: .allowed, switchOn: true, offered: false))
        #expect(!start(access: .allowed, switchOn: true, simulator: true))
    }
}

#endif

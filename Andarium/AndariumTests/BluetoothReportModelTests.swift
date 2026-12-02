// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// The bug report carries the driver's words about Bluetooth, beside the location's, and only when the driver has
/// them: a stub stands for the runtime.
@Suite(.serialized)
@MainActor
struct BluetoothReportModelTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func setup() -> (model: AppModel, driver: StubDriver) {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.phase = .running(.normal)
        return (model, driver)
    }

    private func entries(_ model: AppModel, _ driver: StubDriver) async throws -> [String: String] {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-bluetooth-report-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        model.diagnosticsDirectory = directory
        let file = try TestZip.staged(entries: ["bugreport-test.txt": Data("android\n".utf8)])
        driver.bugReport = { _ in file }
        let report = try await model.bugReportWork()({ _ in })
        defer { try? FileManager.default.removeItem(at: report) }
        var named: [String: String] = [:]
        for entry in try TestZip.entries(of: report) { named[entry.name] = String(decoding: entry.data, as: UTF8.self) }
        return named
    }

    @Test func aBugReportCarriesTheDriversWordsAboutBluetooth() async throws {
        let (model, driver) = setup()
        var session = BluetoothSessionSnapshot()
        session.boot = 1
        session.streamsOpened = 2
        driver.bluetoothReport = BluetoothReport.entry(
            .init(
                switchOn: true, authorization: .allowedAlways, releaseOffers: true, requested: true, session: session,
                availability: .on))
        let named = try await entries(model, driver)
        let text = try #require(named["andarium/bluetooth.txt"])
        #expect(text.hasPrefix("bluetooth switch: on\n"))
        #expect(text.contains("streams opened in the run: 2\n"))
        // Nothing else of Bluetooth travels, and nothing here names a path of the container.
        #expect(!text.contains(NSHomeDirectory()))
    }

    @Test func aDriverWithNoBluetoothAddsNoEntry() async throws {
        let (model, driver) = setup()
        let named = try await entries(model, driver)
        #expect(named["andarium/bluetooth.txt"] == nil)
        #expect(named["andarium/location.txt"] != nil)
    }
}

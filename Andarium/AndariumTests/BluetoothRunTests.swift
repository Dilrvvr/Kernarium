// SPDX-License-Identifier: GPL-2.0-or-later
#if ANDARIUM_BLUETOOTH

import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// What the app's Bluetooth run says of itself, with iOS's authorization and the device set by the test.
struct BluetoothRunTests {
    private func run(authorization: BluetoothAuthorization = .allowedAlways, simulator: Bool = false) -> BluetoothRun {
        BluetoothRun(
            identityFile: { URL(fileURLWithPath: "/nonexistent/identity.json") }, authorization: { authorization },
            simulator: simulator, availability: { .on })
    }

    @Test func whatTheRunAskedForIsStillItsFactAfterTheRunEnded() {
        let run = run()
        #expect(run.begin(switchOn: true, releaseOffers: true))
        run.end()
        #expect(run.requested)
        // The next run says its own.
        #expect(!run.begin(switchOn: false, releaseOffers: true))
        run.end()
        #expect(!run.requested)
    }

    // MARK: The controller's identity for the start

    private func installation(dataDisk: Bool) throws -> (files: InstanceFiles, remove: () -> Void) {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-run-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let files = InstanceFiles(directory: directory)
        try Self.identityText(serial: "a1b2c3d4e5f60718").write(to: files.identity, atomically: true, encoding: .utf8)
        try Self.bluetoothText(serial: "a1b2c3d4e5f60718", address: "0a:51:62:73:84:95").write(
            to: files.bluetooth, atomically: true, encoding: .utf8)
        try Data().write(to: directory.appendingPathComponent("identity.lock"))
        if dataDisk { try Data([0]).write(to: files.data) }
        return (files, { try? FileManager.default.removeItem(at: directory) })
    }

    private static func identityText(serial: String) -> String {
        "{\n  \"ethernet_mac\": \"02:1a:2b:3c:4d:5e\",\n  \"schema\": 1,\n  \"serialno\": \"\(serial)\"\n}\n"
    }

    private static func bluetoothText(serial: String, address: String) -> String {
        "{\n  \"bluetooth_address\": \"\(address)\",\n  \"bluetooth_salt\": \"\(String(repeating: "3b", count: 32))\",\n"
            + "  \"schema\": 1,\n  \"serialno\": \"\(serial)\"\n}\n"
    }

    private func controllerAddresses(_ run: BluetoothRun) -> [[UInt8]] {
        var identifiers = GuestIdentifiers.none
        run.add(to: &identifiers)
        return identifiers.hardwareAddresses
    }

    @Test func aNewDataDiskWhoseIdentityTheStartDidNotReplaceGivesTheRunNoControllerAndTheReportCountsIt() throws {
        let (files, remove) = try installation(dataDisk: false)
        defer { remove() }
        let run = BluetoothRun(
            identityFile: { files.identity }, authorization: { .allowedAlways }, simulator: false,
            availability: { .on })
        #expect(run.begin(switchOn: true, releaseOffers: true))
        // The runtime made the data disk and could not replace the identity file: the old pair stays as it was.
        try Data([0]).write(to: files.data)
        run.runStarted()
        #expect(controllerAddresses(run).isEmpty)
        let text = String(decoding: run.reportEntry(switchOn: true, releaseOffers: true).data, as: UTF8.self)
        #expect(text.contains("starts without bluetooth, identity not confirmed: 1\n"))
        run.end()
        // The next run begins again from what it sees, and counts its own.
        #expect(run.begin(switchOn: true, releaseOffers: true))
        #expect(!String(decoding: run.reportEntry(switchOn: true, releaseOffers: true).data, as: UTF8.self)
            .contains("identity not confirmed"))
        run.end()
    }

    @Test func aStartThatReplacedTheIdentityOfANewDataDiskHasTheNewPairForController() throws {
        let (files, remove) = try installation(dataDisk: false)
        defer { remove() }
        let run = BluetoothRun(
            identityFile: { files.identity }, authorization: { .allowedAlways }, simulator: false,
            availability: { .on })
        #expect(run.begin(switchOn: true, releaseOffers: true))
        try Data([0]).write(to: files.data)
        try Self.identityText(serial: "f9e8d7c6b5a40312").write(to: files.identity, atomically: true, encoding: .utf8)
        try Self.bluetoothText(serial: "f9e8d7c6b5a40312", address: "0e:11:22:33:44:55").write(
            to: files.bluetooth, atomically: true, encoding: .utf8)
        run.runStarted()
        #expect(controllerAddresses(run).contains([0x0e, 0x11, 0x22, 0x33, 0x44, 0x55]))
        #expect(!String(decoding: run.reportEntry(switchOn: true, releaseOffers: true).data, as: UTF8.self)
            .contains("identity not confirmed"))
        run.end()
    }

    @Test func aDataDiskThatWasThereKeepsItsPairForController() throws {
        let (files, remove) = try installation(dataDisk: true)
        defer { remove() }
        let run = BluetoothRun(
            identityFile: { files.identity }, authorization: { .allowedAlways }, simulator: false,
            availability: { .on })
        #expect(run.begin(switchOn: true, releaseOffers: true))
        run.runStarted()
        #expect(controllerAddresses(run).contains([0x0a, 0x51, 0x62, 0x73, 0x84, 0x95]))
        run.end()
    }

    @Test func aPairReplacedAfterTheStartReadItGivesTheRunNoControllerAndTheReportCountsIt() throws {
        let (files, remove) = try installation(dataDisk: true)
        defer { remove() }
        let run = BluetoothRun(
            identityFile: { files.identity }, authorization: { .allowedAlways }, simulator: false,
            availability: { .on })
        #expect(run.begin(switchOn: true, releaseOffers: true))
        // The runtime kept the pair that was there; another one took the names before the application read.
        try Self.identityText(serial: "f9e8d7c6b5a40312").write(to: files.identity, atomically: true, encoding: .utf8)
        try Self.bluetoothText(serial: "f9e8d7c6b5a40312", address: "0e:11:22:33:44:55").write(
            to: files.bluetooth, atomically: true, encoding: .utf8)
        run.runStarted()
        #expect(controllerAddresses(run).isEmpty)
        #expect(String(decoding: run.reportEntry(switchOn: true, releaseOffers: true).data, as: UTF8.self)
            .contains("identity not confirmed: 1"))
        run.end()
    }

    @Test func aRunAsksOnlyWithEveryConditionIncludingAnAllowedDeviceThatIsNotTheSimulator() {
        #expect(!run(simulator: true).begin(switchOn: true, releaseOffers: true))
        #expect(!run(authorization: .denied).begin(switchOn: true, releaseOffers: true))
        #expect(!run().begin(switchOn: true, releaseOffers: false))
        #expect(run().begin(switchOn: true, releaseOffers: true))
    }
}

#endif

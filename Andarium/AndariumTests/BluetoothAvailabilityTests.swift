// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// Bluetooth LE is not available unless the launch says so (`BluetoothLEAvailability`, off in every shipped build):
/// no row, no session, no Core Bluetooth controller, no feedback line, and a stored switch that is neither read nor
/// changed. The rows of the feature itself run with the value on.
@MainActor
struct BluetoothAvailabilityTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model(stored: Bool) -> (model: AppModel, driver: StubDriver) {
        var guest = Guest.fresh(on: host)
        guest.bluetooth = stored
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.openSettings = {}
        // The build and the release have Bluetooth, which is the case that the launch's value alone decides.
        model.bluetoothReleaseOffers = true
        return (model, driver)
    }

    @Test func aNewModelHasBluetoothLEOff() {
        let (model, _) = model(stored: false)
        #expect(model.bluetoothLE == .off)
        #expect(!model.bluetoothOffered)
    }

    @Test func theRowIsOfferedOnlyWithTheValueOnAndTheBuildAndReleaseHavingIt() {
        let (model, _) = model(stored: false)
        for available in [BluetoothLEAvailability.off, .on] {
            for releaseOffers in [false, true] {
                model.bluetoothLE = available
                model.bluetoothReleaseOffers = releaseOffers
                #expect(model.bluetoothOffered == (available.isOn && releaseOffers), "\(available), release \(releaseOffers)")
            }
        }
    }

    @Test func withTheValueOffHomesCapabilitiesHaveNoBluetoothRow() {
        let (model, _) = model(stored: true)
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: true, bluetoothOffered: model.bluetoothOffered)
                == [.location, .microphone, .camera, .haptics])
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: false, bluetoothOffered: model.bluetoothOffered)
                == [.location, .microphone, .camera])
        model.bluetoothLE = .on
        #expect(
            CapabilitiesSection.rows(hapticsAvailable: true, bluetoothOffered: model.bluetoothOffered)
                == [.location, .microphone, .camera, .bluetooth, .haptics])
    }

    @Test func withTheValueOffAStoredSwitchIsReadAsOffAndNothingTakesItBackOrAsksIOS() {
        for access in [BluetoothAccess.notDetermined, .allowed, .denied, .restricted, .unavailable] {
            let (model, driver) = model(stored: true)
            let system = FakeBluetooth(access)
            model.bluetooth = BluetoothController(model: model, source: system)
            // The switch is read as off, and what the guest stored stays.
            #expect(!model.bluetoothShownOn, "\(access)")
            model.bluetooth?.refresh()
            model.bluetoothAccessChanged(access)
            model.setBluetooth(true)
            model.setBluetooth(false)
            #expect(model.guest?.bluetooth == true, "\(access)")
            #expect(driver.savedGuest == nil, "nothing is saved: \(access)")
            #expect(model.permissionPrompt == nil && !model.bluetoothAwaitsSettings, "\(access)")
            #expect(system.asked == 0, "iOS is not asked: \(access)")
            #expect(!model.bluetoothShownOn, "\(access)")
        }
    }

    @Test func withTheValueOnTheSameStoredSwitchIsTakenBackWhereIOSHasNotBeenAsked() {
        // The control of the row above: the rewrite that the value off must not make.
        let (model, driver) = model(stored: true)
        model.bluetoothLE = .on
        model.bluetooth = BluetoothController(model: model, source: FakeBluetooth(.notDetermined))
        model.bluetooth?.refresh()
        #expect(model.guest?.bluetooth == false)
        #expect(driver.savedGuest?.bluetooth == false)
    }

    @Test func withTheValueOffAStoredOnSwitchSurvivesASaveAndAReload() throws {
        let (model, _) = model(stored: true)
        model.bluetoothAccessChanged(.denied)
        let saved = try JSONEncoder().encode(try #require(model.guest))
        #expect(try JSONDecoder().decode(Guest.self, from: saved).bluetooth)
    }

    // Send feedback's information block exists only in a build that has a receiver for it.
    #if FEEDBACK_MAIL
    @Test func withTheValueOffTheFeedbackHasNoBluetoothLine() {
        let (model, _) = model(stored: true)
        model.bluetoothAccess = .allowed
        #expect(!model.feedbackInformation().lines.contains { $0.hasPrefix("Bluetooth") })
        model.bluetoothLE = .on
        #expect(model.feedbackInformation().lines.contains { $0 == "Bluetooth: on, iOS access allowed" })
    }
    #endif

    #if ANDARIUM_BLUETOOTH
    private func run(availability: BluetoothLEAvailability?) -> BluetoothRun {
        let identity = { URL(fileURLWithPath: "/nonexistent/identity.json") }
        guard let availability else {
            // A run that is not given the launch's value.
            return BluetoothRun(identityFile: identity, authorization: { .allowedAlways }, simulator: false)
        }
        return BluetoothRun(
            identityFile: identity, authorization: { .allowedAlways }, simulator: false, availability: { availability })
    }

    @Test func withTheValueOffARunAsksForNothingWhateverTheSwitchTheAccessAndTheReleaseSay() {
        for given in [nil, BluetoothLEAvailability.off] {
            let run = run(availability: given)
            for switchOn in [false, true] {
                for releaseOffers in [false, true] {
                    #expect(!run.begin(switchOn: switchOn, releaseOffers: releaseOffers), "\(String(describing: given))")
                    #expect(!run.requested)
                    // No session is made at the run's start, and the update has nothing to start.
                    run.runStarted()
                    var identifiers = GuestIdentifiers.none
                    run.add(to: &identifiers)
                    #expect(identifiers.hardwareAddresses.isEmpty)
                    run.end()
                }
            }
        }
        // The control: the same allowed radio, switch and release ask when the value is on.
        let on = run(availability: .on)
        #expect(on.begin(switchOn: true, releaseOffers: true))
        on.end()
    }

    @Test func withTheValueOffTheBugReportsBluetoothFileSaysSoAndReadsTheSwitchAsOff() {
        let off = run(availability: .off)
        #expect(!off.begin(switchOn: true, releaseOffers: true))
        let text = String(decoding: off.reportEntry(switchOn: true, releaseOffers: true).data, as: UTF8.self)
        #expect(text == """
            bluetooth switch: off
            iOS bluetooth access: not read in this launch
            Android release offers bluetooth: yes
            this run asked for bluetooth: no
            bluetooth LE in this launch: not available
            bluetooth session in this run: none

            """)
        // The report of a launch that offers it keeps its text.
        let on = run(availability: .on)
        #expect(on.begin(switchOn: true, releaseOffers: true))
        let named = String(decoding: on.reportEntry(switchOn: true, releaseOffers: true).data, as: UTF8.self)
        #expect(named.hasPrefix("bluetooth switch: on\n") && !named.contains("in this launch"))
        on.end()
    }

    /// An application model on a real runtime over empty storage.
    private func makeRuntime(availability: BluetoothLEAvailability, stored: Bool) throws -> (AppModel, LiveRuntime, URL) {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        var guest = Guest.fresh(on: host)
        guest.bluetooth = stored
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.bluetoothLE = availability
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")))
        runtime.bluetoothOffered = true
        model.driver = runtime
        return (model, runtime, directory)
    }

    @Test func withTheValueOffTheRuntimeMakesNoBluetoothControllerAndItsReportSaysSo() throws {
        let (model, runtime, directory) = try makeRuntime(availability: .off, stored: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        // Core Bluetooth is not read at all, so iOS has nothing to ask about.
        #expect(model.bluetooth == nil)
        #expect(model.bluetoothAccess == .unavailable)
        let text = try #require(runtime.bluetoothReportEntry()).data
        let report = String(decoding: text, as: UTF8.self)
        #expect(report.hasPrefix("bluetooth switch: off\n"))
        #expect(report.contains("iOS bluetooth access: not read in this launch\n"))
        #expect(report.contains("Android release offers bluetooth: yes\n"))
        #expect(report.contains("this run asked for bluetooth: no\n"))
        #expect(report.contains("bluetooth LE in this launch: not available\n"))
        #expect(model.guest?.bluetooth == true)
    }

    @Test func withTheValueOnTheRuntimeMakesTheControllerAndItsReportIsTheSwitchAsStored() throws {
        let (model, runtime, directory) = try makeRuntime(availability: .on, stored: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        #expect(model.bluetooth != nil)
        let report = String(decoding: try #require(runtime.bluetoothReportEntry()).data, as: UTF8.self)
        #expect(report.hasPrefix("bluetooth switch: on\n"))
        #expect(!report.contains("in this launch"))
    }
    #endif
}

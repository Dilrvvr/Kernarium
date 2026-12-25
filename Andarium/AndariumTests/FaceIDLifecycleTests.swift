// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit

@testable import Andarium

/// What a machine's Face ID pairing and a run's sensor do over the life of a guest: an erase retires the
/// generation before any data goes, a deleted machine stays pending until its generation is retired, the link opens
/// only for a boot that was recorded and is Android's own (never Recovery's), and a choice that could not be saved
/// is not published.

/// A disk that cannot remove: a generation that cannot be retired.
private struct StuckDisk: VirtualMachineDisk {
    private let disk = SystemVirtualMachineDisk()
    func entries(in directory: URL) throws -> [VirtualMachineDiskEntry] { try disk.entries(in: directory) }
    func facts(of url: URL) throws -> (kind: VirtualMachineDiskEntry.Kind, size: UInt64)? { try disk.facts(of: url) }
    func makeDirectory(_ url: URL, intermediates: Bool) throws {
        try disk.makeDirectory(url, intermediates: intermediates)
    }
    func read(_ url: URL) throws -> Data { try disk.read(url) }
    func write(_ data: Data, to url: URL) throws { try disk.write(data, to: url) }
    func move(_ url: URL, to destination: URL) throws { try disk.move(url, to: destination) }
    func remove(_ url: URL) throws { throw POSIXError(.EIO) }
    func removeEmptyDirectory(_ url: URL) throws { try disk.removeEmptyDirectory(url) }
    func excludeFromBackup(_ url: URL) throws { try disk.excludeFromBackup(url) }
}

@MainActor
struct FaceIDEraseTests {
    private func make(_ fixture: SnapshotTestGuest) throws -> (LiveRuntime, AppModel) {
        var guest = fixture.guest
        guest.faceID = true
        try fixture.storage.save(guest)
        let model = AppModel(
            guest: guest, host: AppEntry.hostDevice(),
            system: SystemInfo(version: "17", release: "test", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: fixture.storage.createRequirementBytes)
        let runtime = LiveRuntime(
            model: model, storage: fixture.storage,
            marker: PauseMarker(url: fixture.directory.appendingPathComponent("pause.json")),
            keyStore: AdbKeyStore(tag: "com.imxieyi.andarium.adb-key.test-\(UUID().uuidString)"))
        return (runtime, model)
    }

    private func folder() -> URL {
        FileManager.default.temporaryDirectory.appendingPathComponent("faceid-erase-\(UUID().uuidString)")
    }

    @Test func eraseRetiresTheGenerationOfTheMachine() async throws {
        let fixture = try await SnapshotTestGuest.make()
        let root = folder()
        defer {
            fixture.remove()
            try? FileManager.default.removeItem(at: root)
        }
        let (runtime, model) = try make(fixture)
        defer { withExtendedLifetime(model) {} }
        let generations = PairingGenerations(root: root)
        runtime.faceIDGenerations = { generations }
        _ = try #require(generations.ensure(runtime.faceIDMachine))
        try await runtime.erase(progress: { _ in })
        #expect(generations.read(runtime.faceIDMachine) == .absent)
        #expect(try fixture.storage.load() == nil)
    }

    @Test func anEraseThatCannotRetireTheGenerationLeavesTheGuestAsItWas() async throws {
        let fixture = try await SnapshotTestGuest.make()
        let root = folder()
        defer {
            fixture.remove()
            try? FileManager.default.removeItem(at: root)
        }
        let (runtime, model) = try make(fixture)
        defer { withExtendedLifetime(model) {} }
        let stuck = PairingGenerations(root: root, disk: StuckDisk())
        let generation = try #require(stuck.ensure(runtime.faceIDMachine))
        runtime.faceIDGenerations = { stuck }
        await #expect(throws: (any Error).self) { try await runtime.erase(progress: { _ in }) }
        #expect(stuck.read(runtime.faceIDMachine) == .present(generation))
        #expect(try fixture.storage.load()?.faceID == true, "the guest was not touched")
        #expect(FileManager.default.fileExists(atPath: fixture.disk.path))
    }

    @Test func anEraseThatCannotOpenTheGenerationStoreLeavesTheGuestAsItWas() async throws {
        let fixture = try await SnapshotTestGuest.make()
        defer { fixture.remove() }
        let (runtime, model) = try make(fixture)
        defer { withExtendedLifetime(model) {} }
        runtime.faceIDGenerations = { nil }
        await #expect(throws: (any Error).self) { try await runtime.erase(progress: { _ in }) }
        #expect(try fixture.storage.load()?.faceID == true)
        #expect(FileManager.default.fileExists(atPath: fixture.disk.path))
    }

    @Test func theConsentStepRetiresTheGenerationAndTurnsTheSwitchOffButKeepsTheData() async throws {
        let fixture = try await SnapshotTestGuest.make()
        let root = folder()
        defer {
            fixture.remove()
            try? FileManager.default.removeItem(at: root)
        }
        let (runtime, model) = try make(fixture)
        defer { withExtendedLifetime(model) {} }
        let generations = PairingGenerations(root: root)
        runtime.faceIDGenerations = { generations }
        _ = try #require(generations.ensure(runtime.faceIDMachine))
        try await runtime.withdrawFaceIDConsent()
        #expect(generations.read(runtime.faceIDMachine) == .absent)
        #expect(try fixture.storage.load()?.faceID == false, "the file says Off")
        #expect(FileManager.default.fileExists(atPath: fixture.disk.path), "no data went")
        #expect(try runtime.readGuestBack()?.faceID == false)
    }

    @Test func aConsentStepThatCannotRetireTheGenerationLeavesTheSwitchOn() async throws {
        let fixture = try await SnapshotTestGuest.make()
        let root = folder()
        defer {
            fixture.remove()
            try? FileManager.default.removeItem(at: root)
        }
        let (runtime, model) = try make(fixture)
        defer { withExtendedLifetime(model) {} }
        let stuck = PairingGenerations(root: root, disk: StuckDisk())
        _ = try #require(stuck.ensure(runtime.faceIDMachine))
        runtime.faceIDGenerations = { stuck }
        await #expect(throws: (any Error).self) { try await runtime.withdrawFaceIDConsent() }
        #expect(try fixture.storage.load()?.faceID == true, "the guest was not touched")
    }

    @Test func aDeletedMachineStaysPendingWhileItsGenerationStoreCannotBeOpened() {
        let defaults = UserDefaults(suiteName: "faceid-forget-\(UUID().uuidString)")!
        #expect(!AppEntry.forgetMachine(VirtualMachineID(), defaults: defaults, generations: { nil }))
    }

    @Test func aDeletedMachineIsForgottenOnceItsGenerationIsRetired() throws {
        let defaults = UserDefaults(suiteName: "faceid-forget-\(UUID().uuidString)")!
        let root = folder()
        defer { try? FileManager.default.removeItem(at: root) }
        let id = VirtualMachineID()
        let generations = PairingGenerations(root: root)
        _ = try #require(generations.ensure(PairingMachine.key(id)))
        #expect(AppEntry.forgetMachine(id, defaults: defaults, generations: { generations }))
        #expect(generations.read(PairingMachine.key(id)) == .absent)
        // A retirement that cannot be done is tried again at the next start.
        let stuck = PairingGenerations(root: root, disk: StuckDisk())
        _ = try #require(stuck.ensure(PairingMachine.key(id)))
        #expect(!AppEntry.forgetMachine(id, defaults: defaults, generations: { stuck }))
    }
}

// MARK: The erase's consent step

/// The Face ID consent of an erase: turned off on disk first, published in memory before any data goes, and the
/// machine does not start from an erase that did not finish until the settings are read back.
@MainActor
struct FaceIDEraseConsentTests {
    private func model() -> (AppModel, StubDriver) {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        var guest = Guest.fresh(on: host)
        guest.faceID = true
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.refreshPlan()
        return (model, driver)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        for _ in 0..<400 {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    @Test func theConsentIsOffInMemoryBeforeAnyDataGoes() async {
        let (model, driver) = model()
        #expect(model.guest?.faceID == true && model.faceID.on)
        driver.eraseHeld = true
        model.erase()
        // The data's removal is under way (held), and the switch already says Off.
        #expect(await eventually { driver.erased == 1 })
        #expect(driver.consentWithdrawals == 1)
        #expect(model.guest?.faceID == false && !model.faceID.on)
        driver.eraseHeld = false
        #expect(await eventually { model.busy == nil })
        #expect(model.guest == nil)
    }

    @Test func aWithdrawalThatCannotBeDoneErasesNothingAndLeavesTheSwitchAsItWas() async {
        let (model, driver) = model()
        driver.withdrawalFails = true
        model.erase()
        #expect(await eventually { model.alert != nil })
        #expect(model.alert?.title == "The virtual machine could not be erased")
        #expect(await eventually { model.busy == nil })
        #expect(driver.erased == 0, "no data went")
        #expect(model.guest?.faceID == true && model.faceID.on, "the file still says On")
        // Nothing of the guest changed: it starts as it was.
        model.alert = nil
        model.start(.normal)
        #expect(driver.begun.count == 1)
        #expect(driver.readBacks == 0)
    }

    @Test func anEraseThatFailsAfterTheWithdrawalLeavesTheSwitchOff() async {
        let (model, driver) = model()
        driver.eraseFails = true
        model.erase()
        #expect(await eventually { model.alert != nil })
        #expect(model.alert?.title == "The virtual machine could not be erased")
        #expect(await eventually { model.busy == nil })
        #expect(driver.consentWithdrawals == 1)
        #expect(model.guest?.faceID == false && !model.faceID.on, "the withdrawal is not undone by the failure")
    }

    @Test func theMachineDoesNotStartFromAnEraseThatDidNotFinishUntilTheSettingsAreReadBack() async {
        let (model, driver) = model()
        driver.eraseFails = true
        model.erase()
        #expect(await eventually { model.alert != nil && model.busy == nil })
        model.alert = nil
        // The settings cannot be read: no start, and the person is told.
        driver.readBackFails = true
        model.start(.normal)
        #expect(driver.begun.isEmpty)
        #expect(model.phase == .home)
        #expect(model.alert?.title == "The virtual machine could not be erased")
        // Read back, the guest is what the disk says, and the start goes on with the consent Off.
        model.alert = nil
        driver.readBackFails = false
        var onDisk = model.guest ?? Guest.fresh(on: model.host)
        onDisk.faceID = false
        driver.settingsOnDisk = onDisk
        model.start(.normal)
        #expect(driver.begun.count == 1)
        #expect(driver.begunGuests.last?.faceID == false)
        #expect(!model.faceID.on)
    }

    @Test func theReadBackTakesTheConsentAloneAndKeepsAChoiceMadeSinceTheFailure() async {
        let (model, driver) = model()
        model.guest?.includeInBackups = true
        driver.eraseFails = true
        model.erase()
        #expect(await eventually { model.alert != nil && model.busy == nil })
        model.alert = nil
        // The file still has the choice of before: the save of the new one waits for a pause in the changes.
        var onDisk = model.guest ?? Guest.fresh(on: model.host)
        onDisk.faceID = false
        driver.settingsOnDisk = onDisk
        model.guest?.includeInBackups = false
        model.start(.normal)
        #expect(driver.readBacks == 1)
        #expect(model.guest?.includeInBackups == false, "a choice the person made is not undone")
        #expect(driver.begunGuests.last?.includeInBackups == false)
        #expect(driver.begunGuests.last?.faceID == false)
    }

    @Test func aFinishedEraseNeedsNoReadBackFromTheGuestThatIsNextSetUp() async {
        let (model, driver) = model()
        model.erase()
        #expect(await eventually { model.busy == nil })
        #expect(driver.erased == 1 && model.guest == nil)
        model.create(Guest.fresh(on: model.host))
        #expect(await eventually { model.guest != nil })
        model.start(.normal)
        #expect(driver.readBacks == 0, "nothing was left unfinished")
        #expect(driver.begun.count == 1)
    }
}

// MARK: The choice

@MainActor
struct FaceIDSwitchSaveTests {
    private func model() -> (AppModel, StubDriver) {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.faceID.offered = true
        model.faceID.biometry = .faceID
        return (model, driver)
    }

    @Test func aChoiceThatIsSavedIsPublishedAndWritten() {
        let (model, driver) = model()
        model.confirmFaceIDOn()
        #expect(model.guest?.faceID == true && model.faceID.on && driver.savedGuest?.faceID == true)
        model.confirmFaceIDOff()
        #expect(model.guest?.faceID == false && !model.faceID.on && driver.savedGuest?.faceID == false)
        #expect(model.alert == nil)
    }

    @Test func aTurnOnThatCannotBeSavedChangesNothingAndSaysSo() {
        let (model, driver) = model()
        driver.saveError = InstanceError.refused("The disk is full.")
        model.faceID.asking = .turnOn
        model.confirmFaceIDOn()
        #expect(model.guest?.faceID == false, "the guest's choice was not changed")
        #expect(!model.faceID.on, "the switch shows what is saved")
        #expect(model.alert?.title == "Settings not saved")
        #expect(model.faceID.asking == nil)
    }

    @Test func aTurnOffThatCannotBeSavedKeepsTheSwitchOnAsTheFileSaysIt() {
        let (model, driver) = model()
        model.confirmFaceIDOn()
        driver.saveError = InstanceError.refused("The disk is full.")
        model.confirmFaceIDOff()
        #expect(model.guest?.faceID == true && model.faceID.on)
        #expect(driver.savedGuest?.faceID == true, "what the file holds is what the switch shows")
        #expect(model.alert?.title == "Settings not saved")
    }

    @Test func aChoiceIsNotMadeWhileAndroidRuns() {
        let (model, driver) = model()
        model.phase = .running(.normal)
        model.confirmFaceIDOn()
        #expect(model.guest?.faceID == false && !model.faceID.on)
        #expect(driver.savedGuest == nil)
    }
}

// MARK: The run

private final class SensorLink: BiometricSensorLink, @unchecked Sendable {
    private let lock = NSLock()
    private var opened = 0
    private var frames: [BiometricFrame] = []
    func open() { lock.withLock { opened += 1 } }
    func close() {}
    func send(_ frame: BiometricFrame) { lock.withLock { frames.append(frame) } }
    func setPaused(_ paused: Bool) {}
    var opens: Int { lock.withLock { opened } }
    var outcomes: [UInt8] { lock.withLock { frames.filter { $0.kind == .result }.compactMap(\.payload.first) } }
}

@MainActor
private final class Domain: BiometricDomainReading {
    func read() -> BiometricDomain { .hash([1, 2, 3, 4]) }
}

/// A test's application may keep no Keychain items.
private struct Secrets: PairingSecretStore {
    func read() -> PairingSecretRead { .present([UInt8](repeating: 5, count: BiometricProtocol.secretSize)) }
    func createIfAbsent() -> PairingSecretRead { read() }
}

@MainActor
private final class Asker: BiometricDeviceAsking {
    private var waiting: CheckedContinuation<Void, Never>?
    var isAsked: Bool { waiting != nil }
    func ask(reason: String) async -> BiometricDeviceResult {
        await withCheckedContinuation { waiting = $0 }
        return .matched
    }
    func saysYes() {
        waiting?.resume()
        waiting = nil
    }
    func abandon() { saysYes() }
}

/// The guest's run, held until the test lets it end.
private final class HeldRun: @unchecked Sendable {
    private let semaphore = DispatchSemaphore(value: 0)
    private let lock = NSLock()
    private var began = false
    func run() -> Int32 {
        lock.withLock { began = true }
        semaphore.wait()
        return 0
    }
    var hasBegun: Bool { lock.withLock { began } }
    func end() { semaphore.signal() }
}

/// What the real runtime does with the sensor over a run: it opens for a normal boot that was recorded, and for no
/// other.
@MainActor
@Suite(.serialized)
final class FaceIDRunLifecycleTests {
    // The model of a test adopts the process's App Intent hub, which other suites replace: these take turns with them.
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private struct Rig {
        let model: AppModel
        let runtime: LiveRuntime
        let directory: URL
        let link: SensorLink
        let asker: Asker
    }

    /// A model on a real runtime whose guest has the switch on in a release that has the sensor. `recorded` is
    /// whether the guest's record can say its start booted (`TwoDiskStorage.bootCompleted`).
    private func rig(recorded: Bool = true) throws -> Rig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity,
            releaseDirectory: systemDirectory)
        if recorded {
            try InstanceFiles(directory: directory).apply(
                InstanceDecision(.create, "A new guest."), release: release.identity)
        }
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 41_000_000_000)
        var guest = Guest.fresh(on: host)
        guest.faceID = true
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(version: "17", release: "r33", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.faceID.offered = true
        model.faceID.biometry = .faceID
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")))
        runtime.faceIDOffered = true
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.prepareFilesOverride = { _ in }
        let generations = PairingGenerations(root: directory.appendingPathComponent("generations"))
        runtime.faceIDGenerations = { generations }
        let link = SensorLink()
        let asker = Asker()
        runtime.makeFaceIDLink = { model, machine, generations, presentation, window in
            FaceIDLinkSync(
                machine: machine, model: model, generations: generations, secrets: Secrets(), domain: Domain(),
                asker: asker,
                presentation: presentation, window: window, makeLink: { _ in link })
        }
        return Rig(model: model, runtime: runtime, directory: directory, link: link, asker: asker)
    }

    /// The run's start as far as the sensor goes: what `begin` does for it, without the guest.
    private func begin(_ rig: Rig) throws {
        let guest = try #require(rig.model.guest)
        try #require(rig.runtime.beginFaceID(for: guest), "the run asked for the sensor")
    }

    private func finish(_ rig: Rig) {
        rig.runtime.endFaceID()
        try? FileManager.default.removeItem(at: rig.directory)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(15)
        while !condition(), ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(10)) }
        return condition()
    }

    /// The person's start, with `view` as the guest's, up to an Android that has booted; the run lasts until it is ended.
    private func start(_ rig: Rig, in view: GuestMetalView = GuestMetalView(frame: .zero, device: nil)) async throws
        -> HeldRun
    {
        let run = HeldRun()
        rig.runtime.guestRunOverride = { run.run() }
        rig.model.start(.normal)
        rig.runtime.viewDidLayout(
            view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
        try #require(await eventually { run.hasBegun }, "the guest's run never began")
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 1)
        return run
    }

    /// What the link did and what the model has over the picture, for an expectation that fails.
    private func report(_ rig: Rig) -> Comment {
        let model = rig.model
        let link = model.faceIDReport.entry().map { String(decoding: $0.data, as: UTF8.self) } ?? "nothing"
        return """
            \(link)phase \(model.phase), alert \(String(describing: model.alert)), \
            sheet \(String(describing: model.sheet)), busy \(String(describing: model.busy)), \
            keys \(model.guestHasKeys), picture \(model.guestPictureUncovered)
            """
    }

    // MARK: The record of the boot

    @Test func theLinkOpensForABootThatWasRecorded() throws {
        let rig = try rig()
        try begin(rig)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 1)
        #expect(!rig.model.faceID.linkLost)
        finish(rig)
    }

    @Test func aBootThatCannotBeRecordedOpensNoLinkAndTheLossIsSaid() throws {
        let rig = try rig(recorded: false)
        try begin(rig)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 0, "an update that is not recorded as applied is not Face ID's to use")
        #expect(rig.model.faceID.linkLost)
        // The framework restarting inside the boot completes again: nothing opens, nothing more is said.
        rig.model.faceID.linkLost = false
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 0 && !rig.model.faceID.linkLost)
        finish(rig)
    }

    // MARK: Android's end

    private func ends(_ rig: Rig) {
        rig.runtime.faceIDLink?.linkEvent(.opened)
        rig.runtime.faceIDLink?.linkEvent(.lost)
    }

    @Test func aLossInAnAndroidThatRunsIsSaid() throws {
        let rig = try rig()
        rig.runtime.beginInputProbe()
        try begin(rig)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        ends(rig)
        #expect(rig.model.faceID.linkLost && rig.model.faceID.failure == .linkLost)
        finish(rig)
    }

    /// init's line that Android powers off or restarts comes before the sensor's end, whoever asked for it.
    @Test func aLossInAnAndroidThatPowersOffOrRestartsIsNotSaidAndTheNextBootsOwnIs() throws {
        let rig = try rig()
        rig.runtime.beginInputProbe()
        try begin(rig)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        rig.runtime.androidGoingDown()
        ends(rig)
        #expect(!rig.model.faceID.linkLost && rig.model.faceID.failure == nil)
        rig.runtime.guestRestarted(.began(restart: 1))
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 2)
        ends(rig)
        #expect(rig.model.faceID.linkLost && rig.model.faceID.failure == .linkLost)
        finish(rig)
    }

    /// The person's own stop ends the sensor with Android.
    @Test func aLossAfterThePersonsStopIsNotSaid() async throws {
        let rig = try rig()
        let run = try await start(rig)
        rig.runtime.stopGuest()
        ends(rig)
        #expect(!rig.model.faceID.linkLost && rig.model.faceID.failure == nil)
        run.end()
        #expect(await eventually { rig.model.phase == .home })
        #expect(!rig.model.faceID.linkLost && rig.model.faceID.failure == nil)
        finish(rig)
    }

    // MARK: The edges of iOS's sheet

    /// A setup that the person has acted on: iOS is asked and has not answered. The guest's picture is in the
    /// application's window.
    private func setupThatIOSIsAsked(_ rig: Rig, in lease: HostWindow.Lease) async throws -> HeldRun {
        // With no guest to turn, the rotation's alert would cover the picture.
        rig.runtime.runtimeShellOverride = { _, _, _ in ShellResult(exitCode: 0) }
        let controller = UIViewController()
        lease.window.rootViewController = controller
        let view = GuestMetalView(frame: controller.view.bounds, device: nil)
        controller.view.addSubview(view)
        let run = try await start(rig, in: view)
        rig.model.phase = .running(.normal)
        rig.model.applicationActive = true
        let nonce = [UInt8](repeating: 7, count: 16)
        let subject = BiometricFrame.Subject(
            user: 10, template: 7, enrolmentNonce: [UInt8](repeating: 8, count: 32), tag: nil)
        rig.runtime.faceIDLink?.linkEvent(.opened)
        rig.runtime.faceIDLink?.linkEvent(.frame(BiometricFrame(kind: .hello, nonce: nonce, number: 0)))
        rig.runtime.faceIDLink?.linkEvent(
            .frame(
                BiometricFrame(kind: .enrol, nonce: nonce, number: 1, payload: BiometricFrame.subjectPayload(subject))))
        rig.model.useFaceID(expected: try #require(rig.model.faceID.request?.shown, report(rig)))
        let asked = await eventually { rig.asker.isAsked }
        try #require(asked, report(rig))
        return run
    }

    private func ends(_ rig: Rig, run: HeldRun) async {
        run.end()
        #expect(await eventually { rig.model.phase == .home })
        finish(rig)
    }

    /// iOS's sheet makes the application inactive and leaves later than its yes comes. The yes waits for the
    /// application to be active again, and ends with a person who leaves for another application instead.
    @Test(arguments: [false, true]) func iOSsYesWaitsForTheApplicationAndEndsWhenItLeaves(leaves: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let rig = try rig()
        let run = try await setupThatIOSIsAsked(rig, in: lease)
        let post = { (name: Notification.Name) in NotificationCenter.default.post(name: name, object: nil) }
        post(UIApplication.willResignActiveNotification)
        rig.asker.saysYes()
        try await Task.sleep(for: .milliseconds(1_300))
        #expect(rig.link.outcomes.isEmpty && rig.model.faceID.request != nil, report(rig))
        if leaves {
            post(UIApplication.didEnterBackgroundNotification)
            #expect(rig.link.outcomes == [BiometricFrame.Outcome.cancel.rawValue], report(rig))
            post(UIApplication.willEnterForegroundNotification)
        }
        post(UIApplication.didBecomeActiveNotification)
        let outcome = leaves ? BiometricFrame.Outcome.cancel : .match
        #expect(rig.link.outcomes == [outcome.rawValue], report(rig))
        // Longer than the next look at the place.
        try await Task.sleep(for: .milliseconds(600))
        #expect(rig.link.outcomes == [outcome.rawValue] && rig.model.faceID.request == nil, report(rig))
        await ends(rig, run: run)
    }

    /// iOS took the window's keys for its sheet, and gives them back last: that edge alone brings the match.
    @Test func aWindowThatIsTheKeyOneAgainBringsTheYesThatWaited() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let rig = try rig()
        let run = try await setupThatIOSIsAsked(rig, in: lease)
        let other = UIWindow(windowScene: lease.scene)
        other.rootViewController = UIViewController()
        other.makeKeyAndVisible()
        defer { other.isHidden = true }
        #expect(!lease.window.isKeyWindow)
        rig.asker.saysYes()
        try await Task.sleep(for: .milliseconds(600))
        #expect(rig.link.outcomes.isEmpty && rig.model.faceID.request != nil, report(rig))
        lease.window.makeKey()
        // With no wait: the edge, and not a later look at the place.
        #expect(rig.link.outcomes == [BiometricFrame.Outcome.match.rawValue], report(rig))
        await ends(rig, run: run)
    }

    // MARK: Recovery

    @Test func theLinkOpensOnlyForANormalBootOfTheRun() throws {
        let rig = try rig()
        try begin(rig)
        rig.runtime.reached([], bootCompleted: false, recoveryStarted: true)
        // Whatever the console says in Recovery, no sensor is there to connect to.
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 0)
        // Android restarts into its own boot, and completes it.
        rig.runtime.guestRestarted(.began(restart: 1))
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 1)
        finish(rig)
    }

    @Test func aRunThatRestartsIntoRecoveryAndBackOpensTheSensorOnlyForItsNormalBoots() throws {
        let rig = try rig()
        try begin(rig)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 1)
        rig.runtime.guestRestarted(.began(restart: 1))
        rig.runtime.reached([], bootCompleted: false, recoveryStarted: true)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 1, "Recovery is no boot the sensor serves")
        rig.runtime.guestRestarted(.began(restart: 2))
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(rig.link.opens == 2)
        finish(rig)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
@testable import Andarium

/// What a start tells Android of the screen's shape at its boot (`AppModel.edgesToldAtBoot`): decided as the start
/// is accepted, before the guest's view lays out, so that the guest has its area from its first frame, and kept
/// to the cases where the shape is certain: a release that takes it, a normal start, a scene that needs a shape.
/// The text for the kernel argument is made at the launch, for the guest display's own size
/// (`AppModel.edgesBootTelling`).
@MainActor
@Suite(.serialized)
final class EdgesBootStartTests {
    // The model of a test adopts the process's App Intent hub, which the suites of Add to Home Screen replace: these
    // take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private func model(
        takesAtBoot: Bool = true, displayEdges: Int = 1, area: ScreenArea = .whole, screen: ScreenReading? = ScreenFixtures.island(),
        marker: PauseMarker? = nil
    ) -> (AppModel, StubDriver) {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r31", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                displayEdges: displayEdges, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.screenNativeScale = 1
        model.launchScale = .factor(2)
        model.screenArea = area
        model.screen = screen
        model.fold = screen?.fold
        model.releaseTakesEdgesAtBoot = takesAtBoot
        model.edgesBootMarker = marker
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.refreshPlan()
        return (model, driver)
    }

    /// The scene's first reading, as the first layout brings it.
    private func read(_ model: AppModel, _ reading: ScreenReading = ScreenFixtures.island()) {
        model.fold = reading.fold
        model.screen = reading
    }

    @Test func aStartAtLaunchWaitsForTheFirstReadingAndIsToldThen() async throws {
        let (model, driver) = model(screen: nil)
        #expect(model.edgesNeed == nil && model.edgesBootAwaitsScene(for: .normal))
        let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
        try await Task.sleep(for: .milliseconds(80))
        #expect(driver.begun.isEmpty, "the start waits for the reading")
        read(model)
        await started.value
        #expect(driver.begun.count == 1)
        #expect(model.edgesLink.outcome == .boot && model.edgesLink.held == model.edgesNeed?.payload)
        #expect(model.guestAreaKind == .whole && model.edgesBootToldAtStart)
    }

    @Test func aStartAtLaunchStartsAsTodayWhenTheReadingDoesNotComeInTime() async throws {
        let (model, driver) = model(screen: nil)
        model.sceneReadingBound = .milliseconds(120)
        let began = ContinuousClock.now
        await model.startAfterSceneReading(.normal)
        #expect(ContinuousClock.now - began >= .milliseconds(120), "the whole bound passed")
        #expect(driver.begun.count == 1)
        #expect(model.edgesLink.outcome == .none && model.edgesLink.held == nil && !model.edgesBootToldAtStart)
        // The reading that comes during the kernel's start changes nothing recorded as told.
        read(model)
        #expect(model.edgesLink.outcome == .none && model.edgesLink.held == nil)
    }

    @Test func aStartAtLaunchThatAnAlertCameUpDuringTheWaitIsNotMade() async throws {
        let (model, driver) = model(screen: nil)
        let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
        try await Task.sleep(for: .milliseconds(40))
        model.alert = AppAlert(title: "An alert", message: "Something needs the person.")
        read(model)
        await started.value
        #expect(driver.begun.isEmpty, "the launch's own check is made again after the wait")
    }

    @Test func nothingWaitsWhereNothingCouldBeToldOrTheReadingIsHere() async throws {
        let long = Duration.seconds(30)
        var cases: [(String, AppModel, StartMode)] = []
        let here = model()
        cases.append(("a reading is here", here.0, .normal))
        let noOption = model(takesAtBoot: false, screen: nil)
        cases.append(("the release does not take the shape", noOption.0, .normal))
        let noHelper = model(displayEdges: 0, screen: nil)
        cases.append(("the release has no helper", noHelper.0, .normal))
        let safe = model(area: .safeArea, screen: nil)
        cases.append(("the safe area is the choice", safe.0, .normal))
        let recovery = model(screen: nil)
        cases.append(("a recovery start", recovery.0, .recovery))
        let homeButton = model(screen: ScreenFixtures.homeButtonPhone())
        cases.append(("a host that is offered no shape", homeButton.0, .normal))
        for (name, model, mode) in cases {
            model.sceneReadingBound = long
            #expect(!model.edgesBootAwaitsScene(for: mode), "\(name)")
            let began = ContinuousClock.now
            await model.awaitSceneReading(for: mode)
            #expect(ContinuousClock.now - began < .seconds(1), "\(name)")
        }
    }

    @Test func aFoldingPhoneWhoseHingeHasNotReportedKeepsTheStartWaitingAndAnIPhoneOrAnIPadDoesNot() async throws {
        // The first reading comes 60 ms into the start. With a hinge still to report the start waits on, and with
        // none to come (an iPhone that does not fold, an iPad) it begins at once, whatever the hinge's bound.
        for (name, reading) in [("an iPhone", ScreenFixtures.island()), ("an iPad", ScreenFixtures.pad())] {
            let (model, driver) = model(screen: nil)
            model.sceneReadingBound = .seconds(30)
            model.hingeReportBound = .seconds(30)
            let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
            try await Task.sleep(for: .milliseconds(60))
            #expect(driver.begun.isEmpty, "\(name): the start waits for the reading")
            let readAt = ContinuousClock.now
            self.read(model, reading)
            await started.value
            #expect(ContinuousClock.now - readAt < .seconds(1), "\(name): nothing waits on for a hinge")
            #expect(driver.begun.count == 1 && model.edgesLink.outcome == .boot, "\(name)")
        }
        let (duo, duoDriver) = model(screen: nil)
        duo.sceneReadingBound = .seconds(30)
        duo.hingeReportBound = .seconds(30)
        let started = Task { @MainActor in await duo.startAfterSceneReading(.normal) }
        try await Task.sleep(for: .milliseconds(60))
        read(duo, ScreenFixtures.innerTurnedBeforeTheHinge())
        try await Task.sleep(for: .milliseconds(150))
        #expect(duoDriver.begun.isEmpty, "the Duo's reading without its hinge is not the one the start is made from")
        #expect(duo.edgesNeed != nil && duo.edgesBootAwaitsScene(for: .normal))
        read(duo, ScreenFixtures.innerTurned())
        await started.value
        #expect(duoDriver.begun.count == 1 && duo.edgesLink.outcome == .boot)
        #expect(duo.edgesLink.held == duo.edgesNeed?.payload, "the shape held is the one the hinge's reading needs")
    }

    @Test func aHingeThatReportsLateWithAnUnsettledReadingIsWaitedForUntilTheReadingSettles() async throws {
        // The first reading comes 60 ms into the start, the hinge reports at 600 ms, past the scene's bound, while the
        // corner probe still has the old window's size, and the reading settles 100 ms later: the start goes on
        // waiting under the hinge's bound and is made from the settled reading.
        let (model, driver) = model(screen: nil)
        let began = ContinuousClock.now
        let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
        try await Task.sleep(for: .milliseconds(60))
        read(model, ScreenFixtures.innerTurnedBeforeTheHinge())
        try await Task.sleep(for: .milliseconds(540))
        read(model, ScreenFixtures.innerTurnedUnsettled())
        try await Task.sleep(for: .milliseconds(50))
        #expect(driver.begun.isEmpty, "the start waits for the reading to settle")
        #expect(model.edgesNeed == nil, "the hinge's first reading does not agree with itself")
        try await Task.sleep(for: .milliseconds(50))
        read(model, ScreenFixtures.innerTurned())
        await started.value
        #expect(ContinuousClock.now - began < .seconds(2), "the wait ends with the settled reading")
        #expect(driver.begun.count == 1 && model.edgesLink.outcome == .boot)
        #expect(model.edgesLink.held == model.edgesNeed?.payload, "the shape held is the settled reading's")
    }

    @Test func aWaitForAHingeThatNeverReportsEndsAtTheHingesBoundNotAtTheSumOfTheTwo() async throws {
        let (model, driver) = model(screen: nil)
        model.sceneReadingBound = .milliseconds(400)
        model.hingeReportBound = .milliseconds(800)
        let began = ContinuousClock.now
        let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
        try await Task.sleep(for: .milliseconds(40))
        read(model, ScreenFixtures.innerTurnedBeforeTheHinge())
        await started.value
        let waited = ContinuousClock.now - began
        #expect(waited >= .milliseconds(800), "the start waited \(waited) for a hinge that was not coming")
        #expect(waited < .milliseconds(1100), "one bound from the start of the wait, not the scene's and then the hinge's: \(waited)")
        #expect(driver.begun.count == 1)
    }

    @Test func aPlainIPhoneAndAnIPadWhoseReadingDoesNotSettleEndAtTheSceneBoundNotTheHinges() async throws {
        for (name, reading) in [("an iPhone", ScreenFixtures.island()), ("an iPad", ScreenFixtures.pad())] {
            var unsettled = reading
            unsettled.corners = nil
            let (model, driver) = model(screen: nil)
            model.sceneReadingBound = .milliseconds(250)
            model.hingeReportBound = .seconds(30)
            let began = ContinuousClock.now
            let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
            try await Task.sleep(for: .milliseconds(30))
            self.read(model, unsettled)
            await started.value
            let waited = ContinuousClock.now - began
            #expect(waited >= .milliseconds(250), "\(name): the start waited \(waited)")
            #expect(waited < .seconds(2), "\(name): nothing waits on for a hinge: \(waited)")
            #expect(driver.begun.count == 1 && model.edgesLink.outcome == .none, "\(name)")
        }
    }

    @Test func theHingesWaitIsNoWaitOnTheSafeAreaOnAReleaseThatTakesNothingOrInRecovery() async throws {
        let long = Duration.seconds(30)
        var cases: [(String, AppModel, StartMode)] = []
        let safe = model(area: .safeArea, screen: ScreenFixtures.innerTurnedBeforeTheHinge())
        cases.append(("the safe area is the choice", safe.0, .normal))
        let noOption = model(takesAtBoot: false, screen: ScreenFixtures.innerTurnedBeforeTheHinge())
        cases.append(("the release does not take the shape", noOption.0, .normal))
        let noHelper = model(displayEdges: 0, screen: ScreenFixtures.innerTurnedBeforeTheHinge())
        cases.append(("the release has no helper", noHelper.0, .normal))
        let recovery = model(screen: ScreenFixtures.innerTurnedBeforeTheHinge())
        cases.append(("a recovery start", recovery.0, .recovery))
        for (name, model, mode) in cases {
            model.sceneReadingBound = long
            model.hingeReportBound = long
            #expect(!model.edgesBootAwaitsScene(for: mode), "\(name)")
            let began = ContinuousClock.now
            await model.awaitSceneReading(for: mode)
            #expect(ContinuousClock.now - began < .seconds(1), "\(name)")
        }
    }

    @Test func aStartTheLaunchHasNoReadingForIsNotWaitedForOnAPersonsStart() throws {
        // A person's start is a tap on Home after the first layout: the reading is here, and `start` is told at once.
        let (model, driver) = model()
        #expect(!model.edgesBootAwaitsScene(for: .normal))
        model.start(.normal)
        #expect(driver.begun.count == 1 && model.edgesLink.outcome == .boot)
    }

    @Test func aReleaseThatTakesTheShapeAtBootStartsToldItAndTheGuestHasItsAreaFromTheFirstFrame() throws {
        let (model, driver) = model()
        let need = try #require(model.edgesNeed)
        #expect(model.guestArea == nil, "before the start the link holds nothing")
        model.start(.normal)
        #expect(driver.begun.count == 1)
        #expect(model.edgesLink.outcome == .boot && model.edgesLink.held == need.payload)
        #expect(model.guestAreaKind == .whole && model.guestArea != nil, "the guest's view lays out at the whole screen")
        #expect(model.edgesBootToldAtStart)
        #expect(!model.edgesNoticeShowing)
    }

    @Test func aStartOfAReleaseThatDoesNotTakeItIsToldNothing() {
        let (model, driver) = model(takesAtBoot: false)
        model.start(.normal)
        #expect(driver.begun.count == 1)
        #expect(model.edgesLink.outcome == .none && model.edgesLink.held == nil)
        #expect(model.guestArea == nil && !model.edgesBootToldAtStart, "the exchange after boot is its only way")
    }

    @Test func aRecoveryStartAReleaseWithNoHelperAndTheSafeAreaAreToldNothing() {
        let recovery = model()
        recovery.0.start(.recovery)
        #expect(recovery.1.begun.map(\.mode) == [.recovery])
        #expect(recovery.0.edgesLink.outcome == .none)
        let noHelper = model(displayEdges: 0)
        noHelper.0.start(.normal)
        #expect(noHelper.1.begun.count == 1 && noHelper.0.edgesLink.outcome == .none)
        let safe = model(area: .safeArea)
        safe.0.start(.normal)
        #expect(safe.1.begun.count == 1 && safe.0.edgesLink.outcome == .none, "the safe area tells no shape")
    }

    @Test func aSceneWhoseReadingsDisagreeIsToldNothing() {
        var reading = ScreenFixtures.island()
        reading.cornersWindow = nil
        let (model, driver) = model(screen: reading)
        #expect(model.edgesNeed == nil, "no shape is needed while the readings disagree")
        model.start(.normal)
        #expect(driver.begun.count == 1)
        #expect(model.edgesLink.outcome == .none && model.guestArea == nil)
    }

    @Test func aMarkThatAnEarlierBootLeftMakesTheNextStartTellNoneOnce() throws {
        let marker = Self.marker()
        defer { try? FileManager.default.removeItem(at: marker.url.deletingLastPathComponent()) }
        #expect(marker.arm())
        let (model, driver) = model(marker: marker)
        model.start(.normal)
        #expect(model.edgesLink.outcome == .none && model.edgesLink.held == nil, "the value the guest could not boot with is not given again")
        #expect(!model.edgesBootToldAtStart)
        #expect(!FileManager.default.fileExists(atPath: marker.url.path), "consumed")
        model.runEnded(RunEnd(result: 0), uptimeSeconds: 60)
        model.start(.normal)
        #expect(model.edgesLink.outcome == .boot, "once: the start after it is told again")
        #expect(driver.begun.count == 2)
    }

    @Test func aRecoveryStartAndASafeAreaStartLeaveTheMarkForTheStartThatWouldTell() throws {
        let marker = Self.marker()
        defer { try? FileManager.default.removeItem(at: marker.url.deletingLastPathComponent()) }
        #expect(marker.arm())
        let recovery = model(marker: marker)
        recovery.0.start(.recovery)
        #expect(FileManager.default.fileExists(atPath: marker.url.path), "a start that tells none anyway consumes nothing")
        let safe = model(area: .safeArea, marker: marker)
        safe.0.start(.normal)
        #expect(FileManager.default.fileExists(atPath: marker.url.path))
    }

    @Test func aToldBootsMemoryRefusalClearsItsMarkAndNothingThatDidNotRunTheGuestClearsAnEarlierBootsMark() throws {
        let marker = Self.marker()
        defer { try? FileManager.default.removeItem(at: marker.url.deletingLastPathComponent()) }
        let (model, _) = model(marker: marker)
        // A start that failed before the guest ran armed nothing, and the refusal of a boot that told nothing
        // likewise: what an earlier boot owes stays.
        #expect(marker.arm())
        for end in [RunEnd(result: -1, startFailure: "the files could not be prepared"), RunEnd(result: 0, memoryRefusedMiB: 4096)] {
            model.runEnded(end, uptimeSeconds: nil)
            #expect(FileManager.default.fileExists(atPath: marker.url.path), "\(end): it is not this boot's to clear")
        }
        marker.disarm()
        // A told boot's own refusal: the guest never ran it.
        model.lifecycle.phase = .home
        model.start(.normal)
        #expect(model.edgesBootToldAtStart && marker.arm())
        model.runEnded(RunEnd(result: 0, memoryRefusedMiB: 4096), uptimeSeconds: nil)
        #expect(!FileManager.default.fileExists(atPath: marker.url.path), "the guest did not run the told boot")
        // A stop, a power-off and a crash of a told boot leave it.
        for end in [RunEnd(result: 0, stoppedByUser: true), RunEnd(result: 0), RunEnd(result: 1)] {
            model.lifecycle.phase = .home
            model.start(.normal)
            #expect(model.edgesBootToldAtStart && marker.arm())
            model.runEnded(end, uptimeSeconds: 5)
            #expect(FileManager.default.fileExists(atPath: marker.url.path), "\(end): Android did not complete the boot")
            marker.disarm()
        }
    }

    @Test func eraseClearsTheMarkAndWhatTheBootsBeforeToldStands() async throws {
        let marker = Self.marker()
        defer { try? FileManager.default.removeItem(at: marker.url.deletingLastPathComponent()) }
        let (model, driver) = model(marker: marker)
        model.start(.normal)
        #expect(model.edgesBootToldAtStart)
        #expect(marker.arm())
        model.runEnded(RunEnd(result: 0), uptimeSeconds: 5)
        #expect(FileManager.default.fileExists(atPath: marker.url.path))
        model.erase()
        #expect(await eventually { driver.erased == 1 && !FileManager.default.fileExists(atPath: marker.url.path) })
        #expect(!model.edgesBootToldAtStart)
    }

    @Test func aWindowIsToldNothingAtBootAndKeepsTheSafeRectangle() throws {
        var window = ScreenFixtures.island()
        window.fillsScreen = false
        let (model, driver) = model(screen: window)
        _ = try #require(model.edgesNeed, "the scene needs a shape: it is the window that is told none")
        #expect(model.edgesToldAtBoot(for: .normal) == nil)
        model.start(.normal)
        #expect(driver.begun.count == 1 && model.edgesLink.outcome == .none && !model.edgesBootToldAtStart)
    }

    @Test func theLaunchTellsTheKernelTheValueOnlyForTheSizeTheGuestWasLaidOutAt() throws {
        let (model, _) = model()
        let need = try #require(model.edgesNeed)
        model.start(.normal)
        let layout = try #require(need.layout)
        let size = try #require(GuestDisplayLayout(scale: model.resolution, points: layout.guest.size, nativeScale: model.screenNativeScale))
        let told = try #require(model.edgesBootTelling(width: size.width, height: size.height))
        #expect(told.payload == need.payload)
        #expect(told.value == EdgesBootValue.value(for: need.payload, width: size.width, height: size.height))
        #expect(told.value.hasPrefix("1/\(size.width)x\(size.height)/"))
        // A display of another size, a link that was not told, or a scene that changed since the start: nothing.
        #expect(model.edgesBootTelling(width: size.width + 2, height: size.height) == nil)
        #expect(model.edgesBootTelling(width: size.width, height: size.height - 2) == nil)
        model.screen = ScreenFixtures.pad()
        #expect(model.edgesBootTelling(width: size.width, height: size.height) == nil, "the scene no longer needs the shape that was told")
        model.screen = ScreenFixtures.island()
        model.edgesRunBegan()
        #expect(model.edgesBootTelling(width: size.width, height: size.height) == nil, "the link holds nothing of this boot")
    }

    // MARK: Through the runtime's launch

    /// The guest's run, held where a test wants it: it ends with `result`, at once or when `release` is called.
    private final class RunGate: @unchecked Sendable {
        private let semaphore = DispatchSemaphore(value: 0)
        private let lock = NSLock()
        private var began = false
        let result: Int32
        let blocks: Bool

        init(result: Int32 = 0, blocks: Bool = true) {
            self.result = result
            self.blocks = blocks
        }

        func run() -> Int32 {
            lock.withLock { began = true }
            if blocks { _ = semaphore.wait(timeout: .now() + 60) }
            return result
        }

        var hasBegun: Bool { lock.withLock { began } }
        func release() { semaphore.signal() }
    }

    /// What the runtime handed the loader as the value of the guest's next boot, in order.
    @MainActor private final class NextBootValues {
        var all: [String?] = []
    }

    private enum RigError: Error { case prepare }

    private struct RuntimeRig {
        let model: AppModel
        let runtime: LiveRuntime
        let directory: URL
        let marker: PauseMarker
        let gate: RunGate
        let values: NextBootValues
        /// The guest display's size in pixels that the scene's layout gives the told start.
        let size: GuestDisplayLayout
    }

    /// The model of `model(...)` on a real runtime over empty storage, whose run is the gate's and whose
    /// preparation of files does nothing.
    /// The device's free space as the runtime reads it, which a test changes while the guest runs.
    private final class FreeSpace: @unchecked Sendable {
        private let lock = NSLock()
        private var value: UInt64
        init(_ bytes: UInt64) { value = bytes }
        var bytes: UInt64 {
            get { lock.withLock { value } }
            set { lock.withLock { value = newValue } }
        }
    }

    private func runtimeRig(
        gate: RunGate = RunGate(), screen: ScreenReading? = ScreenFixtures.island(), area: ScreenArea = .whole,
        markerURL: URL? = nil, freeSpace: FreeSpace? = nil
    ) throws -> RuntimeRig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        let marker = PauseMarker(url: markerURL ?? directory.appendingPathComponent("edges-boot.json"))
        let (model, _) = model(area: area, screen: screen, marker: marker)
        model.launchApplied = true
        let marker2 = PauseMarker(url: directory.appendingPathComponent("pause.json"))
        let runtime = freeSpace.map { space in
            LiveRuntime(model: model, storage: storage, marker: marker2, freeSpace: { space.bytes })
        } ?? LiveRuntime(model: model, storage: storage, marker: marker2)
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.prepareFilesOverride = { _ in }
        runtime.guestRunOverride = { gate.run() }
        let values = NextBootValues()
        runtime.nextBootEdgesSink = { values.all.append($0) }
        // The size the scene's layout gives the guest; a start that is told nothing has any.
        let points = model.edgesNeed?.layout?.guest.size ?? CGSize(width: 402, height: 778)
        let size = try #require(
            GuestDisplayLayout(scale: model.resolution, points: points, nativeScale: model.screenNativeScale))
        return RuntimeRig(model: model, runtime: runtime, directory: directory, marker: marker, gate: gate, values: values, size: size)
    }

    private func layOut(
        _ rig: RuntimeRig, width: Int, height: Int, view: GuestMetalView = GuestMetalView(frame: .zero, device: nil)
    ) {
        rig.runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: width, height: height), dotsPerInch: 320))
    }

    /// The person's start, the display's first layout at the size the start was made for, and the run that begins.
    private func startAndRun(
        _ rig: RuntimeRig, mode: StartMode = .normal, width: Int? = nil, height: Int? = nil,
        view: GuestMetalView = GuestMetalView(frame: .zero, device: nil)
    ) async throws {
        rig.model.start(mode)
        layOut(rig, width: width ?? rig.size.width, height: height ?? rig.size.height, view: view)
        try #require(await eventually(15) { rig.gate.hasBegun }, "the guest's run never began")
    }

    private func finish(_ rig: RuntimeRig) async {
        rig.gate.release()
        _ = await eventually(15) { rig.model.phase == .home || rig.model.phase == .failed }
        try? FileManager.default.removeItem(at: rig.directory)
    }

    private func armed(_ rig: RuntimeRig) -> Bool { FileManager.default.fileExists(atPath: rig.marker.url.path) }

    @Test func aToldBootThatEndsInACrashLeavesTheMarkAndTheNextProcessTellsNoneOnce() async throws {
        let rig = try runtimeRig(gate: RunGate(result: 1, blocks: false))
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        #expect(await eventually { rig.model.phase == .failed }, "a run that ends with a status is a failed one: a relaunch follows")
        #expect(armed(rig), "the failed boot's mark outlives it")
        // The relaunch: a model of a new process over the same file.
        let (fresh, _) = model(marker: PauseMarker(url: rig.marker.url))
        #expect(fresh.edgesToldAtBoot(for: .normal) == nil, "the shape the guest could not boot with is not told again")
        #expect(!armed(rig))
        #expect(fresh.edgesToldAtBoot(for: .normal) != nil, "once")
    }

    @Test func aToldBootThatPowersOffBeforeAndroidIsUpLeavesTheMark() async throws {
        let rig = try runtimeRig(gate: RunGate(result: 0, blocks: false))
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        #expect(await eventually { rig.model.phase == .home })
        #expect(armed(rig))
    }

    @Test func aStartThatFailsBeforeTheGuestRunsNeverArmsTheMark() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        rig.runtime.prepareFilesOverride = { _ in throw RigError.prepare }
        rig.model.start(.normal)
        layOut(rig, width: rig.size.width, height: rig.size.height)
        #expect(await eventually(15) { rig.model.runEnd.startFailure != nil })
        #expect(!rig.gate.hasBegun && !armed(rig))
    }

    /// The end of a start the runtime never ran is a failed start before the runtime: what the start changed
    /// beforehand, and the record of the start, say so.
    @Test func aStartThatFailsBeforeTheGuestRunsEndsBeforeTheRuntime() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        rig.runtime.prepareFilesOverride = { _ in throw RigError.prepare }
        rig.model.start(.normal)
        layOut(rig, width: rig.size.width, height: rig.size.height)
        #expect(await eventually(15) { rig.model.runEnd.startFailure != nil })
        #expect(rig.model.runEnd.beforeRuntime)
        #expect(rig.model.phase == .failed, "a failure is a failure screen, not Home")
        #expect(rig.model.runEnd.result == -1)
    }

    /// A runtime that cannot be loaded is a damaged copy, and no guest runs.
    @Test func aRuntimeThatCannotBeLoadedIsReadAsADamagedCopy() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        rig.runtime.loadRuntimeOverride = { false }
        rig.model.start(.normal)
        layOut(rig, width: rig.size.width, height: rig.size.height)
        #expect(await eventually(15) { rig.model.phase == .failed })
        #expect(rig.model.runEnd.cause == .damagedApp && rig.model.runEnd.beforeRuntime, "\(rig.model.runEnd)")
        #expect(!rig.gate.hasBegun && !armed(rig))
    }

    /// The loader's refusal of the kernel, 126, is a damaged copy only where the boot never passed its start: how far
    /// it got is read when the run ends.
    @Test(arguments: [(BootMilestone.starting, StartCause.damagedApp as StartCause?), (.kernelRunning, nil)])
    func aRunsEndIsReadByHowFarItsBootGot(reached: BootMilestone, cause: StartCause?) async throws {
        let rig = try runtimeRig(gate: RunGate(result: 126))
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        rig.model.bootTracker.reach(reached, atSeconds: 1)
        rig.gate.release()
        #expect(await eventually(15) { rig.model.phase == .failed })
        #expect(rig.model.runEnd.cause == cause, "\(rig.model.runEnd)")
    }

    /// A start the runtime could not prepare ran nothing: it leaves no mark against the screen's shape, and it puts
    /// back the root choices the person's action changed. A root image that cannot be used runs nothing either, and
    /// what the run decides about root stands. A guest that ran keeps both, also where the restart in place that
    /// followed it could not be prepared.
    @Test(arguments: [
        (Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE), false, true, true),
        (Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE), false, true, true),
        (Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY), false, true, true),
        (Int32(KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED), false, true, true),
        (Int32(126), false, true, true),
        (Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE), false, true, false),
        (Int32(1), false, false, false),
        (Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE), true, false, false),
        (Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE), true, false, false),
    ])
    func aStartThatCouldNotBePreparedLeavesNoMarkAndPutsRootBack(
        result: Int32, restarted: Bool, markCleared: Bool, rootPutBack: Bool
    ) async throws {
        let rig = try runtimeRig(gate: RunGate(result: result))
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        rig.model.guest?.root.attention = .failedStart
        let asTheCardFoundIt = rig.model.guest?.root
        rig.model.tryRootAgain()
        layOut(rig, width: rig.size.width, height: rig.size.height)
        try #require(await eventually(15) { rig.gate.hasBegun }, "the guest's run never began")
        #expect(armed(rig))
        if restarted {
            rig.runtime.guestRestarted(.began(restart: 1))
            try #require(rig.model.edgesBootToldAtStart && armed(rig), "the restart is told the shape as the start was")
        }
        rig.gate.release()
        #expect(await eventually(15) { rig.model.phase == .failed })
        #expect(armed(rig) != markCleared, "\(result), restarted \(restarted)")
        #expect(
            (rig.model.guest?.root == asTheCardFoundIt) == rootPutBack,
            "\(result), restarted \(restarted): \(String(describing: rig.model.guest?.root))")
    }

    /// The space watch begins with the boot: where the disk fills while Android is not up, the first reading
    /// the watch takes pauses the guest, and the screen is the one a run's low space has. (The start found room:
    /// the model's own reading is roomy, the runtime's is not.)
    @Test func aDiskThatFillsDuringTheBootPausesTheGuestBeforeAndroidIsUp() async throws {
        let space = FreeSpace(100 * Bytes.mib)
        let rig = try runtimeRig(freeSpace: space)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        rig.model.host.freeStorageBytes = 20 * Limits.bytesPerGiB
        try await startAndRun(rig)
        #expect(await eventually(15) { rig.model.spacePause != nil }, "a disk that fills during the boot is noticed")
        #expect(!rig.runtime.reachedBootCompleted, "Android is not up")
        #expect(rig.model.spacePause?.freeBytes == 100 * Bytes.mib)
        rig.gate.release()
    }

    /// Shut down on that screen, before Android is up, stops the boot as the person's Stop does: there is no
    /// shell to ask, and the run's end says it was the person's.
    @Test func shuttingDownAfterASpacePauseBeforeAndroidIsUpStopsTheBoot() async throws {
        let space = FreeSpace(100 * Bytes.mib)
        let rig = try runtimeRig(freeSpace: space)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        rig.model.host.freeStorageBytes = 20 * Limits.bytesPerGiB
        try await startAndRun(rig)
        #expect(await eventually(15) { rig.model.spacePause != nil })
        // The pause settles (or does not) with no real guest to suspend; whichever it does, the guest may be
        // woken, and the person shuts it down.
        space.bytes = 20 * Limits.bytesPerGiB
        let shutDown = Task { try await rig.runtime.shutDownAfterSpacePause() }
        try await Task.sleep(for: .milliseconds(500))
        rig.gate.release()
        _ = try? await shutDown.value
        #expect(await eventually(20) { !rig.runtime.runActive }, "the boot ended")
        #expect(rig.model.runEnd.stoppedByUser, "it was the person's stop: \(rig.model.runEnd)")
    }

    /// A run that ended before the person's Shut down arrived has its own end on the screen: the shut down finds
    /// nothing to stop and does not make the end that of a start that never ran.
    @Test func shuttingDownAfterTheRunHasEndedLeavesItsEndAlone() async throws {
        let rig = try runtimeRig(gate: RunGate(result: 1, blocks: false))
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        #expect(await eventually { rig.model.phase == .failed }, "the run ended with a status")
        try await rig.runtime.shutDownAfterSpacePause()
        #expect(rig.model.phase == .failed, "the end of the run was kept")
        #expect(!rig.model.runEnd.beforeRuntime, "and is still the end of a run: \(rig.model.runEnd)")
        #expect(!rig.runtime.shuttingDown)
    }

    /// The guest the shut-down wakes may end on its own while it wakes: the shut-down then finds a run that has
    /// ended over, whose end stays what the run said.
    @Test func aGuestThatEndsWhileItWakesIsNotStoppedAgain() async throws {
        let rig = try runtimeRig(gate: RunGate(result: 1))
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        let runtime = rig.runtime
        let gate = rig.gate
        runtime.wakeGuestOverride = {
            gate.release()
            for _ in 0..<1500 where runtime.runActive { try? await Task.sleep(for: .milliseconds(10)) }
        }
        try await runtime.shutDownAfterSpacePause()
        #expect(!runtime.runActive, "the run ended while the guest woke")
        #expect(rig.model.phase == .failed, "the end of the run was kept")
        #expect(rig.model.runEnd.result == 1 && !rig.model.runEnd.beforeRuntime, "and is still its own: \(rig.model.runEnd)")
        #expect(!runtime.shuttingDown)
    }

    /// Whether Android was up is read when the person asks, not when the guest has woken: a boot that completes
    /// meanwhile is stopped as the boot it was when it was asked to stop, which needs no shell (and has none to
    /// ask: the power-off through adb would fail and leave the run).
    @Test func aBootThatCompletesWhileTheGuestWakesIsStoppedAsABootNotAskedToPowerOff() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        let runtime = rig.runtime
        #expect(!runtime.reachedBootCompleted)
        runtime.wakeGuestOverride = { runtime.reached([], bootCompleted: true, recoveryStarted: false) }
        let shutDown = Task { try await runtime.shutDownAfterSpacePause() }
        #expect(await eventually(10) { runtime.userStopped }, "the boot was stopped as the person's Stop stops it")
        #expect(runtime.reachedBootCompleted, "Android's completion was recorded")
        rig.gate.release()
        _ = try? await shutDown.value
        #expect(await eventually(20) { !runtime.runActive }, "the run ended")
        #expect(rig.model.runEnd.stoppedByUser, "it was the person's stop: \(rig.model.runEnd)")
    }

    /// A shut-down under way takes the guest as it is: Android's completion is recorded, and nothing follows from
    /// it. The boot screen is not moved to its end (the root app step would install onto a disk with no room), and a
    /// shut-down that does not end the run gives the boot the end it was held from.
    @Test func aBootThatCompletesDuringAShutDownIsRecordedAndNotCarriedOn() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        let runtime = rig.runtime
        var commands: [String] = []
        runtime.runtimeShellOverride = { command, _, _ in
            commands.append(command)
            return ShellResult(stdout: Data(), exitCode: 0)
        }
        runtime.shuttingDown = true
        runtime.reached([.ready], bootCompleted: true, recoveryStarted: false)
        #expect(runtime.reachedBootCompleted, "Android's completion is recorded")
        #expect(!rig.model.bootTracker.isReady, "the boot screen does not go on to its end")
        try await Task.sleep(for: .milliseconds(400))
        #expect(commands.isEmpty, "nothing is asked of the guest that is going down: \(commands)")
        // The same completion with no shut-down under way asks Android for the screen's shape: the rig does ask.
        runtime.shuttingDown = false
        runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(await eventually(10) { !commands.isEmpty }, "a completion that is not held starts what follows it")
        await finish(rig)
    }

    @Test func aShutDownThatDoesNotEndTheRunGivesTheHeldBootItsEnd() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        let runtime = rig.runtime
        runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(!rig.model.bootTracker.isReady)
        // The boot screen's end arrives while the guest wakes; the power-off is then refused (the rig has no adb).
        runtime.wakeGuestOverride = {
            runtime.reached([.ready], bootCompleted: false, recoveryStarted: false)
            #expect(!rig.model.bootTracker.isReady, "held while the shut-down is under way")
        }
        await #expect(throws: (any Error).self) { try await runtime.shutDownAfterSpacePause() }
        #expect(!runtime.shuttingDown)
        #expect(rig.model.bootTracker.isReady, "the shut-down left the run, so the boot goes on as it would have")
        await finish(rig)
    }

    /// What a shut-down held belongs to the boot that ran: a restart in place leaves none of it.
    @Test func aRestartDropsTheCompletionAShutDownHeld() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        let runtime = rig.runtime
        runtime.reached([], bootCompleted: true, recoveryStarted: false)
        runtime.wakeGuestOverride = {
            runtime.reached([.ready], bootCompleted: true, recoveryStarted: false)
            runtime.guestRestarted(.began(restart: 1))
        }
        await #expect(throws: (any Error).self) { try await runtime.shutDownAfterSpacePause() }
        #expect(!runtime.shuttingDown)
        #expect(!runtime.reachedBootCompleted, "the new boot has completed nothing")
        #expect(!rig.model.bootTracker.isReady, "and its boot screen waits for its own end")
        await finish(rig)
    }

    /// The person's Stop and Android's own power-off outlast a shut-down that reports failure: a completion it
    /// held would read as a guest that runs.
    @Test(arguments: [true, false])
    func aGuestThatIsGoingDownTakesNoHeldCompletionUp(stopped: Bool) async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        let runtime = rig.runtime
        runtime.reached([], bootCompleted: true, recoveryStarted: false)
        runtime.wakeGuestOverride = {
            runtime.reached([.ready], bootCompleted: false, recoveryStarted: false)
            if stopped {
                runtime.userStopped = true
            } else {
                runtime.androidGoingDown()
            }
        }
        await #expect(throws: (any Error).self) { try await runtime.shutDownAfterSpacePause() }
        #expect(!runtime.shuttingDown)
        #expect(!rig.model.bootTracker.isReady, "the boot screen does not go on to its end")
        #expect(runtime.androidIsGoingDown == !stopped, "and Android that is going down stays so")
        await finish(rig)
    }

    @Test func theMarkIsThereWhileTheBootRunsAndAndroidsCompletionClearsIt() async throws {
        let rig = try runtimeRig()
        try await startAndRun(rig)
        #expect(armed(rig), "armed right before the guest runs")
        rig.runtime.reached([], bootCompleted: false, recoveryStarted: false)
        #expect(armed(rig), "a milestone before the completion is no completion")
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(!armed(rig), "Android's completion ends what the told boot owed")
        await finish(rig)
    }

    @Test func aRestartInPlaceThatTellsAShapeArmsTheMarkAgainAndOneThatTellsNoneDoesNot() async throws {
        let rig = try runtimeRig()
        try await startAndRun(rig)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(!armed(rig))
        rig.runtime.guestRestarted(.began(restart: 1))
        #expect(rig.model.edgesLink.outcome == .boot && rig.model.edgesBootToldAtStart, "the restart is told what Android held")
        #expect(armed(rig), "and that boot has not completed")
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(!armed(rig))
        rig.runtime.tellNextBoot(nil)
        rig.runtime.guestRestarted(.began(restart: 2))
        #expect(rig.model.edgesLink.outcome == .none && !rig.model.edgesBootToldAtStart, "the flag follows what the restart told")
        #expect(!armed(rig), "a boot that was told nothing has nothing to withhold")
        await finish(rig)
    }

    @Test func aLaunchWhoseDisplayIsNotTheLayoutsTellsNothingAndSaysSoAndArmsNothing() async throws {
        let rig = try runtimeRig()
        try await startAndRun(rig, width: rig.size.width + 2, height: rig.size.height)
        #expect(rig.model.edgesLink.outcome == .none && !rig.model.edgesBootToldAtStart, "nothing was told")
        #expect(!armed(rig), "a boot that was told nothing owes nothing")
        await finish(rig)
    }

    @Test func aRestartIntoRecoveryCarriesNoShapeAndTheGuestStandsInTheSafeArea() async throws {
        let rig = try runtimeRig()
        try await startAndRun(rig)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        rig.runtime.guestRestarted(.began(restart: 1))
        #expect(rig.model.edgesLink.outcome == .boot && rig.model.guestAreaKind == .whole)
        let whole = try #require(rig.model.guestArea)
        #expect(whole.minY == 0, "the restart's guest has the whole screen, under the camera, until it is known to be Recovery")
        rig.runtime.reached([], bootCompleted: false, recoveryStarted: true)
        #expect(rig.model.edgesLink.outcome == .none && rig.model.edgesLink.held == nil)
        #expect(rig.model.guestAreaKind == .safe && rig.model.guestArea == nil, "Recovery is in the safe area")
        #expect(!rig.model.edgesBootToldAtStart && !armed(rig))
        #expect(rig.values.all.last == .some(nil), "and the boot after it is told none")
        // The session ended: the restart armed the mark for a boot that was Recovery, and the next start is told.
        rig.gate.release()
        #expect(await eventually { rig.model.phase == .home })
        rig.model.start(.normal)
        #expect(rig.model.edgesLink.outcome == .boot, "a Recovery that followed a completed session owes nothing")
        rig.runtime.stopGuest()
        await finish(rig)
    }

    @Test func theNextBootsValueFollowsTheDisplaysSizeAsWellAsTheShapeAndIsMadeOnlyForAReleaseThatTakesIt() async throws {
        let rig = try runtimeRig()
        try await startAndRun(rig)
        let held = try #require(rig.model.edgesLink.held)
        // An iPad turned and settled: the shape (a corner payload) is the same, the display is another size.
        let sizes = [(rig.size.width + 120, rig.size.height - 200), (rig.size.height, rig.size.width)]
        for (width, height) in sizes { layOut(rig, width: width, height: height) }
        #expect(rig.model.edgesLink.held == held, "the shape did not change")
        let expected = sizes.map { width, height -> String? in
            let bounded = GuestInputCoordinateSpace.boundedDisplaySize(CGSize(width: width, height: height))
            return EdgesBootValue.value(for: held, width: Int(bounded.width.rounded(.down)), height: Int(bounded.height.rounded(.down)))
        }
        #expect(rig.values.all == expected, "each settled size states its own value")
        #expect(Set(expected.compactMap { $0 }).count == 2)
        await finish(rig)

        let none = try runtimeRig()
        none.model.releaseTakesEdgesAtBoot = false
        try await startAndRun(none)
        layOut(none, width: none.size.width + 120, height: none.size.height)
        #expect(none.values.all.isEmpty, "a release without the option is handed nothing")
        await finish(none)
    }

    @Test func aCrashedToldBootThenARecoveryFromHomeLeavesTheMarkForTheNextNormalStart() async throws {
        let crashed = try runtimeRig(gate: RunGate(result: 1, blocks: false))
        defer { try? FileManager.default.removeItem(at: crashed.directory) }
        try await startAndRun(crashed)
        #expect(await eventually { crashed.model.phase == .failed })
        #expect(armed(crashed))
        // The relaunch starts Recovery from Home, and the console identifies it.
        let recovery = try runtimeRig(markerURL: crashed.marker.url)
        defer { try? FileManager.default.removeItem(at: recovery.directory) }
        try await startAndRun(recovery, mode: .recovery)
        recovery.runtime.reached([], bootCompleted: false, recoveryStarted: true)
        #expect(armed(recovery), "Recovery is not the boot that was owed")
        recovery.gate.release()
        #expect(await eventually { recovery.model.phase == .home })
        recovery.model.start(.normal)
        #expect(recovery.model.edgesLink.outcome == .none && !armed(recovery), "the next normal start tells none, once")
        recovery.runtime.stopGuest()
        #expect(await eventually { recovery.model.phase == .home })
        recovery.model.start(.normal)
        #expect(recovery.model.edgesLink.outcome == .boot, "and then it is told")
        recovery.runtime.stopGuest()
    }

    @Test func aToldBootThatNeverCompletesAndIsRescuedIntoRecoveryLeavesTheMark() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        try await startAndRun(rig)
        #expect(armed(rig))
        // Android's rescue restarts the guest in place, and the restart is Recovery.
        rig.runtime.guestRestarted(.began(restart: 1))
        rig.runtime.reached([], bootCompleted: false, recoveryStarted: true)
        #expect(armed(rig), "the boot that was owed never completed")
        rig.gate.release()
        #expect(await eventually { rig.model.phase == .home })
        rig.model.start(.normal)
        #expect(rig.model.edgesLink.outcome == .none && !armed(rig), "the next start tells none, once")
        rig.runtime.stopGuest()
    }

    @Test func anUntoldBootThatCompletesLeavesWhatAnEarlierBootOwes() async throws {
        let rig = try runtimeRig(area: .safeArea)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        #expect(rig.marker.arm())
        try await startAndRun(rig)
        #expect(!rig.model.edgesBootToldAtStart)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(armed(rig), "this boot was told nothing, so its completion proves nothing about the shape")
        await finish(rig)
    }

    @Test func aStartThatTellsNothingAndFailsBeforeTheGuestRunsLeavesWhatAnEarlierBootOwes() async throws {
        let rig = try runtimeRig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        #expect(rig.marker.arm())
        rig.runtime.prepareFilesOverride = { _ in throw RigError.prepare }
        rig.model.start(.recovery)
        layOut(rig, width: rig.size.width, height: rig.size.height)
        #expect(await eventually(15) { rig.model.runEnd.startFailure != nil })
        #expect(armed(rig), "a Recovery start owes and clears nothing of the shape")
    }

    @Test func aSizeAResizePassesThroughIsNotHandedOnAndTheSizeItEndsAtIs() async throws {
        let rig = try runtimeRig()
        let view = GuestMetalView(frame: .zero, device: nil)
        try await startAndRun(rig, view: view)
        let held = try #require(rig.model.edgesLink.held)
        view.beginHostResize()
        layOut(rig, width: rig.size.width + 120, height: rig.size.height - 200, view: view)
        layOut(rig, width: rig.size.height, height: rig.size.width, view: view)
        #expect(rig.values.all.isEmpty, "a restart during the resize gets the size the display settled at, not one passed through")
        view.finishHostResize()
        let bounded = GuestInputCoordinateSpace.boundedDisplaySize(CGSize(width: rig.size.height, height: rig.size.width))
        let expected = EdgesBootValue.value(for: held, width: Int(bounded.width.rounded(.down)), height: Int(bounded.height.rounded(.down)))
        #expect(rig.values.all == [expected], "the size it ends at is handed on once the resize is over")
        await finish(rig)
    }

    // MARK: Android going down

    /// The guest's shell as it is while Android powers off: every command is parked, and fails once `open` says its
    /// adb is gone. What the runtime asked of it is counted by kind.
    @MainActor private final class DyingShell {
        private let gate = EdgesRuntimeTests.Gate()
        private(set) var exchanges = 0
        private(set) var rotations = 0
        func shell(_ command: String, _ limit: Duration) async throws -> ShellResult {
            if command.contains(EdgesProtocol.requestKey) { exchanges += 1 } else { rotations += 1 }
            await gate.wait()
            throw CancellationError()
        }
        func open() { gate.open() }
    }

    /// What init prints on the console for a power-off it accepted: the request, then the record that it began the
    /// shutdown.
    private static let powerctl = Data("""
        [  127.889770][   T84] init: Received sys.powerctl='shutdown,' from pid: 571 (system_server)
        [  127.890463][    T1] init: Got shutdown_command 'shutdown,' Calling HandlePowerctlMessage()
        [  127.890594][    T1] init: Clear action queue and start shutdown trigger

        """.utf8)

    /// What it prints for a request it refuses: a shell may write the property, and init has no userspace reboot.
    private static let refusedPowerctl = Data("""
        [  127.889770][   T84] init: Received sys.powerctl='reboot,userspace' from pid: 571 (sh)
        [  127.889900][   T84] init: Unable to set property 'sys.powerctl' from uid:2000 gid:2000 pid:571: \
        Userspace reboot is deprecated.

        """.utf8)

    /// A run whose Android has completed its boot, so that the first exchange and the display's rotation wait for
    /// `shell`; `sink` is its console.
    private func completedBoot(_ rig: RuntimeRig, _ shell: DyingShell) async throws -> ConsoleSink {
        rig.runtime.runtimeShellOverride = { command, limit, _ in try await shell.shell(command, limit) }
        try await startAndRun(rig)
        let sink = rig.runtime.makeConsoleSink()
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        try #require(
            await eventually { shell.exchanges == 1 && shell.rotations == 1 },
            "the exchange after boot and the rotation are in flight")
        return sink
    }

    @Test func anExchangeThatAndroidsPowerOffOvertakesRaisesNoNoticeAndShrinksNothing() async throws {
        let rig = try runtimeRig()
        let shell = DyingShell()
        let sink = try await completedBoot(rig, shell)
        #expect(rig.model.edgesLink.sending != nil, "the exchange after boot is in flight")
        // init receives the power-off, its adb goes, and the exchange fails with it.
        sink.feed(Self.powerctl)
        #expect(rig.model.edgesLink.sending == nil, "the exchange in flight is let go")
        shell.open()
        // The application comes to the front while Android is going down.
        rig.runtime.edges.foreground()
        try? await Task.sleep(for: .milliseconds(600))
        #expect(shell.exchanges == 1, "nothing more is asked of Android")
        #expect(!rig.model.edgesNoticeShowing && rig.model.edgesLink.outcome == .boot, "no fallback is recorded")
        #expect(rig.model.guestAreaKind == .whole, "the guest keeps the area it had")
        await finish(rig)
    }

    @Test func aRestartInPlaceThatAndroidsPowerOffOvertookAnExchangeOfIsStillToldTheShapeItHeld() async throws {
        let rig = try runtimeRig()
        let shell = DyingShell()
        let sink = try await completedBoot(rig, shell)
        let held = try #require(rig.model.edgesLink.held)
        sink.feed(Self.powerctl)
        shell.open()
        rig.runtime.edges.foreground()
        try? await Task.sleep(for: .milliseconds(600))
        #expect(!rig.values.all.contains { $0 == nil }, "nothing is forgotten for the next boot: \(rig.values.all)")
        rig.runtime.guestRestarted(.began(restart: 1))
        #expect(rig.model.edgesLink.outcome == .boot && rig.model.edgesLink.held == held, "the restart's boot is told it")
        #expect(rig.model.edgesBootToldAtStart && rig.model.guestAreaKind == .whole)
        // The restart's boot starts clean: its Android is asked once it is up.
        #expect(!rig.runtime.androidIsGoingDown)
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
        #expect(await eventually { shell.exchanges == 2 }, "the next boot's exchange is sent")
        await finish(rig)
    }

    @Test func aDisplayRotationThatAndroidsPowerOffOvertakesRaisesNoAlertAndIsNotAskedAgain() async throws {
        let rig = try runtimeRig()
        let shell = DyingShell()
        let sink = try await completedBoot(rig, shell)
        sink.feed(Self.powerctl)
        shell.open()
        // The scene changes and the application returns while Android is going down: nothing asks for the rotation.
        rig.runtime.sceneGeometryDidChange()
        try? await Task.sleep(for: .milliseconds(600))
        #expect(rig.model.alert == nil, "no \"Display rotation unavailable\": \(String(describing: rig.model.alert?.title))")
        #expect(shell.rotations == 1, "and nothing more is asked")
        await finish(rig)
    }

    @Test func aPowerRequestThatInitRefusesLeavesTheLiveSessionAsking() async throws {
        let rig = try runtimeRig()
        let shell = DyingShell()
        let sink = try await completedBoot(rig, shell)
        sink.feed(Self.refusedPowerctl)
        #expect(!rig.runtime.androidIsGoingDown && !rig.model.edgesLink.goingDown)
        #expect(rig.model.edgesLink.sending != nil, "the exchange in flight is not let go")
        // Android is still up, so what its shell does is its own: a failure now is a real one.
        shell.open()
        #expect(await eventually { rig.model.edgesLink.outcome == .failed }, "the failure is recorded")
        #expect(rig.model.edgesNoticeShowing && rig.model.guestAreaKind == .safe, "and shown")
        // A return is asked again: nothing latched for the session.
        rig.runtime.edges.foreground()
        #expect(await eventually { shell.exchanges == 2 }, "the session still asks")
        await finish(rig)
    }

    @Test func aFailureBeforeAndroidsPowerOffKeepsItsNoticeInTheHostedRuntimeToo() async throws {
        let rig = try runtimeRig()
        let shell = DyingShell()
        let sink = try await completedBoot(rig, shell)
        shell.open()
        #expect(await eventually { rig.model.edgesLink.outcome == .failed }, "the exchange failed while Android ran")
        #expect(rig.model.edgesNoticeShowing)
        sink.feed(Self.powerctl)
        #expect(rig.model.edgesNoticeShowing && rig.model.edgesLink.outcome == .failed, "it stays announced")
        await finish(rig)
    }

    private static func marker() -> PauseMarker {
        PauseMarker(
            url: FileManager.default.temporaryDirectory.appendingPathComponent("andarium-edges-boot-\(UUID().uuidString)")
                .appendingPathComponent("edges-boot.json"))
    }

    private func eventually(_ seconds: Double = 5, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition(), ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(10)) }
        return condition()
    }
}

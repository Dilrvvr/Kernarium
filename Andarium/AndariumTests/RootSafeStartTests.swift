// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// "Start in safe mode" as the model plays it against a driver that records:
/// when Home offers it, what the start is written with before the runtime is
/// handed it, which starts never carry it, how it answers the cards that
/// offer it, and that the Magisk app waits for the next boot.
@MainActor
final class RootSafeStartTests {
    // The model of a test adopts the process's App Intent hub, which the suites
    // of Add to Home Screen replace: these take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private let release = RootRelease(versionName: "v31.1", versionCode: 31100, apkPath: "root/Magisk-v31.1.apk")
    private let target = "20261109-los24-r20"

    private final class Shell: GuestShell, @unchecked Sendable {
        private let lock = NSLock()
        private var asked: [String] = []
        var commands: [String] { lock.withLock { asked } }
        func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
            lock.withLock { asked.append(command) }
            return GuestShellOutput(text: "", exitCode: 0)
        }
    }

    private func model(
        rootOn: Bool = true, available: Bool = true, safeMode: Bool = true, plan: StartPlan = .normal,
        shell: (any GuestShell)? = nil
    ) -> (AppModel, StubDriver) {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18",
            architecture: "arm64, 4 KiB pages", appVersion: "1")
        var guest = Guest.fresh(on: host)
        guest.root.on = rootOn
        let model = AppModel(
            guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: plan)
        driver.rootRelease = release
        driver.rootApkURL = URL(fileURLWithPath: "/release/root/Magisk-v31.1.apk")
        driver.guestShell = shell
        model.driver = driver
        model.rootAvailable = available
        model.rootSafeModeAvailable = safeMode
        model.refreshPlan()
        return (model, driver)
    }

    // MARK: When it is offered

    @Test func itIsOfferedOnlyWithSupportRootOnAndAPlanThatAllowsAStart() {
        #expect(model().0.rootSafeStartOffered)
        #expect(!model(safeMode: false).0.rootSafeStartOffered, "a release without the init file is offered nothing")
        #expect(!model(rootOn: false).0.rootSafeStartOffered)
        #expect(!model(available: false).0.rootSafeStartOffered)
        #expect(!model(plan: .blocked(.olderAndroid)).0.rootSafeStartOffered)
        #expect(!model(plan: .unfinishedUpdate(to: target, canRetry: false, canRestore: true)).0.rootSafeStartOffered)
        #expect(model(plan: .unfinishedUpdate(to: target, canRetry: true, canRestore: true)).0.rootSafeStartOffered)
        #expect(model(plan: .update(from: "20261108-los24-r18", to: target)).0.rootSafeStartOffered)
    }

    // MARK: What the start is written with

    @Test func aSafeStartIsAStartWithRootThatAsksForTheSafeWord() {
        let (model, driver) = model()
        model.startSafely()
        #expect(driver.begun.count == 1)
        #expect(driver.begun.last?.mode == .normal)
        #expect(driver.begunGuests.last?.root.startRooted == true)
        #expect(driver.begunGuests.last?.root.startSafe == true)
        #expect(model.guest?.root.startSafe == true)
    }

    @Test func theStartAfterASafeOneIsOrdinary() {
        let (model, driver) = model()
        model.startSafely()
        model.runEnded(RunEnd(result: 0), uptimeSeconds: 100)
        model.start(.normal)
        #expect(driver.begun.count == 2)
        #expect(driver.begunGuests.last?.root.startRooted == true)
        #expect(driver.begunGuests.last?.root.startSafe == false, "the safe start outlived its own start")
        #expect(model.lastStartWasSafe == false)
    }

    @Test func noStartIsSafeWithoutRootOrInRecovery() {
        let (recovery, recoveryDriver) = model()
        recovery.start(.recovery, safeMode: true)
        #expect(recoveryDriver.begunGuests.last?.root.startSafe == false)

        let (without, withoutDriver) = model()
        without.start(.normal, withoutRoot: true, safeMode: true)
        #expect(withoutDriver.begunGuests.last?.root.startRooted == false)
        #expect(withoutDriver.begunGuests.last?.root.startSafe == false)

        let (off, offDriver) = model(rootOn: false)
        off.start(.normal, safeMode: true)
        #expect(offDriver.begunGuests.last?.root.startSafe == false)

        let (paused, pausedDriver) = model()
        paused.guest?.root.attention = .failedStart
        paused.start(.normal, safeMode: true)
        #expect(pausedDriver.begunGuests.last?.root.startRooted == false, "a pause starts without root")
        #expect(pausedDriver.begunGuests.last?.root.startSafe == false)
    }

    @Test func aStartTheSupportlessReleaseCannotMakeBeginsNothing() {
        let (model, driver) = model(safeMode: false)
        model.startSafely()
        #expect(driver.begun.isEmpty)
        model.askSafeStart()
        #expect(!model.rootSafeStartAlertShowing)
    }

    @Test func aSafeStartWhoseSettingsCannotBeSavedBeginsWithoutRootAndSoWithoutTheWord() {
        let (model, driver) = model()
        driver.saveError = InstanceError.refused("No.")
        model.startSafely()
        #expect(driver.begunGuests.last?.root.startRooted == false)
        #expect(driver.begunGuests.last?.root.startSafe == false)
        #expect(model.safeBootRun == nil)
    }

    // MARK: How it answers the cards

    @Test func theAlertAsksFirstAndCancelChangesNothing() {
        let (model, driver) = model()
        model.guest?.root.attention = .stoppedStart
        model.askSafeStart()
        #expect(model.rootSafeStartAlertShowing)
        #expect(driver.begun.isEmpty, "the card's button started Android before the alert was answered")
        model.cancelSafeStart()
        #expect(!model.rootSafeStartAlertShowing)
        #expect(driver.begun.isEmpty)
        #expect(model.guest?.root.attention == .stoppedStart)
    }

    @Test func theAlertsStartAnswersAStoppedStartAndBeginsAndroid() {
        let (model, driver) = model()
        model.guest?.root.attention = .stoppedStart
        model.askSafeStart()
        model.startSafely()
        #expect(!model.rootSafeStartAlertShowing)
        #expect(model.guest?.root.attention == nil)
        #expect(model.guest?.root.on == true)
        #expect(driver.begunGuests.last?.root.startSafe == true)
    }

    @Test func aSafeStartEndsAPauseAsTryingRootAgainDoes() {
        let (model, driver) = model()
        model.guest?.root.attention = .failedStart
        model.startSafely()
        #expect(model.guest?.root.attention == nil)
        #expect(model.guest?.root.on == true)
        #expect(driver.begunGuests.last?.root.startRooted == true)
        #expect(driver.begunGuests.last?.root.startSafe == true)
        #expect(driver.savedWhenBegun.last.flatMap { $0 }?.root.attention == nil)
    }

    @Test func aSafeStartFromAnUnfinishedUpdateTriesTheUpdateAgainWithRoot() {
        let (model, driver) = model(plan: .unfinishedUpdate(to: target, canRetry: true, canRestore: true))
        model.startSafely()
        #expect(driver.begun.last?.mode == .normal)
        #expect(driver.begun.last?.kind == .upgrade)
        #expect(driver.begunGuests.last?.root.startRooted == true)
        #expect(driver.begunGuests.last?.root.startSafe == true)
        // A rooted update waits as long as an ordinary start before it offers Stop.
        #expect(model.slowStart.patience == SlowStart.threshold)
    }

    // MARK: A start that ends before the runtime ran

    /// A Stop at the boot screen's JIT question ends the start before the
    /// runtime ran: the choices the start's own action changed are given
    /// back, saved, and the card that offered the action stands again.
    @Test func aSafeStartThatEndsBeforeTheRuntimeGivesTheFailedStartCardBack() {
        let (model, driver) = model()
        model.guest?.root.attention = .failedStart
        let before = model.guest?.root
        model.startSafely()
        #expect(model.guest?.root.attention == nil)
        model.runEnded(RunEnd(result: 0, stoppedByUser: true, beforeRuntime: true), uptimeSeconds: nil)
        #expect(model.guest?.root == before)
        #expect(driver.savedGuest?.root.attention == .failedStart, "the restored choices were not saved")
        #expect(model.rootSafeStartOffered)
    }

    @Test func aStartWithoutRootThatEndsBeforeTheRuntimeGivesTheStoppedStartCardBack() {
        let (model, driver) = model()
        model.guest?.root.attention = .stoppedStart
        let before = model.guest?.root
        model.start(.normal, withoutRoot: true)
        #expect(model.guest?.root.attention == nil)
        model.runEnded(RunEnd(result: 0, stoppedByUser: true, beforeRuntime: true), uptimeSeconds: nil)
        #expect(model.guest?.root == before)
        #expect(driver.savedGuest?.root.attention == .stoppedStart)
    }

    /// Only a start that ended before the runtime ran gives anything back.
    @Test func aStopAfterTheRuntimeRanRestoresNothing() {
        let (model, _) = model()
        model.guest?.root.attention = .failedStart
        model.startSafely()
        model.runStarted(withHighRefresh: false)
        model.runEnded(RunEnd(result: 0, stoppedByUser: true), uptimeSeconds: 30)
        #expect(model.guest?.root.attention != .failedStart, "a run that began had its root choices taken back")
        // Nor does one that ended with the flag but after the runtime began.
        let (late, _) = self.model()
        late.guest?.root.attention = .failedStart
        late.startSafely()
        late.runStarted(withHighRefresh: false)
        late.runEnded(RunEnd(result: 0, stoppedByUser: true, beforeRuntime: true), uptimeSeconds: nil)
        #expect(late.guest?.root.attention != .failedStart)
    }

    /// A root action that does not start (Home's call to StikDebug waits)
    /// writes nothing: the root choices stand as they were and nothing began.
    @Test func theRootButtonsAreRefusedBeforeAnythingIsWrittenWhileTheCallToStikDebugWaits() {
        let (model, driver) = model()
        model.guest?.root.attention = .failedStart
        let before = model.guest?.root
        model.jitAvailable = true
        model.jit.call = .waiting(until: .greatestFiniteMagnitude)
        #expect(model.jitCoordinator.startWaitsForStikDebug)
        model.askSafeStart()
        #expect(!model.rootSafeStartAlertShowing)
        model.startSafely()
        model.tryRootAgain()
        model.reinstallMagiskApp()
        model.start(.normal, withoutRoot: true)
        #expect(driver.begun.isEmpty, "a start went ahead while the call to StikDebug waited")
        #expect(model.guest?.root == before, "a root action wrote its choices before it was refused")
        // Once the wait is over the same action goes ahead.
        model.jit.call = .none
        model.startSafely()
        #expect(driver.begun.count == 1)
    }

    // MARK: The Magisk app and the bug report

    @Test func theMagiskAppStepWaitsForTheNextBootOfAnyKind() async {
        let shell = Shell()
        let (model, driver) = model(shell: shell)
        model.startSafely()
        await model.runRootAppStep(kind: .normal) {}
        #expect(shell.commands.isEmpty, "the step asked the guest in Android's safe mode")
        #expect(driver.rootInstalls == 0)
        // Android's own Restart in the same run boots without the argument: its step runs as usual.
        model.restart()
        #expect(model.safeBootRun != model.bootRun)
        await model.runRootAppStep(kind: .normal) {}
        #expect(!shell.commands.isEmpty, "the next boot did not ask the guest")
    }

    @Test func aLaterStartRunsTheStepToo() async {
        let shell = Shell()
        let (model, _) = model(shell: shell)
        model.startSafely()
        model.runEnded(RunEnd(result: 0), uptimeSeconds: 100)
        model.start(.normal)
        await model.runRootAppStep(kind: .normal) {}
        #expect(!shell.commands.isEmpty)
    }

    @Test func theBugReportSaysTheLastStartWasSafeOnlyWhileItWas() {
        let (model, _) = model()
        model.startSafely()
        let safe = String(decoding: model.rootReportEntry()?.data ?? Data(), as: UTF8.self)
        #expect(safe.contains("last start: safe mode"))
        model.runEnded(RunEnd(result: 0), uptimeSeconds: 100)
        model.start(.normal)
        let ordinary = String(decoding: model.rootReportEntry()?.data ?? Data(), as: UTF8.self)
        #expect(!ordinary.contains("safe mode"))
    }
}

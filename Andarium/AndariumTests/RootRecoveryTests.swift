// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// What Home does for a rooted guest beyond the switch: the card before an
/// update that tells the person to take a snapshot, and the Magisk app row
/// that puts the app back after Magisk's own uninstall.
@MainActor
final class RootRecoveryTests {
    // The model of a test adopts the process's App Intent hub, which the suites
    // of Add to Home Screen replace: these take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private let release = RootRelease(versionName: "v31.1", versionCode: 31100, apkPath: "root/Magisk-v31.1.apk")
    private let from = "20261108-los24-r18"
    private let to = "20261109-los24-r20"

    private func model(
        rootOn: Bool = true, available: Bool = true, plan: StartPlan = .normal, shell: (any GuestShell)? = nil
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
        model.refreshPlan()
        return (model, driver)
    }

    /// A guest shell that answers the package list with `listing`.
    private final class Shell: GuestShell, @unchecked Sendable {
        let listing: String
        let exit: Int
        init(listing: String, exit: Int = 0) { self.listing = listing; self.exit = exit }
        func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
            if command.hasPrefix("pm list") { return GuestShellOutput(text: listing, exitCode: exit) }
            if command.hasPrefix("am get-started-user-state") { return GuestShellOutput(text: "RUNNING_UNLOCKED\n", exitCode: 0) }
            if command.hasPrefix("cmd package resolve-activity") {
                return GuestShellOutput(text: "priority=0 preferredOrder=0 match=0x108000 specificIndex=-1 isDefault=false\ncom.topjohnwu.magisk/.ui.MainActivity\n", exitCode: 0)
            }
            if command.hasPrefix("am start") { return GuestShellOutput(text: "Starting: Intent { cmp=com.topjohnwu.magisk/.ui.MainActivity }\n", exitCode: 0) }
            if command.hasPrefix("dumpsys activity activities") {
                return GuestShellOutput(text: "  topDisplayFocusedRootTask=Task{4125ccd #6 type=standard A=10126:com.topjohnwu.magisk}\n", exitCode: 0)
            }
            return GuestShellOutput(text: "", exitCode: 0)
        }
    }

    // MARK: The card before an update

    @Test func theCardStandsOnlyBeforeAnUpdateThatBootsMagisk() {
        let (model, _) = model(plan: .update(from: from, to: to))
        #expect(model.rootUpdateNoticeIsShown(to: to))
        // Root off, no release with root, or a pause: the next start boots no Magisk.
        let (off, _) = self.model(rootOn: false, plan: .update(from: from, to: to))
        #expect(!off.rootUpdateNoticeIsShown(to: to))
        let (without, _) = self.model(available: false, plan: .update(from: from, to: to))
        #expect(!without.rootUpdateNoticeIsShown(to: to))
        let (paused, _) = self.model(plan: .update(from: from, to: to))
        paused.guest?.root.attention = .failedStart
        #expect(!paused.rootUpdateNoticeIsShown(to: to))
        // A stop is no failure: the next start boots Magisk still.
        let (stopped, _) = self.model(plan: .update(from: from, to: to))
        stopped.guest?.root.attention = .stoppedStart
        #expect(stopped.rootUpdateNoticeIsShown(to: to))
    }

    @Test func aRestoredOlderSnapshotSaysItselfThatTheNextStartUpdatesAndTheCardGivesWay() {
        let (model, _) = model(plan: .update(from: from, to: to))
        var notice = RestoredSnapshotNotice(name: "Before", created: Date())
        notice.updatesTo = "r20"
        model.restoredSnapshot = notice
        #expect(!model.updateNoticeIsShown)
        #expect(!model.rootUpdateNoticeIsShown(to: to))
    }

    @Test func closingTheCardKeepsItAwayForThatReleaseAndIsSaved() {
        let (model, driver) = model(plan: .update(from: from, to: to))
        model.closeRootUpdateNotice(for: to)
        #expect(model.guest?.root.updateNoticeClosed == to)
        #expect(!model.rootUpdateNoticeIsShown(to: to))
        #expect(driver.savedGuest?.root.updateNoticeClosed == to)
        // Another update is another notice.
        #expect(model.rootUpdateNoticeIsShown(to: "20261201-los24-r30"))
        // Restoring the same update (the plan comes back) does not bring it back.
        model.plan = .normal
        model.plan = .update(from: from, to: to)
        #expect(!model.rootUpdateNoticeIsShown(to: to))
    }

    @Test func theCardGoesWithTheUpdateAndComesBackWithRootNotWithTheClosedFlag() {
        let (model, _) = model(plan: .update(from: from, to: to))
        model.closeRootUpdateNotice(for: to)
        model.guest?.root.setOn(false)
        model.guest?.root.setOn(true)
        #expect(model.guest?.root.updateNoticeClosed == to, "the person's close outlives the switch")
        #expect(!model.rootUpdateNoticeIsShown(to: to))
    }

    @Test func takeSnapshotOpensTheSheetAndAsksItForThePrompt() {
        let (model, _) = model(plan: .update(from: from, to: to))
        model.takeSnapshotBeforeRootedUpdate()
        #expect(model.sheet == .snapshots)
        #expect(model.snapshots.takeWhenReady)
        // Opening the sheet takes nothing by itself.
        #expect(!model.snapshots.taking)
    }

    // MARK: The Magisk app row

    @Test func anAppTheStepFoundAbsentAndLeftOutMakesTheRowAndAPresentOneTakesItAway() async {
        let (model, driver) = model(shell: Shell(listing: ""))
        model.guest?.root.appVersionCode = 31100
        model.start(.normal)
        #expect(!model.rootAppReinstallOffered)
        await model.runRootAppStep(kind: .normal) {}
        #expect(model.guest?.root.appAbsentKept == true)
        #expect(driver.rootInstalls == 0, "a removed app is not installed again by itself")
        #expect(driver.savedGuest?.root.appAbsentKept == true)
        #expect(model.alert == nil)
        // The row shows when the guest is stopped: root on and not paused.
        #expect(model.rootAppReinstallOffered)
        // A later rooted start that finds the app clears it.
        driver.guestShell = Shell(listing: "package:com.topjohnwu.magisk versionCode:31100\n")
        model.start(.normal)
        await model.runRootAppStep(kind: .normal) {}
        #expect(model.guest?.root.appAbsentKept == false)
        #expect(driver.savedGuest?.root.appAbsentKept == false)
        #expect(!model.rootAppReinstallOffered)
    }

    @Test func aGuestThatCouldNotBeAskedChangesWhatTheLastAnswerWas() async {
        let (model, _) = model(shell: Shell(listing: "", exit: 1))
        model.guest?.root.appVersionCode = 31100
        model.guest?.root.appAbsentKept = true
        model.start(.normal)
        await model.runRootAppStep(kind: .normal) {}
        #expect(model.guest?.root.appAbsentKept == true)
        #expect(model.rootAppReinstallOffered)
    }

    @Test func anInstallClearsTheRow() async {
        let (model, driver) = model(shell: Shell(listing: ""))
        model.guest?.root.appAbsentKept = true
        model.start(.normal)
        await model.runRootAppStep(kind: .normal) {}
        #expect(driver.rootInstalls == 1)
        #expect(model.guest?.root.appAbsentKept == false)
        #expect(model.guest?.root.appVersionCode == 31100)
    }

    @Test func theRowIsOnlyForARootedGuestThatIsNotPaused() {
        let (model, _) = model()
        model.guest?.root.appAbsentKept = true
        #expect(model.rootAppReinstallOffered)
        model.guest?.root.attention = .failedStart
        #expect(!model.rootAppReinstallOffered)
        model.guest?.root.attention = .stoppedStart
        #expect(model.rootAppReinstallOffered)
        model.guest?.root.setOn(false)
        model.guest?.root.appAbsentKept = true
        #expect(!model.rootAppReinstallOffered)
        let (without, _) = self.model(available: false)
        without.guest?.root.appAbsentKept = true
        #expect(!without.rootAppReinstallOffered)
    }

    @Test func reinstallForgetsTheAppStartsAndroidAndTheStepInstallsIt() async {
        let (model, driver) = model(shell: Shell(listing: ""))
        model.guest?.root.appVersionCode = 31100
        model.guest?.root.appInstall = .init(reason: .absent, installed: true)
        model.guest?.root.appAbsentKept = true
        let period = model.rootPeriod
        model.reinstallMagiskApp()
        #expect(model.guest?.root.appAbsentKept == false)
        #expect(model.guest?.root.appVersionCode == nil && model.guest?.root.appInstall == nil)
        #expect(model.guest?.root.on == true)
        #expect(model.rootPeriod != period)
        // One start, through the Start button's path, with the Magisk ramdisk.
        #expect(driver.begun.count == 1 && driver.begun.first?.mode == .normal)
        #expect(driver.begunGuests.last?.root.startRooted == true)
        #expect(driver.savedWhenBegun.last.flatMap { $0 }?.root.appAbsentKept == false)
        // The rule now installs: the app is absent and nothing is recorded.
        await model.runRootAppStep(kind: .normal) {}
        #expect(driver.rootInstalls == 1)
        #expect(model.guest?.root.appVersionCode == 31100)
        #expect(model.guest?.root.appAbsentKept == false)
    }

    @Test func reinstallWithNoRowDoesNothing() {
        let (model, driver) = model()
        model.reinstallMagiskApp()
        #expect(driver.begun.isEmpty)
    }

    @Test func aReinstallThatCannotBeginAStartStillSaysWhatStartSays() {
        let (model, driver) = model()
        model.guest?.root.appAbsentKept = true
        model.host = HostDevice(
            name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 0)
        model.reinstallMagiskApp()
        #expect(driver.begun.isEmpty)
        #expect(model.startBlocked)
    }

    // MARK: A slow start

    @Test func aRootedUpdateStartShowsTheStopNoticeAfterThreeMinutes() {
        let (model, _) = model(plan: .update(from: from, to: to))
        var now: TimeInterval = 1000
        model.clock = { now }
        model.start(.normal)
        #expect(model.slowStart.longByNature && model.slowStart.rootedUpdate)
        now += 179
        #expect(!model.updateSlowStart())
        now += 2
        #expect(model.updateSlowStart())
        #expect(model.slowStart.showing && model.slowStart.longByNature)
        // Without root the same update keeps its eight minutes.
        let (plain, _) = self.model(rootOn: false, plan: .update(from: from, to: to))
        var later: TimeInterval = 1000
        plain.clock = { later }
        plain.start(.normal)
        #expect(!plain.slowStart.rootedUpdate)
        later += 400
        #expect(!plain.updateSlowStart())
        // A start without root of a rooted guest ("Start without root") is no rooted start.
        let (without, _) = self.model(plan: .update(from: from, to: to))
        without.start(.normal, withoutRoot: true)
        #expect(!without.slowStart.rootedUpdate)
    }
}

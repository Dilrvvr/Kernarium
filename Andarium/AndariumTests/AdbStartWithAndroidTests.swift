// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// Start with Android: ADB over network turning itself on at a boot, as the
/// model plays it against a stub for the runtime. The wait for USB debugging
/// runs with a millisecond step so that the limit is reached quickly.
@MainActor
struct AdbStartWithAndroidTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model(keep: Bool = true, debugging: Bool? = true) -> (AppModel, StubDriver) {
        var guest = Guest.fresh(on: host)
        guest.keepAdbOverNetwork = keep
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        let driver = StubDriver(plan: .normal)
        driver.debugging = debugging
        model.driver = driver
        model.adbKeepStep = .milliseconds(1)
        model.adbKeepAttempts = 20
        model.refreshPlan()
        return (model, driver)
    }

    /// Starts the run and lets the boot finish, as a start does.
    private func boot(_ model: AppModel, _ kind: BootKind = .normal) {
        model.start(kind == .recovery ? .recovery : .normal)
        model.finishBoot(kind)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(5))
        }
        return condition()
    }

    private func settle() async { try? await Task.sleep(for: .milliseconds(150)) }

    @Test func aBootWithTheSettingOnAndUsbDebuggingOnOpensTheListenerAndSaysSo() async throws {
        let (model, driver) = model()
        boot(model)
        #expect(await eventually { model.session.adb })
        #expect(driver.starts == 1 && driver.listening)
        let alert = try #require(model.alert)
        #expect(alert.opensAdbSettings && alert.title == AdbStartupWords.title)
    }

    @Test func theAlertsButtonOpensSettingsAtTheAdbSection() {
        let (model, _) = model(keep: false)
        boot(model)
        model.openAdbSettings()
        #expect(model.sessionSettingsOpen && model.settingsScrollRequest == "developer")
    }

    @Test func theAlertsButtonDoesNothingWithoutARunningSession() {
        // At Home, while Android boots, and in Recovery.
        let without = [
            { (_: AppModel) in },
            { (model: AppModel) in model.start(.normal) },
            { (model: AppModel) in
                model.start(.recovery)
                model.finishBoot(.recovery)
            },
        ]
        for arrange in without {
            let (model, _) = model(keep: false)
            arrange(model)
            model.openAdbSettings()
            #expect(!model.sessionSettingsOpen && model.settingsScrollRequest == nil, "\(model.phase)")
        }
    }

    @Test func aRefusedButtonLeavesNoScrollForALaterSettings() {
        let (model, _) = model(keep: false)
        boot(model)
        model.alert = AppAlert(title: "Another", message: "Something else.")
        model.openAdbSettings()
        #expect(!model.sessionSettingsOpen && model.settingsScrollRequest == nil)
    }

    @Test func theAlertGoesWhenAdbOverNetworkGoes() async throws {
        let ways: [(String, (AppModel, StubDriver) async -> Void)] = [
            ("switched off", { model, _ in model.setAdbOverNetwork(false) }),
            ("Android restarts", { model, _ in model.restart() }),
            ("powered off", { model, _ in model.powerOff() }),
            (
                "USB debugging off",
                { model, driver in
                    driver.debugging = false
                    await model.refreshUsbDebugging()
                }
            ),
            ("paused for space", { model, _ in model.guestPausingForSpace(freeBytes: 0) }),
        ]
        for (way, take) in ways {
            let (model, driver) = model()
            boot(model)
            #expect(await eventually { model.alert?.opensAdbSettings == true }, "\(way)")
            await take(model, driver)
            #expect(!model.session.adb && model.alert?.opensAdbSettings != true, "\(way)")
        }
    }

    @Test func anotherAlertStaysWhenTheAdbOneGoes() async {
        let (model, _) = model()
        boot(model)
        #expect(await eventually { model.alert?.opensAdbSettings == true })
        model.alert = AppAlert(title: "Another", message: "Something else.")
        model.setAdbOverNetwork(false)
        #expect(model.alert?.title == "Another")
    }

    @Test func theAdbAlertWaitingBehindAnotherGoesToo() async throws {
        let (model, _) = model()
        model.start(.normal)
        model.alert = AppAlert(title: "Another", message: "Something else.")
        model.finishBoot(.normal)
        #expect(await eventually { model.session.adb })
        model.setAdbOverNetwork(false)
        let first = try #require(model.alert)
        #expect(first.title == "Another")
        model.answerAlert(first.id)
        #expect(model.alert == nil)
    }

    @Test func switchingItOffInRecoveryLeavesTheChoice() {
        let (model, _) = model()
        boot(model, .recovery)
        model.setAdbOverNetwork(false)
        #expect(model.keepsAdbOverNetwork)
    }

    @Test func aBootWithTheSettingOffStartsNothing() async {
        let (model, driver) = model(keep: false)
        boot(model)
        await settle()
        #expect(driver.starts == 0 && !model.session.adb && model.alert == nil)
    }

    @Test func theWaitStopsAtItsLimit() async {
        let (model, driver) = model(debugging: nil)
        model.adbKeepAttempts = 3
        boot(model)
        await settle()
        driver.debugging = true
        await settle()
        #expect(driver.starts == 0 && !model.session.adb, "the wait is over, so a later reading starts nothing")
    }

    @Test func turningItOffByHandClearsTheSettingAndEndsTheWait() async {
        let (model, driver) = model(debugging: nil)
        boot(model)
        model.setAdbOverNetwork(false)
        #expect(!model.keepsAdbOverNetwork)
        driver.debugging = true
        await settle()
        #expect(driver.starts == 0 && !model.session.adb)
    }

    @Test func aWaitCancelledWhileTheSettingIsReadDoesNothing() async {
        let (model, driver) = model()
        driver.holdsUsbDebuggingReads = true
        boot(model)
        await settle()
        model.setKeepAdbOverNetwork(false)
        driver.holdsUsbDebuggingReads = false
        await settle()
        #expect(driver.starts == 0 && !model.session.adb)
    }

    @Test func aSettingSwitchedOffWhileTheSettingIsReadOpensNothing() async {
        let (model, driver) = model()
        driver.holdsUsbDebuggingReads = true
        boot(model)
        await settle()
        // The setting goes off without the wait being cancelled.
        model.guest?.keepAdbOverNetwork = false
        driver.holdsUsbDebuggingReads = false
        await settle()
        #expect(driver.starts == 0 && !model.session.adb)
    }

    @Test func switchingItOnOpensNothingUntilTheNextBoot() async {
        let (model, driver) = model(keep: false)
        boot(model)
        await model.refreshUsbDebugging()
        model.setKeepAdbOverNetwork(true)
        await settle()
        #expect(model.keepsAdbOverNetwork && driver.starts == 0 && !model.session.adb && model.alert == nil)
        model.finishBoot(.normal)
        #expect(await eventually { model.session.adb })
    }

    @Test func aBootWithUsbDebuggingOffClearsTheSettingAndStartsNothing() async {
        let (model, driver) = model(debugging: false)
        boot(model)
        #expect(await eventually { !model.keepsAdbOverNetwork })
        await settle()
        #expect(driver.starts == 0 && !model.session.adb && model.alert == nil)
    }

    @Test func usbDebuggingGoingOffClearsTheSetting() async {
        let (model, driver) = model()
        model.start(.normal)
        model.finishBoot(.normal)
        #expect(await eventually { model.session.adb })
        driver.debugging = false
        await model.refreshUsbDebugging()
        #expect(!model.keepsAdbOverNetwork && !model.session.adb)
    }

    @Test func aFactoryResetClearsTheSetting() {
        var guest = Guest.fresh(on: host)
        guest.keepAdbOverNetwork = true
        #expect(!guest.erased.keepAdbOverNetwork)
    }

    @Test func aRestartARunEndRecoveryAndASpacePauseStartNothing() async {
        // A restart and the end of the run end the wait.
        for end in [{ (model: AppModel) in model.restart() }, { (model: AppModel) in model.powerOff() }] {
            let (model, driver) = model()
            driver.holdsUsbDebuggingReads = true
            boot(model)
            await settle()
            end(model)
            driver.holdsUsbDebuggingReads = false
            await settle()
            #expect(driver.starts == 0 && !model.session.adb)
        }
        // A recovery boot does not start the wait.
        let (recovery, recoveryDriver) = model()
        boot(recovery, .recovery)
        await settle()
        #expect(recoveryDriver.starts == 0 && !recovery.session.adb)
        // A guest paused for space is not asked and is not started.
        let (paused, pausedDriver) = model()
        paused.spacePause = SpacePause(freeBytes: 0, stage: .pausing)
        boot(paused)
        await settle()
        #expect(pausedDriver.starts == 0 && !paused.session.adb)
    }
}

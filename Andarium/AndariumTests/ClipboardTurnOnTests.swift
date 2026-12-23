// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Turning the Clipboard switch on: the guided setup the model holds for a sheet, what a run's reads show of iOS's
/// setting, and the device's side of the setup.
@MainActor
@Suite(.serialized)
struct ClipboardTurnOnTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func model(device: (any ClipboardSetupDevice)? = nil) -> (model: AppModel, driver: StubDriver, asked: Box) {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.clipboardOffered = true
        model.clipboardDevice = device
        let asked = Box()
        model.openSettings = { asked.settings += 1 }
        return (model, driver, asked)
    }

    final class Box {
        var settings = 0
        var resumes = 0
    }

    /// The device's side as the test states it.
    final class Device: ClipboardSetupDevice {
        var inFront = true
        var found = ClipboardSetup.Look(hasStrings: true, ownWrite: false)
        var read = ClipboardSetup.Read(took: 30, hasText: true)
        private(set) var looks: [Int?] = []
        private(set) var pastes = 0

        func look(ownWrite: Int?) async -> ClipboardSetup.Look {
            looks.append(ownWrite)
            return found
        }

        func paste() async -> ClipboardSetup.Read {
            pastes += 1
            return read
        }
    }

    private func settle(_ model: AppModel) async { await model.clipboardSetupTask?.value }

    private func turnOn(_ model: AppModel) async {
        model.setClipboard(true)
        await settle(model)
    }

    private func paste(_ model: AppModel) async {
        model.pasteInClipboardSetup()
        await settle(model)
    }

    @Test func turningItOnKeepsItOnAndReadsNothing() async {
        let device = Device()
        let (model, driver, _) = model(device: device)
        await turnOn(model)
        #expect(model.guest?.clipboard == true && model.clipboardShownOn && driver.savedGuest?.clipboard == true)
        #expect(model.clipboardSetup.step == .readyToPaste && device.pastes == 0 && model.permissionPrompt == nil)
    }

    @Test func withNothingToPasteOrNotInFrontThereIsNoPaste() async {
        let device = Device()
        device.found = .init(hasStrings: false, ownWrite: false)
        let (model, _, _) = model(device: device)
        await turnOn(model)
        #expect(model.clipboardSetup.step == .nothingToPaste)
        await paste(model)
        #expect(device.pastes == 0 && model.clipboardSetup.step == .nothingToPaste)
        model.setClipboard(false)
        device.found = .init(hasStrings: true, ownWrite: false)
        device.inFront = false
        await turnOn(model)
        #expect(model.clipboardSetup.step == .idle)
    }

    @Test func offMeanwhileLeavesNoSetup() async {
        let (model, _, _) = model(device: Device())
        model.setClipboard(true)
        model.setClipboard(false)
        await settle(model)
        #expect(model.clipboardSetup.step == .idle && model.guest?.clipboard == false && !model.clipboardShownOn)
    }

    @Test func theSwitchStartsNoSetupWhereThereIsNothingToGuide() async {
        for access: ClipboardAccessPreference.State in [.allowed, .unknown] {
            let device = Device()
            let (model, _, _) = model(device: device)
            model.clipboardAccess = access
            model.clipboardIOSHasAsked = access == .unknown
            await turnOn(model)
            #expect(model.clipboardSetup.step == .idle && device.pastes == 0 && model.clipboardShownOn, "\(access)")
        }
    }

    @Test func thePasteIsMadeOnlyInFrontAndItsAnswerIsKept() async {
        let rows: [(took: Int64, hasText: Bool, state: ClipboardAccessPreference.State)] = [
            (30, true, .allowed), (10, false, .unknown), (5_000, true, .asked), (5_000, false, .asked),
        ]
        for row in rows {
            let device = Device()
            device.read = .init(took: row.took, hasText: row.hasText)
            let (model, _, _) = model(device: device)
            await turnOn(model)
            device.inFront = false
            await paste(model)
            #expect(device.pastes == 0 && model.clipboardSetup.step == .readyToPaste)
            device.inFront = true
            await paste(model)
            #expect(device.pastes == 1 && model.clipboardAccess == row.state, "\(row)")
            #expect(model.clipboardIOSHasAsked == (row.took > 500), "\(row)")
            #expect(model.clipboardShownOn, "on whatever the answer is")
        }
    }

    @Test func aReadThatShowsNothingKeepsNothingAndCanBeMadeAgain() async {
        for background in [false, true] {
            let device = Device()
            device.read = .init(took: 5_000, hasText: false, background: background, changed: !background)
            let (model, _, _) = model(device: device)
            await turnOn(model)
            await paste(model)
            #expect(model.clipboardSetup.step == .readyToPaste && model.clipboardAccess == .unknown)
            // A long read in front is a question, whatever became of the copy.
            #expect(model.clipboardIOSHasAsked == !background)
        }
    }

    @Test func openSettingsClaimsNothingAndTheReturnIsSeen() async {
        let device = Device()
        device.read = .init(took: 5_000, hasText: false)
        let (model, _, asked) = model(device: device)
        model.clipboardResumesReads = { asked.resumes += 1 }
        await turnOn(model)
        await paste(model)
        model.openSettingsFromClipboardSetup()
        #expect(asked.settings == 1 && asked.resumes == 1)
        #expect(model.clipboardSetup.step == .inSettings && model.clipboardAccess == .unknown && model.clipboardGuideOver)
        model.clipboardBecameActive()
        await settle(model)
        #expect(model.clipboardSetup.step == .returned)
    }

    @Test func openSettingsDoesNothingBeforeAResult() async {
        let (model, _, asked) = model(device: Device())
        await turnOn(model)
        model.openSettingsFromClipboardSetup()
        #expect(asked.settings == 0 && model.clipboardSetup.step == .readyToPaste)
    }

    @Test func aFirstCopyMadeLaterIsFoundInFront() async {
        let device = Device()
        device.found = .init(hasStrings: false, ownWrite: false)
        let (model, _, _) = model(device: device)
        model.clipboardWrote(changeCount: 41)
        await turnOn(model)
        device.found = .init(hasStrings: true, ownWrite: false)
        model.clipboardBecameActive()
        await settle(model)
        #expect(model.clipboardSetup.step == .readyToPaste)
        #expect(device.looks == [41, 41], "the looks know the application's own write")
    }

    /// Once per switching on: after Done or Not now no read of a run opens the setup again, and switching on again does.
    @Test(arguments: [true, false])
    func theSetupIsShownOncePerSwitchingOn(done: Bool) async {
        let device = Device()
        let (model, _, _) = model(device: device)
        await turnOn(model)
        if done { model.finishClipboardSetup() } else { model.skipClipboardSetup() }
        #expect(model.clipboardGuideOver)
        let step = model.clipboardSetup.step
        model.clipboardReadAsked()
        model.clipboardReadAllowed()
        #expect(model.clipboardSetup.step == step)
        // A new launch starts with no setup and still knows.
        model.clipboardSetup = ClipboardSetup()
        model.clipboardReadsStopped(.denied, notify: false)
        #expect(model.clipboardSetup.step == .idle)
        model.setClipboard(false)
        model.clipboardAccess = .asked
        await turnOn(model)
        #expect(model.clipboardSetup.step == .result(.asked) && !model.clipboardGuideOver)
    }

    @Test func aRunsReadShowsTheAnswerToASetupThatWaits() async {
        let device = Device()
        device.found = .init(hasStrings: false, ownWrite: false)
        let (model, _, _) = model(device: device)
        await turnOn(model)
        model.clipboardReadAsked()
        #expect(model.clipboardSetup.step == .result(.asked))
    }

    @Test func onlyADenyTurnsTheSwitchOff() async {
        let device = Device()
        let (model, driver, _) = model(device: device)
        model.guest?.clipboard = true
        model.clipboardReadAsked()
        model.clipboardReadsStopped(.refused, notify: false)
        #expect(!model.clipboardStopped && model.clipboardShownOn && !model.clipboardDenialSeen)
        #expect(model.clipboardAccess == .asked && model.clipboardIOSHasAsked)
        model.clipboardReadsStopped(.denied, notify: false)
        #expect(model.clipboardStopped && !model.clipboardShownOn && model.clipboardDenialSeen)
        #expect(model.clipboardAccess == .denied && model.guest?.clipboard == true, "the stored choice stays")
        #expect(!model.clipboardStopNoticeShowing && driver.savedGuest == nil)
        device.found = .init(hasStrings: false, ownWrite: false)
        await turnOn(model)
        #expect(!model.clipboardStopped && model.clipboardShownOn && model.clipboardAccess == .denied)
        #expect(model.clipboardSetup.step == .result(.denied), "Settings is offered where there is nothing to paste")
    }

    @Test func theNoticeGoesByItsButtonsAndOpenSettingsReadsOnAfter() {
        let (model, _, asked) = model()
        model.clipboardResumesReads = { asked.resumes += 1 }
        model.clipboardReadsStopped(.denied, notify: true)
        #expect(model.clipboardStopNoticeShowing && model.noticesShowing && model.clipboardStopped)
        model.dismissClipboardStopNotice()
        #expect(!model.clipboardStopNoticeShowing && model.clipboardStopped && asked.settings == 0)
        model.clipboardReadsStopped(.denied, notify: true)
        model.openSettingsFromClipboardNotice()
        #expect(!model.clipboardStopNoticeShowing && !model.clipboardStopped)
        #expect(asked.resumes == 1 && asked.settings == 1)
        model.clipboardReadsStopped(.refused, notify: true)
        #expect(model.clipboardStopNoticeShowing && !model.clipboardStopped)
        model.endClipboardNotice()
        #expect(!model.clipboardStopNoticeShowing && model.clipboardResumesReads == nil)
    }

    @Test func whatIosShowedIsKeptForTheInstall() {
        let suite = "clipboard-access-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: suite)!
        defer { defaults.removePersistentDomain(forName: suite) }
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(suite)
        defer { try? FileManager.default.removeItem(at: directory) }
        let kept = ClipboardAccessPreference(defaults: defaults, directory: directory)
        let (model, _, _) = model()
        let keeper = PreferenceKeeper(model: model, defaults: defaults, clipboardDirectory: directory)
        model.clipboardReadsStopped(.denied, notify: false)
        model.clipboardGuideOver = true
        model.clipboardWrote(changeCount: 9)
        keeper.keep()
        #expect(kept.state == .denied && kept.stopped && kept.guideOver && kept.ownWrite == 9)
        #expect(!kept.iOSHasAsked)
        model.clipboardReadAsked()
        keeper.keep()
        #expect(kept.iOSHasAsked && kept.state == .asked)
        model.clipboardReadAllowed()
        keeper.keep()
        #expect(kept.state == .allowed)
        model.openSettingsFromClipboardNotice()
        keeper.keep()
        #expect(defaults.object(forKey: ClipboardAccessPreference.key) == nil, "unknown keeps nothing")
        #expect(defaults.object(forKey: ClipboardAccessPreference.stoppedKey) == nil)
    }

    // MARK: The row

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(50)) }
        return condition()
    }

    private func switches(in view: UIView) -> [UISwitch] {
        var found: [UISwitch] = []
        if let control = view as? UISwitch { found.append(control) }
        for child in view.subviews { found += switches(in: child) }
        return found
    }

    @Test func theRowsSwitchShowsOffAfterADenyAndATapStartsTheSetup() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _, _) = model(device: Device())
        model.guest?.clipboard = true
        model.clipboardIOSHasAsked = true
        model.clipboardReadsStopped(.denied, notify: false)
        let controller = UIHostingController(rootView: CapabilitiesSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        #expect(await eventually { switches(in: controller.view).count == 4 })
        // Location, Microphone, Camera, Clipboard.
        let clipboard = try #require(switches(in: controller.view).last)
        #expect(!clipboard.isOn)
        clipboard.setOn(true, animated: false)
        clipboard.sendActions(for: .valueChanged)
        #expect(await eventually { model.clipboardShownOn && model.clipboardSetup.step == .result(.denied) })
        #expect(model.permissionPrompt == nil)
        #expect(await eventually { clipboard.isOn })
    }

    // MARK: The device's side

    private struct Kit {
        var pasteboard: FakeDevicePasteboard
        var center: NotificationCenter
        var device: ClipboardTurnOn
    }

    /// The device's side over a fake pasteboard, on the main queue, where the fake is read. The read takes `took`
    /// milliseconds, and `during` happens to the application or the pasteboard while it runs.
    private func kit(
        took: Int64 = 30,
        during: (@MainActor (FakeDevicePasteboard, NotificationCenter) -> Void)? = nil
    ) -> Kit {
        let pasteboard = FakeDevicePasteboard()
        let center = NotificationCenter()
        let clock = SyncClock()
        let reads: ClipboardSync.ReadRunner = { read, done in
            clock.now += took
            during?(pasteboard, center)
            done(read())
        }
        let device = ClipboardTurnOn(
            pasteboard: pasteboard, reads: reads, clock: { clock.now }, center: center, active: { true }, queue: .main)
        return Kit(pasteboard: pasteboard, center: center, device: device)
    }

    @Test func theLookReadsNoContentAndKnowsTheApplicationsOwnText() async {
        let kit = kit()
        #expect(await kit.device.look(ownWrite: nil) == .init(hasStrings: false, ownWrite: false))
        kit.pasteboard.copyOnDevice("words")
        let count = kit.pasteboard.count
        #expect(await kit.device.look(ownWrite: nil) == .init(hasStrings: true, ownWrite: false))
        #expect(await kit.device.look(ownWrite: count) == .init(hasStrings: true, ownWrite: true))
        #expect(await kit.device.look(ownWrite: count - 1) == .init(hasStrings: true, ownWrite: false))
        #expect(kit.pasteboard.contentReads == 0)
    }

    @Test func eachBranchOfTheFirstPaste() async {
        let rows: [(took: Int64, gives: Bool, step: ClipboardSetup.Step)] = [
            (30, true, .result(.allowed)), (10, false, .nothingToPaste), (5_000, true, .result(.asked)),
            (5_000, false, .result(.asked)),
        ]
        for row in rows {
            let kit = kit(took: row.took)
            kit.pasteboard.copyOnDevice("words")
            kit.pasteboard.withholds = !row.gives
            let (model, _, _) = model(device: kit.device)
            await turnOn(model)
            #expect(model.clipboardSetup.step == .readyToPaste && kit.pasteboard.contentReads == 0)
            await paste(model)
            #expect(model.clipboardSetup.step == row.step, "\(row)")
            #expect(kit.pasteboard.contentReads == 1)
        }
    }

    @Test func nothingOrTheApplicationsOwnTextThereIsNotPasted() async {
        for own in [false, true] {
            let kit = kit()
            if own { kit.pasteboard.copyOnDevice("a log line") }
            let (model, _, _) = model(device: kit.device)
            if own { model.clipboardWrote(changeCount: kit.pasteboard.count) }
            await turnOn(model)
            await paste(model)
            #expect(model.clipboardSetup.step == .nothingToPaste && kit.pasteboard.contentReads == 0)
        }
    }

    @Test func aReadInTheBackgroundOrOfAnotherCopyShowsNothing() async {
        let during: [@MainActor (FakeDevicePasteboard, NotificationCenter) -> Void] = [
            { _, center in center.post(name: UIApplication.didEnterBackgroundNotification, object: nil) },
            { pasteboard, _ in pasteboard.copyOnDevice("another") },
        ]
        for (index, event) in during.enumerated() {
            let kit = kit(took: 5_000, during: event)
            kit.pasteboard.copyOnDevice("words")
            let (model, _, _) = model(device: kit.device)
            await turnOn(model)
            await paste(model)
            #expect(model.clipboardSetup.step == .readyToPaste, "\(index)")
            #expect(model.clipboardAccess == .unknown)
        }
    }

    @Test func aPasteboardEmptiedBeforeThePasteIsNotRead() async {
        let kit = kit()
        kit.pasteboard.copyOnDevice("words")
        let (model, _, _) = model(device: kit.device)
        await turnOn(model)
        kit.pasteboard.clear()
        await paste(model)
        #expect(model.clipboardSetup.step == .readyToPaste && kit.pasteboard.contentReads == 0)
    }

    @Test func theApplicationInFrontAndItsOwnWritesAreFollowed() async {
        let device = Device()
        device.found = .init(hasStrings: false, ownWrite: false)
        let (model, _, _) = model(device: device)
        await turnOn(model)
        let center = NotificationCenter()
        let name = UIPasteboard.Name("andarium.test.\(UUID().uuidString)")
        let pasteboard = UIPasteboard(name: name, create: true)!
        defer { UIPasteboard.remove(withName: name) }
        ClipboardTurnOn.follow(model, pasteboard: pasteboard, center: center)
        pasteboard.string = "a log line"
        center.post(name: UIPasteboard.changedNotification, object: pasteboard)
        #expect(await eventually { model.clipboardOwnWrite == pasteboard.changeCount })
        device.found = .init(hasStrings: true, ownWrite: false)
        center.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        #expect(await eventually { model.clipboardSetup.step == .readyToPaste })
    }
}

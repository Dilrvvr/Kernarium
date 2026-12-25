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

    /// The device's side as the test states it. A page's copy waits until the test says it was made or the page is
    /// closed.
    final class Device: ClipboardSetupDevice {
        var inFront = true
        var found = ClipboardSetup.Look(hasStrings: true, ownWrite: false)
        var read = ClipboardSetup.Read(took: 30, hasText: true)
        var opening = ClipboardCopyPageOpening.page(URL(string: "http://127.0.0.1:1/x")!)
        private(set) var looks: [Int?] = []
        private(set) var pastes = 0
        private(set) var openings: [Bool] = []
        private(set) var closes = 0
        private(set) var takenBack = 0
        private var copied = false
        private var waiter: CheckedContinuation<Bool, Never>?
        var waiting: Bool { waiter != nil }

        func look(ownWrite: Int?) async -> ClipboardSetup.Look {
            looks.append(ownWrite)
            return found
        }

        func paste() async -> ClipboardSetup.Read {
            pastes += 1
            return read
        }

        func openCopyPage(keepingOwnText: Bool) async -> ClipboardCopyPageOpening {
            openings.append(keepingOwnText)
            copied = false
            return opening
        }

        func awaitCopy() async -> Bool {
            if copied { return true }
            return await withCheckedContinuation { waiter = $0 }
        }

        /// The page's button was tapped.
        func copy() {
            copied = true
            waiter?.resume(returning: true)
            waiter = nil
        }

        func closeCopyPage() {
            closes += 1
            waiter?.resume(returning: copied)
            waiter = nil
        }

        func takeBackCopy() async { takenBack += 1 }
    }

    private func settle(_ model: AppModel) async { await model.clipboardSetupTask?.value }

    private func turnOn(_ model: AppModel) async {
        model.setClipboard(true)
        await settle(model)
    }

    private func paste(_ model: AppModel) async {
        model.continueClipboardSetup()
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
        #expect(
            model.clipboardSetup.step == .inSettings && model.clipboardAccess == .unknown && model.clipboardGuideOver)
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

    /// Not now: no read of a run opens the setup again or tells of iOS's question, and switching on again does.
    @Test func afterNotNowNothingIsToldUntilTheSwitchIsTurnedOnAgain() async {
        let device = Device()
        let (model, _, _) = model(device: device)
        await turnOn(model)
        model.skipClipboardSetup()
        #expect(model.clipboardGuideOver && model.clipboardSetup.step == .skipped)
        model.clipboardReadAsked(refused: false)
        model.clipboardReadAllowed()
        #expect(model.clipboardSetup.step == .skipped && model.clipboardSettingsNotice == nil)
        // A new launch starts with no setup and still knows.
        model.clipboardSetup = ClipboardSetup()
        model.clipboardReadsStopped(.denied, notify: false)
        model.clipboardReadAsked(refused: false)
        #expect(model.clipboardSetup.step == .idle && model.clipboardSettingsNotice == nil)
        model.setClipboard(false)
        model.clipboardAccess = .asked
        await turnOn(model)
        #expect(model.clipboardSetup.step == .result(.asked) && !model.clipboardGuideOver)
    }

    /// The end after "nothing to paste" leaves the way to Settings to the notice over Android, once.
    @Test func theFirstQuestionInARunIsToldOnce() async {
        for refused in [false, true] {
            let device = Device()
            device.found = .init(hasStrings: false, ownWrite: false)
            let (model, _, _) = model(device: device)
            await turnOn(model)
            model.finishClipboardSetup()
            #expect(!model.clipboardGuideOver && model.clipboardSetup.step == .done)
            model.clipboardReadAsked(refused: refused)
            #expect(model.clipboardSettingsNotice == (refused ? nil : .asked))
            #expect(model.noticesShowing == !refused)
            if refused {
                model.clipboardReadsStopped(.refused, notify: true)
                #expect(model.clipboardSettingsNotice == .stopped)
                continue
            }
            model.dismissClipboardSettingsNotice()
            model.clipboardReadAsked(refused: false)
            #expect(model.clipboardSettingsNotice == nil, "once for each turn-on")
        }
    }

    @Test func aRunsReadShowsTheAnswerToASetupThatWaits() async {
        let device = Device()
        device.found = .init(hasStrings: false, ownWrite: false)
        let (model, _, _) = model(device: device)
        await turnOn(model)
        model.clipboardReadAsked(refused: false)
        #expect(model.clipboardSetup.step == .result(.asked))
        #expect(model.clipboardSettingsNotice == nil, "the sheet tells it")
    }

    @Test func homesLineSaysThatIosAsksAndOpensTheSettingsStep() async {
        let (model, _, asked) = model(device: Device())
        model.guest?.clipboard = true
        model.showClipboardSettingsStep()
        #expect(!model.clipboardAsksEachTime && model.clipboardSetup.step == .idle)
        model.clipboardAccess = .asked
        #expect(model.clipboardAsksEachTime)
        model.showClipboardSettingsStep()
        #expect(model.clipboardSetup.screen == .settings(.none, denied: false))
        model.openSettingsFromClipboardSetup()
        #expect(asked.settings == 1 && !model.clipboardAsksEachTime, "nothing is claimed of what is done there")
        model.clipboardAccess = .asked
        model.clipboardStopped = true
        #expect(!model.clipboardAsksEachTime, "a row that is off says why it is")
    }

    // MARK: The Copy page

    private func copyPage(found: ClipboardSetup.Look) async -> (model: AppModel, device: Device) {
        let device = Device()
        device.found = found
        device.read = .init(took: 5_000, hasText: true)
        let (model, _, _) = model(device: device)
        // The page's load never comes in time by itself.
        model.clipboardCopyPageSleep = { _ in try? await Task.sleep(for: .seconds(3_600)) }
        await turnOn(model)
        #expect(model.clipboardSetup.step == .readyToCopy)
        return (model, device)
    }

    private static let nothing = ClipboardSetup.Look(hasStrings: false, ownWrite: false, empty: true)

    private func open(_ model: AppModel, _ device: Device) async {
        model.continueClipboardSetup()
        #expect(await eventually { device.waiting && model.clipboardCopyPageURL != nil })
    }

    @Test func theCopyPagesCopyIsPastedAndTakenBack() async {
        for own in [false, true] {
            let (model, device) = await copyPage(
                found: own ? .init(hasStrings: true, ownWrite: true) : Self.nothing)
            await open(model, device)
            #expect(device.openings == [own] && model.clipboardSetup.busy && device.pastes == 0)
            device.copy()
            await settle(model)
            #expect(model.clipboardCopyPageURL == nil && device.pastes == 1 && device.takenBack == 1)
            #expect(model.clipboardSetup.screen == .settings(.done, denied: false))
            #expect(model.clipboardAccess == .asked && model.clipboardIOSHasAsked)
            #expect(device.closes >= 1)
        }
    }

    @Test func theCopyPageClosedGoesBackAndItsCopyIsStillFound() async {
        let (model, device) = await copyPage(found: Self.nothing)
        await open(model, device)
        model.clipboardCopyPageClosed()
        await settle(model)
        #expect(model.clipboardSetup.step == .readyToCopy && device.pastes == 0 && model.clipboardCopyPageURL == nil)
        // Continue opens it again, and a copy made before the close counts.
        await open(model, device)
        #expect(device.openings.count == 2)
        device.copy()
        await settle(model)
        #expect(device.pastes == 1)
    }

    @Test func theCopyPageThatDoesNotLoadEndsTheSetup() async {
        for byTime in [false, true] {
            let (model, device) = await copyPage(found: Self.nothing)
            var waited: [Duration] = []
            if byTime {
                model.clipboardCopyPageSleep = { waited.append($0) }
                model.continueClipboardSetup()
            } else {
                await open(model, device)
                model.clipboardCopyPageDidLoad(false)
            }
            await settle(model)
            #expect(model.clipboardSetup.screen == .end(.later), "\(byTime)")
            #expect(model.clipboardCopyPageURL == nil && device.pastes == 0)
            #expect(!byTime || waited == [.seconds(5)])
        }
    }

    @Test func aPageThatLoadedIsNoLongerTimed() async {
        let (model, device) = await copyPage(found: Self.nothing)
        var release: CheckedContinuation<Void, Never>?
        model.clipboardCopyPageSleep = { _ in await withCheckedContinuation { release = $0 } }
        await open(model, device)
        #expect(await eventually { release != nil })
        let wait = model.clipboardCopyPageWait
        model.clipboardCopyPageDidLoad(true)
        release?.resume()
        await wait?.value
        #expect(model.clipboardSetup.step == .copyPage && model.clipboardCopyPageURL != nil)
        device.copy()
        await settle(model)
        #expect(device.pastes == 1)
    }

    @Test func aPageThatCannotBeServedEndsAndAQuestionAboutTheOwnTextIsTheFirstPaste() async {
        let (failed, failing) = await copyPage(found: Self.nothing)
        failing.opening = .failed
        await paste(failed)
        #expect(failed.clipboardSetup.screen == .end(.later) && failed.clipboardCopyPageURL == nil)
        let (asked, asking) = await copyPage(found: .init(hasStrings: true, ownWrite: true))
        asking.opening = .read(.init(took: 5_000, hasText: true))
        await paste(asked)
        #expect(asked.clipboardSetup.screen == .settings(.done, denied: false))
        #expect(asked.clipboardIOSHasAsked && asking.pastes == 0 && asked.clipboardCopyPageURL == nil)
    }

    @Test func whatCameBeforeThePageIsPastedInItsPlace() async {
        let (model, device) = await copyPage(found: Self.nothing)
        device.found = .init(hasStrings: true, ownWrite: false)
        await paste(model)
        #expect(device.openings.isEmpty && device.pastes == 1)
        #expect(model.clipboardSetup.screen == .settings(.done, denied: false))
        let (other, pictured) = await copyPage(found: Self.nothing)
        pictured.found = .init(hasStrings: false, ownWrite: false)
        await paste(other)
        #expect(pictured.openings.isEmpty && pictured.pastes == 0 && other.clipboardSetup.screen == .end(.later))
    }

    @Test func notNowAndTheSwitchOffEndThePage() async {
        for off in [false, true] {
            let (model, device) = await copyPage(found: Self.nothing)
            await open(model, device)
            if off { model.setClipboard(false) } else { model.skipClipboardSetup() }
            await settle(model)
            #expect(model.clipboardCopyPageURL == nil && device.pastes == 0 && device.closes >= 1)
            #expect(model.clipboardSetup.step == (off ? .idle : .skipped))
        }
    }

    @Test func onlyADenyTurnsTheSwitchOff() async {
        let device = Device()
        let (model, driver, _) = model(device: device)
        model.guest?.clipboard = true
        model.clipboardReadAsked(refused: true)
        model.clipboardReadsStopped(.refused, notify: false)
        #expect(!model.clipboardStopped && model.clipboardShownOn && !model.clipboardDenialSeen)
        #expect(model.clipboardAccess == .asked && model.clipboardIOSHasAsked)
        model.clipboardReadsStopped(.denied, notify: false)
        #expect(model.clipboardStopped && !model.clipboardShownOn && model.clipboardDenialSeen)
        #expect(model.clipboardAccess == .denied && model.guest?.clipboard == true, "the stored choice stays")
        #expect(model.clipboardSettingsNotice == nil && driver.savedGuest == nil)
        device.found = .init(hasStrings: false, ownWrite: false)
        await turnOn(model)
        #expect(!model.clipboardStopped && model.clipboardShownOn && model.clipboardAccess == .denied)
        #expect(model.clipboardSetup.step == .result(.denied), "Settings is offered where there is nothing to paste")
    }

    @Test func theNoticeGoesByItsButtonsAndOpenSettingsReadsOnAfter() {
        let (model, _, asked) = model()
        model.clipboardResumesReads = { asked.resumes += 1 }
        model.clipboardReadsStopped(.denied, notify: true)
        #expect(model.clipboardSettingsNotice == .stopped && model.noticesShowing && model.clipboardStopped)
        model.dismissClipboardSettingsNotice()
        #expect(model.clipboardSettingsNotice == nil && model.clipboardStopped && asked.settings == 0)
        model.clipboardReadsStopped(.denied, notify: true)
        model.openSettingsFromClipboardNotice()
        #expect(model.clipboardSettingsNotice == nil && !model.clipboardStopped)
        #expect(asked.resumes == 1 && asked.settings == 1)
        model.clipboardReadsStopped(.refused, notify: true)
        #expect(model.clipboardSettingsNotice == .stopped && !model.clipboardStopped)
        model.endClipboardNotice()
        #expect(model.clipboardSettingsNotice == nil && model.clipboardResumesReads == nil)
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
        model.clipboardReadAsked(refused: false)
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
        #expect(await eventually { switches(in: controller.view).count == 5 })
        // Location, Microphone, Camera, Clipboard, Wi-Fi devices.
        let clipboard = try #require(switches(in: controller.view).dropLast().last)
        #expect(!clipboard.isOn)
        clipboard.setOn(true, animated: false)
        clipboard.sendActions(for: .valueChanged)
        #expect(await eventually { model.clipboardShownOn && model.clipboardSetup.step == .result(.denied) })
        #expect(model.permissionPrompt == nil)
        #expect(await eventually { clipboard.isOn })
    }

    // MARK: The device's side

    /// The setup's other calls to the pasteboard, run at once and told on the main queue, where the fake is read.
    private static let worker: ClipboardSync.Worker = { work in
        let then = work()
        DispatchQueue.main.async { MainActor.assumeIsolated { then() } }
    }

    private struct Kit {
        var pasteboard: FakeDevicePasteboard
        var center: NotificationCenter
        var device: ClipboardTurnOn
    }

    /// The device's side over a fake pasteboard, on the main queue, where the fake is read. A content read takes `took`
    /// milliseconds, and `during` happens to the application or the pasteboard while it runs.
    private func kit(
        took: Int64 = 30,
        during: (@MainActor (FakeDevicePasteboard, NotificationCenter) -> Void)? = nil,
        pause: @escaping @MainActor () async -> Void = {}
    ) -> Kit {
        let pasteboard = FakeDevicePasteboard()
        let center = NotificationCenter()
        let clock = SyncClock()
        pasteboard.clock = clock
        pasteboard.readTakes = took
        let reads: ClipboardSync.ReadRunner = { read, done in
            during?(pasteboard, center)
            done(read())
        }
        let device = ClipboardTurnOn(
            pasteboard: pasteboard, reads: reads, worker: Self.worker,
            clock: { MainActor.assumeIsolated { clock.now } }, center: center, active: { true }, pause: pause)
        return Kit(pasteboard: pasteboard, center: center, device: device)
    }

    @Test func theLookReadsNoContentAndKnowsTheApplicationsOwnText() async {
        let kit = kit()
        #expect(await kit.device.look(ownWrite: nil) == .init(hasStrings: false, ownWrite: false, empty: true))
        kit.pasteboard.picture = true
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

    /// Nothing there, or only the application's own text: the first paste is of the Copy page's text. A picture is
    /// neither pasted nor replaced.
    @Test func nothingOrTheApplicationsOwnTextThereIsNotPasted() async {
        for content in ["nothing", "own", "picture"] {
            let kit = kit()
            if content == "own" { kit.pasteboard.copyOnDevice("a log line") }
            kit.pasteboard.picture = content == "picture"
            let (model, _, _) = model(device: kit.device)
            if content == "own" { model.clipboardWrote(changeCount: kit.pasteboard.count) }
            await turnOn(model)
            let step: ClipboardSetup.Step = content == "picture" ? .nothingToPaste : .readyToCopy
            #expect(model.clipboardSetup.step == step && kit.pasteboard.contentReads == 0, "\(content)")
        }
    }

    @Test func aReadInTheBackgroundOrOfAnotherCopyShowsNothing() async {
        let during: [@MainActor (FakeDevicePasteboard, NotificationCenter) -> Void] = [
            { _, center in center.post(name: UIApplication.didEnterBackgroundNotification, object: nil) },
            { _, _ in },
        ]
        for (index, event) in during.enumerated() {
            let kit = kit(took: 5_000, during: event)
            kit.pasteboard.copyOnDevice("words")
            // The other copy comes while iOS holds the read of the text.
            if index == 1 {
                kit.pasteboard.duringRead = { [pasteboard = kit.pasteboard] in pasteboard.copyOnDevice("another") }
            }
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
        // The button is no dead end: it now leads by way of the Copy page.
        #expect(model.clipboardSetup.step == .readyToCopy && kit.pasteboard.contentReads == 0)
    }

    @Test func theTextGoneWhileTheApplicationWasAwayIsSeenOnReturn() async {
        let device = Device()
        let (model, _, _) = model(device: device)
        await turnOn(model)
        #expect(model.clipboardSetup.step == .readyToPaste)
        device.found = .init(hasStrings: false, ownWrite: false, empty: true)
        model.clipboardBecameActive()
        await settle(model)
        #expect(model.clipboardSetup.step == .readyToCopy)
    }

    /// The first paste's text is not kept once the read is judged, nor the application's own once no copy was made.
    @Test func theFirstPastesTextIsNotKept() async throws {
        let kit = kit()
        kit.pasteboard.copyOnDevice("the person's secret words")
        _ = await kit.device.paste()
        kit.pasteboard.clear()
        var held = ""
        dump(kit.device, to: &held)
        #expect(held.contains("readTheWord") && !held.contains("secret words"))

        kit.pasteboard.copyOnDevice("the application's own words")
        _ = try page(await kit.device.openCopyPage(keepingOwnText: true))
        kit.device.closeCopyPage()
        #expect(await kit.device.awaitCopy() == false)
        kit.pasteboard.clear()
        held = ""
        dump(kit.device, to: &held)
        #expect(!held.contains("own words"))
    }

    /// A service that does not answer the first paste: Not now ends the setup at once, and the late answer changes
    /// nothing of it.
    @Test func notNowEndsASetupWhosePasteNeverEnds() async {
        let pasteboard = FakeDevicePasteboard()
        pasteboard.copyOnDevice("words")
        var late: (@MainActor () -> Void)?
        let reads: ClipboardSync.ReadRunner = { read, done in late = { done(read()) } }
        let device = ClipboardTurnOn(pasteboard: pasteboard, reads: reads, worker: Self.worker, active: { true })
        let (model, _, _) = model(device: device)
        await turnOn(model)
        model.continueClipboardSetup()
        #expect(await eventually { late != nil })
        #expect(model.clipboardSetup.busy)
        model.skipClipboardSetup()
        #expect(model.clipboardSetup.step == .skipped && model.clipboardSetup.screen == nil && model.clipboardShownOn)
        // The switch off and on again while the service is still silent.
        model.setClipboard(false)
        await turnOn(model)
        #expect(model.clipboardSetup.step == .readyToPaste)
        late?()
        await Task.yield()
        try? await Task.sleep(for: .milliseconds(200))
        #expect(model.clipboardSetup.step == .readyToPaste && model.clipboardAccess == .unknown)
    }

    /// A service that does not answer the look holds back the sheet and nothing else.
    @Test func aLookThatNeverEndsLeavesTheSwitchToThePerson() async {
        let device = ClipboardTurnOn(
            pasteboard: FakeDevicePasteboard(), reads: { _, _ in }, worker: { _ in }, active: { true })
        let (model, driver, _) = model(device: device)
        model.setClipboard(true)
        await Task.yield()
        model.clipboardBecameActive()
        #expect(model.clipboardShownOn && model.clipboardSetup.step == .idle && driver.savedGuest?.clipboard == true)
        model.setClipboard(false)
        #expect(!model.clipboardShownOn && driver.savedGuest?.clipboard == false)
    }

    /// Not now and the swipe stay while a step works; the step's own button waits.
    @Test func theSheetsNotNowStaysWhileAStepWorks() async throws {
        let device = ClipboardTurnOn(
            pasteboard: {
                let pasteboard = FakeDevicePasteboard()
                pasteboard.copyOnDevice("words")
                return pasteboard
            }(), reads: { _, _ in }, worker: Self.worker, active: { true })
        let (model, _, _) = model(device: device)
        await turnOn(model)
        model.continueClipboardSetup()
        #expect(model.clipboardSetup.busy)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(rootView: ClipboardSetupSheet().environment(model))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        func button(_ label: String) -> UIAccessibilityTraits? {
            ScreenTree.distinctNodes(in: controller.view).first { $0.accessibilityLabel == label }?
                .accessibilityTraits
        }
        #expect(await eventually { button(LocationNoticeWords.notNow) != nil })
        #expect(button(LocationNoticeWords.notNow)?.contains(.notEnabled) == false)
        #expect(button(ClipboardWords.setupContinue)?.contains(.notEnabled) == true)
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
        ClipboardTurnOn.follow(model, name: name, center: center)
        pasteboard.string = "a log line"
        center.post(name: UIPasteboard.changedNotification, object: pasteboard)
        #expect(await eventually { model.clipboardOwnWrite == pasteboard.changeCount })
        device.found = .init(hasStrings: true, ownWrite: false)
        center.post(name: UIApplication.didBecomeActiveNotification, object: nil)
        #expect(await eventually { model.clipboardSetup.step == .readyToPaste })
    }

    // MARK: The device's Copy page

    /// What the page's address answers, or nil where nothing does.
    private func fetch(_ url: URL) async -> String? {
        let configuration = URLSessionConfiguration.ephemeral
        configuration.timeoutIntervalForRequest = 5
        let session = URLSession(configuration: configuration)
        defer { session.invalidateAndCancel() }
        guard let (data, _) = try? await session.data(from: url) else { return nil }
        return String(data: data, encoding: .utf8)
    }

    private func gone(_ url: URL) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while await fetch(url) != nil {
            guard ContinuousClock.now < deadline else { return false }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return true
    }

    /// What a test does at each pause of the wait for the page's copy, set after the device is made.
    private final class PageScript {
        var during: () -> Void = {}
    }

    private func page(_ opening: ClipboardCopyPageOpening) throws -> URL {
        guard case .page(let url) = opening else {
            throw CocoaError(.featureUnsupported)
        }
        return url
    }

    @Test func thePageIsServedWithItsWordsWhileItIsUp() async throws {
        for background in [false, true] {
            let kit = kit()
            let url = try page(await kit.device.openCopyPage(keepingOwnText: false))
            #expect(url.host == "127.0.0.1")
            let html = try #require(await fetch(url))
            #expect(html.contains("<h1>\(ClipboardWords.copyPageLine.keepingTogether)</h1>"))
            #expect(html.contains(">\(ClipboardWords.copyPageButton)</button>"))
            #expect(html.contains("writeText('Andarium')"))
            if background {
                kit.center.post(name: UIApplication.didEnterBackgroundNotification, object: nil)
            } else {
                kit.device.closeCopyPage()
            }
            #expect(await gone(url), "\(background)")
            kit.device.closeCopyPage()
        }
        let kit = kit()
        #expect(kit.pasteboard.contentReads == 0 && kit.pasteboard.writes.isEmpty && kit.pasteboard.clears == 0)
    }

    @Test func thePageSpeaksEveryLanguageOfTheApplication() throws {
        let languages = Bundle.main.localizations.filter { $0 != "Base" }
        #expect(languages.count == 15, "\(languages)")
        let keys = ["Tap Copy, then tap Allow Paste when asked.", "Copy"]
        for language in languages {
            let path = try #require(Bundle.main.path(forResource: language, ofType: "lproj"), "\(language)")
            let words = try #require(Bundle(path: path), "\(language)")
            let found = keys.map { words.localizedString(forKey: $0, value: "", table: nil) }
            if language != "en" {
                #expect(
                    !found[0].isEmpty && found[0] != keys[0] && !found[1].isEmpty && found[1] != keys[1], "\(language)")
            }
            let html = ClipboardCopyPage.html(line: found[0], button: found[1], language: language)
            #expect(html.contains("<html lang=\"\(language)\" dir=\"\(language == "ar" ? "rtl" : "ltr")\">"))
            #expect(html.contains("<h1>\(found[0])</h1>") && html.contains(">\(found[1])</button>"), "\(language)")
        }
    }

    @Test func thePagesCopyIsToldByTheCountAlone() async throws {
        var polls = 0
        let script = PageScript()
        let made = kit(pause: {
            polls += 1
            script.during()
        })
        let (device, pasteboard) = (made.device, made.pasteboard)
        _ = try page(await device.openCopyPage(keepingOwnText: false))
        script.during = { if polls == 3 { pasteboard.copyOnDevice("Andarium") } }
        #expect(await device.awaitCopy())
        #expect(polls == 3 && pasteboard.contentReads == 0)
        // Closed before a copy, the wait ends with none; a copy made before the close counts.
        for copy in [false, true] {
            _ = try page(await device.openCopyPage(keepingOwnText: false))
            script.during = {
                if copy { pasteboard.copyOnDevice("Andarium") }
                device.closeCopyPage()
            }
            #expect(await device.awaitCopy() == copy, "\(copy)")
        }
        device.closeCopyPage()
    }

    @Test func thePagesWordIsTakenOutOfThePasteboardAgain() async throws {
        // `theirs` is a copy made elsewhere while the page was up, which iOS is told not to give: it is taken for the
        // page's by its count alone.
        enum Then: CaseIterable { case nothing, newer, other, withheld, theirs }
        for then in Then.allCases {
            for own in [ClipboardWriteOptions?.none, ClipboardWriteOptions.none, .sensitive] {
                let script = PageScript()
                let kit = kit(pause: { script.during() })
                if let own { kit.pasteboard.write(.init(plain: "mine", html: "<b>mine</b>"), options: own) }
                _ = try page(await kit.device.openCopyPage(keepingOwnText: own != nil))
                script.during = { [pasteboard = kit.pasteboard] in pasteboard.copyOnDevice("Andarium") }
                #expect(await kit.device.awaitCopy())
                kit.device.closeCopyPage()
                if then == .other || then == .theirs { kit.pasteboard.copyOnDevice("another application's") }
                kit.pasteboard.withholds = then == .withheld || then == .theirs
                _ = await kit.device.paste()
                if then == .newer { kit.pasteboard.copyOnDevice("newer") }
                let writes = kit.pasteboard.writes.count
                await kit.device.takeBackCopy()
                switch then {
                case .nothing:
                    if let own {
                        #expect(kit.pasteboard.writes.count == writes + 1 && kit.pasteboard.clears == 0)
                        #expect(kit.pasteboard.writes.last?.body == .init(plain: "mine", html: "<b>mine</b>"))
                        #expect(kit.pasteboard.writes.last?.options == own)
                    } else {
                        #expect(kit.pasteboard.clears == 1 && kit.pasteboard.writes.count == writes)
                    }
                case .newer, .other, .withheld, .theirs:
                    #expect(kit.pasteboard.clears == 0 && kit.pasteboard.writes.count == writes, "\(then)")
                    let left = [Then.newer: "newer", .withheld: "Andarium"][then] ?? "another application's"
                    #expect(kit.pasteboard.text == left, "\(then)")
                }
                // Nothing is taken twice.
                await kit.device.takeBackCopy()
                #expect(kit.pasteboard.clears <= 1)
            }
        }
    }

    @Test func aQuestionAboutTheOwnTextServesNoPageAndNeitherDoesAnUnreadableOne() async {
        let asked = kit(took: 5_000)
        asked.pasteboard.copyOnDevice("mine")
        guard case .read(let read) = await asked.device.openCopyPage(keepingOwnText: true) else {
            Issue.record("no page where iOS asked about the application's own text")
            return
        }
        #expect(read.took == 5_000 && read.hasText)
        let unread = kit()
        unread.pasteboard.copyOnDevice("mine")
        unread.pasteboard.withholds = true
        #expect(await unread.device.openCopyPage(keepingOwnText: true) == .failed)
        #expect(await unread.device.awaitCopy() == false)
        #expect(unread.pasteboard.writes.isEmpty && unread.pasteboard.clears == 0)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// UIKit refuses a presentation asked for while another is coming, going or
/// up, and SwiftUI does not ask again. Whatever was refused, the model and the
/// screen agree again: an alert that stands gets shown, and no flag of a sheet
/// or a question stays set with nothing on screen.
@Suite(.serialized)
@MainActor
struct RefusedPresentationTests {
    private static let notice = "Notice"
    private static let stopTitle = "Stop the virtual machine?"

    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    private struct Rig {
        let model: AppModel
        let lease: HostWindow.Lease
        let root: UIViewController

        /// What the window presents, from the root up.
        @MainActor var presented: [UIViewController] {
            Array(sequence(first: root, next: \.presentedViewController).dropFirst())
        }
        @MainActor var alert: UIAlertController? { presented.last as? UIAlertController }
        @MainActor var share: UIActivityViewController? { presented.last as? UIActivityViewController }
        /// What of it is the app's own: all but the side keys' tip, a popover
        /// that comes and goes by itself.
        @MainActor var shown: [UIViewController] {
            presented.filter { $0.modalPresentationStyle != .popover || $0 is UIActivityViewController }
        }
        /// The sheet on top, an alert or the share sheet over it aside.
        @MainActor var sheet: UIViewController? {
            shown.last { !($0 is UIAlertController) && !($0 is UIActivityViewController) && !$0.isBeingDismissed }
        }
        @MainActor var sheetIsUp: Bool { sheet != nil }
        /// Nothing stands in the model and nothing is on screen.
        @MainActor var clean: Bool {
            model.alert == nil && model.legacyInstallQuestion == nil && !model.askingToTurnOffHeatLimit
                && !model.confirmingStop && !model.shareSheetUp && shown.isEmpty
        }
    }

    private func onScreen(_ phase: Phase = .running(.normal), _ body: (Rig) async throws -> Void) async throws {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.driver = StubDriver(plan: .normal)
        model.phase = phase
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        try await Task.sleep(for: .milliseconds(700))
        let rig = Rig(model: model, lease: lease, root: controller)
        try await body(rig)
        model.alert = nil
        controller.dismiss(animated: false)
        try await Task.sleep(for: .milliseconds(400))
    }

    private func eventually(seconds: Double = 8, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    private func control(labelled label: String, in view: UIView) -> UIView? {
        if view.accessibilityLabel == label, view.isAccessibilityElement || view is UIControl { return view }
        for sub in view.subviews { if let found = control(labelled: label, in: sub) { return found } }
        return nil
    }

    /// The person's tap on the alert's OK or Cancel, or on the button
    /// `named`: the button's own action, the only thing besides the guest that
    /// puts an alert away.
    private func tap(_ alert: UIAlertController, _ named: String? = nil) async -> Bool {
        let wanted = named.map { [$0] } ?? ["OK", "Cancel"]
        guard let action = alert.actions.first(where: { wanted.contains($0.title ?? "") }),
              let title = action.title,
              await eventually(seconds: 3, { control(labelled: title, in: alert.view) != nil }) else { return false }
        var candidate = control(labelled: title, in: alert.view)
        while let view = candidate {
            if view.accessibilityActivate() { return true }
            guard #unavailable(iOS 27.0) else { return false }
            candidate = view.superview
        }
        guard let handler = action.value(forKey: "handler") as AnyObject? else { return false }
        unsafeBitCast(handler, to: (@convention(block) (UIAlertAction) -> Void).self)(action)
        // A real tap takes the alert away too.
        try? await Task.sleep(for: .milliseconds(100))
        if alert.presentingViewController != nil, !alert.isBeingDismissed { alert.dismiss(animated: true) }
        return true
    }

    /// The person answers every alert that comes, and closes a share sheet,
    /// until the model and the screen are both empty. Returns the titles of
    /// the alerts they saw.
    private func answerEverything(_ rig: Rig) async -> [String] {
        var seen: [String] = []
        var quiet = 0
        let deadline = ContinuousClock.now + .seconds(15)
        while ContinuousClock.now < deadline, quiet < 12 {
            if let alert = rig.alert, !alert.isBeingDismissed, !alert.isBeingPresented {
                quiet = 0
                let title = alert.title ?? ""
                if await tap(alert) {
                    seen.append(title)
                    _ = await eventually(seconds: 3) { rig.alert !== alert }
                }
            } else if let share = rig.share, !share.isBeingDismissed, !share.isBeingPresented {
                quiet = 0
                share.completionWithItemsHandler?(nil, false, nil, nil)
                share.dismiss(animated: true)
                _ = await eventually(seconds: 3) { rig.share !== share }
            } else {
                quiet = rig.clean ? quiet + 1 : 0
            }
            try? await Task.sleep(for: .milliseconds(100))
        }
        #expect(
            rig.clean,
            "left standing: alert \(rig.model.alert?.title ?? "-"), legacy \(rig.model.legacyInstallQuestion != nil), heat \(rig.model.askingToTurnOffHeatLimit), stop \(rig.model.confirmingStop), share \(rig.model.shareSheetUp), presented \(rig.presented.count)")
        return seen
    }

    /// The sheet on top, once it has stopped moving.
    private func settled(_ rig: Rig) async -> UIViewController? {
        let up = await eventually {
            rig.sheet.map { !$0.isBeingPresented && $0.view.window != nil } ?? false
        }
        guard up else { return nil }
        try? await Task.sleep(for: .milliseconds(600))
        return rig.sheet
    }

    /// Settings is shut, the guest has the keys, and Settings opens when asked:
    /// UIKit did not leave a sheet taken for presented.
    private func expectSettingsStillWorks(_ rig: Rig) async {
        #expect(!rig.model.sessionSettingsOpen && rig.model.guestHasKeys)
        rig.model.sessionSettingsOpen = true
        #expect(await eventually { rig.sheetIsUp }, "Settings does not open again")
    }

    private func raiseNotice(_ rig: Rig) {
        rig.model.alert = AppAlert(title: Self.notice, message: "Something happened.")
    }

    // MARK: Settings and the screens' alert

    @Test(arguments: [false, true])
    func anAlertInTheSameTurnAsSettingsIsShownAndSettingsOpensLater(settingsFirst: Bool) async throws {
        try await onScreen { rig in
            if settingsFirst { rig.model.sessionSettingsOpen = true }
            raiseNotice(rig)
            if !settingsFirst { rig.model.sessionSettingsOpen = true }
            #expect(await answerEverything(rig) == [Self.notice])
            await expectSettingsStillWorks(rig)
        }
    }

    @Test func settingsAskedWhileAnAlertComesUpOpensLater() async throws {
        try await onScreen { rig in
            raiseNotice(rig)
            try await Task.sleep(for: .milliseconds(50))
            rig.model.sessionSettingsOpen = true
            #expect(await answerEverything(rig) == [Self.notice])
            await expectSettingsStillWorks(rig)
        }
    }

    @Test(arguments: [0, 200])
    func anAlertRaisedWhileSettingsOpensIsShown(afterMilliseconds: Int) async throws {
        try await onScreen { rig in
            rig.model.sessionSettingsOpen = true
            #expect(await eventually { rig.root.presentedViewController?.isBeingPresented == true })
            try await Task.sleep(for: .milliseconds(afterMilliseconds))
            raiseNotice(rig)
            #expect(await answerEverything(rig) == [Self.notice])
            await expectSettingsStillWorks(rig)
        }
    }

    // MARK: A run that ends or restarts

    /// The run's screen takes Settings with it and SwiftUI writes nothing back to its flag, so the model puts the flag
    /// back: Settings opens in the next run.
    @Test(arguments: [false, true])
    func settingsOpenAsTheRunEndsOrRestartsOpensInTheNext(restarting: Bool) async throws {
        try await onScreen { rig in
            rig.model.sessionSettingsOpen = true
            #expect(await settled(rig) != nil, "Settings did not open")
            if restarting {
                rig.model.restart()
            } else {
                rig.model.runEnded(RunEnd(result: 0), uptimeSeconds: 10)
            }
            #expect(!rig.model.sessionSettingsOpen)
            #expect(await eventually { rig.shown.isEmpty }, "Settings stayed up")
            rig.model.phase = .running(.normal)
            try await Task.sleep(for: .milliseconds(700))
            await expectSettingsStillWorks(rig)
        }
    }

    // MARK: Home's and the feedback sheets

    @Test(arguments: [false, true])
    func anAlertInTheSameTurnAsAHomeSheetIsShownAndTheSheetOpensLater(sheetFirst: Bool) async throws {
        try await onScreen(.home) { rig in
            if sheetFirst { rig.model.sheet = .info }
            raiseNotice(rig)
            if !sheetFirst { rig.model.sheet = .info }
            #expect(await answerEverything(rig) == [Self.notice])
            #expect(rig.model.sheet == nil)
            rig.model.sheet = .info
            #expect(await eventually { rig.sheetIsUp }, "the sheet does not open again")
        }
    }

    #if FEEDBACK_MAIL
    @Test(arguments: [false, true], [false, true])
    func anAlertInTheSameTurnAsSendFeedbackIsShownAndTheSheetOpensLater(fromBoot: Bool, sheetFirst: Bool) async throws {
        try await onScreen(fromBoot ? .booting(.normal) : .home) { rig in
            let flag: ReferenceWritableKeyPath<AppModel, Bool> = fromBoot ? \.feedbackFromBoot : \.feedbackSheetOpen
            if sheetFirst { rig.model[keyPath: flag] = true }
            raiseNotice(rig)
            if !sheetFirst { rig.model[keyPath: flag] = true }
            if sheetFirst {
                // The sheet came first: it stays, and the alert follows it.
                #expect(await settled(rig) != nil, "no sheet")
                #expect(rig.alert == nil)
                #expect(await closeFeedback(rig))
            }
            #expect(await answerEverything(rig) == [Self.notice])
            #expect(!rig.model[keyPath: flag])
            rig.model[keyPath: flag] = true
            #expect(await eventually { rig.sheetIsUp }, "the sheet does not open again")
        }
    }

    enum Place: CaseIterable { case home, settings, boot }

    /// The sheet's close button, tapped: the bar button's own action.
    private func closeFeedback(_ rig: Rig) async -> Bool {
        guard let sheet = await settled(rig) else { return false }
        var button: UIBarButtonItem?
        _ = await eventually(seconds: 3) {
            button = ToolbarProbe.barItems(under: sheet).first { $0.title == "Cancel" }
            return button != nil
        }
        guard let button, let action = button.action else { return false }
        return UIApplication.shared.sendAction(action, to: button.target, from: button, for: nil)
    }

    /// A root alert waits for the sheet and for what the sheet puts over itself,
    /// and the draft stays until the person lets it go.
    @Test(arguments: Place.allCases)
    func anAlertWaitsForASendFeedbackDraft(from place: Place) async throws {
        try await onScreen(place == .boot ? .booting(.normal) : place == .home ? .home : .running(.normal)) { rig in
            var draft: SendFeedbackModel?
            rig.model.feedbackServices.canSendMail = { true }
            rig.model.feedbackServices.previewPrepare = { draft = $0 }
            if place == .settings {
                rig.model.sessionSettingsOpen = true
                #expect(await settled(rig) != nil, "no Settings")
            }
            let flag: ReferenceWritableKeyPath<AppModel, Bool> = place == .boot ? \.feedbackFromBoot : \.feedbackSheetOpen
            rig.model[keyPath: flag] = true
            #expect(await eventually { draft != nil })
            let sheet = try #require(await settled(rig), "no feedback sheet")
            let model = try #require(draft)
            model.form.problem = "The game stops"
            raiseNotice(rig)
            try await Task.sleep(for: .milliseconds(1500))
            #expect(rig.sheet === sheet && rig.alert == nil, "the alert did not wait")
            #expect(rig.model[keyPath: flag] && !model.closed && model.form.problem == "The game stops")
            #expect(rig.model.alert?.title == Self.notice)
            // Cancel asks about the draft, with the alert still behind both.
            #expect(await closeFeedback(rig))
            #expect(await eventually { rig.alert != nil && rig.alert?.isBeingPresented == false })
            let question = try #require(rig.alert)
            #expect(question.title != Self.notice)
            try await Task.sleep(for: .milliseconds(1000))
            #expect(rig.alert === question, "the question about the draft was taken away")
            #expect(await tap(question, "Keep editing"))
            try await Task.sleep(for: .milliseconds(1500))
            #expect(rig.sheet === sheet && rig.alert == nil && model.form.problem == "The game stops")
            // Discarded: the alert follows.
            #expect(await closeFeedback(rig))
            #expect(await eventually { rig.alert != nil && rig.alert?.isBeingPresented == false })
            #expect(await tap(try #require(rig.alert), "Discard"))
            #expect(await answerEverything(rig) == [Self.notice])
            #expect(!rig.model[keyPath: flag] && model.closed)
            if place == .settings { await expectSettingsStillWorks(rig) }
        }
    }

    /// Stop is asked as the boot screen's feedback sheet goes, or while it is
    /// still coming, when UIKit refuses the question. It is shown all the same,
    /// Send feedback opens again afterwards, and the question goes with the boot.
    @Test(arguments: [false, true], [false, true])
    func theStopQuestionAskedWhileTheFeedbackSheetMovesIsShown(coming: Bool, bootEnds: Bool) async throws {
        try await onScreen(.booting(.normal)) { rig in
            try await showSlowStart(rig)
            rig.model.feedbackServices.canSendMail = { true }
            rig.model.feedbackFromBoot = true
            if coming {
                #expect(await eventually { rig.root.presentedViewController?.isBeingPresented == true })
            } else {
                #expect(await closeFeedback(rig))
                try await Task.sleep(for: .milliseconds(100))
                #expect(rig.root.presentedViewController?.isBeingDismissed == true, "the sheet is not on its way out")
            }
            rig.model.askToStop()
            #expect(await eventually { rig.alert?.title == Self.stopTitle }, "the question does not come")
            if bootEnds {
                rig.model.phase = .running(.normal)
                #expect(await eventually { rig.alert == nil && !rig.model.confirmingStop }, "the question stays")
                await expectSettingsStillWorks(rig)
            } else {
                #expect(await answerEverything(rig) == [Self.stopTitle])
                rig.model.feedbackFromBoot = true
                #expect(await eventually { rig.sheetIsUp }, "Send feedback does not open again")
            }
        }
    }
    #endif

    // MARK: Sheets that have settled, and one alert after another

    @Test(arguments: [false, true])
    func anAlertOverASettledSheetClosesItAndIsShown(homes: Bool) async throws {
        try await onScreen(homes ? .home : .running(.normal)) { rig in
            if homes { rig.model.sheet = .info } else { rig.model.sessionSettingsOpen = true }
            #expect(await settled(rig) != nil, "no sheet")
            raiseNotice(rig)
            #expect(await answerEverything(rig) == [Self.notice])
            if homes {
                rig.model.sheet = .info
                #expect(await eventually { rig.sheetIsUp }, "the sheet does not open again")
            } else {
                await expectSettingsStillWorks(rig)
            }
        }
    }

    @Test func theHeatQuestionOverASettledSettingsIsAsked() async throws {
        try await onScreen { rig in
            try await showHeatNotice(rig)
            rig.model.sessionSettingsOpen = true
            #expect(await settled(rig) != nil, "no Settings")
            rig.model.askToTurnOffHeatLimit()
            #expect(await answerEverything(rig) == [HeatLimitAlert.title])
            await expectSettingsStillWorks(rig)
        }
    }

    /// The second keeps its turn, whether it comes while the first is up or in
    /// the same turn; the same words come once.
    @Test(arguments: [false, true])
    func aSecondAlertFollowsTheFirst(sameTurn: Bool) async throws {
        try await onScreen { rig in
            raiseNotice(rig)
            if !sameTurn { #expect(await eventually { rig.alert?.title == Self.notice }) }
            rig.model.alert = AppAlert(title: "Second", message: "Something else happened.")
            raiseNotice(rig)
            try await Task.sleep(for: .milliseconds(1200))
            #expect(rig.alert?.title == Self.notice)
            #expect(await answerEverything(rig) == [Self.notice, "Second"])
        }
    }

    /// The legacy install question and an alert in one turn: neither is lost,
    /// whichever UIKit lets on first.
    @Test(arguments: [false, true])
    func theLegacyQuestionAndAnAlertInOneTurnAreBothAnswered(alertFirst: Bool) async throws {
        try await onScreen { rig in
            if alertFirst { raiseNotice(rig) }
            rig.model.legacyInstallQuestion = LegacyInstallQuestion(target: LegacyTarget(appLevel: 7, requiredLevel: 24))
            if !alertFirst { raiseNotice(rig) }
            #expect(Set(await answerEverything(rig)) == [Self.notice, LegacyInstallWords.title])
        }
    }

    /// An alert that meets the side keys' tip shows once: it is not withdrawn
    /// while the tip is still on its way out.
    @Test func anAlertOverTheSideKeysTipShowsOnce() async throws {
        try await onScreen { rig in
            // Only keys on an edge have the tip: a folding iPhone's cover holds them in a column and its standing
            // deck in a row (`FoldSessionOverlay`).
            let noEdge = { rig.model.sessionPlan.map { $0.keys != .edge } == true }
            #expect(await eventually { rig.presented.last?.modalPresentationStyle == .popover || noEdge() }, "no tip")
            if noEdge() { return }
            try await Task.sleep(for: .milliseconds(700))
            raiseNotice(rig)
            var seen = Set<ObjectIdentifier>()
            var went = false
            let deadline = ContinuousClock.now + .seconds(3)
            while ContinuousClock.now < deadline {
                if let alert = rig.alert {
                    seen.insert(ObjectIdentifier(alert))
                    went = went || alert.isBeingDismissed
                }
                try await Task.sleep(for: .milliseconds(20))
            }
            #expect(seen.count == 1 && !went, "the alert showed \(seen.count) times, went \(went)")
            #expect(await answerEverything(rig) == [Self.notice])
        }
    }

    /// Home's own alerts are outside the rule. One asked for in the same turn
    /// as the screens' alert costs neither of the two.
    @Test(arguments: [false, true])
    func theScreensAlertAndHomesOwnInOneTurnAreBothShown(homesFirst: Bool) async throws {
        try await onScreen(.home) { rig in
            if homesFirst { rig.model.startBlocked = true }
            raiseNotice(rig)
            if !homesFirst { rig.model.startBlocked = true }
            #expect(Set(await answerEverything(rig)) == [Self.notice, StartSpaceWords.title])
            #expect(!rig.model.startBlocked)
        }
    }

    /// While Andarium is not active nothing is offered again; it is once it is.
    @Test func nothingIsOfferedAgainWhileTheApplicationIsNotActive() async throws {
        try await onScreen { rig in
            let center = NotificationCenter.default
            center.post(name: UIApplication.willResignActiveNotification, object: UIApplication.shared)
            defer { center.post(name: UIApplication.didBecomeActiveNotification, object: UIApplication.shared) }
            // UIKit refuses the alert while Settings opens.
            rig.model.sessionSettingsOpen = true
            #expect(await eventually { rig.root.presentedViewController?.isBeingPresented == true })
            raiseNotice(rig)
            try await Task.sleep(for: .seconds(3))
            #expect(rig.alert == nil, "offered while not active")
            center.post(name: UIApplication.didBecomeActiveNotification, object: UIApplication.shared)
            #expect(await answerEverything(rig) == [Self.notice])
        }
    }

    /// Import's Files picker is one of the sheets the rule covers.
    @Test func theFileBrowsersPickerIsNotAskedForWhileAnAlertStands() async throws {
        try await onScreen { rig in
            let browser = FileBrowserModel(backend: FileBrowserModelTests.ScriptedBackend(), center: NotificationCenter())
            rig.model.fileBrowser = browser
            browser.picking = true
            #expect(browser.picking)
            raiseNotice(rig)
            #expect(!browser.picking, "the alert left the picker asked for")
            browser.picking = true
            #expect(!browser.picking, "the picker was asked for under the alert")
            #expect(await answerEverything(rig) == [Self.notice])
            browser.picking = true
            #expect(browser.picking)
            browser.picking = false
        }
    }

    // MARK: The questions

    @Test(arguments: [false, true])
    func theLegacyQuestionInTheSameTurnAsSettingsIsAskedAndSettingsOpensLater(settingsFirst: Bool) async throws {
        try await onScreen { rig in
            if settingsFirst { rig.model.sessionSettingsOpen = true }
            rig.model.legacyInstallQuestion = LegacyInstallQuestion(target: LegacyTarget(appLevel: 7, requiredLevel: 24))
            if !settingsFirst { rig.model.sessionSettingsOpen = true }
            #expect(await answerEverything(rig) == [LegacyInstallWords.title])
            await expectSettingsStillWorks(rig)
        }
    }

    private func showHeatNotice(_ rig: Rig) async throws {
        rig.model.previewThermalNotice()
        try await Task.sleep(for: .milliseconds(600))
    }

    @Test(arguments: [false, true])
    func theHeatQuestionInTheSameTurnAsSettingsIsAskedAndSettingsOpensLater(settingsFirst: Bool) async throws {
        try await onScreen { rig in
            try await showHeatNotice(rig)
            if settingsFirst { rig.model.sessionSettingsOpen = true }
            rig.model.askToTurnOffHeatLimit()
            if !settingsFirst { rig.model.sessionSettingsOpen = true }
            #expect(await answerEverything(rig) == [HeatLimitAlert.title])
            await expectSettingsStillWorks(rig)
        }
    }

    @Test func anAlertRaisedOverTheHeatQuestionIsShownAfterIt() async throws {
        try await onScreen { rig in
            try await showHeatNotice(rig)
            rig.model.askToTurnOffHeatLimit()
            #expect(await eventually { rig.alert?.title == HeatLimitAlert.title })
            raiseNotice(rig)
            try await Task.sleep(for: .seconds(1))
            #expect(rig.alert?.title == HeatLimitAlert.title, "the question was taken away")
            #expect(await answerEverything(rig) == [HeatLimitAlert.title, Self.notice])
        }
    }

    private func showSlowStart(_ rig: Rig) async throws {
        rig.model.clock = { 1_600 }
        rig.model.slowStart.begin(at: 1_000)
        _ = rig.model.updateSlowStart()
        try await Task.sleep(for: .milliseconds(700))
    }

    #if FEEDBACK_MAIL
    /// Stop and Send feedback sit side by side on the slow start's notice.
    @Test(arguments: [false, true])
    func theStopQuestionInTheSameTurnAsSendFeedbackIsAskedAndTheSheetOpensLater(sheetFirst: Bool) async throws {
        try await onScreen(.booting(.normal)) { rig in
            try await showSlowStart(rig)
            if sheetFirst { rig.model.feedbackFromBoot = true }
            rig.model.askToStop()
            if !sheetFirst { rig.model.feedbackFromBoot = true }
            #expect(await answerEverything(rig) == [Self.stopTitle])
            #expect(!rig.model.feedbackFromBoot)
            rig.model.feedbackFromBoot = true
            #expect(await eventually { rig.sheetIsUp }, "the sheet does not open again")
        }
    }
    #endif

    // MARK: The bug report's share sheet

    /// A report the stub driver finishes at once, which the app then shares as
    /// it does any report; `finishing` runs as the driver hands it over.
    private func finishReport(_ rig: Rig, _ finishing: @escaping @MainActor () -> Void = {}) throws -> URL {
        let file = FileManager.default.temporaryDirectory.appending(path: "report-\(UUID().uuidString).zip")
        try Data("report".utf8).write(to: file)
        let driver = try #require(rig.model.driver as? StubDriver)
        driver.bugReport = { _ in
            await finishing()
            return file
        }
        rig.model.createBugReport()
        return file
    }

    @Test(arguments: [false, true])
    func theShareSheetInTheSameTurnAsSettingsLeavesSettingsWorking(settingsFirst: Bool) async throws {
        try await onScreen { rig in
            if settingsFirst {
                _ = try finishReport(rig) { rig.model.sessionSettingsOpen = true }
            } else {
                let present = rig.model.presentShare
                rig.model.presentShare = { file, finished in
                    rig.model.sessionSettingsOpen = true
                    return present(file, finished)
                }
                _ = try finishReport(rig)
            }
            #expect(await eventually { rig.share != nil }, "no share sheet")
            #expect(await answerEverything(rig) == [])
            await expectSettingsStillWorks(rig)
        }
    }

    @Test(arguments: [false, true])
    func anAlertInTheSameTurnAsTheShareSheetIsShown(alertFirst: Bool) async throws {
        try await onScreen { rig in
            let present = rig.model.presentShare
            rig.model.presentShare = { file, finished in
                let shown = present(file, finished)
                if !alertFirst { raiseNotice(rig) }
                return shown
            }
            _ = try finishReport(rig) { if alertFirst { raiseNotice(rig) } }
            #expect(await eventually { rig.share != nil }, "no share sheet")
            // The alert waits for the share sheet; it does not take it away.
            try await Task.sleep(for: .milliseconds(1500))
            #expect(rig.share != nil, "no share sheet")
            #expect(await answerEverything(rig) == [Self.notice])
            #expect(rig.model.guestHasKeys)
        }
    }

    @Test(arguments: [false, true])
    func anAlertWaitsForAnOpenShareSheetAndTheReportStays(overSettings: Bool) async throws {
        try await onScreen { rig in
            if overSettings {
                rig.model.sessionSettingsOpen = true
                #expect(await settled(rig) != nil, "no Settings")
            }
            let file = try finishReport(rig)
            #expect(await eventually { rig.share != nil && rig.share?.isBeingPresented == false }, "no share sheet")
            let share = try #require(rig.share)
            raiseNotice(rig)
            try await Task.sleep(for: .milliseconds(1500))
            #expect(rig.share === share && !share.isBeingDismissed, "the alert took the share sheet away")
            #expect(FileManager.default.fileExists(atPath: file.path), "the report is gone")
            #expect(rig.model.sessionSettingsOpen == overSettings)
            #expect(await answerEverything(rig) == [Self.notice])
            #expect(!FileManager.default.fileExists(atPath: file.path))
            await expectSettingsStillWorks(rig)
        }
    }

    /// A report that finishes while an alert is up: the share sheet comes over
    /// it, and the alert is still there once it closes.
    @Test func aShareSheetThatComesOverAnAlertLeavesIt() async throws {
        try await onScreen { rig in
            raiseNotice(rig)
            #expect(await eventually { rig.alert != nil && rig.alert?.isBeingPresented == false })
            _ = try finishReport(rig)
            #expect(await eventually { rig.share != nil && rig.share?.isBeingPresented == false }, "no share sheet")
            let share = try #require(rig.share)
            try await Task.sleep(for: .milliseconds(1500))
            #expect(rig.share === share && !share.isBeingDismissed, "the share sheet was taken away")
            #expect(await answerEverything(rig) == [Self.notice])
        }
    }
}

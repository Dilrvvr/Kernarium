// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// An alert of the screens that comes while the Profiles sheet is asking
/// something of its own: a name, whether to delete a profile, the words after a
/// choice or after a failure. The alert takes the sheets' place in its turn, and
/// Home's copy of the dialogs is not to ask for the same flag in that turn, where
/// UIKit would refuse one of the two (`RefusedPresentationTests`): the alert
/// is shown, and what the sheet asked comes back once it is answered, never
/// a flag set with nothing on screen. A question asked while a restore runs
/// goes with the sheet that the finished restore closes.
/// SwiftUI publishes its accessibility elements only while application
/// accessibility is on (the Simulator preference
/// `ApplicationAccessibilityEnabled`); a run without it finds none and fails.
@Suite(.serialized)
@MainActor
final class ProfilesPresentationTests {
    // The model of a test adopts the process's App Intent hub, which the suites
    // of Add to Home Screen replace: these take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private static let notice = "Notice"

    enum Question: String, CaseIterable, CustomTestStringConvertible {
        case name, delete, choice, failure
        var testDescription: String { rawValue }
    }

    private static let failureTitle = "The profile could not be deleted"

    /// What the window presents, from the root up.
    private func presented(_ root: UIViewController) -> [UIViewController] {
        Array(sequence(first: root, next: \.presentedViewController).dropFirst())
    }

    private func alert(_ root: UIViewController) -> UIAlertController? {
        presented(root).last as? UIAlertController
    }

    private func eventually(seconds: Double = 10, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    /// Whether the question is up on the screen: an alert of its title on top,
    /// or the name sheet.
    private func isShown(_ question: Question, over root: UIViewController, switcher: VirtualMachineSwitcher) -> Bool {
        let top = presented(root).last
        switch question {
        case .name:
            guard let top, !(top is UIAlertController), !top.isBeingDismissed else { return false }
            return ScreenTree.labels(in: top.view).contains(VirtualMachineWords.tooLong)
        case .delete:
            return alert(root)?.title == String(localized: "Delete \u{201C}Travel\u{201D}?")
        case .choice:
            return alert(root)?.title == String(localized: "Close and reopen Andarium")
        case .failure:
            return alert(root)?.title == Self.failureTitle
        }
    }

    /// Whether the model still holds what the question asked.
    private func isSet(_ question: Question, _ switcher: VirtualMachineSwitcher) -> Bool {
        switch question {
        case .name: switcher.creating
        case .delete: switcher.pendingDelete != nil
        case .choice: switcher.choiceAlert != nil
        case .failure: switcher.failure != nil
        }
    }

    private func control(labelled label: String, in view: UIView) -> UIView? {
        if view.accessibilityLabel == label, view.isAccessibilityElement || view is UIControl { return view }
        for sub in view.subviews { if let found = control(labelled: label, in: sub) { return found } }
        return nil
    }

    /// The person's tap on the button `named` of `alert`.
    private func tap(_ alert: UIAlertController, _ named: String) async -> Bool {
        guard let action = alert.actions.first(where: { $0.title == named }),
              await eventually(seconds: 3, { control(labelled: named, in: alert.view) != nil }) else { return false }
        var candidate = control(labelled: named, in: alert.view)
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

    /// The question the person starts in the sheet, and the wait for it to show.
    private func ask(
        _ question: Question, in home: ProfilesTestHome, over controller: UIViewController
    ) async throws {
        let switcher = home.machines
        switch question {
        case .name: switcher.beginCreate()
        case .delete: switcher.requestDelete(try #require(home.made["Travel"]))
        case .choice: switcher.choose(home.id("Games"))
        case .failure: switcher.failure = .init(title: Self.failureTitle, message: "")
        }
        #expect(await eventually { isShown(question, over: controller, switcher: switcher) },
            "\(question) is not shown over the sheet: \(presented(controller))")
    }

    /// A restore under way when the person asks something of the sheet: the
    /// finished restore closes the sheet (`SnapshotsModel.finishRestore`, which
    /// sets `sheet` to nil as done here), with no alert, and the question goes
    /// with it. It is not left set with nothing on screen, to turn up the
    /// next time the sheet opens.
    @Test(arguments: [Question.name, .delete, .choice])
    func aQuestionAskedWhileARestoreRunsEndsWithTheSheetTheFinishedRestoreCloses(_ question: Question) async throws {
        let home = try ProfilesTestHome(["Games", "Travel"])
        defer { home.remove() }
        let model = home.model
        let switcher = home.machines
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        defer { controller.dismiss(animated: false) }

        model.sheet = .profiles
        #expect(await eventually { presented(controller).count == 1 && !(presented(controller)[0].isBeingPresented) },
            "no Profiles sheet: \(presented(controller))")
        try await Task.sleep(for: .milliseconds(600))
        try await ask(question, in: home, over: controller)
        try await Task.sleep(for: .milliseconds(600))

        // The restore ends and closes the sheet; no alert is up.
        #expect(!model.refusesSheets)
        model.sheet = nil
        #expect(await eventually { presented(controller).isEmpty }, "still up: \(presented(controller))")
        #expect(await eventually { !isSet(question, switcher) }, "\(question) is set with nothing to show it")
        // Nothing comes back: not on Home, not when the sheet opens again.
        try await Task.sleep(for: .milliseconds(1000))
        #expect(!isSet(question, switcher) && presented(controller).isEmpty, "\(question) came back: \(presented(controller))")
        model.sheet = .profiles
        #expect(await eventually { presented(controller).count == 1 && !(presented(controller)[0].isBeingPresented) },
            "no Profiles sheet: \(presented(controller))")
        try await Task.sleep(for: .milliseconds(1000))
        #expect(presented(controller).count == 1, "the sheet opened with a question: \(presented(controller))")
    }

    @Test(arguments: Question.allCases)
    func aRootAlertOverAQuestionOfTheSheetIsShownAndTheQuestionComesBackAfterIt(_ question: Question) async throws {
        let home = try ProfilesTestHome(["Games", "Travel"])
        defer { home.remove() }
        let model = home.model
        let switcher = home.machines
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        defer {
            model.alert = nil
            controller.dismiss(animated: false)
        }

        // The sheet is up, and the question over it.
        model.sheet = .profiles
        #expect(await eventually { presented(controller).count == 1 && !(presented(controller)[0].isBeingPresented) },
            "no Profiles sheet: \(presented(controller))")
        try await Task.sleep(for: .milliseconds(600))
        try await ask(question, in: home, over: controller)
        try await Task.sleep(for: .milliseconds(600))

        // The alert takes the sheet's place, and is the one shown.
        model.alert = AppAlert(title: Self.notice, message: "Something happened.")
        #expect(await eventually { alert(controller)?.title == Self.notice && !(alert(controller)?.isBeingPresented ?? true) },
            "the alert is not shown: \(presented(controller)), over \(model.sheet.map { "\($0)" } ?? "no sheet")")
        #expect(model.sheet == nil)

        // Answered, what the sheet asked is on screen again.
        let notice = try #require(alert(controller))
        #expect(await tap(notice, "OK"))
        #expect(await eventually { model.alert == nil })
        #expect(await eventually(seconds: 10) { isShown(question, over: controller, switcher: switcher) },
            "\(question) does not come back: \(presented(controller)), set: \(isSet(question, switcher))")
        // Whatever is up goes the way a person sends it.
        try await Task.sleep(for: .milliseconds(600))
        switch question {
        case .name:
            switcher.cancelCreate()
        case .delete, .choice, .failure:
            if let up = alert(controller) { _ = await tap(up, question == .delete ? "Cancel" : "OK") }
        }
        #expect(await eventually { !isSet(question, switcher) })
        #expect(await eventually { presented(controller).isEmpty }, "left up: \(presented(controller))")
    }
}

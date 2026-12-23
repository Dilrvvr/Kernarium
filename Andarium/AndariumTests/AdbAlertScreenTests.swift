// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// The alert that ADB over network turned on, on screen: where its button
/// leads, and that it does not outlive what it says.
@Suite(.serialized)
@MainActor
struct AdbAlertScreenTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    private struct Rig {
        let model: AppModel
        let lease: HostWindow.Lease
        let root: UIViewController

        @MainActor var presented: [UIViewController] {
            Array(sequence(first: root, next: \.presentedViewController).dropFirst())
        }
        /// The alert, wherever it stands: the side keys' tip may be above it.
        @MainActor var alert: UIAlertController? { presented.compactMap { $0 as? UIAlertController }.last }
        /// The sheet on top, an alert or the side keys' tip aside.
        @MainActor var sheet: UIViewController? {
            presented.last {
                $0.modalPresentationStyle != .popover && !($0 is UIAlertController) && !$0.isBeingDismissed
            }
        }
    }

    /// The session's screen as Android comes up with Start with Android set,
    /// with Settings open at the end of the boot when `settingsOpen`.
    private func onScreen(settingsOpen: Bool = false, _ body: (Rig) async throws -> Void) async throws {
        var guest = Guest.fresh(on: host)
        guest.keepAdbOverNetwork = true
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        let driver = StubDriver(plan: .normal)
        driver.debugging = true
        model.driver = driver
        model.adbKeepStep = .milliseconds(20)
        model.refreshPlan()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        model.start(.normal)
        try await Task.sleep(for: .milliseconds(500))
        model.sessionSettingsOpen = settingsOpen
        model.finishBoot(.normal)
        try await body(Rig(model: model, lease: lease, root: controller))
        model.alert = nil
        model.sessionSettingsOpen = false
        controller.dismiss(animated: false)
        try await Task.sleep(for: .milliseconds(500))
    }

    private func eventually(seconds: Double = 10, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    /// The alert, once it has stood on screen for a second. The test bundle
    /// shows the side keys' tip, which is offered beside it, and the screens'
    /// alert is offered again when it is not up.
    private func shownAlert(_ rig: Rig) async throws -> UIAlertController {
        var held: (alert: UIAlertController, since: ContinuousClock.Instant)?
        let stood = await eventually(seconds: 20) {
            guard let alert = rig.alert, alert.title == AdbStartupWords.title, !alert.isBeingPresented,
                !alert.isBeingDismissed
            else {
                held = nil
                return false
            }
            if held?.alert !== alert { held = (alert, .now) }
            return held.map { ContinuousClock.now - $0.since >= .seconds(1) } ?? false
        }
        #expect(stood, "no alert that stays: \(rig.presented)")
        return try #require(rig.alert, "\(rig.presented)")
    }

    /// The person's tap on the alert's button.
    private func tapOpenSettings(_ alert: UIAlertController) throws {
        let button = try #require(ScreenTree.control(labelled: AdbStartupWords.openSettings, in: alert.view))
        #expect(ScreenTree.activate(button, over: alert))
    }

    /// Whether Settings stands on screen with both switches of ADB over network
    /// in view. An iPad's half-height sheet ends at the commands under them.
    private func adbSwitchesShow(_ rig: Rig) -> Bool {
        guard let sheet = rig.sheet, !sheet.isBeingPresented, sheet.view.window != nil else { return false }
        let visible = sheet.view.convert(sheet.view.bounds, to: nil).intersection(rig.lease.window.bounds)
        let nodes = ScreenTree.distinctNodes(in: sheet.view)
        return ["ADB over network", "Start with Android"].allSatisfy { label in
            nodes.contains { node in
                let frame = node.accessibilityFrame
                return node.accessibilityLabel == label && frame.height > 0 && frame.minY >= visible.minY
                    && frame.maxY <= visible.maxY
            }
        }
    }

    @Test func theAlertsButtonShowsBothAdbSwitchesOfSettings() async throws {
        try await onScreen { rig in
            try tapOpenSettings(try await shownAlert(rig))
            #expect(await eventually { adbSwitchesShow(rig) }, "the two switches are not in view")
        }
    }

    /// The port closes with the alert unanswered, here by a restart: the alert
    /// leaves the screen, and the next run's own alert opens Settings. With
    /// Settings open at the end of the boot the alert is offered again, and
    /// SwiftUI does not take down such an alert by itself.
    @Test(arguments: [false, true])
    func theAlertGoesWithThePortAndTheNextRunsAlertOpensSettings(settingsOpen: Bool) async throws {
        try await onScreen(settingsOpen: settingsOpen) { rig in
            _ = try await shownAlert(rig)
            rig.model.restart()
            #expect(await eventually { rig.alert == nil }, "the alert stays on screen: \(rig.presented)")
            rig.model.finishBoot(.normal)
            try tapOpenSettings(try await shownAlert(rig))
            #expect(await eventually { adbSwitchesShow(rig) }, "Settings did not open in the next run")
        }
    }
}

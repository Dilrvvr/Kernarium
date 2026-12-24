// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import GuestHostCore
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// The notice over the running guest that iOS keeps a controller's Guide button,
/// drawn in a window as the session draws it, over a stand-in for iOS's setting
/// (the Simulator has no controller). It needs application accessibility on, as
/// `CameraOffNoticeBannerTests` says.
@MainActor
struct GuideButtonNoticeScreenTests {
    private final class StandIn: GamepadGuideButtonSettings {
        var owner = GamepadGuideButtonOwner.system
        var changed: (@MainActor () -> Void)?
        private(set) var opened = 0
        func openSettings() { opened += 1 }
    }

    private let kind = GamepadControllerKind(name: "DualSense Wireless Controller", category: "DualSense")
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    /// A running guest with a controller connected, whose button iOS keeps.
    private func model(_ settings: StandIn, suite: String) -> AppModel {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18",
            architecture: "arm64, 4 KiB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
            createRequirementBytes: 1)
        model.phase = .running(.normal)
        let notice = GamepadGuideButtonNotice(settings: settings, defaults: UserDefaults(suiteName: suite)!)
        notice.controllersChanged([kind])
        model.guideButtonNotice = notice
        return model
    }

    private struct Parts {
        var title: NSObject
        var detail: NSObject
        var settings: NSObject
        var dismiss: NSObject
    }

    private func parts(in controller: UIViewController) async -> Parts? {
        await ScreenTree.eventually {
            controller.view.layoutIfNeeded()
            let title = ScreenTree.first(in: controller.view) {
                $0.accessibilityLabel == GamepadGuideButtonWords.title
            }
            let detail = ScreenTree.first(in: controller.view) {
                $0.accessibilityLabel == GamepadGuideButtonWords.detail(guest: "Android")
            }
            let settings = ScreenTree.button(labelled: LocationNoticeWords.openSettings, in: controller.view)
            let dismiss = ScreenTree.button(labelled: GraphicsNotice.dismissLabel, in: controller.view)
            guard let title, let detail, let settings, let dismiss else { return nil }
            return Parts(title: title, detail: detail, settings: settings, dismiss: dismiss)
        }
    }

    private func hosted(_ model: AppModel, width: CGFloat, in lease: HostWindow.Lease) -> UIViewController {
        let controller = UIHostingController(
            rootView: SessionNoticesOverlay().environment(model).dynamicTypeSize(.large).frame(width: width))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        return controller
    }

    private func gone(from controller: UIViewController) async -> Bool {
        await ScreenTree.eventuallyTrue {
            controller.view.layoutIfNeeded()
            let title = ScreenTree.first(in: controller.view) {
                $0.accessibilityLabel == GamepadGuideButtonWords.title
            }
            return title == nil
        }
    }

    /// iOS's own manager can be made and read in the application, with no
    /// controller too (iOS then answers from the person's setting), and no
    /// notice follows without one.
    @available(iOS 27.0, *)
    @Test func iOSsOwnSettingCanBeReadAndShowsNothingWithoutAController() {
        let suite = "GuideButtonNoticeScreenTests.\(UUID().uuidString)"
        defer { UserDefaults(suiteName: suite)!.removePersistentDomain(forName: suite) }
        let settings = SystemGuideButtonSettings()
        _ = settings.owner
        let notice = GamepadGuideButtonNotice(settings: settings, defaults: UserDefaults(suiteName: suite)!)
        notice.controllersChanged([])
        #expect(!notice.isShowing)
    }

    @Test func theNoticeOpensTheSettingAndIsNotShownAgain() async throws {
        let suite = "GuideButtonNoticeScreenTests.\(UUID().uuidString)"
        defer { UserDefaults(suiteName: suite)!.removePersistentDomain(forName: suite) }
        let settings = StandIn()
        let model = model(settings, suite: suite)
        #expect(model.noticesShowing)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = hosted(model, width: 390, in: lease)
        let found = try #require(
            await parts(in: controller), "The notice was not found: is application accessibility on in this Simulator?")
        // On the screen is seen: another notice over the same store has nothing to say.
        let later = GamepadGuideButtonNotice(settings: StandIn(), defaults: UserDefaults(suiteName: suite)!)
        later.controllersChanged([kind])
        #expect(!later.isShowing)
        #expect(found.settings.accessibilityActivate())
        #expect(settings.opened == 1)
        #expect(!model.noticesShowing)
        #expect(await gone(from: controller), "the notice is off the screen")
    }

    @Test func dismissingTheNoticePutsItAway() async throws {
        let suite = "GuideButtonNoticeScreenTests.\(UUID().uuidString)"
        defer { UserDefaults(suiteName: suite)!.removePersistentDomain(forName: suite) }
        let settings = StandIn()
        let model = model(settings, suite: suite)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = hosted(model, width: 320, in: lease)
        let found = try #require(
            await parts(in: controller), "The notice was not found: is application accessibility on in this Simulator?")
        let column = controller.view.convert(controller.view.bounds, to: nil)
            .insetBy(dx: (controller.view.bounds.width - 320) / 2, dy: 0)
        for frame in [found.title, found.detail, found.settings, found.dismiss].map(\.accessibilityFrame) {
            #expect(
                frame.minX >= column.minX - 0.5 && frame.maxX <= column.maxX + 0.5,
                "inside the column \(column): \(frame)")
        }
        #expect(found.dismiss.accessibilityActivate())
        #expect(settings.opened == 0)
        #expect(await gone(from: controller), "the notice is off the screen")
    }
}

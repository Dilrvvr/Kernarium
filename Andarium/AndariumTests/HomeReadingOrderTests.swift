// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The order VoiceOver reads Home in: Start first of Home's own (so right after the title and the bar's button),
/// before the content, with What's New after it. The button stays at the foot of the screen.
@MainActor
struct HomeReadingOrderTests {
    enum Layout: CaseIterable, CustomTestStringConvertible, Sendable {
        case narrow, tall, wide, foldedUpright, foldedTurned

        var testDescription: String {
            switch self {
            case .narrow: "narrow"
            case .tall: "tall"
            case .wide: "wide"
            case .foldedUpright: "folded, upright"
            case .foldedTurned: "folded, turned"
            }
        }

        var size: CGSize {
            switch self {
            case .narrow: CGSize(width: 390, height: 2600)
            case .tall: CGSize(width: 820, height: 2600)
            case .wide: CGSize(width: 1366, height: 1300)
            case .foldedUpright: CGSize(width: 951, height: 635)
            case .foldedTurned: CGSize(width: 669, height: 917)
            }
        }

        var fold: FoldReading? {
            switch self {
            case .narrow, .tall, .wide: nil
            case .foldedUpright: FoldSessionHostingTests.Pose.uprightBook.reading
            case .foldedTurned: FoldSessionHostingTests.Pose.turnedBook.reading
            }
        }
    }

    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    private func model(fold: FoldReading?, ribbon: Bool) -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.driver = StubDriver(plan: .normal)
        model.phase = .home
        model.fold = fold
        model.screenDidChange(nativeScale: 3)
        if ribbon {
            model.whatsNew.launch(
                releases: [
                    WhatsNewRelease(
                        build: 2, version: "1", entries: [WhatsNewEntry(id: "a", title: "A new thing", symbol: "star")])
                ],
                record: WhatsNewRecord(seenBuild: 1), currentBuild: 2, hasGuest: true, offers: { _ in true })
        }
        return model
    }

    /// Home's labels in the order of its accessibility tree, once they have stayed the same four times.
    private func order(of model: AppModel, size: CGSize, direction: LayoutDirection) async throws -> [String] {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let controller = UIHostingController(
            rootView: AnyView(
                HomeView(hints: ScreenHints()).environment(model).environment(\.layoutDirection, direction)))
        container.addChild(controller)
        controller.view.frame = CGRect(origin: .zero, size: size)
        container.view.addSubview(controller.view)
        controller.didMove(toParent: container)
        defer {
            controller.willMove(toParent: nil)
            controller.view.removeFromSuperview()
            controller.removeFromParent()
        }
        var found: [String] = []
        var steady = 0
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline, steady < 4 {
            try await Task.sleep(for: .milliseconds(250))
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            let labels = ScreenTree.distinctNodes(in: controller.view)
                .filter(\.isAccessibilityElement)
                .compactMap(\.accessibilityLabel).filter { !$0.isEmpty }
            steady = !labels.isEmpty && labels == found ? steady + 1 : 0
            found = labels
        }
        return found
    }

    @Test(arguments: Layout.allCases, [false, true])
    func startIsReadBeforeTheContent(_ layout: Layout, ribbon: Bool) async throws {
        for direction in [LayoutDirection.leftToRight, .rightToLeft] {
            let labels = try await order(
                of: model(fold: layout.fold, ribbon: ribbon), size: layout.size, direction: direction)
            let drawn = "\(layout), \(direction): \(labels)"
            // These are Home's own elements; the navigation bar, with the title, is UIKit's and above them.
            let starts = [String(localized: "Start"), String(localized: "Start and set up")]
            #expect(labels.first.map(starts.contains) == true, "\(drawn)")
            // The virtual machine's section follows, before what else the pages hold.
            #expect(labels.dropFirst().first == String(localized: "Virtual machine"), "\(drawn)")
            let erase = try #require(labels.firstIndex { $0.hasPrefix("Erase") }, "\(drawn)")
            if ribbon {
                let news = try #require(labels.firstIndex(of: String(localized: "What\u{2019}s New")), "\(drawn)")
                #expect(news > erase, "\(drawn)")
            }
        }
    }
}

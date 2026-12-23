// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The places where a longer language's words need room of their own on the narrowest iPhone: the buttons of
/// the card that says Android is paused for want of space, Settings' "When hot" row, and the welcome screen
/// under a notice card.
/// SwiftUI publishes its accessibility elements only while application accessibility is on (the Simulator
/// preference `ApplicationAccessibilityEnabled`); a run without it finds none and the tests fail.
@MainActor
struct LongWordLayoutTests {
    private func model(entitlements: MemoryEntitlements = .notApplicable, guest: Bool = true) -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000, memoryEntitlements: entitlements, installation: .standalone)
        let model = AppModel(
            guest: guest ? Guest.fresh(on: host) : nil, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.phase = .home
        return model
    }

    /// `view` in the application's window, in `language`, as wide and tall as an iPhone SE.
    private func hosted(
        _ view: some View, _ model: AppModel, language: String, in lease: HostWindow.Lease
    ) -> UIViewController {
        let controller = UIHostingController(
            rootView: view.environment(model).environment(\.locale, Locale(identifier: language))
                .dynamicTypeSize(.large).frame(width: 375, height: 667))
        lease.window.rootViewController = controller
        return controller
    }

    /// What `look` finds, waiting at most five seconds for SwiftUI to publish it.
    private func eventually<Found>(_ controller: UIViewController, _ look: () -> Found?) async throws -> Found? {
        let deadline = ContinuousClock.now + .seconds(5)
        while ContinuousClock.now < deadline {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            if let found = look() { return found }
            try await Task.sleep(for: .milliseconds(50))
        }
        return look()
    }

    /// The catalog's words for `key` in `language`, as the screen draws them.
    private func words(_ key: String.LocalizationValue, _ language: String) -> String {
        String(localized: LocalizedStringResource(key, locale: Locale(identifier: language), bundle: .main))
    }

    /// The frame of the first element that says `label`.
    private func frame(saying label: String, in controller: UIViewController) async throws -> CGRect? {
        try await eventually(controller) {
            ScreenTree.first(in: controller.view) { $0.accessibilityLabel == label }.map(\.accessibilityFrame)
        }
    }

    @Test(arguments: [("en", true), ("pt-BR", false)])
    func theLowSpaceCardsButtonsShareALineOnlyWhereTheirWordsFit(language: String, oneLine: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let card = LowSpaceOverlay(
            pause: SpacePause(freeBytes: 820 * Limits.bytesPerMiB, stage: .notPaused), resume: {}, shutDown: {},
            checkAgain: {})
        let controller = hosted(card, model(), language: language, in: lease)
        let check = try #require(try await frame(saying: words("Check again", language), in: controller))
        let shutDown = try #require(try await frame(saying: words("Shut down", language), in: controller))
        if oneLine {
            #expect(abs(check.midY - shutDown.midY) < 1, "\(check) \(shutDown)")
        } else {
            #expect(check.maxY <= shutDown.minY, "\(check) \(shutDown)")
        }
    }

    /// The choice stands at the end of the row in English, and under the name where the two cannot share a line.
    @Test func theWhenHotRowGrowsWhereItsNameAndChoiceCannotShareALine() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        var heights: [String: CGFloat] = [:]
        for language in ["en", "pt-BR"] {
            let controller = hosted(List { PerformanceSection() }, model(), language: language, in: lease)
            let row = try #require(try await frame(saying: words("When hot", language), in: controller), "\(language)")
            heights[language] = row.height
        }
        #expect(try #require(heights["pt-BR"]) > (try #require(heights["en"])) + 8, "\(heights)")
    }

    /// Without a notice card the welcome column keeps its place; under one it scrolls, as a language's longer
    /// words can make it taller than the screen.
    @Test(arguments: [false, true])
    func theWelcomeScreenScrollsUnderANoticeCard(missingKey: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let entitlements = MemoryEntitlements(
            increasedMemoryLimit: missingKey ? .missing : .notApplicable, extendedVirtualAddressing: .notApplicable)
        let model = model(entitlements: entitlements, guest: false)
        let controller = hosted(WelcomeView(), model, language: "en", in: lease)
        let shown: Bool? = try await eventually(controller) {
            ScreenTree.button(labelled: "Set up virtual machine", in: controller.view) == nil ? nil : true
        }
        #expect(shown == true, "no Welcome")
        func holdsScrollView(_ view: UIView) -> Bool {
            view is UIScrollView || view.subviews.contains(where: holdsScrollView)
        }
        #expect(holdsScrollView(controller.view) == missingKey)
    }
}

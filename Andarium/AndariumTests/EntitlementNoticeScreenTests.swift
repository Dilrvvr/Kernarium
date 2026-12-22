// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The card for a capability this installation was signed without, on Home and
/// Welcome: it shows for each state of what is missing (Increased Memory Limit's
/// whatever Extended Virtual Addressing says, Extended Virtual Addressing's where
/// the other is not missing), its button reaches the
/// project's page, it has no close button, Start stays possible, a session
/// shows none, and the Simulator, which has nothing to lack, shows nothing.
/// SwiftUI publishes its accessibility elements only while application
/// accessibility is on (the Simulator preference
/// `ApplicationAccessibilityEnabled`); a run without it finds none and fails.
@MainActor
@Suite(.serialized)
struct EntitlementNoticeScreenTests {
    private static let missingMemory = MemoryEntitlements(
        increasedMemoryLimit: .missing, extendedVirtualAddressing: .present)
    private static let missingSpace = MemoryEntitlements(
        increasedMemoryLimit: .present, extendedVirtualAddressing: .missing)
    /// What the card of Increased Memory Limit covers: it also brings the address space.
    private static let missingBoth = MemoryEntitlements(
        increasedMemoryLimit: .missing, extendedVirtualAddressing: .missing)
    /// The iPad mini 6 without either key: Increased Memory Limit changes nothing at 4 GiB, and its
    /// small address space holds a virtual machine of up to 1984 MiB.
    private static let iPadMiniWithoutEitherKey = MemoryEntitlements(
        increasedMemoryLimit: .notApplicable, extendedVirtualAddressing: .notApplicable)
    /// The iPhone 15 Pro Max without either key: Increased Memory Limit is missing and brings the
    /// address space; the small one still holds a virtual machine.
    private static let iPhoneWithoutEitherKey = MemoryEntitlements(
        increasedMemoryLimit: .missing, extendedVirtualAddressing: .notApplicable)

    private func model(
        _ entitlements: MemoryEntitlements, guest: Bool = true, installation: Installation = .standalone
    ) -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000, memoryEntitlements: entitlements, installation: installation)
        let model = AppModel(
            guest: guest ? Guest.fresh(on: host) : nil, host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.driver = StubDriver(plan: .normal)
        model.phase = .home
        return model
    }

    private func button(labelled label: String, in node: NSObject) -> NSObject? {
        ScreenTree.button(labelled: label, in: node)
    }

    /// Every accessibility node under `node`, in tree order.
    private func nodes(in node: NSObject) -> [NSObject] { ScreenTree.nodes(in: node) }

    private func element(containing text: String, in node: NSObject) -> NSObject? {
        nodes(in: node).first { $0.accessibilityLabel?.contains(text) == true }
    }

    /// Every accessibility label under `node`, for a message that says what a screen did show.
    private func labels(in node: NSObject) -> [String] { nodes(in: node).compactMap(\.accessibilityLabel) }

    /// A custom action named How to fix, on any node under `node`.
    private func howToFixAction(in node: NSObject) -> UIAccessibilityCustomAction? {
        nodes(in: node).lazy.compactMap { $0.accessibilityCustomActions?.first { $0.name == "How to fix" } }.first
    }

    /// Whether anything under `node` offers How to fix, in a label or as a custom action.
    private func offersHowToFix(in node: NSObject) -> Bool {
        element(containing: "How to fix", in: node) != nil || howToFixAction(in: node) != nil
    }

    /// The card with `title` and how it offers How to fix to VoiceOver. Before iOS 27 the card is one
    /// element whose label is its title and words and whose custom action is its button
    /// (`AppUpdateNoticeTests` reads the update card so); from iOS 27 the button's words are in a label.
    @MainActor private struct Card {
        let node: NSObject
        let action: UIAccessibilityCustomAction?
        let fixLabel: NSObject?

        var offersHowToFix: Bool { action != nil || fixLabel != nil }

        /// What VoiceOver's user does to take How to fix: the custom action from the actions menu, or
        /// the activation of the element that says it.
        func activateHowToFix() -> Bool {
            if let action { return action.actionHandler?(action) ?? false }
            return (fixLabel ?? node).accessibilityActivate()
        }
    }

    /// The card titled `title` under `root`, once it is up and offers How to fix; nil until then.
    private func card(titled title: String, in root: NSObject) -> Card? {
        guard let node = element(containing: title, in: root) else { return nil }
        let card = Card(
            node: node, action: node.accessibilityCustomActions?.first { $0.name == "How to fix" },
            fixLabel: element(containing: "How to fix", in: root))
        return card.offersHowToFix ? card : nil
    }

    /// What a screen did show of the card, for a message: the labels and the custom actions' names.
    private func showed(_ node: NSObject) -> String {
        "labels \(labels(in: node)), custom actions \(nodes(in: node).compactMap { $0.accessibilityCustomActions?.map(\.name) })"
    }

    /// Waits up to ten seconds for what `look` finds.
    private func eventually<Found>(_ look: () -> Found?) async -> Found? {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if let found = look() { return found }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return look()
    }

    private func home(_ model: AppModel, in lease: HostWindow.Lease) -> UIViewController {
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        return controller
    }

    // MARK: The model

    @Test func theModelShowsTheNoticeOfWhatIsMissingAndNothingElse() {
        #expect(model(Self.missingMemory).entitlementNoticeShowing == .increasedMemoryLimit)
        #expect(model(Self.missingSpace).entitlementNoticeShowing == .extendedVirtualAddressing)
        #expect(model(Self.missingBoth).entitlementNoticeShowing == .increasedMemoryLimit)
        #expect(model(Self.iPadMiniWithoutEitherKey).entitlementNoticeShowing == nil)
        #expect(model(Self.iPhoneWithoutEitherKey).entitlementNoticeShowing == .increasedMemoryLimit)
        #expect(model(.notApplicable).entitlementNoticeShowing == nil)
        let unknown = MemoryEntitlements(increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown)
        #expect(model(unknown).entitlementNoticeShowing == nil)
        let present = MemoryEntitlements(increasedMemoryLimit: .present, extendedVirtualAddressing: .present)
        #expect(model(present).entitlementNoticeShowing == nil)
    }

    @Test func theSimulatorHasNothingToLack() {
        #expect(AppEntry.memoryEntitlements() == .notApplicable)
    }

    @Test func howToFixOpensTheGuideThroughTheModel() {
        let model = model(Self.missingMemory)
        var opened: [URL] = []
        model.openAddress = { opened.append($0) }
        model.openSideloadingGuide()
        #expect(opened == [EntitlementNotice.guideURL(in: InfoSheet.projectURL)])
        #expect(opened.first?.absoluteString == InfoSheet.projectURL.absoluteString + "/wiki/Sideloading")
    }

    // MARK: The screens

    @Test(arguments: [
        (EntitlementNotice.increasedMemoryLimit, "Installed without Increased Memory Limit"),
        (EntitlementNotice.extendedVirtualAddressing, "Installed without Extended Virtual Addressing"),
    ])
    func homeShowsTheCardForEachStateWithStartAndTheButton(notice: EntitlementNotice, title: String) async throws {
        let entitlements: MemoryEntitlements =
            switch notice {
            case .increasedMemoryLimit: Self.missingMemory
            case .extendedVirtualAddressing: Self.missingSpace
            }
        let model = model(entitlements)
        var opened: [URL] = []
        model.openAddress = { opened.append($0) }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = home(model, in: lease)
        let shown = await eventually { card(titled: title, in: controller.view) }
        let found = try #require(
            shown,
            "Home shows the card titled \(title) with How to fix: is application accessibility on in this Simulator? Home showed \(showed(controller.view))")
        #expect(button(labelled: "Dismiss", in: controller.view) == nil, "the card has no close button")
        #expect(found.activateHowToFix())
        #expect(opened == [EntitlementNotice.guideURL(in: InfoSheet.projectURL)], "How to fix reaches the model and the page")
        let start = try #require(button(labelled: "Start", in: controller.view), "Start is on Home")
        #expect(!start.accessibilityTraits.contains(.notEnabled), "Start stays possible")
    }

    /// Inside another application the card says to install Andarium on its own or sign the host app, with How
    /// to fix; from AltStore PAL it says to update from AltStore PAL and offers no button.
    @Test(arguments: [
        (Installation.hosted, "The app running Andarium lacks this capability, so Android gets less memory.", true),
        (
            .altStorePAL,
            "Android may get less memory or fail to start. Update or reinstall Andarium from AltStore PAL.", false
        ),
    ])
    func homesCardFollowsTheInstallation(installation: Installation, words: String, offers: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = model(Self.missingMemory, installation: installation)
        let controller = home(model, in: lease)
        let shown = await eventually { element(containing: words, in: controller.view) }
        try #require(shown != nil, "Home shows the card's words: \(showed(controller.view))")
        #expect(element(containing: "Installed without Increased Memory Limit", in: controller.view) != nil)
        #expect(offersHowToFix(in: controller.view) == offers)
        let start = try #require(button(labelled: "Start", in: controller.view), "Start is on Home")
        #expect(!start.accessibilityTraits.contains(.notEnabled), "Start stays possible")
    }

    @Test func homeShowsNoCardWhereNothingIsMissing() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = home(model(.notApplicable), in: lease)
        let start = await eventually { button(labelled: "Start", in: controller.view) }
        try #require(start != nil, "Home is up: is application accessibility on in this Simulator?")
        try await Task.sleep(for: .milliseconds(500))
        #expect(!offersHowToFix(in: controller.view))
        #expect(element(containing: "Installed without", in: controller.view) == nil)
    }

    /// The iPad mini 6 installed without either key shows nothing: nothing is missing it could do without.
    @Test func homeShowsNoCardOnTheIPadMiniWithoutEitherKey() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = home(model(Self.iPadMiniWithoutEitherKey), in: lease)
        let start = await eventually { button(labelled: "Start", in: controller.view) }
        try #require(start != nil, "Home is up: is application accessibility on in this Simulator?")
        try await Task.sleep(for: .milliseconds(500))
        #expect(!offersHowToFix(in: controller.view))
        #expect(element(containing: "Installed without", in: controller.view) == nil)
    }

    /// The iPhone 15 Pro Max installed without either key shows the card of Increased Memory Limit only.
    @Test func homeShowsOnlyTheCardOfIncreasedMemoryLimitOnThePhoneWithoutEitherKey() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = home(model(Self.iPhoneWithoutEitherKey), in: lease)
        let shown = await eventually { card(titled: "Installed without Increased Memory Limit", in: controller.view) }
        try #require(
            shown != nil,
            "Home shows the card with How to fix: is application accessibility on in this Simulator? Home showed \(showed(controller.view))")
        #expect(element(containing: "Installed without Extended Virtual", in: controller.view) == nil)
        #expect(element(containing: "Installed without", in: controller.view) != nil)
    }

    @Test func welcomeShowsTheCardBesideSetUpWhichStaysPossible() async throws {
        let model = model(Self.missingMemory, guest: false)
        var opened: [URL] = []
        model.openAddress = { opened.append($0) }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = home(model, in: lease)
        let shown = await eventually { card(titled: "Installed without Increased Memory Limit", in: controller.view) }
        let found = try #require(
            shown,
            "Welcome shows the card with How to fix: is application accessibility on in this Simulator? Welcome showed \(showed(controller.view))")
        #expect(button(labelled: "Dismiss", in: controller.view) == nil, "the card has no close button")
        #expect(found.activateHowToFix())
        #expect(opened == [EntitlementNotice.guideURL(in: InfoSheet.projectURL)])
        let setUp = try #require(button(labelled: "Set up virtual machine", in: controller.view))
        #expect(!setUp.accessibilityTraits.contains(.notEnabled), "setting up stays possible")
    }

    @Test func welcomeShowsNoCardWhereNothingIsMissing() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = home(model(.notApplicable, guest: false), in: lease)
        let setUp = await eventually { button(labelled: "Set up virtual machine", in: controller.view) }
        try #require(setUp != nil, "Welcome is up: is application accessibility on in this Simulator?")
        try await Task.sleep(for: .milliseconds(500))
        #expect(!offersHowToFix(in: controller.view))
        #expect(element(containing: "Installed without", in: controller.view) == nil)
    }

    /// A place shorter than the card (Welcome on the cover of a folding phone)
    /// squeezes what has no fixed height; the title is not cut short to one line.
    @Test func aShortPlaceDoesNotCutTheTitleShort() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        func height(of place: CGFloat) async throws -> CGFloat {
            let card = NoticeCard(
                symbol: "memorychip", color: .orange, title: EntitlementNotice.extendedVirtualAddressing.title,
                text: EntitlementNotice.extendedVirtualAddressing.text
            )
            .frame(width: 330, height: place, alignment: .top)
            let controller = UIHostingController(rootView: card)
            lease.window.rootViewController = controller
            controller.view.layoutIfNeeded()
            let found = await eventually { element(containing: "Installed without Extended Virtual", in: controller.view) }
            return try #require(found, "the card is up: is application accessibility on in this Simulator?").accessibilityFrame.height
        }
        let roomy = try await height(of: 600)
        let short = try await height(of: 60)
        #expect(short >= roomy - 1, "the card is \(short) points in a short place and \(roomy) in a tall one")
    }

    @Test func aSessionShowsNoCard() async throws {
        let model = model(Self.missingMemory)
        model.phase = .running(.normal)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(rootView: SessionNoticesOverlay().environment(model))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        try await Task.sleep(for: .milliseconds(500))
        #expect(!offersHowToFix(in: controller.view))
        #expect(element(containing: "Installed without", in: controller.view) == nil)
    }
}

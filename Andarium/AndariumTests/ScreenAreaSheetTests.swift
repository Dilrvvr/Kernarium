// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Home's "Screen area": the row is on every device that has something to gain from it, on any release, beside
/// Resolution; it states the choice the display will get, and its Change opens the list of the display's
/// choices, which Save keeps (`FoldSessionHostingTests` has the layout in every pose and Home's resolution
/// following the choice, `EdgesRuntimeTests` what Android is told, `ScreenAreaPreferenceTests` the rules of
/// what is ticked and what saving stores).
@MainActor
@Suite(.serialized)
struct ScreenAreaSheetTests {
    private static let title = "Screen area"

    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    /// Home with a machine to start, on a display that reads as `fold` (nil: one that does not fold), and
    /// the window's own reading and the helper's version in the release, where a test says so.
    private func model(fold: FoldReading?, screen: ScreenReading? = nil, displayEdges: Int = 0) -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
                displayEdges: displayEdges, appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        model.launchApplied = true
        model.driver = StubDriver(plan: .normal)
        model.phase = .home
        model.fold = fold
        model.screen = screen
        return model
    }

    /// An accessibility element as Home draws it.
    private struct Element {
        var label: String
        var value: String?
        var frame: CGRect
        var traits: UIAccessibilityTraits
        var node: NSObject
    }

    private static func elements(in root: UIView) -> [Element] {
        var found: [Element] = []
        var seen = Set<ObjectIdentifier>()
        func walk(_ node: NSObject, depth: Int) {
            guard depth < 64, seen.insert(ObjectIdentifier(node)).inserted else { return }
            if let label = node.accessibilityLabel, !label.isEmpty {
                found.append(Element(
                    label: label, value: node.accessibilityValue, frame: node.accessibilityFrame,
                    traits: node.accessibilityTraits, node: node))
            }
            var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
            if let view = node as? UIView { children += view.subviews }
            for child in children { walk(child, depth: depth + 1) }
        }
        walk(root, depth: 0)
        return found
    }

    /// Home hosted in a view tall enough to draw every section, which a test reads the accessibility tree of and
    /// acts on. The model's fold reading stays as the test gave it: nothing here reads the scene's.
    private final class HomeHost {
        let lease: HostWindow.Lease
        let container = UIViewController()
        let controller: UIHostingController<AnyView>

        init(_ model: AppModel) async throws {
            lease = try await HostWindow.take()
            lease.window.rootViewController = container
            controller = UIHostingController(
                rootView: AnyView(HomeView(hints: ScreenHints()).environment(model)))
            container.addChild(controller)
            controller.view.frame = CGRect(x: 0, y: 0, width: 390, height: 2600)
            container.view.addSubview(controller.view)
            controller.didMove(toParent: container)
        }

        func end() {
            controller.willMove(toParent: nil)
            controller.view.removeFromSuperview()
            controller.removeFromParent()
            lease.give()
        }

        /// The elements in the order VoiceOver reads them, once Home has drawn the same ones four times
        /// running.
        func settled() async throws -> [Element] {
            var found: [Element] = []
            var steady = 0
            let deadline = ContinuousClock.now + .seconds(10)
            while ContinuousClock.now < deadline, steady < 4 {
                try await Task.sleep(for: .milliseconds(250))
                controller.view.setNeedsLayout()
                controller.view.layoutIfNeeded()
                let elements = ScreenAreaSheetTests.elements(in: controller.view)
                steady = !elements.isEmpty && elements.map(\.label) == found.map(\.label) ? steady + 1 : 0
                found = elements
            }
            return found
        }
    }

    private static let poses: [(String, FoldReading?)] = [
        ("cover", FoldSessionHostingTests.Pose.cover.reading),
        ("cover, turned", FoldSessionHostingTests.Pose.coverTurned.reading),
        ("upright, book", FoldSessionHostingTests.Pose.uprightBook.reading),
        ("upright, flat", FoldSessionHostingTests.Pose.uprightFlat.reading),
        ("turned, book (standing)", FoldSessionHostingTests.Pose.turnedBook.reading),
        ("turned, flat", FoldSessionHostingTests.Pose.turnedFlat.reading),
    ]

    /// Home's own row, in the Virtual machine group beside Resolution, shown where the display folds, in any of
    /// its poses and on any release, and, where the display does not fold, only once the window has been read.
    @Test(arguments: poses.indices)
    func theRowShowsOnADisplayThatFolds(_ index: Int) async throws {
        let (name, fold) = Self.poses[index]
        for displayEdges in [1, 0] {
            let home = try await HomeHost(model(fold: fold, displayEdges: displayEdges))
            let labels = try await home.settled().map(\.label)
            home.end()
            #expect(labels.contains { $0.hasPrefix(Self.title) }, "\(name), release \(displayEdges): \(labels)")
            #expect(labels.contains { $0.hasPrefix("Resolution") }, "\(name): \(labels)")
        }
        let unread = try await HomeHost(model(fold: nil))
        defer { unread.end() }
        let labels = try await unread.settled().map(\.label)
        #expect(!labels.contains { $0.hasPrefix(Self.title) }, "before the window was read: \(labels)")
    }

    /// The row shows on every device that has something to gain, on any release, and only there: an island, a
    /// notch and an iPad do, a Mac, a Vision Pro and a phone with a home button do not.
    @Test func theRowShowsOnEveryOfferedDeviceOnAnyRelease() async throws {
        var plainPhone = ScreenFixtures.island()
        plainPhone.safeArea = CGRect(x: 0, y: 0, width: 402, height: 874)
        plainPhone.model = "iPhone14,6"
        plainPhone.occlusions = []
        var mac = ScreenFixtures.pad()
        mac.device = .mac
        var vision = ScreenFixtures.pad()
        vision.device = .vision
        let cases: [(String, ScreenReading, Bool)] = [
            ("an island iPhone", ScreenFixtures.island(), true),
            ("an iPad", ScreenFixtures.pad(), true),
            ("a Mac", mac, false),
            ("a Vision Pro", vision, false),
            ("an iPhone with a home button", plainPhone, false),
        ]
        for (name, screen, shown) in cases {
            for edges in [1, 0] {
                let home = try await HomeHost(model(fold: nil, screen: screen, displayEdges: edges))
                let labels = try await home.settled().map(\.label)
                home.end()
                #expect(labels.contains { $0.hasPrefix(Self.title) } == shown, "\(name), release \(edges): \(labels)")
                #expect(labels.contains { $0.hasPrefix("Resolution") }, "\(name): \(labels)")
            }
        }
    }

    /// The row is Resolution's neighbour: after it and before Storage, in the group of the machine's system. It
    /// needs a machine, as Resolution does, so Home before one exists has none.
    @Test(arguments: [FoldSessionHostingTests.Pose.cover, .uprightFlat])
    func theRowFollowsResolutionAndNeedsAMachine(_ pose: FoldSessionHostingTests.Pose) async throws {
        let home = try await HomeHost(model(fold: pose.reading))
        let labels = try await home.settled().map(\.label)
        home.end()
        let at = { (prefix: String) in labels.firstIndex { $0.hasPrefix(prefix) } ?? Int.max }
        #expect(at("Resolution") < at(Self.title), "\(pose): the order is \(labels)")
        #expect(at(Self.title) < at("Storage"), "\(pose): the order is \(labels)")
        let without = model(fold: pose.reading)
        without.guest = nil
        let welcome = try await HomeHost(without)
        defer { welcome.end() }
        let before = try await welcome.settled().map(\.label)
        #expect(!before.contains { $0.hasPrefix(Self.title) }, "\(pose): \(before)")
    }

    /// The row states the choice the display will get, and VoiceOver reads it with the title and then reaches
    /// Change as its own button, named for what it changes.
    @Test func theRowStatesTheChoiceTheDisplayWillGetAndChangeIsAButton() async throws {
        let cases: [(String, FoldReading?, ScreenReading?, Int, ScreenArea, String)] = [
            ("cover", FoldSessionHostingTests.Pose.cover.reading, nil, 1, .bottom, "Extend to bottom"),
            ("cover, whole", FoldSessionHostingTests.Pose.cover.reading, nil, 1, .whole, "Whole screen"),
            ("cover, whole, no helper", FoldSessionHostingTests.Pose.cover.reading, nil, 0, .whole, "Extend to bottom"),
            ("inner, bottom", FoldSessionHostingTests.Pose.uprightFlat.reading, nil, 0, .bottom, "Whole screen"),
            ("inner, safe", FoldSessionHostingTests.Pose.uprightFlat.reading, nil, 0, .safeArea, "Safe area"),
            ("island", nil, ScreenFixtures.island(), 1, .bottom, "Extend to bottom"),
            ("island, default", nil, ScreenFixtures.island(), 1, ScreenAreaPreference.defaultArea, "Whole screen"),
            ("island, default, no helper", nil, ScreenFixtures.island(), 0, ScreenAreaPreference.defaultArea, "Extend to bottom"),
            ("cover, default", FoldSessionHostingTests.Pose.cover.reading, nil, 1, ScreenAreaPreference.defaultArea, "Whole screen"),
            ("iPad", nil, ScreenFixtures.pad(), 0, .bottom, "Whole screen"),
            ("iPad, default", nil, ScreenFixtures.pad(), 0, ScreenAreaPreference.defaultArea, "Whole screen"),
        ]
        for (name, fold, screen, edges, area, choice) in cases {
            let model = model(fold: fold, screen: screen, displayEdges: edges)
            model.screenArea = area
            let home = try await HomeHost(model)
            let elements = try await home.settled()
            home.end()
            let row = try #require(elements.first { $0.label.hasPrefix(Self.title) }, "\(name): \(elements.map(\.label))")
            #expect(row.label == "\(Self.title), \(choice)", "\(name): \(row.label)")
            let change = try #require(elements.first { $0.label == "Change screen area" }, "\(name): \(elements.map(\.label))")
            #expect(change.traits.contains(.button), "\(name): \(change.traits)")
            #expect(elements.filter { $0.label.hasPrefix(Self.title) }.count == 1, "\(name)")
        }
    }

    // MARK: The sheet

    /// The sheet over Home, read as VoiceOver reads it.
    private final class SheetHost {
        let home: HomeHost
        init(_ model: AppModel) async throws {
            home = try await HomeHost(model)
            model.sheet = .screenArea
        }
        func end() { home.end() }

        var presented: UIViewController? {
            home.container.presentedViewController ?? home.controller.presentedViewController
        }

        /// The sheet's elements, once it has drawn the same ones four times running.
        func settled() async throws -> [Element] {
            var found: [Element] = []
            var steady = 0
            let deadline = ContinuousClock.now + .seconds(10)
            while ContinuousClock.now < deadline, steady < 4 {
                try await Task.sleep(for: .milliseconds(250))
                guard let view = presented?.view else { continue }
                view.setNeedsLayout()
                view.layoutIfNeeded()
                let elements = ScreenAreaSheetTests.elements(in: view)
                steady = !elements.isEmpty && elements.map(\.label) == found.map(\.label) ? steady + 1 : 0
                found = elements
            }
            return found
        }
    }

    private static func choice(_ elements: [Element], _ name: String) -> Element? {
        elements.first { $0.label.hasPrefix("\(name), ") }
    }

    /// The sheet's Save button, the node VoiceOver reaches. Before iOS 27 the bar hosts a button in a view
    /// that has the label too and is no accessibility element, ahead of the button itself
    /// (`ResolutionScreenTests` reads its bar the same way); that view never says Save is dimmed.
    private static func save(in elements: [Element]) throws -> Element {
        try #require(
            elements.first { $0.label == "Save" && ($0.node.isAccessibilityElement || $0.node is UIControl) },
            "no accessibility element is labelled Save: \(elements.map { "\(type(of: $0.node)) \($0.label)" })")
    }

    /// A display with a housing lists three choices, each with its line; the one in force is ticked (a never-stored
    /// install: the whole screen with the helper, Extend to bottom without it); the whole screen is dimmed with
    /// its own line where the release carries no helper.
    @Test func aDisplayWithAHousingListsThreeChoicesAndDimsTheWholeScreenWithoutTheHelper() async throws {
        for edges in [1, 0] {
            let model = model(fold: nil, screen: ScreenFixtures.island(), displayEdges: edges)
            let sheet = try await SheetHost(model)
            defer { sheet.end() }
            let elements = try await sheet.settled()
            let labels = elements.map(\.label)
            let safe = try #require(Self.choice(elements, "Safe area"), "\(labels)")
            let extend = try #require(Self.choice(elements, "Extend to bottom"), "\(labels)")
            let whole = try #require(Self.choice(elements, "Whole screen"), "\(labels)")
            #expect(safe.label == "Safe area, Android stays clear of the camera and the bar at the bottom.")
            #expect(extend.label == "Extend to bottom, Android\u{2019}s status bar stays below the camera.")
            #expect(model.screenArea == ScreenAreaPreference.defaultArea)
            #expect(!safe.traits.contains(.selected))
            #expect(whole.traits.contains(.selected) == (edges >= 1) && extend.traits.contains(.selected) == (edges < 1))
            if edges >= 1 {
                #expect(whole.label == "Whole screen, Android takes every edge and is told where the camera is.")
                #expect(!whole.traits.contains(.notEnabled))
            } else {
                #expect(whole.label == "Whole screen, Needs a newer Android version.", "\(whole.label)")
                #expect(whole.traits.contains(.notEnabled))
            }
            #expect(labels.contains("Takes effect at the next start.") || labels.contains { $0.contains("next start") }, "\(labels)")
            #expect(labels.contains("Save") && labels.contains("Cancel"), "\(labels)")
        }
    }

    /// A display without a housing lists two, with lines that name no camera, whatever the release.
    @Test func aDisplayWithoutAHousingListsTwoChoicesAndNeverDimsTheWholeScreen() async throws {
        for (name, fold, screen) in [
            ("iPad", FoldReading?.none, Optional(ScreenFixtures.pad())),
            ("inner", FoldSessionHostingTests.Pose.uprightFlat.reading, nil),
        ] {
            // The default is the whole screen; a stored `bottom` is shown as the whole screen too.
            for (edges, stored) in [(1, ScreenAreaPreference.defaultArea), (0, ScreenAreaPreference.defaultArea), (1, .bottom)] {
                let model = model(fold: fold, screen: screen, displayEdges: edges)
                #expect(model.screenArea == ScreenAreaPreference.defaultArea)
                model.screenArea = stored
                let sheet = try await SheetHost(model)
                defer { sheet.end() }
                let elements = try await sheet.settled()
                let labels = elements.map(\.label)
                #expect(Self.choice(elements, "Extend to bottom") == nil, "\(name): \(labels)")
                let safe = try #require(Self.choice(elements, "Safe area"), "\(name): \(labels)")
                let whole = try #require(Self.choice(elements, "Whole screen"), "\(name): \(labels)")
                #expect(safe.label == "Safe area, Android stays clear of the bar at the bottom.")
                #expect(whole.label == "Whole screen, Android reaches every edge of the screen.")
                #expect(whole.traits.contains(.selected) && !whole.traits.contains(.notEnabled), "\(name), \(stored)")
            }
        }
    }

    /// Save keeps the row picked, writes nothing where the tick did not change, and is available only once a
    /// row other than the ticked one is picked.
    @Test func savingKeepsThePickedRowAndNothingWhereTheTickDidNotChange() async throws {
        // An iPad ticks the whole screen for the stored default; picking it again changes nothing.
        let pad = model(fold: nil, screen: ScreenFixtures.pad(), displayEdges: 1)
        let padSheet = try await SheetHost(pad)
        var elements = try await padSheet.settled()
        let wholeOnPad = try #require(Self.choice(elements, "Whole screen"))
        #expect(wholeOnPad.node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(300))
        var save = try Self.save(in: await padSheet.settled())
        #expect(save.traits.contains(.notEnabled), "nothing to save: the tick did not change")
        // Picking the safe area saves it; the pad then ticks it.
        let safeOnPad = try #require(Self.choice(elements, "Safe area"))
        #expect(safeOnPad.node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(300))
        elements = try await padSheet.settled()
        save = try Self.save(in: elements)
        #expect(!save.traits.contains(.notEnabled))
        #expect(save.node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(500))
        #expect(pad.screenArea == .safeArea)
        padSheet.end()

        // A display with a housing and the helper, Extend to bottom stored: the whole screen is stored as the whole
        // screen.
        let island = model(fold: nil, screen: ScreenFixtures.island(), displayEdges: 1)
        island.screenArea = .bottom
        let islandSheet = try await SheetHost(island)
        defer { islandSheet.end() }
        elements = try await islandSheet.settled()
        #expect(try #require(Self.choice(elements, "Whole screen")).node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(300))
        save = try Self.save(in: await islandSheet.settled())
        #expect(save.node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(500))
        #expect(island.screenArea == .whole)
    }

    /// The tick the sheet compares a pick with is the one it opened with. Opened on the cover with Extend to
    /// bottom stored, the whole screen picked, and the phone unfolded before Save: the inner display ticks the
    /// whole screen for the same stored value, and the pick is still a change, which Save keeps.
    @Test func aPickSurvivesTheDisplayChangingWhileTheSheetIsOpen() async throws {
        let model = model(fold: FoldSessionHostingTests.Pose.cover.reading, displayEdges: 1)
        model.screenArea = .bottom
        let sheet = try await SheetHost(model)
        defer { sheet.end() }
        var elements = try await sheet.settled()
        #expect(try #require(Self.choice(elements, "Extend to bottom")).traits.contains(.selected))
        #expect(try #require(Self.choice(elements, "Whole screen")).node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(300))
        // The phone unfolds before the pick is saved.
        model.fold = FoldSessionHostingTests.Pose.uprightFlat.reading
        elements = try await sheet.settled()
        let whole = try #require(Self.choice(elements, "Whole screen"), "\(elements.map(\.label))")
        #expect(whole.traits.contains(.selected), "the pick stays ticked")
        let save = try Self.save(in: elements)
        #expect(!save.traits.contains(.notEnabled), "it is a change from what the sheet opened with")
        #expect(save.node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(500))
        #expect(model.screenArea == .whole)
    }

    /// N4: a tap on the row that is already ticked for the display now shown is no pick. Opened on the cover with
    /// Extend to bottom stored, the phone unfolds with no pick made: the inner display ticks the whole screen for
    /// the same stored value, and tapping that row, then Save, changes nothing.
    @Test func aTapOnTheRowTickedForTheDisplayNowShownIsNoPick() async throws {
        let model = model(fold: FoldSessionHostingTests.Pose.cover.reading, displayEdges: 1)
        model.screenArea = .bottom
        let sheet = try await SheetHost(model)
        defer { sheet.end() }
        var elements = try await sheet.settled()
        #expect(try #require(Self.choice(elements, "Extend to bottom")).traits.contains(.selected))
        model.fold = FoldSessionHostingTests.Pose.uprightFlat.reading
        elements = try await sheet.settled()
        let whole = try #require(Self.choice(elements, "Whole screen"), "\(elements.map(\.label))")
        #expect(whole.traits.contains(.selected), "the inner display ticks it for the stored value")
        #expect(whole.node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(300))
        elements = try await sheet.settled()
        let save = try Self.save(in: elements)
        #expect(save.traits.contains(.notEnabled), "nothing was picked, so there is nothing to save")
        #expect(model.screenArea == .bottom)
    }

    /// N4: a pick that comes back to the tick the display showed when the picking began saves nothing, whichever
    /// rows were tapped between: the same sheet, unfolded, the safe area tapped and then the whole screen.
    @Test func aPickThatReturnsToTheTickTheDisplayShowedWhenPickingBeganSavesNothing() async throws {
        let model = model(fold: FoldSessionHostingTests.Pose.cover.reading, displayEdges: 1)
        model.screenArea = .bottom
        let sheet = try await SheetHost(model)
        defer { sheet.end() }
        var elements = try await sheet.settled()
        model.fold = FoldSessionHostingTests.Pose.uprightFlat.reading
        elements = try await sheet.settled()
        #expect(try #require(Self.choice(elements, "Safe area")).node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(300))
        elements = try await sheet.settled()
        #expect(!(try Self.save(in: elements)).traits.contains(.notEnabled), "the safe area is a pick")
        #expect(try #require(Self.choice(elements, "Whole screen")).node.accessibilityActivate())
        try await Task.sleep(for: .milliseconds(300))
        elements = try await sheet.settled()
        let save = try Self.save(in: elements)
        #expect(save.traits.contains(.notEnabled), "back at what the inner display showed: nothing to save")
        #expect(model.screenArea == .bottom)
    }

    /// A stored whole screen the release cannot tell shows as Extend to bottom, the choice in force, and saving
    /// with that tick unchanged leaves what is stored as it is.
    @Test func aWholeScreenTheReleaseCannotTellIsNotRewrittenByASaveThatChangesNothing() async throws {
        let model = model(fold: nil, screen: ScreenFixtures.island(), displayEdges: 0)
        model.screenArea = .whole
        let sheet = try await SheetHost(model)
        defer { sheet.end() }
        let elements = try await sheet.settled()
        #expect(try #require(Self.choice(elements, "Extend to bottom")).traits.contains(.selected))
        let save = try Self.save(in: elements)
        #expect(save.traits.contains(.notEnabled))
        #expect(model.screenArea == .whole)
    }
}

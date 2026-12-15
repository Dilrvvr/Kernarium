// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Every sheet finds the model it reads, and Settings over a session keeps the
/// session's status bar hidden, at either height. On a Mac (Designed for iPad)
/// a sheet without either ends the application. While VoiceOver runs, that
/// Settings and Home's Display sheet have the whole screen and nothing behind
/// them takes a touch.
@MainActor
@Suite(.serialized)
struct SheetPresentationTests {
    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    /// Whether `condition` holds, and for two seconds more, in which a sheet takes a change.
    private func stays(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(2)
        while condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    private func model(phase: Phase = .home) -> AppModel {
        let host = HostDevice(
            name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
        )
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        model.launchApplied = true
        model.driver = StubDriver(plan: .normal)
        model.phase = phase
        return model
    }

    /// Waits for the sheet `controller` presents to be on screen and to
    /// settle: its presentation preferences are read again after the
    /// transition.
    private func waitForSheet(of controller: UIViewController) async throws {
        let shown = await eventually {
            guard let presented = controller.presentedViewController else { return false }
            presented.view.layoutIfNeeded()
            return presented.view.window != nil
        }
        try #require(shown)
        try await Task.sleep(for: .seconds(1))
    }

    @Test(arguments: SheetKind.allCases)
    func homePresentsEverySheet(_ kind: SheetKind) async throws {
        let model = model()
        // The update detail shows nothing without the notice it reads.
        if kind == .appUpdate { model.appUpdate = AppUpdateFixture.notice(installed: ["altstore"]) }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        lease.window.rootViewController = controller
        try #require(await eventually { controller.viewIfLoaded?.window != nil })
        model.sheet = kind
        try await waitForSheet(of: controller)
        model.sheet = nil
        #expect(await eventually { controller.presentedViewController == nil })
    }

    private struct SessionStandIn: View {
        let model: AppModel
        let large: Bool
        @State private var settings = false

        var body: some View {
            Color.black
                .statusBarHidden(true)
                .sessionSettings(isPresented: $settings, large: large, model: model)
                .task { settings = true }
        }
    }

    @Test(arguments: [false, true])
    func sessionSettingsKeepTheStatusBarHidden(large: Bool) async throws {
        let model = model(phase: .running(.normal))
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(rootView: SessionStandIn(model: model, large: large), model: model)
        lease.window.rootViewController = controller
        try await waitForSheet(of: controller)
        #expect(lease.scene.statusBarManager?.isStatusBarHidden == true)
        controller.dismiss(animated: false)
        #expect(await eventually { controller.presentedViewController == nil })
    }

    // MARK: Settings and VoiceOver

    /// VoiceOver as the model reads it, switched as the system switches it:
    /// with its notification.
    @MainActor
    private final class VoiceOver {
        var running: Bool
        /// A change nothing tells the sheet of: VoiceOver is on from the second read, with no notification.
        var turnsOnAfterTheFirstRead = false

        init(_ running: Bool) { self.running = running }

        func read() -> Bool {
            defer {
                if turnsOnAfterTheFirstRead {
                    turnsOnAfterTheFirstRead = false
                    running = true
                }
            }
            return running
        }

        func turn(_ on: Bool) {
            running = on
            NotificationCenter.default.post(name: UIAccessibility.voiceOverStatusDidChangeNotification, object: nil)
        }
    }

    /// A sheet over a window as UIKit has it.
    private struct SheetState {
        let detents: Set<UISheetPresentationController.Detent.Identifier>
        let selected: UISheetPresentationController.Detent.Identifier?
        /// A touch outside the sheet reaches what is behind it.
        let behindTakesTouches: Bool
        /// Where the sheet is in the window.
        let frame: CGRect
        /// The sheet reaches the top of the window and most of the way down.
        let tall: Bool
        let wholeWidth: Bool

        /// One height, the whole screen, and nothing behind it in reach.
        var hasTheWholeScreen: Bool { detents == [.large] && !behindTakesTouches && tall && wholeWidth }
        /// Both heights, at the lower one, over a screen that takes touches.
        var isAtHalfHeight: Bool {
            detents == [.medium, .large] && selected != .large && behindTakesTouches && !tall
        }
    }

    private func state(over controller: UIViewController, in window: UIWindow) -> SheetState? {
        guard let presented = controller.presentedViewController,
              let sheet = presented.sheetPresentationController else { return nil }
        let frame = presented.view.convert(presented.view.bounds, to: window)
        // Places the sheet does not cover: at its full height the top of the window can be on it.
        let bounds = window.bounds
        let outside = [
            CGPoint(x: bounds.midX, y: window.safeAreaInsets.top + 2), CGPoint(x: bounds.midX, y: 2),
            CGPoint(x: 2, y: bounds.midY), CGPoint(x: bounds.maxX - 2, y: bounds.midY), CGPoint(x: 2, y: 2),
        ].filter { !frame.contains($0) }
        return SheetState(
            detents: Set(sheet.detents.map(\.identifier)), selected: sheet.selectedDetentIdentifier,
            behindTakesTouches: outside.contains {
                window.hitTest($0, with: nil)?.isDescendant(of: controller.view) == true
            },
            frame: frame,
            tall: frame.minY < 100 && frame.maxY > window.bounds.maxY - 100,
            wholeWidth: frame.width > window.bounds.width - 40)
    }

    /// Presents Settings over a session and hands `body` a wait for a state
    /// of it.
    private func overASession(
        voiceOver: VoiceOver, large: Bool = false, fold: FoldReading? = nil,
        _ body: (_ becomes: (@MainActor (SheetState) -> Bool) async -> Bool) async throws -> Void
    ) async throws {
        let model = model(phase: .running(.normal))
        model.fold = fold
        model.voiceOverRunning = { voiceOver.read() }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(rootView: SessionStandIn(model: model, large: large), model: model)
        // The controller reads the display it is on, over the model's fold.
        if let fold { controller.foldReader.stub = { fold } }
        lease.window.rootViewController = controller
        try await waitForSheet(of: controller)
        try await body { condition in
            await eventually { state(over: controller, in: lease.window).map(condition) == true }
        }
        controller.dismiss(animated: false)
        #expect(await eventually { controller.presentedViewController == nil })
    }

    @Test(arguments: [false, true])
    func underVoiceOverSessionSettingsHasTheWholeScreen(large: Bool) async throws {
        try await overASession(voiceOver: VoiceOver(true), large: large) { becomes in
            #expect(await becomes { $0.hasTheWholeScreen })
        }
    }

    @Test func voiceOverTurningOnTakesSessionSettingsFromHalfHeightToTheWholeScreen() async throws {
        // Where an ordinary sheet is at its full height. The system decides: on an iPad, iOS 26 gives a card in
        // the middle of the screen and iOS 27 one that reaches from near the top to the bottom.
        var full = CGRect.null
        try await overASession(voiceOver: VoiceOver(false), large: true) { becomes in
            #expect(await becomes {
                full = $0.frame
                return $0.selected == .large
            })
        }
        let voiceOver = VoiceOver(false)
        try await overASession(voiceOver: voiceOver) { becomes in
            var half = CGRect.null
            #expect(await becomes {
                half = $0.frame
                return $0.isAtHalfHeight
            })
            #expect(full.height > half.height + 100, "the full height \(full) over the half height \(half)")
            voiceOver.turn(true)
            #expect(await becomes { $0.hasTheWholeScreen })
            // Off again: the half height is offered, and the sheet stays at the full height.
            voiceOver.turn(false)
            var after = CGRect.null
            let stayed = await becomes {
                after = $0.frame
                return $0.detents == [.medium, .large] && $0.selected == .large
                    && abs(after.minY - full.minY) < 1 && abs(after.height - full.height) < 1
                    && abs(after.minX - full.minX) < 1 && abs(after.width - full.width) < 1
            }
            #expect(stayed, "after VoiceOver the sheet is at \(after), an ordinary full height at \(full)")
        }
    }

    /// VoiceOver turns on after the sheet read it and before it listened for the change, which no notification
    /// reaches: it is read again as the sheet appears.
    @Test func voiceOverTurningOnBeforeTheSheetListensIsReadWhenItAppears() async throws {
        let voiceOver = VoiceOver(false)
        voiceOver.turnsOnAfterTheFirstRead = true
        try await overASession(voiceOver: voiceOver) { becomes in
            #expect(await becomes { $0.hasTheWholeScreen })
        }
    }

    @Test(arguments: FoldSessionHostingTests.Pose.keepingSheetHeights([.turnedBook]))
    func underVoiceOverSessionSettingsLeavesTheFold(_ pose: FoldSessionHostingTests.Pose) async throws {
        let voiceOver = VoiceOver(false)
        try await overASession(voiceOver: voiceOver, fold: pose.reading) { becomes in
            let atTheFold: @MainActor (SheetState) -> Bool = {
                $0.detents.count == 1 && $0.detents != [.large] && $0.behindTakesTouches && !$0.tall && $0.wholeWidth
            }
            #expect(await becomes(atTheFold))
            voiceOver.turn(true)
            #expect(await becomes { $0.hasTheWholeScreen })
            voiceOver.turn(false)
            #expect(await becomes(atTheFold))
        }
    }

    // MARK: Display and VoiceOver

    /// Presents the Display sheet over Home and hands `body` a wait for a state of it and the sheet's controller.
    /// With `missedChange` VoiceOver turns on after the sheet's first read of it, which nothing tells the sheet of.
    private func overHome(
        voiceOver: VoiceOver, missedChange: Bool = false, fold: FoldReading? = nil,
        _ body: (
            _ becomes: (@MainActor (SheetState) -> Bool) async -> Bool,
            _ remains: (@MainActor (SheetState) -> Bool) async -> Bool,
            _ presentation: () -> UISheetPresentationController?
        ) async throws -> Void
    ) async throws {
        let model = model()
        model.fold = fold
        model.voiceOverRunning = { voiceOver.read() }
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(
            rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
        // The controller reads the display it is on, over the model's fold.
        if let fold { controller.foldReader.stub = { fold } }
        lease.window.rootViewController = controller
        try #require(await eventually { controller.viewIfLoaded?.window != nil })
        voiceOver.turnsOnAfterTheFirstRead = missedChange
        model.sheet = .display
        try await waitForSheet(of: controller)
        try await body(
            { condition in await eventually { state(over: controller, in: lease.window).map(condition) == true } },
            { condition in await stays { state(over: controller, in: lease.window).map(condition) == true } },
            { controller.presentedViewController?.sheetPresentationController })
        model.sheet = nil
        #expect(await eventually { controller.presentedViewController == nil })
    }

    @Test func underVoiceOverTheDisplaySheetHasTheWholeScreen() async throws {
        let voiceOver = VoiceOver(true)
        try await overHome(voiceOver: voiceOver) { becomes, remains, _ in
            #expect(await becomes { $0.hasTheWholeScreen })
            // Off again: an iPad's sheet keeps the whole screen, and a phone's offers the half height again.
            voiceOver.turn(false)
            if UIDevice.current.userInterfaceIdiom == .pad {
                #expect(await remains { $0.hasTheWholeScreen })
            } else {
                #expect(await becomes { $0.detents == [.medium, .large] && $0.selected == .large && $0.tall })
            }
        }
    }

    /// Without VoiceOver a phone's sheet opens at full height and can be dragged to half height, and an iPad's is a
    /// form sheet of its own height. VoiceOver turning on takes it to the whole screen and, off again, leaves it at
    /// full height.
    @Test func voiceOverTurningOnTakesTheDisplaySheetToTheWholeScreen() async throws {
        let voiceOver = VoiceOver(false)
        let pad = UIDevice.current.userInterfaceIdiom == .pad
        let formSheet: @MainActor (SheetState) -> Bool = {
            $0.detents.count == 1 && $0.detents != [.large] && !$0.wholeWidth && !$0.tall
        }
        try await overHome(voiceOver: voiceOver) { becomes, remains, presentation in
            if pad {
                #expect(await becomes(formSheet))
            } else {
                #expect(await becomes { $0.detents == [.medium, .large] && $0.tall })
                // The person drags it to half height, which the system tells the sheet's delegate.
                let sheet = try #require(presentation())
                sheet.animateChanges { sheet.selectedDetentIdentifier = .medium }
                sheet.delegate?.sheetPresentationControllerDidChangeSelectedDetentIdentifier?(sheet)
                #expect(await becomes { $0.selected == .medium && !$0.tall })
            }
            voiceOver.turn(true)
            #expect(await becomes { $0.hasTheWholeScreen })
            voiceOver.turn(false)
            if pad {
                #expect(await remains { $0.hasTheWholeScreen })
            } else {
                #expect(await becomes { $0.detents == [.medium, .large] && $0.selected == .large && $0.tall })
            }
        }
    }

    /// VoiceOver turns on after the sheet read it and before it listened for the change: it is read again as the
    /// sheet appears.
    @Test func voiceOverTurningOnBeforeTheDisplaySheetListensIsReadWhenItAppears() async throws {
        try await overHome(voiceOver: VoiceOver(false), missedChange: true) { becomes, _, _ in
            #expect(await becomes { $0.hasTheWholeScreen })
        }
    }

    @Test(arguments: FoldSessionHostingTests.Pose.keepingSheetHeights([.turnedBook]))
    func underVoiceOverTheDisplaySheetLeavesTheFold(_ pose: FoldSessionHostingTests.Pose) async throws {
        let voiceOver = VoiceOver(false)
        try await overHome(voiceOver: voiceOver, fold: pose.reading) { becomes, _, _ in
            let atTheFold: @MainActor (SheetState) -> Bool = {
                $0.detents.count == 1 && $0.detents != [.large] && !$0.tall && $0.wholeWidth
            }
            #expect(await becomes(atTheFold))
            voiceOver.turn(true)
            #expect(await becomes { $0.hasTheWholeScreen })
            voiceOver.turn(false)
            #expect(await becomes(atTheFold))
        }
    }
}

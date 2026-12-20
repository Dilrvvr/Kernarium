// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// The cards over Android's picture that fill the glass (busy, low space, the screen reader's), the Paste card where
/// it is told to stay upright, and the side keys' tip, in each of Android's turns: where each puts its words, as
/// VoiceOver reaches them. The hosted layer is `TurnedLayerTests`; the Face ID control and the key bar's faces are
/// `TurnedViewsTests`.
@MainActor
@Suite(.serialized)
struct TurnedCoversTests {
    static let turns: [AndroidTurn] = [.upright, .left, .upsideDown, .right]

    private static func model() -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        return AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
    }

    /// The letters and digits of `text`: the spaces and the invisible joiners that sizes and names bring differ in
    /// what accessibility says and what the words are.
    private static func plain(_ text: String) -> String { text.filter { $0.isLetter || $0.isNumber } }

    /// The labelled accessibility nodes of `controller`'s screen with their frames in the window's coordinates.
    private static func frames(of controller: UIViewController) -> [(label: String, frame: CGRect)] {
        guard let window = controller.view.window else { return [] }
        return FoldSessionHostingTests.labelledNodes(in: controller.view).compactMap { node in
            guard let label = node.accessibilityLabel else { return nil }
            return (
                plain(label),
                window.convert(node.accessibilityFrame, from: window.screen.coordinateSpace)
            )
        }
    }

    private static func frame(
        of text: String, in found: [(label: String, frame: CGRect)]
    ) -> CGRect? {
        found.first { $0.label.contains(plain(text)) }?.frame
    }

    /// Where the person's down lies on the glass when Android is turned: the way a card reads from its title to what
    /// is under it.
    static func towardPersonsBottom(_ turn: AndroidTurn) -> CGVector {
        switch turn {
        case .upright: CGVector(dx: 0, dy: 1)
        case .left: CGVector(dx: -1, dy: 0)
        case .upsideDown: CGVector(dx: 0, dy: -1)
        case .right: CGVector(dx: 1, dy: 0)
        }
    }

    /// The turn the views draw for on the display the test runs on: Android's where the display is an iPhone's, which
    /// does not fold, and upright where the interface turns itself or a folding phone's cover keeps its own plan for
    /// the pieces (`AppModel.androidTurn`, which `TurnedViewsTests` pins on scripted displays). The hosted window is
    /// the Simulator's own display, so on the iPhone Duo's cover the covers stay upright in every turn.
    static func drawnTurn(_ asked: AndroidTurn, on model: AppModel) -> AndroidTurn {
        let drawn: AndroidTurn = model.foldPose == .plain && !model.hostDrivesGuestRotation ? asked : .upright
        #expect(model.androidTurn == drawn, "\(asked): the views draw for \(model.androidTurn), not \(drawn)")
        return drawn
    }

    /// What is read from `first` to `second` goes the way of the person's down, and both are on the glass.
    private static func expectReads(
        _ first: String, then second: String, in found: [(label: String, frame: CGRect)], turn: AndroidTurn,
        glass: CGRect
    ) {
        guard let upper = frame(of: first, in: found), let lower = frame(of: second, in: found) else {
            Issue.record("\(turn): no \(first) or no \(second) among \(found.map(\.label))")
            return
        }
        let way = towardPersonsBottom(turn)
        // The words are as long as they are, so only the way along the person's down counts: the lower words' middle
        // is further toward the person's bottom than the upper words' by about a line.
        let along = (lower.midX - upper.midX) * way.dx + (lower.midY - upper.midY) * way.dy
        #expect(
            along > 8, "\(turn): from \(first) \(upper) to \(second) \(lower) is not toward the person's bottom")
        #expect(glass.insetBy(dx: -1, dy: -1).contains(upper), "\(turn): \(first) \(upper) leaves the glass")
        #expect(glass.insetBy(dx: -1, dy: -1).contains(lower), "\(turn): \(second) \(lower) leaves the glass")
    }

    private func hosted(
        _ root: some View, model: AppModel, in lease: HostWindow.Lease
    ) async throws -> AndariumHostingController<AnyView> {
        let controller = AndariumHostingController(rootView: AnyView(root.environment(model)), model: model)
        lease.window.rootViewController = controller
        try await Task.sleep(for: .milliseconds(700))
        controller.view.layoutIfNeeded()
        return controller
    }

    // MARK: The covers

    @Test(arguments: turns)
    func theBusyCoverReadsItsTitleAboveItsTextInEveryTurn(_ turn: AndroidTurn) async throws {
        let model = Self.model()
        model.busy = BusyState(title: "Installing Notes", detail: "Copying the files to Android", progress: nil)
        model.androidTurned(to: turn)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = try await hosted(
            RootView(entry: AppEntry(overrides: LaunchOverrides())), model: model, in: lease)
        Self.expectReads(
            "Installing Notes", then: "Copying the files to Android", in: Self.frames(of: controller),
            turn: Self.drawnTurn(turn, on: model), glass: lease.window.bounds)
    }

    @Test(arguments: turns)
    func theBusyCoversCancelReachesItsActionInEveryTurn(_ turn: AndroidTurn) async throws {
        let model = Self.model()
        var cancelled = 0
        model.busy = BusyState(
            title: "Installing Notes", detail: "Copying the files to Android", progress: 0.4,
            cancel: BusyCancel { cancelled += 1 })
        model.androidTurned(to: turn)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = try await hosted(
            RootView(entry: AppEntry(overrides: LaunchOverrides())), model: model, in: lease)
        let button = try #require(
            FoldSessionHostingTests.labelledNodes(in: controller.view).first { $0.accessibilityLabel == "Cancel" },
            "\(turn): the cover has no Cancel")
        let title = try #require(Self.frame(of: "Installing Notes", in: Self.frames(of: controller)))
        let frame = lease.window.convert(button.accessibilityFrame, from: lease.window.screen.coordinateSpace)
        // The button is under the words for the person: toward the person's bottom from the title.
        let drawn = Self.drawnTurn(turn, on: model)
        let way = Self.towardPersonsBottom(drawn)
        #expect(
            (frame.midX - title.midX) * way.dx + (frame.midY - title.midY) * way.dy > 20,
            "\(drawn): Cancel \(frame) is not under the title \(title)")
        #expect(button.accessibilityActivate())
        #expect(cancelled == 1)
    }

    @Test(arguments: turns)
    func theLowSpaceCoverReadsItsTitleAboveItsTextInEveryTurn(_ turn: AndroidTurn) async throws {
        let model = Self.model()
        let pause = SpacePause(guest: "Android", freeBytes: 820 << 20)
        model.spacePause = pause
        model.androidTurned(to: turn)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = try await hosted(
            RootView(entry: AppEntry(overrides: LaunchOverrides())), model: model, in: lease)
        Self.expectReads(
            SpacePauseWords.title(pause), then: SpacePauseWords.detail(pause), in: Self.frames(of: controller),
            turn: Self.drawnTurn(turn, on: model), glass: lease.window.bounds)
    }

    @Test(arguments: turns)
    func theScreenReaderCardReadsItsTitleAboveItsButtonsInEveryTurn(_ turn: AndroidTurn) async throws {
        let model = Self.model()
        model.session.reader.card = .ask
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = try await hosted(
            ScreenReaderCard(card: .ask).environment(\.androidTurn, turn), model: model, in: lease)
        Self.expectReads(
            model.screenReaderCardTitle, then: ScreenReaderWords.notNow, in: Self.frames(of: controller), turn: turn,
            glass: lease.window.bounds)
    }

    // MARK: The Paste card

    @MainActor
    private final class StillPaste: ClipboardPasting {
        func pasteControlActivated() -> Int? { nil }
        func pasteControlLoading(cancel: @escaping () -> Void) {}
        func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?) {}
    }

    /// The captions of the Paste card on a hosted session with `pasteCardTurns` as told: the card in the turned
    /// layer, or outside it as `SessionView` draws it.
    private func pasteCaptions(
        turn: AndroidTurn, cardTurns: Bool, in lease: HostWindow.Lease
    ) async throws -> [CGRect] {
        let model = Self.model()
        model.clipboardPaste = StillPaste()
        model.offerClipboardPaste()
        model.androidTurned(to: turn)
        let switchWas = TurnedViews.pasteCardTurns
        TurnedViews.pasteCardTurns = cardTurns
        defer { TurnedViews.pasteCardTurns = switchWas }
        let controller = try await hosted(
            SessionHud(stats: { EmptyView() }).overlay { UprightPasteCard() }.environment(\.androidTurn, turn),
            model: model, in: lease)
        let found = Self.frames(of: controller)
        model.endClipboardOffer()
        return found.filter { $0.label.contains(Self.plain(ClipboardWords.offerCaption)) }.map(\.frame)
    }

    @Test func thePasteCardTurnsUnlessTheSwitchSaysOtherwise() async throws {
        // Held with the window: `pasteCaptions` changes the switch while it has it.
        let lease = try await HostWindow.take()
        defer { lease.give() }
        #expect(TurnedViews.pasteCardTurns, "the card turns with the others until a phone refuses it")
    }

    @Test(arguments: [AndroidTurn.left, .upsideDown, .right])
    func thePasteCardHangsFromThePersonsTopWhileItTurns(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let captions = try await pasteCaptions(turn: turn, cardTurns: true, in: lease)
        let caption = try #require(captions.first, "no card")
        #expect(captions.count == 1, "\(turn): the card shows \(captions.count) times")
        let glass = lease.window.bounds
        let edge: CGFloat =
            switch turn {
            case .left: glass.maxX - caption.maxX
            case .upsideDown: glass.maxY - caption.maxY
            default: caption.minX
            }
        #expect(edge >= 0 && edge < 200, "\(turn): the card's words are \(edge) from the person's top: \(caption)")
    }

    @Test(arguments: [AndroidTurn.left, .upsideDown, .right])
    func theCardTheSwitchLeavesUprightStaysAtTheGlassTopOnce(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let captions = try await pasteCaptions(turn: turn, cardTurns: false, in: lease)
        let caption = try #require(captions.first, "no card")
        #expect(captions.count == 1, "\(turn): the card shows \(captions.count) times, not once")
        #expect(caption.minY >= 0 && caption.minY < 200, "\(turn): the card is not at the top: \(caption)")
        #expect(caption.width > caption.height, "\(turn): the card's words are turned: \(caption)")
    }

    // MARK: The side keys' tip

    /// The turn the keys' environment holds, which the test changes from outside.
    @MainActor
    @Observable
    final class TurnBox {
        var value: AndroidTurn
        init(_ value: AndroidTurn) { self.value = value }
    }

    private struct KeysOnATurn: View {
        let box: TurnBox
        let tip: SideKeysTip

        var body: some View {
            let nothing = {}
            SideKeysOverlay(
                mode: .normal, lit: true, open: .constant(false), tip: tip,
                actions: SideKeyActions(
                    power: nothing, powerHold: nothing, volumeUp: nothing, volumeDown: nothing, back: nothing,
                    home: nothing, settings: nothing)
            )
            .environment(\.androidTurn, box.value)
        }
    }

    @Test func theTipWaitsWhileAndroidIsTurnedAndComesBackWhenItIsUpright() async throws {
        let lease = try await HostWindow.take()
        defer {
            lease.window.traitOverrides.remove(UITraitPreferredContentSizeCategory.self)
            lease.give()
        }
        lease.window.traitOverrides.preferredContentSizeCategory = .large
        let box = TurnBox(.left)
        let container = UIViewController()
        let host = UIHostingController(
            rootView: KeysOnATurn(box: box, tip: SideKeysTip(offersInstall: true)))
        host.safeAreaRegions = []
        let holder = UIView(frame: CGRect(x: 0, y: 0, width: 390, height: 667))
        lease.window.rootViewController = container
        container.view.addSubview(holder)
        container.addChild(host)
        holder.addSubview(host.view)
        host.view.frame = holder.bounds
        host.didMove(toParent: container)
        // Android is turned from the start: the tip, which a popover cannot turn, does not come up.
        try await Task.sleep(for: .milliseconds(2500))
        #expect(container.presentedViewController == nil, "the tip came up over turned keys")
        box.value = .upright
        let shown = await ScreenTree.eventuallyTrue { container.presentedViewController != nil }
        #expect(shown, "the tip did not come up once Android was upright")
        box.value = .left
        let gone = await ScreenTree.eventuallyTrue { container.presentedViewController == nil }
        #expect(gone, "the tip stayed up when Android turned")
    }
}

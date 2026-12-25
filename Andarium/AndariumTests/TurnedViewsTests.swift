// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Observation
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// What the views over Android's picture do with Android's turn: when they turn at all, while a finger holds them, where
/// the Face ID control and the key bar's faces stand and what VoiceOver reads of them in each turn. The layer itself
/// is `TurnedLayerTests`; what asks the guest is `AndroidTurnRuntimeTests`.
@MainActor
@Suite(.serialized)
struct TurnedViewsTests {
    static let turns: [AndroidTurn] = [.upright, .left, .upsideDown, .right]
    private static let glass = CGSize(width: 390, height: 844)

    private static func model(folds: Bool = false) -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        return AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
    }

    /// The name the model gives what answers Android's sensor on the device the test's model describes.
    private static var deviceName: String { model().faceID.name }

    // MARK: When the views turn

    @Test func theViewsTurnWithAndroidWhereTheInterfaceDoesNotTurnItself() {
        let model = Self.model()
        #expect(model.androidTurn == .upright)
        model.androidTurned(to: .left)
        #expect(model.androidTurn == .left)
        model.androidTurned(to: .right)
        #expect(model.androidTurn == .right)
    }

    @Test func theViewsAreAsTheInterfaceIsWhereTheInterfaceTurnsItself() {
        let model = Self.model()
        model.androidTurned(to: .left)
        model.hostDrivesGuestRotation = true
        #expect(model.androidTurn == .upright, "an iPad or a folding phone's inner screen turns the interface instead")
        model.hostDrivesGuestRotation = false
        #expect(model.androidTurn == .left)
    }

    @Test func aFoldingPhonesCoverKeepsItsViewsUprightWhateverTheTurnAndAPlainDisplayDoesNot() {
        let model = Self.model()
        model.androidTurned(to: .left)
        model.fold = FoldReading(
            window: CGRect(x: 0, y: 0, width: 466, height: 678), safeArea: CGRect(x: 0, y: 0, width: 382, height: 644),
            hinge: .closed)
        #expect(model.foldPose == .cover)
        #expect(model.androidTurn == .upright, "the cover has a plan of its own for the pieces, and they stay upright")
        model.fold = .plain(
            window: CGRect(x: 0, y: 0, width: 402, height: 874), safeArea: CGRect(x: 0, y: 62, width: 402, height: 778))
        #expect(model.androidTurn == .left, "a display that does not fold is a phone")
        model.fold = nil
        #expect(model.androidTurn == .left)
    }

    @Test func aFingerOnTheViewsHoldsTheirTurnUntilItIsUp() {
        let model = Self.model()
        model.androidTurned(to: .left)
        model.ownTouchBegan()
        model.androidTurned(to: .right)
        #expect(model.androidTurn == .left, "a press keeps the frame it began in")
        model.ownTouchEnded()
        #expect(model.androidTurn == .right)
    }

    @Test func aFingerOnTheViewsRedrawsNothingWhileTheTurnTheyDrawIsTheSame() {
        let model = Self.model()
        model.androidTurned(to: .left)
        var redrawn = false
        withObservationTracking {
            _ = model.androidTurn
        } onChange: {
            redrawn = true
        }
        model.ownTouchBegan()
        model.ownTouchBegan()
        model.ownTouchEnded()
        #expect(!redrawn, "the views are drawn for the same turn, so nothing that reads it is asked to draw again")
        model.androidTurned(to: .right)
        #expect(!redrawn, "Android turned while a finger holds the views: they keep their frame")
        model.ownTouchEnded()
        #expect(redrawn, "the finger is up, and the views draw for the turn Android is at")
        #expect(model.androidTurn == .right)
    }

    @Test func fingersTheApplicationNeverHeardTheEndOfAreLetGo() {
        let model = Self.model()
        model.ownTouchBegan()
        model.ownTouchBegan()
        model.androidTurned(to: .upsideDown)
        #expect(model.androidTurn == .upright)
        model.ownTouchesLost()
        #expect(model.androidTurn == .upsideDown)
    }

    @Test func theRunsEndPutsTheViewsUpright() {
        let model = Self.model()
        model.androidTurned(to: .right)
        model.androidTurnEnded()
        #expect(model.androidTurn == .upright)
    }

    // MARK: The edge the keys are on

    @Test func theCardsLeaveRoomForTheKeysOnTheGlassEdgeTheyAreOn() {
        let model = Self.model()
        #expect(model.sideKeysGlassEdge == nil, "keys that report no edge have none")
        model.session.keysEdge = .left
        #expect(model.sideKeysGlassEdge == .left)
        model.session.keysEdge = .right
        #expect(model.sideKeysGlassEdge == .right)
        model.session.keysEdge = .bottom
        #expect(model.sideKeysGlassEdge == nil, "keys along the bottom are not on a side")
    }

    @Test func theKeyBarIsNoKeysOnAnEdge() {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.voiceOverRunning = { true }
        model.screenReaderWatchInterval = .seconds(3)
        model.refreshPlan()
        model.start(.normal)
        model.finishBoot(model.bootKind(.normal))
        model.followVoiceOver()
        model.followRunForKeyBar()
        #expect(model.keyBarShown, "VoiceOver runs: the key bar stands in for the side keys")
        // The side keys keep their side while the bar is up, but they are not drawn.
        model.session.keysOnAnEdge = true
        model.session.keysSide = .left
        #expect(model.sideKeysGlassEdge == nil, "the bar is at the bottom, whatever side the keys last had")
    }

    // MARK: The reading ranks

    /// Two cards in one stack, each an accessibility container of its own, whose words carry the shared modifiers'
    /// ranks; the close is in the card's top corner, where the glass's order reads it first.
    private struct Stack: View {
        private func card(_ number: Int) -> some View {
            VStack(alignment: .leading) {
                HStack {
                    Spacer()
                    Button {
                    } label: {
                        Text("X\(number)").noticeButtonWords()
                    }.buttonStyle(.bordered).turnedReadingOrder(TurnedReadingRank.close)
                }
                Text("T\(number)").noticeTitleText()
                Text("L\(number)").noticeBodyText()
                Button {
                } label: {
                    Text("B\(number)").noticeButtonWords()
                }.buttonStyle(.bordered)
            }
            .accessibilityElement(children: .contain)
        }

        var body: some View {
            VStack(alignment: .leading) {
                card(1)
                card(2)
            }
        }
    }

    @Test(arguments: turns)
    func theRanksOfACardsWordsOrderThemAsThePersonReadsThemInEveryTurn(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(rootView: Stack().environment(\.androidTurn, turn).frame(width: 300))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        try await Task.sleep(for: .milliseconds(300))
        let order = FoldSessionHostingTests.labelledNodes(in: controller.view).compactMap(\.accessibilityLabel)
        for number in 1...2 {
            let title = try #require(order.firstIndex(of: "T\(number)"))
            let line = try #require(order.firstIndex(of: "L\(number)"))
            let button = try #require(order.firstIndex(of: "B\(number)"))
            let close = try #require(order.firstIndex(of: "X\(number)"))
            #expect(title < line && line < button && button < close, "\(turn): card \(number) reads \(order)")
        }
    }

    /// The session's cards as the notices' column draws them, in the layer that turns them, in the person's order from
    /// the top: the network notice, the graphics memory notice, the heat notice and the camera notice.
    private struct Cards: View {
        var body: some View {
            TurnedLayer {
                VStack(spacing: StatsPlacement.noticeGap) {
                    NetworkNoticeBanner(denial: .wifi, openSettings: {}, dismiss: {})
                    GraphicsNoticeBanner(dismiss: {})
                    ThermalNoticeBanner(ask: {}, dismiss: {})
                    CameraNoticeBanner(notice: .cameraOff, dismiss: {})
                }
            }
        }
    }

    @Test(arguments: turns)
    func voiceOverReadsTheCardsInThePersonsOrderFromTheTopAndEachCardsPartsAsHeReadsThemInEveryTurn(
        _ turn: AndroidTurn
    ) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(rootView: Cards().environment(\.androidTurn, turn))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        try await Task.sleep(for: .milliseconds(400))
        let order = FoldSessionHostingTests.labelledNodes(in: controller.view).compactMap(\.accessibilityLabel)
        let landmarks = [
            NetworkWords.title(for: .wifi), NetworkWords.text(for: .wifi).keepingTogether,
            NetworkWords.settingsLabel, NetworkWords.dismissLabel, GraphicsNotice.title,
            GraphicsNotice.detail.keepingTogether, GraphicsNotice.dismissLabel, ThermalNotice.text,
            ThermalNotice.dismissLabel, CameraWords.noticeTitle(for: .cameraOff),
            (CameraWords.noticeDetail(for: .cameraOff) ?? "").keepingTogether, NetworkWords.dismissLabel,
        ]
        var at = -1
        for landmark in landmarks {
            let found = order.enumerated().first { $0.offset > at && $0.element == landmark }
            let place = try #require(found, "\(turn): \(landmark) is not read after \(at) in \(order)").offset
            at = place
        }
    }

    // MARK: The touches that hold

    @Test func aTouchOnTheGuestsDisplayIsNotOneOnAndariumsOwnViews() {
        let own = UIView()
        let nested = UIView()
        own.addSubview(nested)
        #expect(OwnTouchRecognizer.isOwn(nested))
        #expect(OwnTouchRecognizer.isOwn(nil))
        let display = GuestMetalView(frame: .zero, device: nil)
        let above = UIView()
        display.addSubview(above)
        #expect(!OwnTouchRecognizer.isOwn(display))
        #expect(!OwnTouchRecognizer.isOwn(above), "a view over the display is on the display")
    }

    /// A finger that lies on `view`.
    private final class FingerOn: UITouch {
        private let on: UIView
        init(_ view: UIView) {
            on = view
            super.init()
        }
        override var view: UIView? { on }
    }

    @Test func theRecognizerReceivesOnlyTheFingersThatLieOnAndariumsOwnViews() {
        let recognizer = OwnTouchRecognizer(began: {}, ended: {}, lost: {})
        let own = UIView()
        let display = GuestMetalView(frame: .zero, device: nil)
        #expect(recognizer.gestureRecognizer(recognizer, shouldReceive: FingerOn(own)))
        #expect(!recognizer.gestureRecognizer(recognizer, shouldReceive: FingerOn(display)))
    }

    @Test func theRecognizerTellsEveryFingerThatComesDownEndsOrIsCancelledAndWhenItIsReset() {
        var told: [String] = []
        let recognizer = OwnTouchRecognizer(
            began: { told.append("down") }, ended: { told.append("up") }, lost: { told.append("lost") })
        let event = UIEvent()
        let fingers: Set<UITouch> = [UITouch(), UITouch()]
        recognizer.touchesBegan(fingers, with: event)
        #expect(told == ["down", "down"])
        recognizer.touchesEnded(fingers, with: event)
        recognizer.touchesCancelled(fingers, with: event)
        #expect(told == ["down", "down", "up", "up", "up", "up"])
        recognizer.reset()
        #expect(told.last == "lost")
    }

    @Test func theHostingControllerCountsFingersAndLosesThemWithItsRecognizer() throws {
        let model = Self.model()
        let controller = AndariumHostingController(rootView: Color.clear, model: model)
        controller.loadViewIfNeeded()
        let recognizer = try #require(
            controller.view.gestureRecognizers?.compactMap { $0 as? OwnTouchRecognizer }.first)
        #expect(!recognizer.cancelsTouchesInView, "a finger on a control reaches the control")
        model.ownTouchBegan()
        model.androidTurned(to: .left)
        #expect(model.androidTurn == .upright)
        recognizer.reset()
        #expect(model.androidTurn == .left, "the recognizer's reset is every finger gone")
    }

    // MARK: Where the glyphs go

    @Test func aSymbolSpinsToItsNewPlaceUnlessMotionIsReduced() {
        #expect(TurnedGlyph.animation(reduceMotion: true) == nil, "under Reduce Motion the symbol changes in place")
        #expect(TurnedGlyph.animation(reduceMotion: false) != nil)
    }

    /// The mass of a triangle that points up, from its centre, once `turnedGlyph` has turned it for `turn`: a point
    /// that looks up has its mass below the middle.
    private func massCentre(turn: AndroidTurn, rightToLeft: Bool = false) throws -> CGPoint {
        let triangle = Image(systemName: "triangle.fill")
            .resizable().scaledToFit().frame(width: 100, height: 100)
            .foregroundStyle(.black).turnedGlyph().environment(\.androidTurn, turn)
            .environment(\.layoutDirection, rightToLeft ? .rightToLeft : .leftToRight)
        let renderer = ImageRenderer(content: triangle)
        renderer.scale = 1
        let image = try #require(renderer.cgImage)
        let width = image.width
        let height = image.height
        var pixels = [UInt8](repeating: 0, count: width * height * 4)
        let context = try #require(
            CGContext(
                data: &pixels, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
        context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
        var sumX = 0.0
        var sumY = 0.0
        var count = 0.0
        for y in 0..<height {
            for x in 0..<width where pixels[(y * width + x) * 4 + 3] > 128 {
                sumX += Double(x)
                sumY += Double(y)
                count += 1
            }
        }
        try #require(count > 100, "nothing was drawn")
        return CGPoint(x: sumX / count - Double(width) / 2, y: sumY / count - Double(height) / 2)
    }

    @Test(arguments: turns, [false, true])
    func aKeysSymbolTurnsWithAndroidSoThatItReadsUprightToThePerson(_ turn: AndroidTurn, rightToLeft: Bool) throws {
        // The glass is turned a quarter to the person's left (`left`): their top is the glass's right, so a symbol that
        // looks up for them looks to the glass's right, and its mass lies on the glass's left. A right-to-left layout
        // turns it the same way.
        let centre = try massCentre(turn: turn, rightToLeft: rightToLeft)
        let toward: CGPoint =
            switch turn {
            case .upright: CGPoint(x: 0, y: 1)
            case .left: CGPoint(x: -1, y: 0)
            case .upsideDown: CGPoint(x: 0, y: -1)
            case .right: CGPoint(x: 1, y: 0)
            }
        let along = centre.x * toward.x + centre.y * toward.y
        let across = centre.x * toward.y - centre.y * toward.x
        #expect(
            along > 4 && abs(across) < 3, "\(turn)\(rightToLeft ? ", right to left" : ""): the mass is at \(centre)")
    }

    // MARK: The open keys

    @Test(arguments: turns)
    func theOpenKeysKeepTheirPlaceAndTheirVolumeKeysStillSendTheirKeys(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = TurnedViewsTests.Log()
        let actions = SideKeyActions(
            power: {}, powerHold: {}, volumeUp: { log.calls.append("up") }, volumeDown: { log.calls.append("down") },
            back: {}, home: {}, settings: {})
        let controller = UIHostingController(
            rootView: SideKeysOverlay(
                mode: .normal, lit: true, open: .constant(true), tip: SideKeysTip(offersInstall: false),
                actions: actions
            )
            .environment(\.androidTurn, turn).frame(width: 390, height: 700))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let found = await ScreenTree.eventually { () -> [String: NSObject]? in
            let nodes = FoldSessionHostingTests.labelledNodes(in: controller.view)
            let named = Dictionary(nodes.compactMap { node in node.accessibilityLabel.map { ($0, node) } }) {
                first, _ in first
            }
            return named["Volume up"] != nil && named["Volume down"] != nil ? named : nil
        }
        let nodes = try #require(found, "\(turn): the volume keys are not on screen")
        let up = try #require(nodes["Volume up"])
        let down = try #require(nodes["Volume down"])
        // The keys keep their place whatever Android's turn: the rocker's plus is above its minus on the glass.
        #expect(up.accessibilityFrame.midY < down.accessibilityFrame.midY, "\(turn): the rocker moved")
        #expect(up.accessibilityActivate())
        #expect(down.accessibilityActivate())
        #expect(log.calls == ["up", "down"], "\(turn): the keys sent \(log.calls)")
    }

    // MARK: The key bar's faces

    @Test(arguments: turns)
    func aFaceShowsItsNameOnlyWhileAndroidIsNotSideways(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let key = KeyBar.Key.home
        let controller = UIHostingController(
            rootView: BarFace(key: key).environment(\.androidTurn, turn).frame(width: 90, height: 56))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        try await Task.sleep(for: .milliseconds(300))
        let found = ScreenTree.nodes(in: controller.view).compactMap(\.accessibilityLabel)
        let sideways = turn == .left || turn == .right
        #expect(found.contains(key.label) == !sideways, "\(turn): \(found)")
    }

    @Test(arguments: turns)
    func everyKeyKeepsItsNameForVoiceOverWhateverTheFaceShows(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = TurnedViewsTests.Log()
        let actions = SideKeyActions(
            power: { log.calls.append("power") }, powerHold: {}, volumeUp: {}, volumeDown: {},
            back: {}, home: {}, settings: {}, overview: {})
        let controller = UIHostingController(
            rootView: SideKeysBar(recovery: false, actions: actions, volume: nil).environment(\.androidTurn, turn)
                .frame(width: 390, height: 300))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let keys = KeyBar.keys(recovery: false)
        let labels = await ScreenTree.eventually { () -> [String]? in
            let found = ScreenTree.nodes(in: controller.view)
                .filter { $0.isAccessibilityElement }.compactMap(\.accessibilityLabel).filter { !$0.isEmpty }
            return found.count >= keys.count ? found : nil
        }
        #expect(labels == keys.map(\.label), "\(turn): the keys are read in their order by their own names")
    }

    private final class Log {
        var calls: [String] = []
    }

    // MARK: The Face ID control

    /// The accessibility nodes of a hosted session overlay in a `turn`, in the order VoiceOver goes through them.
    private func faceIDScreen(_ turn: AndroidTurn, in lease: HostWindow.Lease) async throws -> (
        nodes: [NSObject], frames: [String: CGRect]
    ) {
        let model = Self.model()
        model.faceID.biometry = .faceID
        model.faceIDRequestArrived(.scan, shown: 1)
        let container = UIViewController()
        lease.window.rootViewController = container
        let host = UIHostingController(
            rootView: SessionHud(stats: { EmptyView() }).environment(model).environment(\.androidTurn, turn))
        container.addChild(host)
        let holder = UIView(frame: CGRect(origin: .zero, size: Self.glass))
        container.view.addSubview(holder)
        host.view.frame = holder.bounds
        holder.addSubview(host.view)
        host.didMove(toParent: container)
        try await Task.sleep(for: .milliseconds(700))
        host.view.layoutIfNeeded()
        let nodes = FoldSessionHostingTests.labelledNodes(in: host.view)
        var frames: [String: CGRect] = [:]
        for node in nodes {
            guard let screen = holder.window?.screen else { continue }
            frames[node.accessibilityLabel ?? ""] = holder.convert(
                node.accessibilityFrame, from: screen.coordinateSpace)
        }
        host.willMove(toParent: nil)
        host.view.removeFromSuperview()
        host.removeFromParent()
        holder.removeFromSuperview()
        return (nodes, frames)
    }

    @Test(arguments: turns)
    func theFaceIDControlHangsFromThePersonsTopInEveryTurn(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = try await faceIDScreen(turn, in: lease)
        let use = try #require(
            screen.frames[FaceIDWords.use(Self.deviceName)], "no control among \(screen.frames.keys)")
        let glass = CGRect(origin: .zero, size: Self.glass)
        #expect(glass.contains(use), "\(turn): the control is at \(use)")
        // The control is near the edge that is the person's top, and as wide along it as it is tall across it.
        let edge: CGFloat
        switch turn {
        case .upright: edge = use.minY
        case .left: edge = glass.maxX - use.maxX
        case .upsideDown: edge = glass.maxY - use.maxY
        case .right: edge = use.minX
        }
        #expect(edge >= 0 && edge < 160, "\(turn): the control is \(edge) from the person's top: \(use)")
        let sideways = turn == .left || turn == .right
        #expect(sideways ? use.height > use.width : use.width > use.height, "\(turn): the control is \(use)")
    }

    @Test(arguments: turns)
    func voiceOverReadsTheControlsWordsThenTheButtonThenTheCloseInEveryTurn(_ turn: AndroidTurn) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let screen = try await faceIDScreen(turn, in: lease)
        let order = screen.nodes.compactMap(\.accessibilityLabel)
        let use = try #require(order.firstIndex(of: FaceIDWords.use(Self.deviceName)), "no button among \(order)")
        let close = try #require(order.firstIndex(of: FaceIDWords.notNow), "no close among \(order)")
        let title = try #require(order.firstIndex(of: FaceIDWords.scanTitle), "no title among \(order)")
        #expect(title < use && use < close, "\(turn): the order is \(order)")
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// The session's overlays in the two sideways turns: how far the first piece hangs from the glass edge that is the
/// person's top (the statistics capsule, or the first notice, card, pill or Paste card), with the side keys on that
/// edge or the other, in either layout direction; and that nothing on a piece that takes a touch lies under the closed
/// keys' touch frame. The numbers are `TurnedHudPlacement`'s and `ClosedKeysPlacement`'s own, which `AndariumCoreTests`
/// pins; these tests hold the views to them.
@MainActor
@Suite(.serialized)
struct TurnedGapTests {
    static let glass = CGSize(width: 390, height: 844)
    static let sideways: [AndroidTurn] = [.left, .right]

    /// A thing that hangs over Android's picture.
    enum Piece: CaseIterable, CustomStringConvertible {
        case pill, failure, faceID, paste, network, thermal

        var description: String {
            switch self {
            case .pill: "pill"
            case .failure: "failure card"
            case .faceID: "Face ID card"
            case .paste: "Paste card"
            case .network: "network card"
            case .thermal: "heat card"
            }
        }

        /// The buttons a card takes a touch on, by the words VoiceOver reads for them. The Paste card's own control is
        /// the system's view, which `Hosted.pasteControl` finds.
        func controls(_ model: AppModel) -> [String] {
            switch self {
            case .pill: []
            case .failure: [AndroidAppsWords.tryAgain, AndroidAppsWords.dismiss]
            case .faceID: [FaceIDWords.use(model.faceID.name), FaceIDWords.notNow]
            case .paste: [AndroidAppsWords.dismiss]
            case .network: [NetworkWords.settingsLabel, NetworkWords.dismissLabel]
            case .thermal: []
            }
        }
    }

    @MainActor
    private final class PasteStub: ClipboardPasting {
        func pasteControlActivated() -> Int? { nil }
        func pasteControlLoading(cancel: @escaping () -> Void) {}
        func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?) {}
    }

    private static func model(showing piece: Piece?, stats: Bool = false) -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.session.showStats = stats
        let app = ScriptedAndroidApps.installedApps[0]
        func request() -> AppOpenRequest? {
            _ = model.androidApps.open.request(
                app.component, label: app.label,
                in: AppOpenSituation(
                    phase: .running(.normal), plan: .normal, verdict: .allowed(.normal), holdsGuestFiles: false,
                    spacePaused: false),
                now: Date())
            return model.androidApps.open.pending?.request
        }
        switch piece {
        case nil: break
        case .pill?: _ = request()
        case .failure?:
            if let request = request() { model.androidApps.open.opened(.failed, for: request, now: Date()) }
        case .faceID?:
            model.faceID.biometry = .faceID
            model.faceIDRequestArrived(.scan, shown: 1)
        case .paste?:
            model.clipboardPaste = PasteStub()
            model.offerClipboardPaste()
        case .network?: model.previewNetworkNotice(.wifi)
        case .thermal?: model.previewThermalNotice()
        }
        return model
    }

    /// The session's overlays as `Live/SessionView` stacks them (the statistics and the notices, the Paste card the
    /// switch leaves upright, the keys over them) on a black glass, in the dark style: a card's own colour is then
    /// never black, and what shows is the pieces.
    private struct Overlays: View {
        let model: AppModel
        let turn: AndroidTurn
        let hud: Bool
        let keys: Bool

        var body: some View {
            let nothing = {}
            ZStack {
                GuestStandIn().ignoresSafeArea()
                if hud {
                    SessionHud(stats: { StatsOverlay(memoryMiB: 2048) })
                    UprightPasteCard()
                }
                if keys {
                    SideKeysOverlay(
                        mode: .normal, lit: true, open: .constant(false), tip: SideKeysTip(offersInstall: false),
                        actions: SideKeyActions(
                            power: nothing, powerHold: nothing, volumeUp: nothing, volumeDown: nothing, back: nothing,
                            home: nothing, settings: nothing))
                }
            }
            .environment(model).environment(\.androidTurn, turn).environment(\.colorScheme, .dark)
        }
    }

    /// What Android's picture is to a touch: a view of UIKit's under the overlays, which a touch reaches where no
    /// overlay takes it, black.
    private final class GuestView: UIView {}

    private struct GuestStandIn: UIViewRepresentable {
        func makeUIView(context: Context) -> GuestView {
            let view = GuestView()
            view.backgroundColor = .black
            return view
        }

        func updateUIView(_ view: GuestView, context: Context) {}
    }

    /// How far a point of a sideways turn's glass is from the glass edge that is the person's top.
    private static func depth(of point: CGPoint, turn: AndroidTurn) -> CGFloat {
        turn == .left ? glass.width - point.x : point.x
    }

    /// The overlays hosted on the glass, and what can be asked of them.
    private struct Hosted {
        let lease: HostWindow.Lease
        let controller: UIViewController
        let host: UIViewController
        let holder: UIView
        let turn: AndroidTurn

        init(
            _ model: AppModel, turn: AndroidTurn, rightToLeft: Bool = false, hud: Bool = true, keys: Bool = false,
            in lease: HostWindow.Lease
        ) async throws {
            self.lease = lease
            self.turn = turn
            model.androidTurned(to: turn)
            let container = UIViewController()
            lease.window.rootViewController = container
            let host = UIHostingController(rootView: Overlays(model: model, turn: turn, hud: hud, keys: keys))
            if rightToLeft { host.traitOverrides.layoutDirection = .rightToLeft }
            container.addChild(host)
            let holder = UIView(frame: CGRect(origin: .zero, size: TurnedGapTests.glass))
            container.view.addSubview(holder)
            host.view.frame = holder.bounds
            holder.addSubview(host.view)
            host.didMove(toParent: container)
            controller = container
            self.host = host
            self.holder = holder
            try await Task.sleep(for: .milliseconds(900))
            host.view.layoutIfNeeded()
        }

        func end() {
            host.willMove(toParent: nil)
            host.view.removeFromSuperview()
            host.removeFromParent()
            holder.removeFromSuperview()
        }

        /// The glass frames of the labelled accessibility elements.
        func frames() -> [(label: String, frame: CGRect)] {
            host.view.layoutIfNeeded()
            return FoldSessionHostingTests.labelled(in: host.view, relativeTo: holder).map { ($0.label, $0.frame) }
        }

        func frame(of label: String) -> CGRect? {
            frames().first { $0.label == label }?.frame
        }

        /// The safe area's inset at the glass edge that is the person's top.
        var topInset: CGFloat {
            let insets = host.view.safeAreaInsets
            switch turn {
            case .upright: return insets.top
            case .left: return insets.right
            case .upsideDown: return insets.bottom
            case .right: return insets.left
            }
        }

        /// The safe area's inset at the glass's left or right edge, which the keys keep to. The glass is a fixed size
        /// over the window, and a window with a strip beside its safe area, which the folding phone's cover keeps for
        /// its camera, reaches into it, as `topInset` does for the person's top.
        func sideInset(onTheLeft: Bool) -> CGFloat {
            onTheLeft ? host.view.safeAreaInsets.left : host.view.safeAreaInsets.right
        }

        /// How far each depth from the person's top is lit, along the glass's middle (the pieces hang from the middle
        /// of the person's width) or `across` of it: the pixels that differ from the black glass. Index = whole points
        /// from the glass edge.
        func lit(across asked: CGFloat? = nil) -> [Bool] {
            let format = UIGraphicsImageRendererFormat()
            format.scale = 1
            format.preferredRange = .standard
            let size = TurnedGapTests.glass
            let image = UIGraphicsImageRenderer(bounds: holder.bounds, format: format).image { _ in
                _ = host.view.drawHierarchy(in: host.view.bounds, afterScreenUpdates: true)
            }
            guard let drawn = image.cgImage else { return [] }
            var bytes = [UInt8](repeating: 0, count: drawn.width * drawn.height * 4)
            bytes.withUnsafeMutableBytes { buffer in
                CGContext(
                    data: buffer.baseAddress, width: drawn.width, height: drawn.height, bitsPerComponent: 8,
                    bytesPerRow: drawn.width * 4, space: CGColorSpaceCreateDeviceRGB(),
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)?
                    .draw(drawn, in: CGRect(x: 0, y: 0, width: drawn.width, height: drawn.height))
            }
            let sideways = turn == .left || turn == .right
            let across = Int(asked ?? (sideways ? size.height : size.width) / 2)
            let reach = Int(sideways ? size.width : size.height)
            return (0..<reach).map { depth in
                (across - 12...across + 12).contains { other in
                    let (x, y): (Int, Int)
                    switch turn {
                    case .left: (x, y) = (Int(size.width) - 1 - depth, other)
                    case .right: (x, y) = (depth, other)
                    case .upright: (x, y) = (other, depth)
                    case .upsideDown: (x, y) = (other, Int(size.height) - 1 - depth)
                    }
                    let at = (y * drawn.width + x) * 4
                    return max(bytes[at], bytes[at + 1], bytes[at + 2]) > 10
                }
            }
        }

        /// How far from the glass's left or right edge the first lit point of the row at `y` is.
        func litAlong(row y: CGFloat, fromTheLeft: Bool) -> Int? {
            let format = UIGraphicsImageRendererFormat()
            format.scale = 1
            format.preferredRange = .standard
            let image = UIGraphicsImageRenderer(bounds: holder.bounds, format: format).image { _ in
                _ = host.view.drawHierarchy(in: host.view.bounds, afterScreenUpdates: true)
            }
            guard let drawn = image.cgImage else { return nil }
            var bytes = [UInt8](repeating: 0, count: drawn.width * drawn.height * 4)
            bytes.withUnsafeMutableBytes { buffer in
                CGContext(
                    data: buffer.baseAddress, width: drawn.width, height: drawn.height, bitsPerComponent: 8,
                    bytesPerRow: drawn.width * 4, space: CGColorSpaceCreateDeviceRGB(),
                    bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)?
                    .draw(drawn, in: CGRect(x: 0, y: 0, width: drawn.width, height: drawn.height))
            }
            let rows = (Int(y) - 20...Int(y) + 20)
            for depth in 0..<Int(TurnedGapTests.glass.width) {
                let x = fromTheLeft ? depth : drawn.width - 1 - depth
                if rows.contains(where: { row in
                    let at = (row * drawn.width + x) * 4
                    return max(bytes[at], bytes[at + 1], bytes[at + 2]) > 10
                }) {
                    return depth
                }
            }
            return nil
        }

        /// The depth of the first lit point at or beyond `from`.
        func firstLit(from: Int = 0, across: CGFloat? = nil) -> Int? {
            lit(across: across).enumerated().first { $0.offset >= from && $0.element }?.offset
        }

        /// The system's Paste control, in the glass's coordinates.
        func pasteControl() -> (view: UIView, frame: CGRect)? {
            func find(_ view: UIView) -> UIView? {
                if view is ClipboardPasteTarget { return view }
                for sub in view.subviews { if let found = find(sub) { return found } }
                return nil
            }
            guard let view = find(host.view) else { return nil }
            return (view, view.convert(view.bounds, to: holder))
        }

        /// What a touch at `point` of the glass reaches: the hit view, or nil.
        func hit(_ point: CGPoint) -> UIView? {
            host.view.hitTest(host.view.convert(point, from: holder), with: nil)
        }

        /// Puts the closed keys on the glass's left or right edge, as VoiceOver's actions move them (the layout's
        /// leading edge is the glass's right one where it runs right to left). Returns whether they are there.
        func putKeys(onTheLeft: Bool) async -> Bool {
            func onTheLeftNow() -> Bool { (frame(of: "Side keys")?.midX ?? 0) < TurnedGapTests.glass.width / 2 }
            if onTheLeftNow() != onTheLeft {
                _ = await moveKeys("Move to the left edge")
                if onTheLeftNow() != onTheLeft { _ = await moveKeys("Move to the right edge") }
            }
            return onTheLeftNow() == onTheLeft
        }

        /// Moves the closed side keys as VoiceOver's actions do. Returns whether the action was offered.
        func moveKeys(_ name: String) async -> Bool {
            host.view.layoutIfNeeded()
            let keys = FoldSessionHostingTests.labelledNodes(in: host.view).first {
                $0.accessibilityLabel == "Side keys"
            }
            guard let action = keys?.accessibilityCustomActions?.first(where: { $0.name == name }) else { return false }
            _ = action.actionHandler?(action)
            try? await Task.sleep(for: .milliseconds(450))
            host.view.layoutIfNeeded()
            return true
        }
    }

    /// The first piece hangs 20 points from the glass edge that is the person's top, as the cards and the pill do,
    /// whichever way Android is turned, which edge the keys are on and which way the layout runs.
    @Test(arguments: sideways, [false, true])
    func theFirstPieceHangsTwentyPointsFromThePersonsTop(_ turn: AndroidTurn, rightToLeft: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        for piece in Piece.allCases {
            for keysOnTheLeft in [false, true] {
                let model = Self.model(showing: piece)
                model.session.keysEdge = keysOnTheLeft ? .left : .right
                let shown = try await Hosted(model, turn: turn, rightToLeft: rightToLeft, in: lease)
                defer { shown.end() }
                // The Face ID card stands beside Android's prompt, not in the middle
                // (`TurnedHudPlacement.besidePrompt`): look along the middle of its button.
                let across = piece == .faceID ? try #require(shown.frame(of: piece.controls(model)[0])).midY : nil
                let first = try #require(shown.firstLit(across: across), "\(turn), \(piece): nothing is drawn")
                let expected = TurnedHudPlacement.sidewaysFirstPiece + shown.topInset
                #expect(
                    abs(CGFloat(first) - expected) <= 1.5,
                    "\(turn), keys \(keysOnTheLeft ? "left" : "right"), \(rightToLeft ? "RTL" : "LTR"), \(piece): the first piece is \(first) points from the edge"
                )
                model.endClipboardOffer()
            }
        }
    }

    /// The statistics capsule is the first piece when the statistics show: 20 points from the edge, and the notices
    /// hang below it, the capsule's height and the gap on.
    @Test(arguments: sideways, [false, true])
    func theCapsuleHangsTwentyPointsFromThePersonsTopAndTheNoticesBelowIt(
        _ turn: AndroidTurn, rightToLeft: Bool
    ) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = Self.model(showing: .network, stats: true)
        let shown = try await Hosted(model, turn: turn, rightToLeft: rightToLeft, keys: false, in: lease)
        defer { shown.end() }
        let memoryMiB = model.guest?.memoryMiB ?? Limits.defaultMemoryRangeMiB.lowerBound
        let spoken = model.session.readout.spoken(memoryMiB: memoryMiB, recovery: false)
        let capsule = try #require(shown.frame(of: spoken), "no capsule among \(shown.frames().map(\.label))")
        let near = Self.depth(of: CGPoint(x: capsule.minX, y: 0), turn: turn)
        let far = Self.depth(of: CGPoint(x: capsule.maxX, y: 0), turn: turn)
        // The capsule's frame is the whole capsule to VoiceOver on iOS 27 and only the figures inside it, centred in
        // the capsule, on iOS 26: the middle of the frame is the capsule's on both.
        let edge = (near + far) / 2 - shown.topInset - HudPlacement.capsuleHeight / 2
        #expect(abs(edge - TurnedHudPlacement.sidewaysFirstPiece) <= 1.5, "the capsule is \(edge) points from the edge")
        let below = edge + HudPlacement.capsuleHeight + HudPlacement.noticeGap + shown.topInset
        let notice = try #require(
            shown.firstLit(from: Int(below - HudPlacement.noticeGap + 2)), "no notice below the capsule")
        #expect(abs(CGFloat(notice) - below) <= 1.5, "the notice is \(notice) points from the edge, not \(below)")
    }

    /// Upright and upside down, the pieces hang where they did: the first notice 36 points from the top safe-area edge,
    /// or 72 below the statistics capsule, which is 24 from it.
    @Test(arguments: [AndroidTurn.upright, .upsideDown], [false, true])
    func theFirstPieceOfAnUprightTurnIsWhereItWas(_ turn: AndroidTurn, stats: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = Self.model(showing: .network, stats: stats)
        let shown = try await Hosted(model, turn: turn, in: lease)
        defer { shown.end() }
        let first = try #require(shown.firstLit(from: Int(shown.topInset)), "nothing is drawn")
        let expected = (stats ? HudPlacement.capsuleTop : HudPlacement.noticeTopAlone) + shown.topInset
        // The capsule is glass, which the pixels may not show: then the notice below it is the first thing lit.
        let notice = stats ? HudPlacement.capsuleTop + HudPlacement.capsuleHeight + HudPlacement.noticeGap : expected
        #expect(
            abs(CGFloat(first) - expected) <= 1.5 || abs(CGFloat(first) - (notice + shown.topInset)) <= 1.5,
            "\(turn), statistics \(stats): the first piece is \(first) points from the edge")
    }

    /// A card's buttons and close, and the Paste control, lie outside the closed keys' touch frame: while a notice is
    /// up and Android is sideways it is as wide as the keys' glass and its room (`ClosedKeysPlacement.touchWidth`),
    /// and the first piece starts where it ends.
    @Test(arguments: sideways, [false, true])
    func everyControlOfACardIsOutsideTheKeysTouchFrame(_ turn: AndroidTurn, rightToLeft: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        var reachable = 0
        var total = 0
        for piece in Piece.allCases {
            let model = Self.model(showing: piece)
            let shown = try await Hosted(model, turn: turn, rightToLeft: rightToLeft, keys: false, in: lease)
            defer { shown.end() }
            let touch = ClosedKeysPlacement.touchWidth(turn: turn, noticeShowing: model.noticesShowing)
            #expect(model.noticesShowing, "\(piece): no notice shows")
            for label in piece.controls(model) {
                let frame = try #require(
                    shown.frame(of: label), "\(turn), \(piece): no \(label) among \(shown.frames().map(\.label))")
                let edge = min(
                    Self.depth(of: CGPoint(x: frame.minX, y: 0), turn: turn),
                    Self.depth(of: CGPoint(x: frame.maxX, y: 0), turn: turn))
                total += 1
                if edge >= touch - 0.5 { reachable += 1 }
                #expect(
                    edge >= touch - 0.5,
                    "\(turn), \(piece): \(label) starts \(edge) points from the edge, the keys' touch frame reaches \(touch)"
                )
            }
            if piece == .paste, let control = shown.pasteControl() {
                let edge = min(
                    Self.depth(of: CGPoint(x: control.frame.minX, y: 0), turn: turn),
                    Self.depth(of: CGPoint(x: control.frame.maxX, y: 0), turn: turn))
                total += 1
                if edge >= touch - 0.5 { reachable += 1 }
                #expect(edge >= touch - 0.5, "\(turn): the Paste control starts \(edge) points from the edge")
            }
            model.endClipboardOffer()
        }
        #expect(reachable == total && total == 8, "\(reachable) of \(total) controls are outside the keys' touch frame")
    }

    /// The keys, in the place a drag leaves them over the Paste control, take no touch from it (iOS refuses a control
    /// that is covered): a touch on any part of the control reaches the control, at every place the keys can be moved
    /// to, in both sideways turns with the keys on the person's top edge.
    @Test(arguments: sideways, [false, true])
    func theKeysOverThePasteControlTakeNoTouchFromIt(_ turn: AndroidTurn, rightToLeft: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = Self.model(showing: .paste)
        // The person's top edge is the glass's right edge in a left turn and its left edge in a right turn: the keys
        // are on it.
        let shown = try await Hosted(model, turn: turn, rightToLeft: rightToLeft, keys: true, in: lease)
        defer { shown.end() }
        #expect(await shown.putKeys(onTheLeft: turn == .right))
        _ = await shown.moveKeys("Move up")
        _ = await shown.moveKeys("Move up")
        let control = try #require(shown.pasteControl(), "no Paste control")
        var overlapped = 0
        var reached = 0
        var places = 0
        while places < 8 {
            let keys = try #require(shown.frame(of: "Side keys"), "no keys")
            for length in [0.1, 0.5, 0.9] {
                for depthIn in [2.0, 6.0, control.frame.width / 2] {
                    let alongPerson = turn == .left ? control.frame.maxX - depthIn : control.frame.minX + depthIn
                    let point = CGPoint(x: alongPerson, y: control.frame.minY + control.frame.height * length)
                    guard keys.minY <= point.y && point.y <= keys.maxY else { continue }
                    overlapped += 1
                    if let view = shown.hit(point), view === control.view || view.isDescendant(of: control.view) {
                        reached += 1
                    }
                }
            }
            places += 1
            guard await shown.moveKeys("Move down") else { break }
        }
        #expect(overlapped >= 6, "the keys went over the control at only \(overlapped) points")
        #expect(reached == overlapped, "\(reached) of \(overlapped) touches over the keys reached the Paste control")
    }

    /// What the keys' hit shape is where a notice is up: the keys' glass and its room, and not the whole 36 points,
    /// while Android is sideways; the whole frame otherwise, and the narrow part is the one at the edge they keep to in
    /// either layout direction. A touch 28 points in from that edge, on the keys' row, reaches Android's picture under
    /// the narrow shape and stays with the keys under the whole one; a touch 6 points in is the keys' either way.
    @Test(arguments: [AndroidTurn.left, .right, .upright], [false, true])
    func theKeysTouchFrameIsNarrowWhereANoticeIsUpAndAndroidIsSideways(
        _ turn: AndroidTurn, rightToLeft: Bool
    ) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        for notice in [false, true] {
            let model = Self.model(showing: notice ? .thermal : nil)
            // The keys alone over the picture: no card is where the probes are.
            let shown = try await Hosted(model, turn: turn, rightToLeft: rightToLeft, hud: false, keys: true, in: lease)
            defer { shown.end() }
            let onTheLeft = turn == .right
            #expect(await shown.putKeys(onTheLeft: onTheLeft))
            let keys = try #require(shown.frame(of: "Side keys"), "no keys")
            let narrow = turn != .upright && notice
            let width = narrow ? ClosedKeysPlacement.neighbourInset : ClosedKeysPlacement.size.width
            #expect(ClosedKeysPlacement.touchWidth(turn: turn, noticeShowing: model.noticesShowing) == width)
            // VoiceOver's element is the touch frame: nothing of a card is under it either.
            #expect(abs(keys.width - width) < 0.6, "\(turn), notice \(notice): VoiceOver finds the keys at \(keys)")
            let inset = shown.sideInset(onTheLeft: onTheLeft)
            func reachesPicture(inFromTheEdge points: CGFloat) -> Bool {
                let x = onTheLeft ? inset + points : Self.glass.width - inset - points
                return shown.hit(CGPoint(x: x, y: keys.midY)) is GuestView
            }
            guard #available(iOS 27.1, *) else { continue }
            let words = "\(turn), \(rightToLeft ? "RTL" : "LTR"), notice \(notice), keys at \(keys)"
            #expect(!reachesPicture(inFromTheEdge: 6), "\(words): a touch on the keys reached the picture")
            #expect(
                reachesPicture(inFromTheEdge: 28) == narrow,
                "\(words): a touch 28 points in \(narrow ? "stayed with the keys" : "reached the picture")")
        }
    }

    /// Where the closed keys are drawn: the glass key's edge is `ClosedKeysPlacement.edgeInset` from the edge they keep
    /// to, the safe area's, in either layout direction.
    @Test(arguments: [false, true])
    func theClosedKeysAreDrawnAtTheGlassEdgeInEitherLayoutDirection(_ rightToLeft: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = Self.model(showing: nil)
        let shown = try await Hosted(model, turn: .upright, rightToLeft: rightToLeft, hud: false, keys: true, in: lease)
        defer { shown.end() }
        let keys = try #require(shown.frame(of: "Side keys"), "no keys")
        let onTheLeft = keys.midX < Self.glass.width / 2
        let drawn = try #require(shown.litAlong(row: keys.midY, fromTheLeft: onTheLeft), "nothing drawn")
        let expected = ClosedKeysPlacement.edgeInset + shown.sideInset(onTheLeft: onTheLeft)
        #expect(
            abs(CGFloat(drawn) - expected) <= 1.5,
            "\(rightToLeft ? "RTL" : "LTR"): the glass key is \(drawn) points from the edge, not \(expected), the keys' frame is \(keys)"
        )
    }
}

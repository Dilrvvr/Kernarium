// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What VoiceOver finds under a finger on a card over Android's picture: the card, not Android's screen, though the
/// screen is under it. The run is the application's own root with its keys up, the key bar that is always up on a phone
/// while VoiceOver runs or a folding display's own form of them (`SessionPlan.Keys`), and the question is UIKit's
/// accessibility hit test, the one VoiceOver asks. SwiftUI publishes its elements only while application
/// accessibility is on (`KeyBarAccessibilityTests`).
@MainActor
@Suite(.serialized)
struct CardTouchTests {
    enum Card: CaseIterable, Sendable {
        case faceID, network, graphics, heat, camera

        @MainActor func show(on model: AppModel) {
            switch self {
            case .faceID:
                model.faceIDRequestArrived(.scan)
                model.faceID.request?.stage = .notRecognized
            case .network: model.previewNetworkNotice(.cellular)
            case .graphics: model.previewGraphicsNotice()
            case .heat: model.previewThermalNotice()
            case .camera: model.previewCameraNotice()
            }
        }

        var identifier: String {
            switch self {
            case .faceID: "faceid-banner"
            case .network: "network-notice"
            case .graphics: "graphics-notice"
            case .heat: "thermal-notice"
            case .camera: "camera-notice"
            }
        }
    }

    /// A run on a phone, with the key bar up, in the test's window.
    private final class Run {
        let model: AppModel
        let lease: HostWindow.Lease

        init(readerOn: Bool = false, turn: AndroidTurn = .upright) async throws {
            let host = HostDevice(
                name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
                freeStorageBytes: 40_000_000_000)
            let system = SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
            model = AppModel(
                guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
                createRequirementBytes: 1)
            let driver = StubDriver(plan: .normal)
            let talkBack = ScreenReader.services[0]
            driver.screenReaderState = ScreenReaderState(
                installedService: talkBack, enabledServices: readerOn ? [talkBack] : [])
            model.driver = driver
            model.voiceOverRunning = { true }
            model.refreshPlan()
            model.start(.normal)
            model.finishBoot(model.bootKind(.normal))
            model.followVoiceOver()
            model.followRunForKeyBar()
            model.shownAndroidTurn = turn
            await model.refreshScreenReader()
            model.session.reader.card = nil
            lease = try await HostWindow.take()
            lease.window.rootViewController = AndariumHostingController(
                rootView: RootView(entry: AppEntry(overrides: LaunchOverrides())).environment(model), model: model)
            lease.window.layoutIfNeeded()
        }

        var elements: [NSObject] {
            guard let root = lease.window.rootViewController?.view else { return [] }
            return ScreenTree.distinctNodes(in: root).filter(\.isAccessibilityElement)
        }

        /// SwiftUI's containers: no elements, but UIKit goes through them to the elements.
        var boxes: [NSObject] {
            guard let root = lease.window.rootViewController?.view else { return [] }
            return ScreenTree.distinctNodes(in: root).filter { !($0 is UIView) && !$0.isAccessibilityElement }
        }

        var display: GuestDisplayElement? { elements.lazy.compactMap { $0 as? GuestDisplayElement }.first }

        /// The display's frame once it is no longer `old`.
        func frame(after old: CGRect) async -> CGRect? {
            await ScreenTree.eventually { () -> CGRect? in
                guard let frame = display?.accessibilityFrame, frame != old else { return nil }
                return frame
            }
        }

        /// The display's frame once it has been the same for a second. Just after the window is laid out it is still
        /// where the display was, so it is the frame at rest that the tests keep as the whole display.
        func frameAtRest() async -> CGRect? {
            var last: CGRect?
            var since = ContinuousClock.now
            return await ScreenTree.eventually {
                let frame = display?.accessibilityFrame
                if frame != last { (last, since) = (frame, .now) }
                return since.duration(to: .now) >= .seconds(1) ? frame : nil
            }
        }

        /// Whether the cards are over Android's picture: a folding display standing turned has them on the keys' half.
        var cardsAreOverAndroid: Bool {
            if case .deck = model.sessionPlan?.keys { false } else { true }
        }

        /// The display's frame once the cards that are up have their share of it, which is nothing on a deck.
        func frameUnderCards(_ whole: CGRect) async -> CGRect? {
            if cardsAreOverAndroid { return await frame(after: whole) }
            let frame = await frameAtRest()
            return frame == whole ? frame : nil
        }

        /// Whether the display has `whole` again.
        func wholeAgain(_ whole: CGRect) async -> Bool {
            await ScreenTree.eventually { display?.accessibilityFrame == whole ? true : nil } == true
        }

        /// The first element on screen whose identifier starts with `prefix`.
        func element(starting prefix: String) async -> NSObject? {
            guard let root = lease.window.rootViewController?.view else { return nil }
            return await ScreenTree.eventually {
                ScreenTree.first(in: root) { Self.identifier(of: $0)?.hasPrefix(prefix) == true }
            }
        }

        /// SwiftUI's own nodes have the identifier without conforming to `UIAccessibilityIdentification`.
        private static func identifier(of node: NSObject) -> String? {
            guard node.responds(to: #selector(getter: UIAccessibilityIdentification.accessibilityIdentifier)) else {
                return nil
            }
            return node.value(forKey: "accessibilityIdentifier") as? String
        }

        /// The card's container and its elements, once the card is up and at rest.
        func parts(of card: Card) async -> (frame: CGRect, parts: [NSObject])? {
            guard let root = lease.window.rootViewController?.view else { return nil }
            var last = CGRect.null
            return await ScreenTree.eventually {
                let container = ScreenTree.first(in: root) { Self.identifier(of: $0) == card.identifier }
                guard let container else { return nil }
                let parts = ScreenTree.distinctNodes(in: container).filter(\.isAccessibilityElement)
                let frame = parts.reduce(CGRect.null) { $0.union($1.accessibilityFrame) }
                defer { last = frame }
                return parts.count > 1 && frame == last ? (frame, parts) : nil
            }
        }

        /// With `cards` up and at rest: the controls and words that nothing is over, and points of Android's screen
        /// that nothing is over, on a grid.
        func targets(cards: [Card]) async -> (controls: [NSObject], points: [CGPoint])? {
            guard let display, let root = lease.window.rootViewController?.view else { return nil }
            let names = cards.map(\.identifier)
            var last: [CGRect] = []
            var since = ContinuousClock.now
            let rested = await ScreenTree.eventuallyTrue {
                let shown = names.compactMap { name in ScreenTree.first(in: root) { Self.identifier(of: $0) == name } }
                let now = elements.map(\.accessibilityFrame) + model.touchCovers
                if now != last || shown.count < names.count { (last, since) = (now, .now) }
                return since.duration(to: .now) >= .milliseconds(400)
            }
            guard rested else { return nil }
            let whole = display.accessibilityFrame
            let bar = model.session.openTextBarCovers
            // The column or row of keys a folding display has beside Android's picture.
            let beside: CGRect? =
                switch model.sessionPlan?.keys {
                case .rail(let frame), .deck(let frame): frame
                case .edge, nil: nil
                }
            // The message bar is over the cards. The statistics let touches through and have no control. While Android is
            // upside down the pieces share the key bar's place and are read first: its keys there are left out.
            let statistics = elements.first { $0.accessibilityLabel?.contains(Readout.unknownSpoken) == true }
            let capsule = statistics?.accessibilityFrame ?? .null
            let controls = elements.filter { element in
                guard element !== display, element !== statistics else { return false }
                let centre = CardTouchTests.centre(element.accessibilityFrame)
                let identifier = Self.identifier(of: element) ?? ""
                let covered = model.touchCovers.contains { $0.contains(centre) }
                if identifier.hasPrefix("text-message") { return true }
                if beside?.contains(centre) == true { return !bar.contains { $0.contains(centre) } }
                if identifier.hasPrefix("key-bar") { return !covered && !capsule.contains(centre) }
                return covered && !bar.contains { $0.contains(centre) }
            }
            // A piece's shadow and the room at its sides are left out.
            let taken =
                elements.filter { $0 !== display }.map { $0.accessibilityFrame.insetBy(dx: -30, dy: -30) }
                + model.touchCovers.map { $0.insetBy(dx: -30, dy: -30) }
            let grid = stride(from: whole.minX + 4, to: whole.maxX, by: 32).flatMap { x in
                stride(from: whole.minY + 4, to: whole.maxY, by: 24).map { CGPoint(x: x, y: $0) }
            }
            return (controls, grid.filter { point in !taken.contains { $0.contains(point) } })
        }

        /// What VoiceOver finds at a point of the screen.
        func touched(_ screenPoint: CGPoint) -> NSObject? {
            let window = lease.window
            let point = window.convert(screenPoint, from: window.screen.coordinateSpace)
            return window.accessibilityHitTest(point, event: nil) as? NSObject
        }

        /// Whether a finger on `part` finds it.
        func finds(_ part: NSObject) -> Bool {
            let found = touched(CardTouchTests.centre(part.accessibilityFrame))
            return found?.accessibilityLabel == part.accessibilityLabel
                && found?.accessibilityFrame == part.accessibilityFrame
        }
    }

    private static func centre(_ frame: CGRect) -> CGPoint { CGPoint(x: frame.midX, y: frame.midY) }

    /// Every element of `card` is what a finger on it finds.
    private func expectTheCardIsTouched(_ card: Card, _ run: Run, _ said: String) async throws {
        let (_, parts) = try #require(
            await run.parts(of: card), "\(said): no card: is ApplicationAccessibilityEnabled set?")
        // The card comes to rest a moment after it is there.
        _ = await ScreenTree.eventuallyTrue { parts.allSatisfy(run.finds) }
        for part in parts {
            let found = run.touched(Self.centre(part.accessibilityFrame))
            #expect(
                run.finds(part),
                "\(said): “\(part.accessibilityLabel ?? "")” is found as “\(found?.accessibilityLabel ?? "nothing")”")
        }
    }

    @Test(arguments: Card.allCases)
    func aFingerOnACardFindsTheCard(_ card: Card) async throws {
        let run = try await Run()
        defer { run.lease.give() }
        card.show(on: run.model)
        try await expectTheCardIsTouched(card, run, "\(card)")
        // The display knows of the card with the reader off too: iOS 26 has no other way to know it (on iOS 27 the
        // window's hit test knows it as well).
        let (place, _) = try #require(await run.parts(of: card))
        let covers = run.model.touchCovers
        #expect(covers.contains { $0.contains(place) }, "\(card) at \(place) is not among \(covers)")
        // Android's screen is there beside the card.
        let display = try #require(run.display)
        let foot = CGPoint(x: display.accessibilityFrame.midX, y: display.accessibilityFrame.maxY - 20)
        #expect(run.touched(foot) === display)
        try await expectTheReadingOrder(card, run, display)
    }

    /// The order VoiceOver reads in follows the form of the keys: a phone reads Android's screen first and a card last,
    /// a folding display reads the card first.
    private func expectTheReadingOrder(_ card: Card, _ run: Run, _ display: GuestDisplayElement) async throws {
        let order = run.elements.map(\.accessibilityLabel)
        let cards = try #require(await run.parts(of: card)).parts.map(\.accessibilityLabel)
        switch run.model.sessionPlan?.keys {
        case nil:
            #expect(order.first == display.accessibilityLabel, "\(card): read in the order \(order)")
            #expect(Array(order.suffix(cards.count)) == cards, "\(card): \(cards) are not read last in \(order)")
        case .rail, .deck:
            // The column or row of keys is read after Android's screen.
            #expect(
                Array(order.prefix(cards.count + 1)) == cards + [display.accessibilityLabel],
                "\(card): read in the order \(order)")
        case .edge:
            // The handle of the side keys is read before Android's screen.
            let handle = try #require(await run.element(starting: "side-keys"), "no side keys")
            #expect(
                order == cards + [handle.accessibilityLabel, display.accessibilityLabel],
                "\(card): read in the order \(order)")
        }
    }

    @Test(arguments: [AndroidTurn.left, .right, .upsideDown])
    func aFingerOnACardFindsItWithAndroidTurned(_ turn: AndroidTurn) async throws {
        let run = try await Run(turn: turn)
        defer { run.lease.give() }
        Card.faceID.show(on: run.model)
        try await expectTheCardIsTouched(.faceID, run, "\(turn)")
    }

    /// While Android's screen reader is on VoiceOver takes every touch in the display's frame, whatever is over it:
    /// the frame leaves the cards out while one is up, and is the whole display again after it.
    @Test(arguments: [AndroidTurn.upright, .left, .right, .upsideDown])
    func androidsScreenReaderLeavesTheCardsTheirTouches(_ turn: AndroidTurn) async throws {
        let run = try await Run(readerOn: true, turn: turn)
        defer { run.lease.give() }
        let whole = try #require(await run.frameAtRest(), "no display at rest")
        #expect(run.display?.accessibilityTraits == .allowsDirectInteraction)
        Card.faceID.show(on: run.model)
        let (card, _) = try #require(await run.parts(of: .faceID), "no card")
        let frame = try #require(await run.frameUnderCards(whole), "the display has \(whole) under the card at \(card)")
        #expect(!frame.intersects(card), "the display's \(frame) is under the card at \(card)")
        #expect(frame.width * frame.height > whole.width * whole.height / 2, "the display kept \(frame) of \(whole)")
        try await expectTheCardIsTouched(.faceID, run, "reader on, \(turn)")
        run.model.faceID.request = nil
        #expect(await run.wholeAgain(whole), "no frame back: \(String(describing: run.display?.accessibilityFrame))")
    }

    /// A finger beside a card, at each edge and in the corners finds Android's screen, in every turn, and on the card's
    /// place once it has gone.
    @Test(arguments: [AndroidTurn.upright, .left, .right, .upsideDown])
    func aFingerAwayFromACardFindsAndroidsScreen(_ turn: AndroidTurn) async throws {
        let run = try await Run(turn: turn)
        defer { run.lease.give() }
        let display = try #require(await ScreenTree.eventually { run.display })
        Card.faceID.show(on: run.model)
        let (card, _) = try #require(await run.parts(of: .faceID), "no card")
        let whole = display.accessibilityFrame
        // The card, its padding and the room its shadow takes.
        let taken = card.insetBy(dx: -30, dy: -30)
        let across = [whole.minX + 4, whole.minX + 12, whole.midX, whole.maxX - 12, whole.maxX - 4]
        let down = [
            whole.minY + 4, whole.minY + whole.height / 4, whole.midY, whole.maxY - whole.height / 4, whole.maxY - 4,
        ]
        // iOS 26 answers with the first box that has the point, though it is no element: the turned layer's, which is
        // read before the display, is its pieces' own.
        let boxes = run.boxes.map(\.accessibilityFrame).filter { $0.contains(card) }
        #expect(!boxes.isEmpty, "\(turn): the card at \(card) is in no box")
        var asked = 0
        // A folding display's closed side keys are on its edge, over Android's picture.
        let keys = run.model.touchCovers.filter { !$0.intersects(card) }
        for point in across.flatMap({ x in down.map { CGPoint(x: x, y: $0) } })
        where !taken.contains(point) && !keys.contains(where: { $0.contains(point) }) {
            asked += 1
            #expect(run.touched(point) === display, "\(turn): \(point) is not Android's (card at \(card))")
            if turn != .upright {
                #expect(!boxes.contains { $0.contains(point) }, "\(turn): \(point) is in a box of \(boxes)")
            }
        }
        #expect(asked > 8, "\(turn): only \(asked) points beside the card at \(card)")
        run.model.faceID.request = nil
        guard run.cardsAreOverAndroid else { return }
        // A card that hangs over the key bar leaves only the part over Android's picture.
        let there = CGPoint(x: card.midX, y: min(max(card.midY, whole.minY + 4), whole.maxY - 4))
        #expect(card.contains(there), "\(turn): the card \(card) is not over Android's picture \(whole)")
        #expect(
            await ScreenTree.eventually { run.touched(there) === display ? true : nil } == true,
            "\(turn): the card's place is not Android's after it went")
    }

    /// Two pieces that hang from the person's top at once.
    enum Pair: CaseIterable, Sendable {
        case statisticsAndCard, faceIDAndNotice, twoNotices

        var cards: [Card] {
            switch self {
            case .statisticsAndCard: [.faceID]
            case .faceIDAndNotice: [.faceID, .network]
            case .twoNotices: [.graphics, .camera]
            }
        }
    }

    /// With two pieces up, and the message bar closed and open, a finger on a control finds it, and one where nothing of
    /// Andarium's is finds Android's screen. iOS 26 answers with the first box that has the point, so no box may be larger
    /// than what it holds.
    @Test(arguments: [AndroidTurn.upright, .left, .right, .upsideDown], Pair.allCases)
    func aFingerFindsEveryControlAndAndroidBesideThem(_ turn: AndroidTurn, _ pair: Pair) async throws {
        let run = try await Run(turn: turn)
        defer { run.lease.give() }
        run.model.session.showStats = pair == .statisticsAndCard
        for card in pair.cards { card.show(on: run.model) }
        try await expectControlsAndAndroidAreFound(run, pair.cards, "\(turn), \(pair)")
        run.model.session.textMessage.open(sender: "Andarium")
        _ = try #require(await run.element(starting: "text-message-send"), "no message bar")
        try await expectControlsAndAndroidAreFound(run, pair.cards, "\(turn), \(pair), message bar")
    }

    private func expectControlsAndAndroidAreFound(_ run: Run, _ cards: [Card], _ said: String) async throws {
        let display = try #require(run.display)
        let (controls, points) = try #require(await run.targets(cards: cards), "\(said): not at rest")
        #expect(controls.count > 3, "\(said): only \(controls.count) controls")
        #expect(points.count > 10, "\(said): only \(points.count) points beside the pieces")
        for control in controls {
            let found = run.touched(Self.centre(control.accessibilityFrame))
            #expect(
                run.finds(control),
                "\(said): “\(control.accessibilityLabel ?? "")” is found as “\(found?.accessibilityLabel ?? "a box")”")
        }
        let missed = points.filter { run.touched($0) !== display }
        #expect(missed.isEmpty, "\(said): \(missed.count) of \(points.count) are not Android's: \(missed)")
    }

    /// The card's padding is the card's: a finger there touches no Android, and the reader's display ends where the
    /// card does.
    @Test func theCardsPaddingIsTheCards() async throws {
        let off = try await Run()
        Card.faceID.show(on: off.model)
        let (card, _) = try #require(await off.parts(of: .faceID), "no card")
        let padding = CGPoint(x: card.minX - 7, y: card.midY)
        #expect(await ScreenTree.eventuallyTrue { off.touched(padding) !== off.display }, "\(padding) is Android's")
        off.lease.give()

        let on = try await Run(readerOn: true)
        defer { on.lease.give() }
        let whole = try #require(await on.frameAtRest(), "no display at rest")
        Card.faceID.show(on: on.model)
        let (shown, _) = try #require(await on.parts(of: .faceID), "no card")
        let frame = try #require(await on.frameUnderCards(whole), "the display kept \(whole)")
        guard on.cardsAreOverAndroid else { return }
        // Just above the display is the card's still, and just inside it is Android's.
        #expect(frame.minY >= shown.maxY, "\(frame) starts in the card \(shown)")
        #expect(on.touched(CGPoint(x: shown.midX, y: frame.minY - 2)) !== on.display, "\(frame) under \(shown)")
        #expect(on.touched(CGPoint(x: shown.midX, y: frame.minY + 2)) === on.display, "\(frame) under \(shown)")
    }

    /// Two cards are both kept out of, and each still takes its own touches.
    @Test func theReadersDisplayKeepsOutOfEveryCard() async throws {
        let run = try await Run(readerOn: true)
        defer { run.lease.give() }
        let whole = try #require(await run.frameAtRest(), "no display at rest")
        Card.faceID.show(on: run.model)
        Card.network.show(on: run.model)
        let (first, _) = try #require(await run.parts(of: .faceID), "no Face ID card")
        let (second, _) = try #require(await run.parts(of: .network), "no network card")
        let frame = try #require(await run.frameUnderCards(whole), "the display kept \(whole)")
        for card in [first, second] {
            #expect(!frame.intersects(card), "the display's \(frame) is under the card at \(card)")
        }
        try await expectTheCardIsTouched(.faceID, run, "two cards")
        try await expectTheCardIsTouched(.network, run, "two cards")
    }

    /// The pill of an app being opened lets every touch through, so the reader keeps the whole display.
    @Test func theOpeningPillTakesNothingFromTheReader() async throws {
        let run = try await Run(readerOn: true)
        defer { run.lease.give() }
        let whole = try #require(await run.frameAtRest(), "no display at rest")
        let app = ScriptedAndroidApps.installedApps[0]
        _ = run.model.androidApps.open.request(
            app.component, label: app.label,
            in: AppOpenSituation(
                phase: .running(.normal), plan: .normal, verdict: .allowed(.normal), holdsGuestFiles: false,
                spacePaused: false),
            now: Date())
        #expect(run.model.noticesShowing)
        #expect(await run.element(starting: "app-open-pill") != nil, "no pill")
        try await Task.sleep(for: .milliseconds(500))
        #expect(run.display?.accessibilityFrame == whole, "the pill took the display's room")
    }

    /// The text message bar takes its own touches: the reader's display ends above it, and has its frame back once the
    /// bar closes.
    @Test func theMessageBarKeepsItsTouchesFromTheReader() async throws {
        let run = try await Run(readerOn: true)
        defer { run.lease.give() }
        let whole = try #require(await run.frameAtRest(), "no display at rest")
        run.model.session.textMessage.open(sender: "Andarium")
        let send = try #require(await run.element(starting: "text-message-send"), "no message bar")
        _ = try #require(await run.frame(after: whole), "the display kept \(whole)")
        // The bar is up before its keyboard, which lifts it a moment later.
        let frame = try #require(await run.frameAtRest(), "the display's frame did not come to rest")
        #expect(frame.maxY <= send.accessibilityFrame.minY, "the display's \(frame) is under the bar")
        #expect(frame.minY == whole.minY && frame.height > 100, "the display kept \(frame) of \(whole) above the bar")
        for prefix in ["text-message-close", "text-message-sender", "text-message-text", "text-message-send"] {
            let part = try #require(await run.element(starting: prefix))
            #expect(!frame.intersects(part.accessibilityFrame), "the display's \(frame) is under \(prefix)")
        }
        _ = run.model.session.textMessage.close()
        #expect(await run.wholeAgain(whole), "no frame back: \(String(describing: run.display?.accessibilityFrame))")
    }

    /// Over Settings, an alert and the reader's own card the reader's display has no room at all, and it has its frame
    /// back after each.
    @Test func whatIsOverTheWholeScreenLeavesTheReaderNothing() async throws {
        let run = try await Run(readerOn: true)
        defer { run.lease.give() }
        // The alert waits while the run's start is still being spoken.
        run.model.endRunSentenceHold()
        let whole = try #require(await run.frameAtRest(), "no display at rest")
        // The element is kept while it is covered, and a card that keeps VoiceOver's focus leaves it out of the tree:
        // its frame is read from the element itself, so that a display that lost it would fail here.
        let display = try #require(run.display)
        #expect(whole.width * whole.height > 0, "the display had no room to begin with")
        let covers: [(String, @MainActor (AppModel) -> Void, @MainActor (AppModel) -> Void)] = [
            // (`.ask` is put away while the reader is on; this one stays.)
            ("the reader's card", { $0.session.reader.card = .unavailable }, { $0.session.reader.card = nil }),
            ("Settings", { $0.sessionSettingsOpen = true }, { $0.sessionSettingsOpen = false }),
            (
                "an alert", { $0.alert = AppAlert(title: "Title", message: "Words") },
                { model in if let alert = model.alert { model.answerAlert(alert.id) } }
            ),
        ]
        for (name, show, hide) in covers {
            show(run.model)
            let gone = await ScreenTree.eventually { () -> Bool? in
                display.accessibilityFrame.width * display.accessibilityFrame.height == 0 ? true : nil
            }
            #expect(gone == true, "\(name): the display keeps \(display.accessibilityFrame)")
            hide(run.model)
            #expect(
                await run.wholeAgain(whole),
                "\(name): no frame back: \(String(describing: run.display?.accessibilityFrame))")
        }
    }

    /// The side keys give the frame they take, closed or open, and the open ones keep VoiceOver's focus.
    @Test(arguments: [false, true])
    func theSideKeysGiveTheirFrame(open: Bool) async throws {
        let covers = TouchCovers()
        let run = try await Run()
        defer { run.lease.give() }
        run.model.voiceOverIsOn = true
        let keys = SideKeysOverlay(
            mode: .normal, lit: true, open: .constant(open), tip: SideKeysTip(offersInstall: false),
            actions: SideKeyActions(
                power: {}, powerHold: {}, volumeUp: {}, volumeDown: {}, back: {}, home: {}, settings: {})
        )
        .frame(width: 390, height: 700)
        .collectsTouchCovers(in: covers)
        let controller = ScreenTree.host(keys, model: run.model, in: run.lease)
        let frame = try #require(
            await ScreenTree.eventually { covers.places.count == 1 ? covers.places.first : nil },
            "the keys gave \(covers.places)")
        #expect(frame.maxX > 300 && frame.width < 390 / 2, "\(frame) is not on the right edge")
        guard open else {
            #expect(abs(frame.height - ClosedKeysPlacement.size.height) < 1, "\(frame)")
            return
        }
        let power = await ScreenTree.eventually {
            ScreenTree.first(in: controller.view) { $0.accessibilityLabel == KeyBar.Key.power.label }
        }
        let key = try #require(power, "no Power key")
        #expect(frame.insetBy(dx: -1, dy: -1).contains(key.accessibilityFrame), "\(key.accessibilityFrame) of \(frame)")
        let modal = await ScreenTree.eventually {
            ScreenTree.first(in: controller.view) { $0.accessibilityViewIsModal }
        }
        #expect(modal != nil, "the open keys do not keep VoiceOver's focus")
    }

    /// A column of cards too tall for its room scrolls and takes every touch in it, so its own frame stands for those
    /// of its cards.
    @Test(arguments: [(300.0, 1), (900.0, 8)])
    func aScrollingColumnGivesItsOwnFrame(height: Double, frames: Int) async throws {
        let covers = TouchCovers()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let column = NoticeColumn {
            VStack(spacing: 8) {
                ForEach(0..<8, id: \.self) { _ in
                    Color.blue.frame(height: 90).frame(maxWidth: NoticeBacking.cardWidth).noticeBacking()
                }
            }
        }
        .frame(width: 390, height: height)
        .collectsTouchCovers(in: covers)
        lease.window.rootViewController = UIHostingController(rootView: column)
        #expect(
            await ScreenTree.eventually { covers.places.count == frames ? true : nil } == true,
            "the column of \(height) gave \(covers.places)")
        if frames == 1, let scroll = covers.places.first {
            // The room the cards' shadow needs is above and below the scroll view's own frame.
            #expect(abs(scroll.height - (height + 2 * NoticeBacking.shadowRoom)) < 1, "\(scroll)")
        }
    }

    /// A card that gave way to another request while the notices' column scrolled is there when the column is plain
    /// again, as Android's turns make it, and none is left over.
    @Test(arguments: [0, 20, 400]) func aColumnThatChangesItsFormKeepsItsCards(pause: Int) async throws {
        let covers = TouchCovers()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        func column(height: CGFloat, request: Int) -> some View {
            NoticeColumn {
                VStack(spacing: 8) {
                    ForEach(0..<4, id: \.self) { number in
                        Color.blue.frame(height: 90).frame(maxWidth: NoticeBacking.cardWidth).noticeBacking()
                            .id(number == 0 ? request : -number)
                    }
                }
            }
            .frame(width: 390, height: height)
            .collectsTouchCovers(in: covers)
        }
        let host = UIHostingController(rootView: column(height: 700, request: 1))
        lease.window.rootViewController = host
        #expect(await ScreenTree.eventuallyTrue { covers.places.count == 4 }, "at first \(covers.places)")
        for (height, request) in [(200, 1), (200, 2), (700, 2), (200, 3), (700, 4)] as [(CGFloat, Int)] {
            host.rootView = column(height: height, request: request)
            if pause > 0 { try await Task.sleep(for: .milliseconds(pause)) }
        }
        #expect(await ScreenTree.eventuallyTrue { covers.places.count == 4 }, "\(covers.places)")
        host.rootView = column(height: 200, request: 4)
        #expect(await ScreenTree.eventuallyTrue { covers.places.count == 1 }, "\(covers.places)")
    }

    /// Steps down one after the other, all in the update of the first one.
    private struct Steps: View {
        static let last = 6
        static let height: CGFloat = 40
        let start: AsyncStream<Void>
        @State private var step = 0

        var body: some View {
            Color.blue.frame(width: 120, height: Self.height)
                .takesTouchesFromAndroid()
                .offset(y: CGFloat(step) * Self.height)
                .background {
                    ForEach(1..<Self.last, id: \.self) { number in
                        Color.clear.onChange(of: step >= number) { step = number + 1 }
                    }
                }
                .task { for await _ in start { step = 1 } }
                .frame(width: 390, height: 600, alignment: .top)
        }
    }

    /// Several changes in one moment leave a view's place right: it is asked for, and no report of it can be lost
    /// (SwiftUI drops the third one within a frame).
    @Test func aViewThatMovesSeveralTimesInOneFrameIsWhereItCameToRest() async throws {
        let covers = TouchCovers()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (start, go) = AsyncStream.makeStream(of: Void.self)
        lease.window.rootViewController = UIHostingController(
            rootView: Steps(start: start).collectsTouchCovers(in: covers))
        let first = try #require(await ScreenTree.eventually { covers.places.first }, "the view is not there")
        go.yield()
        let rest = first.offsetBy(dx: 0, dy: CGFloat(Steps.last) * Steps.height)
        #expect(
            await ScreenTree.eventuallyTrue { covers.places == [rest] }, "\(covers.places) from \(first), not \(rest)")
        lease.window.rootViewController = nil
        #expect(await ScreenTree.eventuallyTrue { covers.places.isEmpty }, "\(covers.places) stayed")
    }

    /// The display is not updated because a card comes, changes its height or goes, or, with Android's screen reader
    /// off, the message bar opens: an update is work for every frame of a drag, and used to count as a new layout of
    /// Android's screen.
    @Test func whatIsOverTheDisplayChangesNothingOfIt() async throws {
        @MainActor final class Seen { var changes = 0 }
        let seen = Seen()
        let run = try await Run()
        defer { run.lease.give() }
        // At rest: a folding display is read after the window is laid out, and the keys then change their form.
        _ = try #require(await run.frameAtRest(), "no display at rest")
        let display = try #require(run.display)
        let described = GuestLayer.accessibility(of: run.model)
        // A folding display's side keys cover their place all along.
        let covers = run.model.touchCovers
        withObservationTracking {
            _ = GuestLayer.accessibility(of: run.model)
        } onChange: { [seen] in
            MainActor.assumeIsolated { seen.changes += 1 }
        }
        Card.faceID.show(on: run.model)
        let (card, _) = try #require(await run.parts(of: .faceID), "no card")
        #expect(run.touched(Self.centre(card)) !== display)
        run.model.faceID.request?.stage = .waiting
        run.model.session.textMessage.open(sender: "Andarium")
        _ = try #require(await run.element(starting: "text-message-send"), "no message bar")
        run.model.faceID.request = nil
        _ = run.model.session.textMessage.close()
        #expect(await ScreenTree.eventuallyTrue { run.model.touchCovers == covers }, "\(run.model.touchCovers) stayed")
        #expect(run.touched(Self.centre(display.accessibilityFrame)) === display)
        #expect(seen.changes == 0 && GuestLayer.accessibility(of: run.model) == described)
    }
}

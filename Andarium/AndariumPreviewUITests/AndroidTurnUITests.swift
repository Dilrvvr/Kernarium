// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import UIKit
import XCTest

/// The views over Android's picture while Android is turned, in the Simulator preview (`-androidTurn left|right|down`,
/// and `-androidTurnAfter <ms>` for a turn while the screen is up): a card hangs from the person's top edge, whichever
/// glass edge that is, with its words read in order and its controls where a tap reaches them; the Paste control still
/// pastes without iOS asking; the open keys stay where they are and the closed ones come back whole; the status capsule
/// hangs from the person's top. Each scenario leaves a picture among the test's attachments. What only a phone shows
/// (what iOS does with a turned Paste control, VoiceOver's voice, the system Face ID sheet) is named in the Andarium
/// README.
///
/// An iPad's interface turns with the device, so the host drives Android's rotation and the views are drawn for the
/// interface, whatever turn the preview mocks (`AppModel.androidTurn`). On an iPad each test states what the views do
/// then: they stay as the interface is, which turns when the iPad is turned onto its side.
final class AndroidTurnUITests: XCTestCase {
    private static let turns = ["left", "right", "down"]

    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(
        _ screen: String, turn: String? = nil, after: Int? = nil, keysFadeTo opacity: Int? = nil,
        keysWait wait: Int = 4,
        extra: [String] = []
    ) -> XCUIApplication {
        let app = XCUIApplication()
        var arguments = previewTestLanguage + ["-screen", screen] + extra
        if let turn { arguments += ["-androidTurn", turn] }
        if let after { arguments += ["-androidTurnAfter", String(after)] }
        if let opacity { arguments += ["-sideKeysIdleOpacity", String(opacity), "-sideKeysIdleDelay", String(wait)] }
        app.launchArguments = arguments
        app.launchEnvironment["KERNARIUM_AUDIO_OUTPUT"] = "null"
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    private var pad: Bool { UIDevice.current.userInterfaceIdiom == .pad }

    /// The turn the views draw for while the preview holds Android at `turn`: that turn on a phone, upright on an iPad.
    private func drawn(_ turn: String?) -> String? { pad ? nil : turn }

    private func sideways(_ turn: String?) -> Bool { turn == "left" || turn == "right" }

    private func element(_ app: XCUIApplication, _ identifier: String) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    private func picture(_ name: String) {
        let attachment = XCTAttachment(screenshot: XCUIScreen.main.screenshot())
        attachment.name = name
        attachment.lifetime = .keepAlways
        add(attachment)
    }

    /// How far a frame is from the edge of the glass that is the person's top for `turn`.
    private func distanceFromTop(_ frame: CGRect, turn: String?, glass: CGRect) -> CGFloat {
        switch turn {
        case "left": return glass.maxX - frame.maxX
        case "right": return frame.minX - glass.minX
        case "down": return glass.maxY - frame.maxY
        default: return frame.minY - glass.minY
        }
    }

    /// iOS asks "Allow Paste" in SpringBoard when it refuses a Paste control's tap.
    private func pasteAlertAppears(timeout: TimeInterval) -> Bool {
        XCUIApplication(bundleIdentifier: "com.apple.springboard").alerts.firstMatch.waitForExistence(timeout: timeout)
    }

    // MARK: Cards

    @MainActor
    func testTheNoticeCardHangsFromThePersonsTopAndItsButtonIsTappedInEveryTurn() {
        for turn in [nil] + Self.turns.map(Optional.some) {
            let app = launch("session-graphics-notice", turn: turn)
            let card = element(app, "graphics-notice")
            XCTAssertTrue(card.waitForExistence(timeout: 20), "\(turn ?? "upright"): no card")
            // The card takes its place with the turn at the start, and a fade of its own shows nothing of it before.
            sleep(1)
            // The card's own frame is the union of its parts and its backing; its words show where it is.
            let words = card.staticTexts.firstMatch
            let glass = app.windows.firstMatch.frame
            XCTAssertTrue(
                glass.contains(words.frame), "\(turn ?? "upright"): the words are at \(words.frame) in \(glass)")
            let distance = distanceFromTop(words.frame, turn: drawn(turn), glass: glass)
            XCTAssertTrue(
                (0..<150).contains(distance), "\(turn ?? "upright"): the words are \(distance) from the person's top")
            XCTAssertEqual(
                words.frame.height > words.frame.width, sideways(drawn(turn)),
                "\(turn ?? "upright"): the words lie the wrong way")
            picture("notice-\(turn ?? "upright")")
            // A tap on the button, where the person sees it, dismisses the card.
            card.buttons["graphics-notice-dismiss"].firstMatch.tap()
            XCTAssertTrue(card.waitForNonExistence(timeout: 5), "\(turn ?? "upright"): Dismiss left the card up")
            app.terminate()
        }
    }

    @MainActor
    func testACardUpWhenAndroidTurnsTurnsWithItAndKeepsItsButton() {
        let app = launch("session-graphics-notice", turn: "left", after: 2500)
        let card = element(app, "graphics-notice")
        XCTAssertTrue(card.waitForExistence(timeout: 20), "no card")
        let words = card.staticTexts.firstMatch
        XCTAssertTrue(words.frame.width > words.frame.height, "the words are not upright before the turn")
        picture("turn-before")
        let glass = app.windows.firstMatch.frame
        if pad {
            // The turn comes 2.5 s after the screen is up: the card is where it was, as the interface is.
            sleep(5)
            XCTAssertTrue(words.frame.width > words.frame.height, "an iPad's card turned with Android")
            let distance = distanceFromTop(words.frame, turn: nil, glass: glass)
            XCTAssertTrue((0..<150).contains(distance), "the card is \(distance) from the interface's top")
        } else {
            let turned = NSPredicate { _, _ in
                self.distanceFromTop(words.frame, turn: "left", glass: glass) < 150
                    && words.frame.height > words.frame.width
            }
            expectation(for: turned, evaluatedWith: nil)
            waitForExpectations(timeout: 15)
            sleep(1)
        }
        picture("turn-after")
        card.buttons["graphics-notice-dismiss"].firstMatch.tap()
        XCTAssertTrue(card.waitForNonExistence(timeout: 5), "Dismiss left the card up")
    }

    // MARK: Reading order

    /// What VoiceOver reads of the screen, in order: the accessibility tree, depth first, of the elements that have
    /// words or an identifier of their own.
    private struct Read {
        let identifier: String
        let label: String
        let type: XCUIElement.ElementType
    }

    private func readingOrder(of app: XCUIApplication) throws -> [Read] {
        var found: [Read] = []
        func walk(_ node: XCUIElementSnapshot) {
            if !node.identifier.isEmpty || !node.label.isEmpty {
                found.append(Read(identifier: node.identifier, label: node.label, type: node.elementType))
            }
            for child in node.children { walk(child) }
        }
        walk(try app.snapshot())
        return found
    }

    /// The position of the first element of `identifier`, or the first whose label contains `words`.
    private func place(_ order: [Read], identifier: String? = nil, words: String? = nil, after: Int = 0) -> Int? {
        order.indices.first { index in
            index >= after
                && (identifier.map { order[index].identifier == $0 } ?? false
                    || words.map { order[index].label.contains($0) } ?? false)
        }
    }

    /// Asserts that each of `parts` is found after the one before it.
    private func assertReadInOrder(
        _ order: [Read], _ parts: [(String, String?, String?)], turn: String?, card: String? = nil,
        file: StaticString = #filePath, line: UInt = #line
    ) {
        var at = 0
        var previous = ""
        for (name, identifier, words) in parts {
            guard let found = place(order, identifier: identifier, words: words, after: at) else {
                let reads = order.map { "\($0.identifier)|\($0.label)" }
                XCTFail(
                    "\(turn ?? "upright"): \(card.map { "\($0): " } ?? "")\(name) is not read after \(previous.isEmpty ? "the start" : previous): \(reads)",
                    file: file, line: line)
                return
            }
            at = found + 1
            previous = name
        }
    }

    @MainActor
    func testTheFailedOpenCardIsAsWideAsTheOtherCardsInEveryTurn() throws {
        for turn in [nil] + Self.turns.map(Optional.some) {
            let app = launch("session-notices", turn: turn)
            let network = element(app, "network-notice")
            XCTAssertTrue(network.waitForExistence(timeout: 20), "\(turn ?? "upright"): no notices")
            sleep(2)
            let failure = element(app, "app-open-banner")
            XCTAssertTrue(failure.exists, "\(turn ?? "upright"): no failed-open card")
            // The card's width is its size across the person's line: the glass's height while Android is sideways.
            let sideways = sideways(drawn(turn))
            let wide = { (frame: CGRect) in sideways ? frame.height : frame.width }
            XCTAssertEqual(
                wide(failure.frame), wide(network.frame), accuracy: 1.5,
                "\(turn ?? "upright"): the failed-open card keeps the others' width")
            picture("failure-width-\(turn ?? "upright")")
            app.terminate()
        }
    }

    @MainActor
    func testTheNoticesAreReadInThePersonsOrderFromTheTopInEveryTurn() throws {
        // The person sees, from the top: the capsule, the opening pill, the failed-open card, then the network,
        // graphics memory, heat and camera notices. VoiceOver goes through them in that order, and through each
        // card's parts as the person reads them (the title, the line, the card's main button, Dismiss), whichever way
        // Android is turned.
        continueAfterFailure = true
        for turn in [nil] + Self.turns.map(Optional.some) {
            let app = launch("session-notices", turn: turn, extra: ["-statsOn", "YES"])
            XCTAssertTrue(
                element(app, "network-notice").waitForExistence(timeout: 20), "\(turn ?? "upright"): no notices")
            sleep(2)
            let order = try readingOrder(of: app)
            assertReadInOrder(
                order,
                [
                    ("the capsule", nil, "CPU"), ("the pill", "app-open-pill", nil),
                    ("the failed-open card", "app-open-banner", nil), ("the network notice", "network-notice", nil),
                    ("the graphics notice", "graphics-notice", nil), ("the heat notice", "thermal-notice", nil),
                    ("the camera notice", "camera-off-notice", nil),
                ], turn: turn)
            let cards: [(String, [(String, String?, String?)])] = [
                (
                    "app-open-banner",
                    [
                        ("the title", nil, "didn’t open"), ("the line", nil, "took too long"),
                        ("Try again", "app-open-try-again", nil), ("Dismiss", "app-open-banner-dismiss", nil),
                    ]
                ),
                (
                    "network-notice",
                    [
                        ("the title", nil, "off for Andarium"), ("the line", nil, "Android is offline"),
                        ("Open Settings", "network-notice-settings", nil), ("Dismiss", "network-notice-dismiss", nil),
                    ]
                ),
                (
                    "graphics-notice",
                    [
                        ("the title", nil, "ran out of graphics memory"), ("the line", nil, "If an app looks broken"),
                        ("Dismiss", "graphics-notice-dismiss", nil),
                    ]
                ),
                (
                    "thermal-notice",
                    [("the words", "thermal-notice-ask", nil), ("Dismiss", "thermal-notice-dismiss", nil)]
                ),
                (
                    "camera-off-notice",
                    [
                        ("the title", nil, "Camera is off"), ("the line", nil, "Shut down the virtual machine"),
                        ("Dismiss", "camera-off-notice-dismiss", nil),
                    ]
                ),
            ]
            for (card, parts) in cards {
                guard let start = place(order, identifier: card) else {
                    XCTFail("\(turn ?? "upright"): \(card) is not in \(order.map(\.identifier))")
                    continue
                }
                assertReadInOrder(Array(order[start...]), parts, turn: turn, card: card)
            }
            picture("order-\(turn ?? "upright")")
            app.terminate()
        }
    }

    // MARK: Paste

    @MainActor
    func testThePasteControlPastesWithoutAPromptInEveryTurn() {
        for turn in Self.turns {
            UIPasteboard.general.string = "a few artificial words"
            let app = launch("session-clipboard-offer", turn: turn)
            let card = element(app, "clipboard-offer")
            XCTAssertTrue(card.waitForExistence(timeout: 20), "\(turn): no card")
            sleep(1)
            let glass = app.windows.firstMatch.frame
            let paste = element(app, "clipboard-offer-paste")
            let distance = distanceFromTop(paste.frame, turn: drawn(turn), glass: glass)
            XCTAssertTrue((0..<200).contains(distance), "\(turn): the control is \(distance) from the person's top")
            picture("paste-\(turn)")
            paste.tap()
            XCTAssertTrue(
                element(app, "clipboard-notice-sent").waitForExistence(timeout: 10),
                "\(turn): the tap did not deliver the text")
            XCTAssertFalse(pasteAlertAppears(timeout: 2), "\(turn): iOS asked to allow the paste")
            app.terminate()
        }
    }

    // MARK: Keys and capsule

    @MainActor
    func testTheOpenKeysStayWhereTheyAreWhileAndroidTurns() {
        let upright = launch("session-open")
        let power = upright.buttons["Power"].firstMatch
        XCTAssertTrue(power.waitForExistence(timeout: 20), "no Power key")
        sleep(1)
        let place = power.frame
        let settings = upright.buttons["Settings"].firstMatch.frame
        upright.terminate()
        for turn in Self.turns {
            let app = launch("session-open", turn: turn)
            let key = app.buttons["Power"].firstMatch
            XCTAssertTrue(key.waitForExistence(timeout: 20), "\(turn): no Power key")
            sleep(1)
            XCTAssertEqual(key.frame.midX, place.midX, accuracy: 1, "\(turn): Power moved sideways")
            XCTAssertEqual(key.frame.midY, place.midY, accuracy: 1, "\(turn): Power moved up or down")
            XCTAssertEqual(
                app.buttons["Settings"].firstMatch.frame.midY, settings.midY, accuracy: 1, "\(turn): Settings moved")
            picture("keys-\(turn)")
            app.terminate()
        }
    }

    /// The share of the element's pixels that are bright: the closed keys are white capsules on Android's screen, so
    /// whole they cover a good part of their frame and faded very little of it (`SideKeysIdleUITests`).
    private func brightShare(of element: XCUIElement) -> Double {
        guard let image = element.screenshot().image.cgImage else { return -1 }
        let width = image.width
        let height = image.height
        var bytes = [UInt8](repeating: 0, count: width * height * 4)
        let drawn = bytes.withUnsafeMutableBytes { raw -> Bool in
            guard
                let context = CGContext(
                    data: raw.baseAddress, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                    space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            else { return false }
            context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
            return true
        }
        guard drawn else { return -1 }
        var bright = 0
        for pixel in stride(from: 0, to: bytes.count, by: 4) {
            let luminance =
                0.299 * Double(bytes[pixel]) + 0.587 * Double(bytes[pixel + 1]) + 0.114 * Double(bytes[pixel + 2])
            if luminance >= 205 { bright += 1 }
        }
        return Double(bright) / Double(width * height)
    }

    /// Polls until the keys' bright share passes `test`, for at most `timeout` seconds; the last share seen.
    private func waitForShare(
        of element: XCUIElement, timeout: TimeInterval, _ test: (Double) -> Bool
    ) -> (met: Bool, share: Double) {
        let deadline = Date().addingTimeInterval(timeout)
        var seen = brightShare(of: element)
        while !test(seen), Date() < deadline {
            usleep(300_000)
            seen = brightShare(of: element)
        }
        return (test(seen), seen)
    }

    @MainActor
    func testTheFadedKeysComeBackWholeWhenAndroidTurns() throws {
        try XCTSkipIf(
            pad,
            "an iPad's views do not follow Android's turn; its own rotation brings the keys back (SideKeysIdleUITests)")
        // The keys wait four seconds, fade to the floor, and Android turns at sixteen: a turn shows the person where
        // the keys are, as a touch does.
        let app = launch("session", turn: "left", after: 16000, keysFadeTo: 20, keysWait: 4)
        let keys = element(app, "side-keys")
        XCTAssertTrue(keys.waitForExistence(timeout: 20), "no closed keys")
        let faded = waitForShare(of: keys, timeout: 12) { $0 >= 0 && $0 <= 0.03 }
        XCTAssertTrue(faded.met, "the keys did not fade (share \(faded.share))")
        let whole = waitForShare(of: keys, timeout: 20) { $0 >= 0.08 }
        XCTAssertTrue(whole.met, "the keys did not come back when Android turned (share \(whole.share))")
        picture("keys-after-turn")
    }

    // MARK: The key bar

    /// The level Android's own volume panel shows ("9 of 15"), while it is up.
    private func panelLevel(in app: XCUIApplication) -> Int? {
        let panel = element(app, "guest-volume-panel")
        guard panel.exists else { return nil }
        return (panel.value as? String).flatMap { $0.split(separator: " ").first.flatMap { Int($0) } }
    }

    private func waitForPanel(in app: XCUIApplication, _ condition: (Int) -> Bool) -> Int? {
        let deadline = Date().addingTimeInterval(15)
        while Date() < deadline {
            if let level = panelLevel(in: app), condition(level) { return level }
            Thread.sleep(forTimeInterval: 0.25)
        }
        return nil
    }

    /// A slide across the Volume key along `way` (a unit step on the glass), a little over a third of the key each side
    /// of its middle.
    private func slide(_ volume: XCUIElement, along way: CGVector) {
        let from = volume.coordinate(withNormalizedOffset: CGVector(dx: 0.5 - 0.35 * way.dx, dy: 0.5 - 0.35 * way.dy))
        let to = volume.coordinate(withNormalizedOffset: CGVector(dx: 0.5 + 0.35 * way.dx, dy: 0.5 + 0.35 * way.dy))
        from.press(forDuration: 0.05, thenDragTo: to)
    }

    @MainActor
    func testASlideOnTheKeyBarsVolumeGoesTowardThePersonsTopInEveryTurn() {
        // Toward the person's top is toward the glass's right while Android is turned left, its left while turned
        // right and its bottom when upside down; away from it is quieter.
        let ways: [(turn: String, toward: CGVector)] = [
            ("left", CGVector(dx: 1, dy: 0)), ("right", CGVector(dx: -1, dy: 0)), ("down", CGVector(dx: 0, dy: 1)),
        ]
        for (turn, turned) in ways {
            // An iPad's key bar is upright whatever the preview mocks: toward the person's top is up the glass.
            let toward = pad ? CGVector(dx: 0, dy: -1) : turned
            // VoiceOver is on as the run begins and stops two seconds in: the run keeps the bar, and the slide acts.
            let app = launch(
                "session", turn: turn, extra: ["-talkBack", "on", "-voiceOver", "YES", "-keyBarVoiceOverFlips", "2"])
            let volume = element(app, "key-bar-volume")
            XCTAssertTrue(volume.waitForExistence(timeout: 20), "\(turn): no Volume key")
            sleep(4)
            picture("keybar-\(turn)")
            slide(volume, along: toward)
            let raised = waitForPanel(in: app) { $0 > 9 }
            XCTAssertNotNil(raised, "\(turn): a slide toward the person's top did not raise Android's volume")
            slide(volume, along: CGVector(dx: -toward.dx, dy: -toward.dy))
            let lowered = waitForPanel(in: app) { $0 < (raised ?? 9) }
            XCTAssertNotNil(lowered, "\(turn): a slide away from the person's top did not lower it")
            app.terminate()
        }
    }

    @MainActor
    func testTheStatusCapsuleHangsFromThePersonsTopInEveryTurn() {
        for turn in Self.turns {
            let app = launch("session-stats", turn: turn)
            let stats = app.staticTexts["CPU"].firstMatch
            XCTAssertTrue(stats.waitForExistence(timeout: 20), "\(turn): no status capsule")
            sleep(1)
            let glass = app.windows.firstMatch.frame
            let distance = distanceFromTop(stats.frame, turn: drawn(turn), glass: glass)
            XCTAssertTrue((0..<140).contains(distance), "\(turn): the capsule is \(distance) from the person's top")
            picture("stats-\(turn)")
            app.terminate()
        }
    }

    // MARK: An iPad on its side

    @MainActor
    func testAnIPadOnItsSideDrawsForItsInterfaceWhateverAndroidsTurn() throws {
        try XCTSkipUnless(pad, "an iPhone's interface stays portrait")
        XCUIDevice.shared.orientation = .landscapeLeft
        addTeardownBlock {
            XCUIDevice.shared.orientation = .portrait
            // The next test starts upright only once the rotation has settled.
            Thread.sleep(forTimeInterval: 2)
        }
        let app = launch("session-graphics-notice", turn: "left")
        let card = element(app, "graphics-notice")
        XCTAssertTrue(card.waitForExistence(timeout: 20), "no card")
        sleep(2)
        let glass = app.windows.firstMatch.frame
        XCTAssertGreaterThan(glass.width, glass.height, "the iPad is not on its side")
        let words = card.staticTexts.firstMatch
        XCTAssertGreaterThan(words.frame.width, words.frame.height, "the words lie the wrong way")
        let distance = distanceFromTop(words.frame, turn: nil, glass: glass)
        XCTAssertTrue((0..<150).contains(distance), "the words are \(distance) from the interface's top")
        picture("ipad-on-its-side")
        card.buttons["graphics-notice-dismiss"].firstMatch.tap()
        XCTAssertTrue(card.waitForNonExistence(timeout: 5), "Dismiss left the card up")
    }

    @MainActor
    func testAPictureOfEachScreenInEachTurn() {
        for screen in ["session-closed-left", "session-faceid", "session-thermal-alert", "session-notices"] {
            for turn in [nil] + Self.turns.map(Optional.some) {
                let app = launch(screen, turn: turn)
                sleep(2)
                picture("\(screen)-\(turn ?? "upright")")
                app.terminate()
            }
        }
    }
}

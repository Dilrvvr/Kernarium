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
            let distance = distanceFromTop(words.frame, turn: turn, glass: glass)
            XCTAssertTrue(
                (0..<150).contains(distance), "\(turn ?? "upright"): the words are \(distance) from the person's top")
            let sideways = turn == "left" || turn == "right"
            XCTAssertEqual(
                words.frame.height > words.frame.width, sideways, "\(turn ?? "upright"): the words lie the wrong way")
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
        let turned = NSPredicate { _, _ in
            self.distanceFromTop(words.frame, turn: "left", glass: glass) < 150
                && words.frame.height > words.frame.width
        }
        expectation(for: turned, evaluatedWith: nil)
        waitForExpectations(timeout: 15)
        sleep(1)
        picture("turn-after")
        card.buttons["graphics-notice-dismiss"].firstMatch.tap()
        XCTAssertTrue(card.waitForNonExistence(timeout: 5), "Dismiss left the card up")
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
            let distance = distanceFromTop(paste.frame, turn: turn, glass: glass)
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
        for (turn, toward) in ways {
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
            let distance = distanceFromTop(stats.frame, turn: turn, glass: glass)
            XCTAssertTrue((0..<140).contains(distance), "\(turn): the capsule is \(distance) from the person's top")
            picture("stats-\(turn)")
            app.terminate()
        }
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

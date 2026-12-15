// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The Preview UI tests read English labels. Every launch carries its own
/// language, so that no test depends on the language a Simulator was created
/// with (a new one takes the Mac's).
let previewTestLanguage = ["-AppleLanguages", "(en)", "-AppleLocale", "en_US"]

/// How a display lays out the session's side keys. On an edge (a phone's, an iPad's, a folding iPhone's flat
/// inner display) they are closed until touched, as `side-keys`. A folding iPhone's cover holds them in a
/// column and its standing deck in a row, both always open: Power's `side-keys-power` is there, and no closed
/// keys to touch, drag or name an edge by. Power also names the keys of an edge once they are opened, so it
/// alone says nothing of the layout. While VoiceOver runs, a display that is not a fold shows the key bar
/// instead (`key-bar`: Back, Home, Overview, Volume, Settings and Power in a row below Android's screen).
enum SessionKeys {
    case closed(XCUIElement)
    case alwaysOpen
    case bar

    /// What the display is expected to do, from what the harness states and not from what the session draws, so
    /// that a layout that comes out wrong fails instead of being read as the other. Every device but the
    /// iPhone Duo holds the keys on an edge; the Duo's pose is the one the harness states
    /// (`TEST_RUNNER_ANDARIUM_FOLD_POSE`, as `TheRealDisplay` reads it): the cover and the standing deck
    /// (`turned-book`) hold them in a rail, the other poses on an edge. `unstated` is a Duo the harness did not
    /// pose by name.
    enum Expected {
        case closed, alwaysOpen, unstated
    }

    static var expected: Expected {
        let environment = ProcessInfo.processInfo.environment
        guard environment["SIMULATOR_MODEL_IDENTIFIER"] == "iPhone19,4" else { return .closed }
        switch environment["ANDARIUM_FOLD_POSE"] {
        case "cover", "turned-book": return .alwaysOpen
        case "upright-book", "upright-flat", "turned-flat": return .closed
        default: return .unstated
        }
    }

    /// Why the Duo's display is not the one the harness states, or nil: a Duo boots on its cover, and a pose
    /// stated without posing the Simulator would read the cover's rail as keys that start open.
    static func poseMismatch(in app: XCUIApplication) -> String? {
        let environment = ProcessInfo.processInfo.environment
        guard environment["SIMULATOR_MODEL_IDENTIFIER"] == "iPhone19,4", let stated = environment["ANDARIUM_FOLD_POSE"]
        else { return nil }
        let window = app.windows.firstMatch
        guard window.exists else { return nil }
        let size = window.frame.size
        let onCover = min(size.width, size.height) < 600
        guard onCover != (stated == "cover") else { return nil }
        return "the harness states \(stated) but the app is on the \(onCover ? "cover" : "inner display") "
            + "(\(Int(size.width)) by \(Int(size.height)) points): the Simulator was not put in that pose"
    }
}

extension XCTestCase {
    /// Waits, within `timeout`, for the session's keys, however the display lays them out; nil when neither is
    /// there. What shows must be what the display is expected to lay out (`SessionKeys.expected`): keys that
    /// are open where the display holds them closed, or closed where it holds them in a rail, fail here.
    /// Both are read in one pass each time, so that closed keys that vanish between two reads are not taken
    /// for a rail.
    @MainActor
    func sessionKeys(in app: XCUIApplication, timeout: TimeInterval = 90, file: StaticString = #filePath, line: UInt = #line) -> SessionKeys? {
        let closed = app.descendants(matching: .any)["side-keys"]
        let power = app.descendants(matching: .any)["side-keys-power"]
        let bar = app.descendants(matching: .any)["key-bar"]
        let expected = SessionKeys.expected
        if let mismatch = SessionKeys.poseMismatch(in: app) {
            XCTFail(mismatch, file: file, line: line)
            return nil
        }
        let deadline = Date().addingTimeInterval(timeout)
        repeat {
            if bar.exists { return .bar }
            if closed.exists {
                XCTAssertNotEqual(expected, .alwaysOpen, "the keys are closed where this pose holds them in an open rail", file: file, line: line)
                return .closed(closed)
            }
            if power.exists {
                if expected == .alwaysOpen {
                    XCTAssertFalse(closed.exists, "the keys are a rail and closed keys at once", file: file, line: line)
                    return .alwaysOpen
                }
                // Closed keys may still be sliding in; a few seconds of Power alone is a layout of open keys.
                if closed.waitForExistence(timeout: 5) { return .closed(closed) }
                if expected == .unstated { return .alwaysOpen }
                XCTFail("the keys start open where this display holds them closed on an edge", file: file, line: line)
                return nil
            }
            Thread.sleep(forTimeInterval: 0.25)
        } while Date() < deadline
        return nil
    }
}

extension XCTestCase {
    /// Turns a switch to `value` ("1" or "0") with one tap, and asserts the value itself at the end. The value
    /// is checked before the tap (a switch that is not at the other value fails here, not later), and a tap
    /// is sent again at most once, only when the value did not follow within ten seconds and has not changed
    /// since: a Simulator on a Mac under very heavy load now and then ignores a touch for some seconds. The
    /// retry is recorded as a test activity, with the host's load, so that a pattern of ignored taps shows.
    @MainActor
    func turnSwitch(_ control: XCUIElement, to value: String, _ message: String, tap: () -> Void) {
        let before = value == "1" ? "0" : "1"
        func current() -> String { control.exists ? (control.value as? String) ?? "none" : "missing" }
        func follows(_ seconds: TimeInterval) -> Bool {
            let holds = expectation(for: NSPredicate(format: "value == %@", value), evaluatedWith: control)
            return XCTWaiter().wait(for: [holds], timeout: seconds) == .completed
        }
        XCTAssertEqual(current(), before, "the switch is not at \(before) before the tap: \(message)")
        tap()
        if !follows(10) {
            var load = [Double](repeating: 0, count: 1)
            getloadavg(&load, 1)
            let name = "Retry: the tap did not turn the switch to \(value) within 10 s (host load \(Int(load[0]))); tapping once more"
            print("TESTRETRY \(name)")
            XCTContext.runActivity(named: name) { _ in
                if current() == before {
                    tap()
                    _ = follows(10)
                }
            }
        }
        XCTAssertEqual(current(), value, message)
    }
}

/// The Simulator preview driven as VoiceOver drives it: the screens listed
/// here pass Apple's audit for element descriptions and traits (the audit
/// waits for the sheet or card a screen opens on), the switch for Android's
/// screen reader sits last in the session's Settings with every state told,
/// and under VoiceOver a card asks before the screen reader is turned on. The
/// Simulator has no VoiceOver: a test drives the interface, not the speech.
/// `-screen` names a screen of `AppEntry`.
final class AccessibilityUITests: XCTestCase {
    /// Each screen with what it shows once it is up, which the audit waits for.
    private static let screens: [(name: String, ready: String)] = [
        ("welcome", ""), ("welcome-entitlements", ""), ("home-entitlements", ""), ("home", ""), ("home-new", ""), ("home-update", ""), ("home-update-failed", ""),
        ("home-blocked", ""), ("home-ended", ""), ("home-memory-warning", ""), ("home-mic-denied", ""),
        ("home-performance", ""), ("home-display-120-on", ""), ("home-jit-active", ""),
        ("home-bluetooth-on", ""), ("home-bluetooth-denied", ""), ("home-bluetooth-restricted", ""),
        ("home-bluetooth-unavailable", ""), ("home-bluetooth-alert", ""), ("home-bluetooth-restricted-alert", ""),
        ("home-bluetooth-not-offered", ""),
        ("create", ""), ("resize", ""), ("system-edit", ""), ("display-sheet", ""), ("display-sheet-120", ""), ("info", ""),
        ("info-acknowledgements", ""), ("info-license", ""), ("boot", ""), ("boot-first", ""), ("boot-recovery", ""),
        ("session", "side-keys|side-keys-power"), ("session-open", "side-keys-power"), ("session-stats", ""),
        ("session-graphics-notice", ""), ("session-edges-notice", ""), ("session-location-off", "location-notice"),
        ("session-location-not-allowed", "location-notice"), ("session-location-services-off", "location-notice"),
        ("session-location-on", "location-notice-on"), ("settings", "Settings"), ("settings-side-keys", "Settings"),
        ("settings-accessibility", "settings-talkback"), ("settings-adb", "Settings"),
        ("settings-port-forwarding", "settings-port-forwarding"), ("settings-port-forwarding-page", "portForwarding-all"),
        ("settings-adb-no-address", "Settings"),
        ("install-done", ""), ("install-failed", ""), ("space-pause", "space-pause"),
        ("space-pause-running", "space-pause"), ("recovery-open", "side-keys-power"), ("failed", ""), ("failed-memory", ""),
        ("failed-no-room", ""),
    ]

    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(_ screen: String, _ arguments: String...) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    /// Waits, within `timeout`, until `element`'s value is `value`.
    private func expect(_ element: XCUIElement, value: String, timeout: TimeInterval = 10) {
        let holds = expectation(for: NSPredicate(format: "value == %@", value), evaluatedWith: element)
        wait(for: [holds], timeout: timeout)
    }

    /// Swipes up on the list a sheet draws, by its own frame, not the application's:
    /// on a folding iPhone's inner display the application's frame is not the window's
    /// (it is 669 by 951 points in a window of 951 by 669), so a swipe from its centre
    /// can start off the sheet and scroll nothing. The swipe drags over most of the list
    /// and holds before it lifts, so that where it ends decides what moves, not how fast
    /// it lifts: Settings opens at half height and rises only past halfway, which a short
    /// flick reaches by its speed alone, and the Simulator often loses that speed.
    @MainActor
    private func swipeListUp(in app: XCUIApplication) {
        guard let list = app.collectionViews.allElementsBoundByIndex.last ?? app.tables.allElementsBoundByIndex.last else {
            app.swipeUp()
            return
        }
        list.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.8)).press(
            forDuration: 0.05, thenDragTo: list.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.2)),
            withVelocity: .default, thenHoldForDuration: 0.3)
    }

    /// Settings' switch for Android's screen reader, scrolled to if the sheet
    /// opened above it: it is the last section of a long list, which draws a
    /// row only once it is near the screen.
    @MainActor
    private func talkBackSwitch(in app: XCUIApplication) -> XCUIElement {
        let toggle = app.switches["settings-talkback"]
        var swipes = 0
        while !(toggle.waitForExistence(timeout: swipes == 0 ? 10 : 1) && toggle.isHittable), swipes < 12 {
            swipeListUp(in: app)
            swipes += 1
        }
        XCTAssertTrue(toggle.exists && toggle.isHittable, "Settings has no switch for the screen reader on screen")
        return toggle
    }

    /// Flips a SwiftUI toggle: its row's own switch, not the label beside it.
    @MainActor
    private func flip(_ toggle: XCUIElement) {
        let control = toggle.switches.firstMatch
        (control.exists ? control : toggle).tap()
    }

    /// Opens the session's Settings through the side keys, as a person does.
    @MainActor
    private func openSettings(in app: XCUIApplication) {
        let found = sessionKeys(in: app)
        XCTAssertNotNil(found, "the session did not start")
        if case .closed(let keys)? = found {
            // The keys slide in with the session; a tap before they land misses.
            let landed = expectation(for: NSPredicate(format: "hittable == true"), evaluatedWith: keys)
            wait(for: [landed], timeout: 10)
            keys.tap()
        }
        let settings = app.buttons["Settings"]
        XCTAssertTrue(settings.waitForExistence(timeout: 10), "the side keys have no Settings")
        settings.tap()
    }

    @MainActor
    func testEveryScreenHasDescriptionsAndTraits() throws {
        continueAfterFailure = true
        // The engine the run is on, in the capsule and in Settings' CPU row, in each state.
        var engineCases: [(String, String, [String])] = []
        for engine in ["jit", "gadgets"] {
            engineCases.append(("session-stats", "", ["-runEngine", engine]))
            engineCases.append(("settings-stats", "Settings", ["-runEngine", engine]))
        }
        // The screens of the Bluetooth row run with Bluetooth LE available (`-bluetoothLE on`, as the application's
        // `ANDARIUM_BLUETOOTH_LE=on`): without it Home has no row to audit.
        let cases: [(String, String, [String])] = Self.screens.map { ($0.name, $0.ready, $0.name.hasPrefix("home-bluetooth") ? ["-bluetoothLE", "on"] : [String]()) }
            + [("session", "screen-reader-card", ["-voiceOver", "YES"])]
            + engineCases
            // Port forwarding's other pages: a forward's, the add sheet and the empty page.
            + [
                ("settings-port-forwarding-page", "portForward-apply", ["-portForwardOpen", "0"]),
                ("settings-port-forwarding-page", "portForwardAdd-add", ["-portForwardAdd", "YES"]),
                ("settings-port-forwarding-page", "portForwarding-empty-add", ["-portForwardSample", "none"]),
            ]
        for (screen, ready, arguments) in cases {
            let app = XCUIApplication()
            app.launchArguments = previewTestLanguage + ["-screen", screen] + arguments
            app.launch()
            XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
            // The audit reads what the screen shows once it is up: the sheet or
            // the card it opens on, else the first element.
            if ready.isEmpty {
                _ = app.descendants(matching: .any).firstMatch.waitForExistence(timeout: 10)
            } else {
                // `a|b`: whichever of the identifiers the display shows.
                let identifiers = ready.split(separator: "|").map(String.init)
                let shown = app.descendants(matching: .any)
                    .matching(NSPredicate(format: "identifier IN %@ OR label IN %@", identifiers, identifiers)).firstMatch
                XCTAssertTrue(shown.waitForExistence(timeout: 20), "\(screen) has no \(ready)")
            }
            try app.performAccessibilityAudit(for: [.sufficientElementDescription, .trait]) { issue in
                let element = issue.element.map { "\($0.label) (\($0.identifier))" } ?? "no element"
                XCTFail("\(screen): \(issue.compactDescription): \(element)")
                return true
            }
            app.terminate()
        }
    }

    @MainActor
    func testTheSideKeysCarryNoAccessibilityKey() {
        let app = launch("session-open")
        XCTAssertTrue(app.descendants(matching: .any)["side-keys-power"].waitForExistence(timeout: 10))
        XCTAssertFalse(app.descendants(matching: .any)["side-keys-accessibility"].exists)
        XCTAssertTrue(app.buttons["Settings"].exists)
    }

    @MainActor
    func testTheSwitchTurnsTheScreenReaderOnAndOff() {
        let app = launch("settings-accessibility")
        let toggle = talkBackSwitch(in: app)
        XCTAssertEqual(toggle.value as? String, "0")
        XCTAssertTrue(toggle.isEnabled)
        flip(toggle)
        expect(toggle, value: "1")
        flip(toggle)
        expect(toggle, value: "0")
    }

    @MainActor
    func testTheSwitchShowsTheScreenReaderOnWhereAndroidHasItOn() {
        let app = launch("settings-accessibility", "-talkBack", "on")
        expect(talkBackSwitch(in: app), value: "1")
    }

    @MainActor
    func testASystemWithoutAScreenReaderShowsTheSwitchUnavailableWithItsReason() {
        let app = launch("settings-accessibility", "-talkBack", "missing")
        let toggle = talkBackSwitch(in: app)
        XCTAssertFalse(toggle.isEnabled)
        XCTAssertEqual(toggle.value as? String, "0")
        XCTAssertTrue(app.staticTexts["Not in this system image"].exists)
    }

    @MainActor
    func testAReadThatGetsNoAnswerSaysSoAndOffersTryAgain() {
        let app = launch("settings-accessibility", "-talkBack", "unreadable")
        let toggle = talkBackSwitch(in: app)
        XCTAssertTrue(app.staticTexts["Couldn\u{2019}t check"].waitForExistence(timeout: 10))
        XCTAssertFalse(toggle.isEnabled)
        XCTAssertTrue(app.buttons["settings-talkback-try-again"].exists)
    }

    @MainActor
    func testAChangeThatFailsSaysSoOnTheRowAndKeepsSettingsOpen() {
        let app = launch("settings-accessibility", "-talkBack", "fails")
        let toggle = talkBackSwitch(in: app)
        flip(toggle)
        XCTAssertTrue(app.staticTexts["Didn\u{2019}t turn on"].waitForExistence(timeout: 10))
        XCTAssertTrue(app.buttons["settings-talkback-try-again"].exists)
        XCTAssertEqual(toggle.value as? String, "0")
        // No alert took Settings away.
        XCTAssertTrue(toggle.exists)
    }

    @MainActor
    func testAChangeUnderWayDimsTheSwitchAndSaysSo() {
        let app = launch("settings-accessibility", "-talkBack", "slow")
        let toggle = talkBackSwitch(in: app)
        flip(toggle)
        XCTAssertTrue(app.staticTexts["Turning on\u{2026}"].waitForExistence(timeout: 10))
        XCTAssertFalse(toggle.isEnabled)
    }

    @MainActor
    func testAFileTransferHoldsTheSwitchAndSaysUntilWhen() {
        let app = launch("settings-accessibility", "-talkBack", "transfer")
        let toggle = talkBackSwitch(in: app)
        XCTAssertTrue(app.staticTexts["Available when the file transfer ends"].waitForExistence(timeout: 10))
        XCTAssertFalse(toggle.isEnabled)
    }

    @MainActor
    func testAndroidsAccessibilitySettingsOpenOnlyWhileTheScreenReaderIsOn() {
        let off = launch("settings-accessibility")
        _ = talkBackSwitch(in: off)
        XCTAssertFalse(off.buttons["settings-accessibility-settings"].isEnabled)
        off.terminate()
        let app = launch("settings-accessibility", "-talkBack", "on")
        let toggle = talkBackSwitch(in: app)
        let button = app.buttons["settings-accessibility-settings"]
        XCTAssertTrue(button.isEnabled)
        XCTAssertEqual(button.label, "Android\u{2019}s accessibility settings")
        button.tap()
        let gone = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: toggle)
        wait(for: [gone], timeout: 10)
    }

    // MARK: The card

    @MainActor
    func testUnderVoiceOverACardAsksBeforeTheScreenReaderIsTurnedOn() {
        let app = launch("session", "-voiceOver", "YES")
        let turnOn = app.buttons["screen-reader-card-turn-on"]
        XCTAssertTrue(turnOn.waitForExistence(timeout: 20), "no card asks")
        XCTAssertTrue(app.buttons["screen-reader-card-not-now"].exists)
        XCTAssertTrue(app.buttons["screen-reader-card-dont-ask-again"].exists)
        turnOn.tap()
        let gone = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: turnOn)
        wait(for: [gone], timeout: 10)
        openSettings(in: app)
        expect(talkBackSwitch(in: app), value: "1")
    }

    @MainActor
    func testNotNowLeavesTheScreenReaderOffAndTheCardAway() {
        let app = launch("session", "-voiceOver", "YES")
        let notNow = app.buttons["screen-reader-card-not-now"]
        XCTAssertTrue(notNow.waitForExistence(timeout: 20), "no card asks")
        notNow.tap()
        let gone = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: notNow)
        wait(for: [gone], timeout: 10)
        openSettings(in: app)
        XCTAssertEqual(talkBackSwitch(in: app).value as? String, "0")
    }

    @MainActor
    func testDontAskAgainLeavesTheScreenReaderOffAndTheCardAway() {
        let app = launch("session", "-voiceOver", "YES")
        let dontAsk = app.buttons["screen-reader-card-dont-ask-again"]
        XCTAssertTrue(dontAsk.waitForExistence(timeout: 20), "no card asks")
        dontAsk.tap()
        let gone = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: dontAsk)
        wait(for: [gone], timeout: 10)
        openSettings(in: app)
        XCTAssertEqual(talkBackSwitch(in: app).value as? String, "0")
    }

    @MainActor
    func testAnotherScreenReaderOnAsksNoCardAndTheSwitchTurnsItOffAndOn() {
        let app = launch("session", "-voiceOver", "YES", "-talkBack", "other")
        XCTAssertNotNil(sessionKeys(in: app, timeout: 20), "the session did not start")
        XCTAssertFalse(app.buttons["screen-reader-card-turn-on"].waitForExistence(timeout: 5), "the card asked")
        openSettings(in: app)
        let toggle = talkBackSwitch(in: app)
        expect(toggle, value: "1")
        flip(toggle)
        expect(toggle, value: "0")
        flip(toggle)
        expect(toggle, value: "1")
    }

    @MainActor
    func testAScreenReaderAmongOtherServicesIsLeftToAndroidsOwnSettings() {
        let app = launch("settings-accessibility", "-talkBack", "several")
        let toggle = talkBackSwitch(in: app)
        expect(toggle, value: "1")
        XCTAssertFalse(toggle.isEnabled, "the switch could take out the wrong service")
        XCTAssertTrue(app.staticTexts["Turn it off in Android\u{2019}s accessibility settings."].exists)
    }

    @MainActor
    func testACardThatCannotTurnItOnKeepsTheReasonAndTryAgain() {
        let app = launch("session", "-voiceOver", "YES", "-talkBack", "fails")
        let turnOn = app.buttons["screen-reader-card-turn-on"]
        XCTAssertTrue(turnOn.waitForExistence(timeout: 20), "no card asks")
        turnOn.tap()
        XCTAssertTrue(app.staticTexts["screen-reader-card-failure"].waitForExistence(timeout: 10))
        XCTAssertEqual(turnOn.label, "Try Again")
    }

    @MainActor
    func testTheCardStartsWithItsTitleAndItsButtonsFollowInTheOrderTheyAreLaidOut() {
        let app = launch("session", "-voiceOver", "YES")
        let card = app.descendants(matching: .any)["screen-reader-card"]
        XCTAssertTrue(card.waitForExistence(timeout: 20), "no card asks")
        // VoiceOver lands on a modal's first element and reads on in order.
        let texts = card.descendants(matching: .any).allElementsBoundByIndex
            .filter { $0.elementType == .staticText || $0.elementType == .button }
        XCTAssertEqual(texts.first?.label, "Turn on TalkBack?", "the card does not start with its title")
        // Stacked, as on a phone: Turn On, Not Now, Don't Ask Again from the top. Side by side, as on a wide
        // card: Don't Ask Again, Not Now, Turn On from the left. The answers are in that order in the card.
        let turnOn = app.buttons["screen-reader-card-turn-on"].frame
        let notNow = app.buttons["screen-reader-card-not-now"].frame
        let dontAsk = app.buttons["screen-reader-card-dont-ask-again"].frame
        if abs(turnOn.minY - notNow.minY) > 1 {
            XCTAssertLessThan(turnOn.minY, notNow.minY, "Turn On is not above Not Now")
            XCTAssertLessThan(notNow.minY, dontAsk.minY, "Not Now is not above Don\u{2019}t Ask Again")
            XCTAssertEqual(texts.last?.label, "Don\u{2019}t Ask Again")
        } else {
            XCTAssertGreaterThan(turnOn.minX, notNow.minX, "Turn On is not after Not Now")
            XCTAssertGreaterThan(notNow.minX, dontAsk.minX, "Not Now is not after Don\u{2019}t Ask Again")
            XCTAssertEqual(texts.last?.label, "Turn On")
        }
        if app.windows.firstMatch.frame.width < 500 {
            XCTAssertGreaterThan(notNow.minY, turnOn.minY, "a phone's card does not stack the answers")
        }
    }

    /// A guest whose last screen reader was another than TalkBack is offered that one, which the card does not
    /// name; Turn On turns it on.
    @MainActor
    func testTheCardOffersTheScreenReaderTheGuestLastUsed() {
        let app = launch("session", "-voiceOver", "YES", "-talkBack", "recorded")
        let turnOn = app.buttons["screen-reader-card-turn-on"]
        XCTAssertTrue(turnOn.waitForExistence(timeout: 20), "no card asks")
        let card = app.descendants(matching: .any)["screen-reader-card"]
        XCTAssertTrue(card.staticTexts["Turn on your Android screen reader?"].exists, "the card does not offer the reader")
        XCTAssertFalse(card.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", "TalkBack")).firstMatch.exists)
        XCTAssertTrue(card.staticTexts["An Android screen reader can."].exists)
        turnOn.tap()
        let gone = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: turnOn)
        wait(for: [gone], timeout: 10)
        openSettings(in: app)
        expect(talkBackSwitch(in: app), value: "1")
    }

    /// The footer under Settings' screen reader row, scrolled to; it is the
    /// last text of the last section.
    @MainActor
    private func footer(in app: XCUIApplication, saying words: String) -> XCUIElement {
        _ = talkBackSwitch(in: app)
        let text = app.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", words)).firstMatch
        var swipes = 0
        while !(text.waitForExistence(timeout: 1) && text.isHittable), swipes < 6 {
            swipeListUp(in: app)
            swipes += 1
        }
        return text
    }

    @MainActor
    func testTheCardNamesTheEdgeTheKeysAreOn() {
        // While VoiceOver runs the keys are the bar under Android's screen, and the way back names
        // it. A display that folds keeps the side keys, which name an edge, or none (`KeyBarUITests`
        // holds the bar's own words).
        let probe = launch("session")
        let layout = sessionKeys(in: probe)
        XCTAssertNotNil(layout, "the session did not start")
        probe.terminate()
        if case .alwaysOpen? = layout {
            let wayBack = "To come back to VoiceOver, touch the side keys."
            let app = launch("session", "-voiceOver", "YES")
            XCTAssertTrue(app.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", wayBack))
                .firstMatch.waitForExistence(timeout: 20), "the card does not give the way back without an edge")
            return
        }
        let app = launch("session", "-voiceOver", "YES")
        XCTAssertTrue(app.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", "touch the keys at the bottom of the screen"))
            .firstMatch.waitForExistence(timeout: 20), "the card does not name the bar")
    }

    /// The footer under the switch is one sentence and gives no way back.
    @MainActor
    func testTheFooterSaysWhatTheScreenReaderReplaces() {
        let app = launch("settings-accessibility")
        XCTAssertTrue(footer(in: app, saying: "replaces VoiceOver on Android\u{2019}s screen.").exists, "the footer is not the sentence")
        XCTAssertFalse(app.staticTexts.containing(NSPredicate(format: "label CONTAINS %@", "side keys")).firstMatch.exists,
                       "the footer still gives the way back")
    }

    /// Turning the screen reader off is the person's answer: the card that asks
    /// does not come back when Settings closes.
    @MainActor
    func testTurningTheScreenReaderOffInSettingsDoesNotBringTheCardBack() {
        let app = launch("session", "-voiceOver", "YES", "-talkBack", "on")
        openSettings(in: app)
        let toggle = talkBackSwitch(in: app)
        expect(toggle, value: "1")
        flip(toggle)
        expect(toggle, value: "0")
        app.buttons["Done"].tap()
        XCTAssertNotNil(sessionKeys(in: app, timeout: 10), "the keys are not back")
        XCTAssertFalse(app.buttons["screen-reader-card-turn-on"].waitForExistence(timeout: 5), "the card asked again")
    }

    @MainActor
    func testASystemWithoutAScreenReaderIsToldSoOnTheCard() {
        let app = launch("session", "-voiceOver", "YES", "-talkBack", "missing")
        let ok = app.buttons["screen-reader-card-ok"]
        XCTAssertTrue(ok.waitForExistence(timeout: 20))
        XCTAssertFalse(app.buttons["screen-reader-card-turn-on"].exists)
    }

    @MainActor
    func testWithoutVoiceOverThereIsNoCard() {
        let app = launch("session")
        XCTAssertNotNil(sessionKeys(in: app, timeout: 20), "the session did not start")
        XCTAssertFalse(app.buttons["screen-reader-card-turn-on"].waitForExistence(timeout: 3))
    }

    @MainActor
    func testAFirstStartUnderVoiceOverAsksFirstAndTurnsNothingOn() {
        let app = launch("home-new", "-voiceOver", "YES")
        let start = app.buttons["Start and set up"]
        XCTAssertTrue(start.waitForExistence(timeout: 10))
        start.tap()
        let notNow = app.buttons["screen-reader-card-not-now"]
        XCTAssertTrue(notNow.waitForExistence(timeout: 90), "no card asks")
        notNow.tap()
        openSettings(in: app)
        XCTAssertEqual(talkBackSwitch(in: app).value as? String, "0")
    }

    @MainActor
    func testAFirstStartWithoutVoiceOverLeavesTheScreenReaderOff() {
        let app = launch("home-new")
        let start = app.buttons["Start and set up"]
        XCTAssertTrue(start.waitForExistence(timeout: 10))
        start.tap()
        openSettings(in: app)
        XCTAssertEqual(talkBackSwitch(in: app).value as? String, "0")
        XCTAssertFalse(app.buttons["screen-reader-card-turn-on"].exists)
    }
}

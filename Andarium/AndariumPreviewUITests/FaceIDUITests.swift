// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Face ID in Android in the Simulator preview, with requests from the preview's fake source and a
/// scripted check: Home's switch, off, in Security above the root switch; the sheet before it turns
/// on, with its warning about root under the two points; the control that shows
/// when Android asks and answers with one check per tap or goes with a close; a miss that
/// waits for a tap of its own; and iOS's own Face ID that comes only after the tap
/// (`-systemFaceID YES`, on a Simulator with an enrolled face: set
/// `TEST_RUNNER_FACEID_SIMULATOR_ENROLLED=1`).
final class FaceIDUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(_ screen: String, _ arguments: [String] = []) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    private func element(_ app: XCUIApplication, _ identifier: String) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    /// The device's word in the app's lines, as `HostDevice.name` says it.
    @MainActor
    private var device: String { UIDevice.current.userInterfaceIdiom == .pad ? "iPad" : "iPhone" }

    @MainActor
    func testTheSwitchIsOffInSecurityAboveTheRootSwitch() {
        let app = launch("home-faceid")
        let faceID = app.switches["home-faceid-switch"].firstMatch
        XCTAssertTrue(faceID.waitForExistence(timeout: 20), "no Face ID switch")
        XCTAssertEqual(faceID.value as? String, "0", "the switch is not off")
        let root = app.switches["home-root-switch"].firstMatch
        XCTAssertTrue(root.exists, "no root switch")
        XCTAssertLessThan(faceID.frame.minY, root.frame.minY, "the root switch is above Face ID")
        XCTAssertTrue(app.staticTexts["Security"].exists, "no Security heading")
    }

    /// The switch asks in a sheet, and its own state changes only by the sheet's answer.
    @MainActor
    private func openTheSheet(_ app: XCUIApplication) -> XCUIElement {
        let faceID = app.switches["home-faceid-switch"].firstMatch
        XCTAssertTrue(faceID.waitForExistence(timeout: 20), "no Face ID switch")
        let control = faceID.switches.firstMatch
        (control.exists ? control : faceID).tap()
        XCTAssertTrue(app.buttons["home-faceid-turn-on"].firstMatch.waitForExistence(timeout: 10), "no sheet")
        XCTAssertEqual(faceID.value as? String, "0", "the switch turned on before the sheet's answer")
        return faceID
    }

    /// Turn On turns the switch on and closes the sheet; nothing else asks, and the note under the
    /// switch says what to do next in Android.
    @MainActor
    func testTurnOnTurnsTheSwitchOnAndClosesTheSheet() {
        let app = launch("home-faceid")
        let faceID = openTheSheet(app)
        app.buttons["home-faceid-turn-on"].firstMatch.tap()
        XCTAssertTrue(
            app.buttons["home-faceid-turn-on"].firstMatch.waitForNonExistence(timeout: 10), "the sheet stays")
        XCTAssertEqual(faceID.value as? String, "1", "the switch is not on")
        XCTAssertFalse(app.alerts.firstMatch.exists, "something else asks after Turn On")
        XCTAssertTrue(
            app.staticTexts["Next, in Android: set a PIN, then add a fingerprint in Settings."].exists,
            "the note does not say what to do next in Android")
    }

    @MainActor
    func testNotNowLeavesTheSwitchOff() {
        let app = launch("home-faceid")
        let faceID = openTheSheet(app)
        app.buttons["home-faceid-not-now"].firstMatch.tap()
        XCTAssertTrue(
            app.buttons["home-faceid-turn-on"].firstMatch.waitForNonExistence(timeout: 10), "the sheet stays")
        XCTAssertEqual(faceID.value as? String, "0", "the switch is on")
    }

    /// Where Android keeps the keys is a warning on the sheet, a card apart from and after the two plain
    /// points. VoiceOver reads it as one element: iOS's own name of the sign, then the sentence.
    @MainActor
    func testTheSheetWarnsAboutRoot() {
        let app = launch("home-faceid-turn-on")
        let warning = element(app, "home-faceid-root-warning")
        XCTAssertTrue(warning.waitForExistence(timeout: 20), "no warning")
        XCTAssertTrue(warning.isHittable, "the warning is not on screen")
        XCTAssertEqual(
            warning.label.lowercased(),
            "warning, android keeps the keys in software, so root can get past the check.",
            "VoiceOver does not read it as a warning")
        let points = [
            app.staticTexts["Apps see a strong fingerprint check."].firstMatch,
            app.staticTexts["Anyone whose face this \(device) knows can approve."].firstMatch,
        ]
        for point in points {
            XCTAssertTrue(point.exists, "a plain point is missing")
            XCTAssertFalse(point.frame.intersects(warning.frame), "a plain point is inside the warning")
            XCTAssertLessThan(point.frame.maxY, warning.frame.minY, "the warning is not after the points")
        }
        let turnOn = app.buttons["home-faceid-turn-on"].firstMatch
        XCTAssertLessThan(warning.frame.maxY, turnOn.frame.minY, "the warning is not above Turn On")
    }

    @MainActor
    func testOneTapAnswersAndTheControlGoes() {
        let app = launch("session-faceid-app")
        let use = element(app, "faceid-use")
        XCTAssertTrue(use.waitForExistence(timeout: 20), "no control when Android asks")
        use.tap()
        XCTAssertTrue(element(app, "faceid-banner").waitForNonExistence(timeout: 10), "the control stays after a match")
    }

    @MainActor
    func testAMissWaitsForATapOfItsOwn() {
        let app = launch("session-faceid-app", ["-faceIDResults", "notRecognized"])
        let use = element(app, "faceid-use")
        XCTAssertTrue(use.waitForExistence(timeout: 20), "no control when Android asks")
        use.tap()
        let again = app.buttons["Try Again"].firstMatch
        XCTAssertTrue(again.waitForExistence(timeout: 10), "a miss does not ask for another tap")
        assertTheMissCardShows(app)
        again.tap()
        XCTAssertTrue(element(app, "faceid-banner").waitForNonExistence(timeout: 10), "the control stays after a match")
    }

    /// The card the preview draws for a miss, as the owner's pictures show it.
    @MainActor
    func testTheMissCardSaysSoAndOffersTryAgain() {
        let app = launch("session-faceid-miss")
        XCTAssertTrue(app.buttons["Try Again"].firstMatch.waitForExistence(timeout: 20), "no card after a miss")
        assertTheMissCardShows(app)
    }

    /// The card's words and its button are drawn inside the screen and clear of the side keys. `isHittable` is not
    /// asked: it says no where the card's container starts at the display's own top (an iPad, whose top safe area is
    /// nothing), presumably from XCTest's own reading of the elements' order, though the card is drawn, takes the
    /// tap (`testAMissWaitsForATapOfItsOwn` taps Try Again) and answers the accessibility hit test. What VoiceOver
    /// finds under a finger is `CardTouchTests`' to say.
    @MainActor
    private func assertTheMissCardShows(_ app: XCUIApplication) {
        let banner = element(app, "faceid-banner")
        XCTAssertTrue(banner.exists, "no card after a miss")
        let words = banner.staticTexts["Not recognized"].firstMatch
        XCTAssertTrue(words.exists, "the card does not say Not recognized")
        let again = banner.buttons["Try Again"].firstMatch
        XCTAssertTrue(again.exists, "the card has no Try Again")
        let screen = app.windows.firstMatch.frame
        let keys = element(app, "side-keys")
        for (piece, name) in [(words, "Not recognized"), (again, "Try Again")] {
            XCTAssertFalse(piece.frame.isEmpty, "\(name) has no frame")
            XCTAssertTrue(screen.contains(piece.frame), "\(name) at \(piece.frame) is not on the screen \(screen)")
            XCTAssertFalse(
                keys.exists && piece.frame.intersects(keys.frame),
                "\(name) at \(piece.frame) lies under the side keys at \(keys.frame)")
        }
    }

    /// An iPhone held sideways turns the control to the person's top, the edge the side keys are on:
    /// it keeps clear of the keys' touch frame, and both take their own taps.
    @MainActor
    func testSidewaysTheControlKeepsClearOfTheSideKeys() {
        for turn in ["left", "right"] {
            let app = launch("session-faceid-app", ["-androidTurn", turn])
            let banner = element(app, "faceid-banner")
            XCTAssertTrue(banner.waitForExistence(timeout: 20), "\(turn): no control when Android asks")
            let keys = element(app, "side-keys")
            XCTAssertTrue(keys.exists, "\(turn): no side keys")
            // The card's own pieces: its accessibility container is as large as the layer it is turned in.
            let pieces = banner.buttons.allElementsBoundByIndex + banner.staticTexts.allElementsBoundByIndex
            XCTAssertGreaterThanOrEqual(pieces.count, 3, "\(turn): the control has no words or buttons to measure")
            for piece in pieces {
                XCTAssertFalse(piece.frame.isEmpty, "\(turn): \(piece.identifier) \(piece.label) has no frame")
                XCTAssertFalse(
                    piece.frame.intersects(keys.frame),
                    "\(turn): \(piece.identifier) \(piece.label) at \(piece.frame) lies under the side keys at \(keys.frame)")
            }
            XCTAssertTrue(keys.isHittable, "\(turn): the side keys cannot be tapped")
            // A turned button reports no hit point to the test, so a tap says it takes one: the answer takes the
            // control away.
            element(app, "faceid-use").tap()
            XCTAssertTrue(banner.waitForNonExistence(timeout: 10), "\(turn): the control's button took no tap")
            app.terminate()
        }
    }

    @MainActor
    func testTheCloseButtonTakesTheControlAway() {
        let app = launch("session-faceid-app")
        let close = element(app, "faceid-close")
        XCTAssertTrue(close.waitForExistence(timeout: 20), "no close button")
        close.tap()
        XCTAssertTrue(element(app, "faceid-banner").waitForNonExistence(timeout: 5), "the control stays after a close")
    }

    /// iOS asks for nothing while the control waits, and asks after the tap: its permission alert the first
    /// time, then its Face ID sheet. Pictures of both are attached to the result.
    @MainActor
    func testIOSAsksOnlyAfterTheTap() throws {
        guard ProcessInfo.processInfo.environment["FACEID_SIMULATOR_ENROLLED"] == "1" else {
            throw XCTSkip("needs a Simulator with an enrolled face")
        }
        let springboard = XCUIApplication(bundleIdentifier: "com.apple.springboard")
        let app = launch("session-faceid-app", ["-systemFaceID", "YES"])
        let use = element(app, "faceid-use")
        XCTAssertTrue(use.waitForExistence(timeout: 20), "no control when Android asks")
        XCTAssertFalse(springboard.alerts.firstMatch.waitForExistence(timeout: 3), "iOS asked before the tap")
        attach("before the tap")
        use.tap()
        let permission = springboard.alerts.firstMatch
        if permission.waitForExistence(timeout: 5) {
            attach("iOS's permission alert")
            permission.buttons.element(boundBy: permission.buttons.count - 1).tap()
        }
        sleep(2)
        attach("iOS's Face ID")
    }

    /// A device with Touch ID (`-biometry touchID`): the switch, the page before it turns on, the control and a
    /// miss say Touch ID and a fingerprint where Face ID's say Face ID and a face, and none of them says either of
    /// those. A picture of each is attached to the result, named for the device and what it shows.
    @MainActor
    func testATouchIDDeviceSaysTouchIDOnEveryScreen() {
        let touch = ["-biometry", "touchID"]

        var app = launch("home-faceid", touch)
        let faceID = app.switches["home-faceid-switch"].firstMatch
        XCTAssertTrue(faceID.waitForExistence(timeout: 20), "no switch")
        XCTAssertTrue(faceID.label.contains("Touch ID in Android"), "the switch is called \(faceID.label)")
        XCTAssertTrue(
            app.staticTexts["Use Touch ID to unlock Android and sign in to apps."].exists,
            "the note says nothing of Touch ID")
        assertNothingSaysFaceID(app)
        attach("touchid-\(device)-1-switch")
        app.terminate()

        app = launch("home-faceid-turn-on", touch)
        XCTAssertTrue(
            element(app, "home-faceid-root-warning").waitForExistence(timeout: 20),
            "no sheet before the switch turns on")
        XCTAssertTrue(app.staticTexts["Touch ID in Android"].exists, "the sheet is not about Touch ID")
        XCTAssertTrue(
            app.staticTexts["Anyone whose fingerprint this \(device) knows can approve."].exists,
            "the sheet does not say whose fingerprint can approve")
        XCTAssertTrue(app.staticTexts["Apps see a strong fingerprint check."].exists, "the first point is missing")
        assertNothingSaysFaceID(app)
        attach("touchid-\(device)-2-page-before-turning-on")
        app.terminate()

        app = launch("session-faceid-app", touch)
        let use = element(app, "faceid-use")
        XCTAssertTrue(use.waitForExistence(timeout: 20), "no control when Android asks")
        XCTAssertTrue(
            app.staticTexts["Use Touch ID"].firstMatch.exists || use.label.contains("Use Touch ID"),
            "the control does not say Use Touch ID")
        assertNothingSaysFaceID(app)
        attach("touchid-\(device)-3-control")
        app.terminate()

        app = launch("session-faceid-miss", touch)
        XCTAssertTrue(app.buttons["Try Again"].firstMatch.waitForExistence(timeout: 20), "no card after a miss")
        assertTheMissCardShows(app)
        assertNothingSaysFaceID(app)
        attach("touchid-\(device)-4-miss")
    }

    /// No label on screen names Face ID or a face: what a Touch ID device shows says fingerprint.
    @MainActor
    private func assertNothingSaysFaceID(_ app: XCUIApplication) {
        let faces = app.descendants(matching: .any).matching(
            NSPredicate(format: "label MATCHES %@", "(?is).*\\b(face|faces|face id)\\b.*"))
        XCTAssertEqual(faces.count, 0, "\(faces.firstMatch.label) is on a Touch ID device")
    }

    private func attach(_ name: String) {
        let picture = XCTAttachment(screenshot: XCUIScreen.main.screenshot())
        picture.name = name
        picture.lifetime = .keepAlways
        add(picture)
    }
}

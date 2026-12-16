// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Face ID in Android in the Simulator preview, with requests from the preview's fake source and a
/// scripted check: Home's switch, off, in Security above the root switch; the sheet before it turns
/// on, with its warning about root in both forms drawn for the owner; the control that shows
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

    /// Where Android keeps the keys is a warning on the sheet, apart from and after the two plain points,
    /// in both forms: a card under the points, or right above Turn On. VoiceOver reads it as one element:
    /// iOS's own name of the sign, then the sentence.
    @MainActor
    func testTheSheetWarnsAboutRoot() {
        for form in ["card", "aboveButton"] {
            let app = launch("home-faceid-turn-on", ["-faceIDWarning", form])
            let warning = element(app, "home-faceid-root-warning")
            XCTAssertTrue(warning.waitForExistence(timeout: 20), "no warning (\(form))")
            XCTAssertTrue(warning.isHittable, "the warning is not on screen (\(form))")
            XCTAssertEqual(
                warning.label.lowercased(),
                "warning, android keeps the keys in software, so root can get past the check.",
                "VoiceOver does not read it as a warning (\(form))")
            let points = [
                app.staticTexts["Apps see a strong fingerprint check."].firstMatch,
                app.staticTexts["Anyone whose face this iPhone knows can approve."].firstMatch,
            ]
            for point in points {
                XCTAssertTrue(point.exists, "a plain point is missing (\(form))")
                XCTAssertFalse(point.frame.intersects(warning.frame), "a plain point is inside the warning (\(form))")
                XCTAssertLessThan(point.frame.maxY, warning.frame.minY, "the warning is not after the points (\(form))")
            }
            let turnOn = app.buttons["home-faceid-turn-on"].firstMatch
            XCTAssertLessThan(warning.frame.maxY, turnOn.frame.minY, "the warning is not above Turn On (\(form))")
            if form == "aboveButton" {
                XCTAssertLessThan(
                    turnOn.frame.minY - warning.frame.maxY, 24, "the warning is not right above Turn On")
            }
            app.terminate()
        }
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

    @MainActor
    private func assertTheMissCardShows(_ app: XCUIApplication) {
        let banner = element(app, "faceid-banner")
        XCTAssertTrue(banner.exists, "no card after a miss")
        let words = banner.staticTexts["Not recognized"].firstMatch
        XCTAssertTrue(words.exists, "the card does not say Not recognized")
        XCTAssertTrue(words.isHittable, "Not recognized is not on screen")
        XCTAssertTrue(banner.buttons["Try Again"].firstMatch.isHittable, "Try Again cannot be tapped")
    }

    /// An iPhone held sideways turns the control to the person's top, the edge the side keys are on:
    /// it keeps clear of the keys' touch frame, and both take their own taps.
    @MainActor
    func testSidewaysTheControlKeepsClearOfTheSideKeys() {
        let app = launch("session-faceid-app", ["-faceIDTurn", "left"])
        let banner = element(app, "faceid-banner")
        XCTAssertTrue(banner.waitForExistence(timeout: 20), "no control when Android asks")
        let keys = element(app, "side-keys")
        XCTAssertTrue(keys.exists, "no side keys")
        XCTAssertFalse(banner.frame.intersects(keys.frame), "the control lies under the side keys")
        XCTAssertTrue(element(app, "faceid-use").isHittable, "the control's button cannot be tapped")
        XCTAssertTrue(keys.isHittable, "the side keys cannot be tapped")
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

    private func attach(_ name: String) {
        let picture = XCTAttachment(screenshot: XCUIScreen.main.screenshot())
        picture.name = name
        picture.lifetime = .keepAlways
        add(picture)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Home's "Screen area" in the Simulator preview, in the Virtual machine group beside Resolution. The row states
/// the choice the display will get, and its Change opens the list of the display's choices (the application's
/// own target checks the accessibility tree too, in `ScreenAreaSheetTests`). It is on every device that has a
/// housing, a strip or corners to gain from, whether or not the mock system carries the display edges helper
/// (`-displayEdges 1`); only an iPhone with a home button has none.
final class ScreenAreaUITests: XCTestCase {
    private static let title = "Screen area"
    private static let homeButtonPhone = "iPhone14,6"
    private static let theDuo = "iPhone19,4"

    override func setUp() {
        continueAfterFailure = false
    }

    private var model: String {
        ProcessInfo.processInfo.environment["SIMULATOR_MODEL_IDENTIFIER"] ?? ""
    }

    private var hasHousing: Bool {
        // An iPhone, and the Duo's cover (the sheet of the Duo's inner display is the one without).
        model.hasPrefix("iPhone")
    }

    /// Home, once it is up: Resolution's Change button is on the screen.
    @MainActor
    private func launchHome(_ extra: [String] = []) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", "home"] + extra
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "Home did not open")
        XCTAssertTrue(app.buttons["home-resolution-change"].waitForExistence(timeout: 20), "Home has no Resolution row")
        return app
    }

    private func change(in app: XCUIApplication) -> XCUIElement {
        app.buttons["home-screen-area-change"].firstMatch
    }

    @MainActor
    func testTheRowIsOnEveryDeviceThatHasSomethingToGainWithAndWithoutTheHelper() throws {
        try XCTSkipIf(model == Self.homeButtonPhone || model.isEmpty, "a phone with a home button has nothing to gain")
        for extra in [[], ["-displayEdges", "1"]] {
            let app = launchHome(extra)
            let button = change(in: app)
            XCTAssertTrue(button.waitForExistence(timeout: 10), "\(model) has no Change for the screen area (\(extra))")
            XCTAssertTrue(app.staticTexts[Self.title].exists, "\(model) does not say the title")
            XCTAssertEqual(button.label, "Change screen area")
            XCTAssertTrue(button.isHittable, "Change is not on the screen")
            // It follows Resolution's Change button and comes before Storage's Resize.
            let resolution = app.buttons["home-resolution-change"]
            XCTAssertGreaterThan(button.frame.minY, resolution.frame.minY, "the row is above Resolution")
            let storage = app.buttons["home-storage-resize"]
            if storage.exists { XCTAssertLessThan(button.frame.minY, storage.frame.minY, "the row is below Storage") }
            app.terminate()
        }
    }

    @MainActor
    func testAPhoneWithAHomeButtonHasNoRow() throws {
        try XCTSkipUnless(model == Self.homeButtonPhone, "only a phone without a strip has no row")
        let app = launchHome(["-displayEdges", "1"])
        XCTAssertFalse(change(in: app).exists, "a home-button phone has the row")
        XCTAssertFalse(app.staticTexts[Self.title].exists)
    }

    /// The default is "Whole screen", which the sheet lists on every display; the sheet picks another, and Save
    /// keeps it, stating it in the row.
    @MainActor
    func testTheSheetPicksAChoiceAndSaveStatesItInTheRow() throws {
        try XCTSkipIf(model == Self.homeButtonPhone || model.isEmpty, "a phone with a home button has nothing to gain")
        let app = launchHome(["-displayEdges", "1"])
        let button = change(in: app)
        XCTAssertTrue(button.waitForExistence(timeout: 10))
        // A touch in the first moments after the launch is lost: the preview is still putting its state in place.
        Thread.sleep(forTimeInterval: 2)
        button.tap()
        let safe = app.buttons["screen-area-choice-safeArea"]
        XCTAssertTrue(safe.waitForExistence(timeout: 10), "the sheet lists no safe area")
        let whole = app.buttons["screen-area-choice-whole"]
        XCTAssertTrue(whole.exists, "the sheet lists no whole screen")
        XCTAssertEqual(app.buttons["screen-area-choice-bottom"].exists, hasHousing, "the middle choice is for a housing")
        // Nothing to save until another row is picked.
        let save = app.buttons["screen-area-save"]
        XCTAssertFalse(save.isEnabled, "Save is on before a choice")
        safe.tap()
        XCTAssertTrue(save.isEnabled, "Save is off after a choice")
        save.tap()
        XCTAssertTrue(app.staticTexts["Safe area"].waitForExistence(timeout: 10), "the row does not say the safe area")
        // And back to the whole screen, which the sheet lists on every display.
        button.tap()
        XCTAssertTrue(whole.waitForExistence(timeout: 10))
        whole.tap()
        save.tap()
        XCTAssertTrue(app.staticTexts["Whole screen"].waitForExistence(timeout: 10), "the row does not say the whole screen")
    }

    /// A release without the helper dims the whole screen of a display with a housing and says why.
    @MainActor
    func testTheWholeScreenOfADisplayWithAHousingNeedsTheHelper() throws {
        try XCTSkipUnless(hasHousing && model != Self.homeButtonPhone, "only a display with a housing dims it")
        let app = launchHome()
        let button = change(in: app)
        XCTAssertTrue(button.waitForExistence(timeout: 10))
        Thread.sleep(forTimeInterval: 2)
        button.tap()
        let whole = app.buttons["screen-area-choice-whole"]
        XCTAssertTrue(whole.waitForExistence(timeout: 10))
        XCTAssertFalse(whole.isEnabled, "the whole screen can be picked without the helper")
        XCTAssertTrue(whole.label.contains("Needs a newer Android version."), whole.label)
        app.terminate()
        let withHelper = launchHome(["-displayEdges", "1"])
        let again = change(in: withHelper)
        XCTAssertTrue(again.waitForExistence(timeout: 10))
        Thread.sleep(forTimeInterval: 2)
        again.tap()
        XCTAssertTrue(withHelper.buttons["screen-area-choice-whole"].waitForExistence(timeout: 10))
        XCTAssertTrue(withHelper.buttons["screen-area-choice-whole"].isEnabled)
    }
}

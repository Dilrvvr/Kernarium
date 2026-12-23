// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// What Home and Welcome say, and offer, where no start can happen: a copy of Andarium with no system (the
/// alert of the launch, and Start and Set up virtual machine off), a chip with no Metal 4 (a card, and both
/// off), and a device short of the space the next start asks (the card's figure is that start's own: the first
/// start of a guest asks for more than a start of a guest that has run). `-screen` names a screen of
/// `AppEntry`.
final class StartPreconditionsUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(_ screen: String) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    /// A label with its no-break spaces read as spaces.
    private func labels(_ app: XCUIApplication) -> [String] {
        app.staticTexts.allElementsBoundByIndex.map { $0.label.replacingOccurrences(of: "\u{00A0}", with: " ") }
    }

    private func waitForText(_ app: XCUIApplication, containing words: String, timeout: TimeInterval = 20) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if labels(app).contains(where: { $0.contains(words) }) { return true }
            Thread.sleep(forTimeInterval: 0.25)
        }
        return false
    }

    @MainActor
    func testACopyWithNoSystemSaysItIsIncompleteAndStartIsOff() {
        let app = launch("home-no-system")
        let alert = app.alerts["Andarium is incomplete"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20), "the launch's alert")
        // Matched by a predicate: an element is named by a string of at most 128 characters.
        let message =
            "This copy of Andarium is missing files it needs to start. Install Andarium again to fix it. Your virtual machine is erased if you delete Andarium first."
        XCTAssertTrue(alert.staticTexts.matching(NSPredicate(format: "label == %@", message)).firstMatch.exists)
        alert.buttons["OK"].tap()
        let start = app.buttons["Start"]
        XCTAssertTrue(start.waitForExistence(timeout: 20))
        XCTAssertFalse(start.isEnabled, "Start would only act out a boot")
        XCTAssertTrue(app.staticTexts["home-start-blocked"].exists, "the words under Start that say why")
    }

    /// Erase is the one row of the guest's own on Home that a copy with no system has nothing behind: it is off
    /// there, and on where the chip has no Metal 4 (a guest that exists can be erased).
    private func eraseCard(_ app: XCUIApplication) -> XCUIElement {
        app.buttons.matching(NSPredicate(format: "label BEGINSWITH %@", "Erase virtual machine")).firstMatch
    }

    @MainActor
    func testACopyWithNoSystemHasNothingToErase() {
        let app = launch("home-no-system")
        let alert = app.alerts["Andarium is incomplete"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20))
        alert.buttons["OK"].tap()
        let erase = eraseCard(app)
        XCTAssertTrue(erase.waitForExistence(timeout: 20), "Home's Erase card")
        XCTAssertFalse(erase.isEnabled, "erasing would only act on a guest that is not there")
    }

    @MainActor
    func testAChipWithNoMetal4CanStillEraseItsGuest() {
        let app = launch("home-no-metal")
        let erase = eraseCard(app)
        XCTAssertTrue(erase.waitForExistence(timeout: 20), "Home's Erase card")
        XCTAssertTrue(erase.isEnabled)
    }

    @MainActor
    func testACopyWithNoSystemOffersNoSetUp() {
        let app = launch("welcome-no-system")
        let alert = app.alerts["Andarium is incomplete"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20))
        alert.buttons["OK"].tap()
        let setUp = app.buttons["Set up virtual machine"]
        XCTAssertTrue(setUp.waitForExistence(timeout: 20))
        XCTAssertFalse(setUp.isEnabled)
        XCTAssertTrue(app.staticTexts["welcome-setup-blocked"].exists, "the words under Set up that say why")
    }

    @MainActor
    func testAChipWithNoMetal4SaysSoAndStartIsOff() {
        let app = launch("home-no-metal")
        XCTAssertTrue(app.staticTexts["Needs an A14 chip or later"].waitForExistence(timeout: 20))
        XCTAssertTrue(waitForText(app, containing: "needs Metal 4"))
        XCTAssertFalse(app.buttons["Start"].isEnabled)
    }

    @MainActor
    func testAChipWithNoMetal4OffersNoSetUpOnWelcome() {
        let app = launch("welcome-no-metal")
        XCTAssertTrue(app.staticTexts["Needs an A14 chip or later"].waitForExistence(timeout: 20))
        XCTAssertFalse(app.buttons["Set up virtual machine"].isEnabled)
    }

    /// Home warns by the figure of the start it would refuse: 1.5 GiB for a guest that has run, 3 GiB for the
    /// first start of one.
    @MainActor
    func testHomesLowSpaceCardNamesTheFigureOfTheNextStart() {
        let ran = launch("home-low-space")
        XCTAssertTrue(waitForText(ran, containing: "Starting needs 1.5 GiB free"), "\(labels(ran))")
        ran.terminate()
        let first = launch("home-first-start-low-space")
        XCTAssertTrue(waitForText(first, containing: "Starting needs 3 GiB free"), "\(labels(first))")
    }
}

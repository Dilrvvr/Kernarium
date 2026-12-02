// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The notice over the running guest when Android asks for the location while
/// the host will not answer, in the Simulator preview (`-screen
/// session-location-off`, `-not-allowed`, `-services-off` and `-on`): each
/// state with its words and its buttons, Not now, Turn On and the confirmation
/// that follows it, and no Location row in the session's Settings.
final class LocationNoticeUITests: XCTestCase {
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

    private func element(_ app: XCUIApplication, _ identifier: String) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    @MainActor
    func testLocationOffSaysSoAndOffersTurnOnAndNotNow() {
        let app = launch("session-location-off")
        XCTAssertTrue(element(app, "location-notice").waitForExistence(timeout: 20), "no notice")
        XCTAssertTrue(app.staticTexts["Location is off"].exists)
        XCTAssertTrue(app.staticTexts["Android asked for this device\u{2019}s location."].exists)
        XCTAssertTrue(app.buttons["Turn On"].exists)
        XCTAssertTrue(app.buttons["Not now"].exists)
        XCTAssertFalse(app.buttons["Open Settings"].exists, "iOS holds no way out here: Turn On is the fix")
    }

    @MainActor
    func testNotNowPutsTheNoticeAwayAndNothingTurnsOn() {
        let app = launch("session-location-off")
        let notice = element(app, "location-notice")
        XCTAssertTrue(notice.waitForExistence(timeout: 20))
        app.buttons["Not now"].tap()
        XCTAssertTrue(notice.waitForNonExistence(timeout: 5), "the notice stays after Not now")
        XCTAssertFalse(element(app, "location-notice-on").exists, "Not now turned Location on")
    }

    @MainActor
    func testTurnOnGivesWayToTheConfirmation() {
        let app = launch("session-location-off")
        XCTAssertTrue(element(app, "location-notice").waitForExistence(timeout: 20))
        app.buttons["Turn On"].tap()
        // Only what a short life allows: the confirmation goes by itself after four seconds, so its words
        // are checked on the screen that holds it (`testTheConfirmationStandsAloneWithNoButton`).
        XCTAssertTrue(element(app, "location-notice-on").waitForExistence(timeout: 10), "no confirmation")
        XCTAssertFalse(element(app, "location-notice").exists, "the notice stays beside its confirmation")
    }

    @MainActor
    func testWhenIOSDoesNotAllowAndroidIsTold() {
        let app = launch("session-location-not-allowed")
        XCTAssertTrue(element(app, "location-notice").waitForExistence(timeout: 20), "no notice")
        XCTAssertTrue(app.staticTexts["Andarium can\u{2019}t use the location"].exists)
        XCTAssertTrue(
            app.staticTexts["Android asked for it. Allow Location for Andarium in Settings."].exists)
        XCTAssertTrue(app.buttons["Open Settings"].exists)
        XCTAssertTrue(app.buttons["Not now"].exists)
        XCTAssertFalse(app.buttons["Turn On"].exists, "a refusal cannot be turned on from here")
    }

    @MainActor
    func testWhenLocationServicesAreOffTheNoticeSaysWhere() {
        let app = launch("session-location-services-off")
        XCTAssertTrue(element(app, "location-notice").waitForExistence(timeout: 20), "no notice")
        XCTAssertTrue(app.staticTexts["Location Services are off"].exists)
        XCTAssertTrue(
            app.staticTexts[
                "Android asked for your location. Turn them on in Settings, under Privacy & Security."
            ].exists)
        XCTAssertTrue(app.buttons["Open Settings"].exists)
        XCTAssertTrue(app.buttons["Not now"].exists)
        XCTAssertFalse(app.buttons["Turn On"].exists)
    }

    @MainActor
    func testTheConfirmationStandsAloneWithNoButton() {
        let app = launch("session-location-on")
        XCTAssertTrue(element(app, "location-notice-on").waitForExistence(timeout: 20), "no confirmation")
        XCTAssertTrue(app.staticTexts["Location is on"].exists)
        XCTAssertTrue(app.staticTexts["If the app is still searching, try again in the app."].exists)
        XCTAssertFalse(element(app, "location-notice").exists)
        XCTAssertFalse(app.buttons["Turn On"].exists || app.buttons["Not now"].exists)
    }

    @MainActor
    func testTheSessionsSettingsHasNoLocationRow() {
        let app = launch("session-location-off")
        XCTAssertTrue(element(app, "location-notice").waitForExistence(timeout: 20))
        let found = sessionKeys(in: app, timeout: 20)
        XCTAssertNotNil(found, "no side keys")
        if case .closed(let keys)? = found {
            // The keys slide in with the session; a tap before they land misses.
            let landed = expectation(for: NSPredicate(format: "hittable == true"), evaluatedWith: keys)
            wait(for: [landed], timeout: 10)
            keys.tap()
        }
        let settings = app.buttons["Settings"]
        XCTAssertTrue(settings.waitForExistence(timeout: 10), "the side keys have no Settings")
        settings.tap()
        // The sheet is up when its first section is: Install APK, as in every session.
        let installRow = app.descendants(matching: .any)
            .matching(NSPredicate(format: "label BEGINSWITH %@", "Install APK")).firstMatch
        XCTAssertTrue(installRow.waitForExistence(timeout: 10), "Settings did not open")
        XCTAssertFalse(app.switches["settings-location"].exists, "the session's Settings has a Location switch")
        XCTAssertFalse(app.staticTexts["Location"].exists, "the session's Settings has a Location row")
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import XCTest

/// The switch for finding devices on the Wi-Fi in the preview's Home: off with
/// the line that says why, on, and with the local network refused.
final class LocalDiscoveryUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func open(_ screen: String) -> (XCUIApplication, XCUIElement) {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen]
        app.launch()
        let toggle = app.switches["home-local-discovery-switch"].firstMatch
        XCTAssertTrue(toggle.waitForExistence(timeout: 30), "\(screen) has no switch for finding devices")
        return (app, toggle)
    }

    @MainActor
    private func attachPicture(_ name: String) {
        let attachment = XCTAttachment(screenshot: XCUIScreen.main.screenshot())
        attachment.name = name
        attachment.lifetime = .keepAlways
        add(attachment)
    }

    @MainActor
    private func tap(_ toggle: XCUIElement) {
        (toggle.switches.firstMatch.exists ? toggle.switches.firstMatch : toggle).tap()
    }

    @MainActor
    func testTheSwitchIsOffUntilItIsTurnedOn() {
        let (app, toggle) = open("home-local-discovery")
        XCTAssertEqual(toggle.value as? String, "0")
        XCTAssertTrue(toggle.label.contains("Device discovery"), toggle.label)
        XCTAssertTrue(
            toggle.label.contains("Android apps can find printers, speakers and more on your Wi-Fi."), toggle.label)
        attachPicture("local-discovery-off")
        tap(toggle)
        let on = XCTNSPredicateExpectation(predicate: NSPredicate(format: "value == '1'"), object: toggle)
        XCTAssertEqual(XCTWaiter.wait(for: [on], timeout: 10), .completed, "\(String(describing: toggle.value))")
        XCTAssertFalse(app.alerts.firstMatch.exists, "the preview asks nothing of its own")
        attachPicture("local-discovery-on")
    }

    @MainActor
    func testARefusalIsSaidAndTheTapOffersSettings() {
        let (app, toggle) = open("home-local-discovery-refused")
        XCTAssertEqual(toggle.value as? String, "0")
        XCTAssertTrue(toggle.label.contains("Not allowed in Settings"), toggle.label)
        attachPicture("local-discovery-refused")
        tap(toggle)
        let alert = app.alerts.firstMatch
        XCTAssertTrue(alert.waitForExistence(timeout: 10))
        XCTAssertTrue(alert.buttons["Open Settings"].exists, "\(alert.debugDescription)")
        attachPicture("local-discovery-refused-alert")
        alert.buttons["Not now"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 10))
        XCTAssertEqual(toggle.value as? String, "0")
    }
}

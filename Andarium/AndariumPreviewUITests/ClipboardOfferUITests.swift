// SPDX-License-Identifier: GPL-2.0-or-later
import UIKit
import XCTest

/// The card over the running guest that offers a copy made on this device, in the Simulator preview (`-screen
/// session-clipboard-offer`): its caption and the system's Paste control, a tap on the real control that sends the
/// pasteboard's text and says so, no "Allow Paste" prompt from iOS (the card is opaque and uncovered, which iOS
/// checks), and a close that takes it away without sending anything.
final class ClipboardOfferUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch() -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", "session-clipboard-offer"]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "session-clipboard-offer did not open")
        return app
    }

    private func element(_ app: XCUIApplication, _ identifier: String) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    /// iOS asks "Allow Paste" in SpringBoard when it refuses a Paste control's tap.
    private func pasteAlertAppears(timeout: TimeInterval) -> Bool {
        let springboard = XCUIApplication(bundleIdentifier: "com.apple.springboard")
        return springboard.alerts.firstMatch.waitForExistence(timeout: timeout)
    }

    @MainActor
    func testTheCardSaysWhatWasCopiedAndHoldsTheSystemPasteControl() {
        let app = launch()
        XCTAssertTrue(element(app, "clipboard-offer").waitForExistence(timeout: 20), "no card")
        XCTAssertTrue(app.staticTexts["Copied on this device"].exists)
        XCTAssertTrue(element(app, "clipboard-offer-paste").exists, "no Paste control")
        XCTAssertTrue(app.buttons["Dismiss"].exists)
    }

    @MainActor
    func testTappingTheRealControlSendsTheTextAndTakesTheCardAway() {
        UIPasteboard.general.string = "a few artificial words"
        let app = launch()
        let card = element(app, "clipboard-offer")
        XCTAssertTrue(card.waitForExistence(timeout: 20), "no card")
        element(app, "clipboard-offer-paste").tap()
        XCTAssertTrue(
            element(app, "clipboard-notice-sent").waitForExistence(timeout: 10),
            "the tap did not deliver the text: no \u{201C}Copied to Android.\u{201D} notice")
        XCTAssertTrue(card.waitForNonExistence(timeout: 5), "the card stays after the tap")
        XCTAssertFalse(pasteAlertAppears(timeout: 2), "iOS asked to allow the paste: the card failed its checks")
    }

    @MainActor
    func testTheCloseButtonTakesTheCardAwayAndSendsNothing() {
        UIPasteboard.general.string = "words that must stay on this device"
        let app = launch()
        let card = element(app, "clipboard-offer")
        XCTAssertTrue(card.waitForExistence(timeout: 20), "no card")
        app.buttons["Dismiss"].tap()
        XCTAssertTrue(card.waitForNonExistence(timeout: 5), "the card stays after Dismiss")
        XCTAssertFalse(element(app, "clipboard-notice-sent").exists, "Dismiss sent the text")
    }
}

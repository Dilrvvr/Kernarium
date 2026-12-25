// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The failure screen of a start the host refused for memory, in the Simulator preview: where the
/// installation was signed without a capability its memory needs (`-entitlements`), the screen takes the
/// Home card's title, says to install again, offers How to fix and names the capability in its report;
/// where nothing is missing it says what it couldn't give. An end that is no memory refusal offers nothing of
/// the sort. `-screen` names a screen of `AppEntry`; the words of every card are `StartCardUITests`'.
final class FailedStartUITests: XCTestCase {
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

    private func text(_ app: XCUIApplication, containing words: String) -> XCUIElement {
        app.staticTexts.matching(NSPredicate(format: "label CONTAINS %@", words)).firstMatch
    }

    private func howToFix(_ app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any)["end-entitlement-fix"].firstMatch
    }

    @MainActor
    func testAStartWithNoRoomNamesTheCapabilityAndOffersHowToFix() {
        let app = launch("failed-no-room")
        XCTAssertTrue(app.staticTexts["Installed without Increased Memory Limit"].waitForExistence(timeout: 20))
        // A query by a string takes 128 characters at most.
        let words =
            "The virtual machine couldn’t get enough memory to start. See How\u{00A0}to\u{00A0}fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first."
        XCTAssertTrue(
            app.staticTexts.matching(NSPredicate(format: "label == %@", words)).firstMatch.exists,
            "the text, with the button's label kept on one line")
        XCTAssertTrue(howToFix(app).exists, "no How to fix")
        XCTAssertTrue(app.buttons["How to fix"].exists)
        XCTAssertTrue(app.buttons["Copy report"].exists)
        // The report names the capability, and no longer says the device has no room.
        XCTAssertTrue(text(app, containing: "installed without Increased Memory Limit").exists)
        XCTAssertFalse(text(app, containing: "no room").exists, "the report still blames the device")
        XCTAssertFalse(app.staticTexts["The virtual machine could not start"].exists)
    }

    @MainActor
    func testExtendedVirtualAddressingIsNamedWhereThatIsWhatIsMissing() {
        let app = launch("failed-no-room", ["-entitlements", "eva"])
        XCTAssertTrue(app.staticTexts["Installed without Extended Virtual Addressing"].waitForExistence(timeout: 20))
        XCTAssertTrue(howToFix(app).exists)
        XCTAssertTrue(text(app, containing: "installed without Extended Virtual Addressing").exists)
    }

    @MainActor
    func testWithNothingMissingTheScreenSaysThereIsNoRoom() {
        let app = launch("failed-no-room", ["-entitlements", "none"])
        XCTAssertTrue(app.staticTexts["The virtual machine could not start"].waitForExistence(timeout: 20))
        XCTAssertTrue(text(app, containing: "couldn’t make enough memory room").exists)
        XCTAssertFalse(howToFix(app).exists, "How to fix with nothing missing")
        XCTAssertTrue(
            text(app, containing: "this device has no room for the virtual machine’s memory").exists,
            "the report's reason changed")
    }

    @MainActor
    func testARefusedSizeOffersInstallingAgainAndLoweringTheMemory() {
        let app = launch("failed-memory", ["-entitlements", "iml"])
        XCTAssertTrue(app.staticTexts["Installed without Increased Memory Limit"].waitForExistence(timeout: 20))
        XCTAssertTrue(
            text(
                app,
                containing:
                    "lower memory with Edit under Virtual machine. Or see How\u{00A0}to\u{00A0}fix to install Andarium again with its memory capability."
            )
            .exists)
        XCTAssertTrue(text(app, containing: "lower memory with Edit under Virtual machine").exists)
        // The figure keeps its unit: a no-break space joins it and GiB, as on the Home card. It is the preview
        // guest's own size, what a new guest gets on the mock device: 2.5 GiB on a phone, 3.5 GiB on an iPad.
        let size = UIDevice.current.userInterfaceIdiom == .pad ? "3.5" : "2.5"
        XCTAssertTrue(text(app, containing: "couldn’t get \(size)\u{00A0}GiB of memory").exists, "the size can split across lines")
        XCTAssertTrue(howToFix(app).exists)
    }

    @MainActor
    func testARefusedSizeWithNothingMissingKeepsItsWords() {
        let app = launch("failed-memory")
        XCTAssertTrue(app.staticTexts["The virtual machine could not start"].waitForExistence(timeout: 20))
        XCTAssertTrue(text(app, containing: "This device couldn’t give it").exists)
        XCTAssertFalse(howToFix(app).exists)
    }

    /// How to fix is the way to the fix, so it is a control of the ordinary size: 44 points at the least, as
    /// Copy report is (the minimum touch target), where the text is long and where it is short.
    @MainActor
    func testHowToFixIsAtLeast44PointsHigh() {
        for (screen, arguments) in [
            ("failed-no-room", [String]()), ("failed-no-room", ["-entitlements", "eva"]),
            ("failed-memory", ["-entitlements", "iml"]),
        ] {
            let app = launch(screen, arguments)
            let fix = app.buttons["How to fix"]
            XCTAssertTrue(fix.waitForExistence(timeout: 20), "\(screen) \(arguments)")
            XCTAssertGreaterThanOrEqual(fix.frame.height, 44, "\(screen) \(arguments): How to fix is too short to touch")
            XCTAssertGreaterThanOrEqual(fix.frame.width, 44)
            app.terminate()
        }
    }

    /// At the largest ordinary text size the words are taller than a small screen, in Japanese most: the
    /// column scrolls to its end instead of cutting the words with an ellipsis.
    @MainActor
    func testALargeTextSizeScrollsTheColumnInsteadOfCuttingTheWords() {
        for (screen, arguments) in [("failed-memory", ["-entitlements", "iml"]), ("failed-no-room", [String]())] {
            let app = launch(screen, arguments + ["-UIPreferredContentSizeCategoryName", "UICTContentSizeCategoryXXXL"])
            XCTAssertTrue(howToFix(app).waitForExistence(timeout: 20), screen)
            XCTAssertEqual(app.scrollViews.count, 1, "\(screen): the column does not scroll")
            let copy = app.buttons["Copy report"]
            var swipes = 0
            while !copy.isHittable, swipes < 4 {
                app.swipeUp()
                swipes += 1
            }
            XCTAssertTrue(copy.isHittable, "\(screen): Copy report cannot be reached")
            app.terminate()
        }
    }

    /// The address a button opened, read from the alert the preview shows in place of the page
    /// (`-recordOpenedAddress`): the Simulator opens nothing.
    @MainActor
    private func openedAddress(_ screen: String, _ arguments: [String] = []) -> String {
        let app = launch(screen, ["-recordOpenedAddress", "YES"] + arguments)
        // By label: the Home card's identifier is on the whole card as well as on its button.
        let button = app.buttons["How to fix"]
        XCTAssertTrue(button.waitForExistence(timeout: 20), "\(screen) has no How to fix")
        button.tap()
        let alert = app.alerts["Opened address"]
        XCTAssertTrue(alert.waitForExistence(timeout: 10), "\(screen): How to fix opened nothing")
        let address = alert.staticTexts.matching(NSPredicate(format: "label BEGINSWITH %@", "http")).firstMatch
        XCTAssertTrue(address.exists, "the alert names no address")
        let opened = address.label
        app.terminate()
        return opened
    }

    /// The failure screen's How to fix opens what the Home card's button opens: the sideloading notes.
    @MainActor
    func testHowToFixOpensWhatTheHomeCardsButtonOpens() {
        let card = openedAddress("home-entitlements")
        XCTAssertTrue(card.hasSuffix("/wiki/Sideloading"), "the card opened \(card)")
        XCTAssertEqual(openedAddress("failed-no-room"), card)
        XCTAssertEqual(openedAddress("failed-memory", ["-entitlements", "iml"]), card, "a smaller size offered")
    }

    /// The screens the installation's words and button change pass the audit the other screens pass
    /// (`AccessibilityUITests`): element descriptions and traits.
    @MainActor
    func testTheScreensWithTheButtonPassTheAccessibilityAudit() throws {
        for (screen, arguments) in [
            ("failed-no-room", [String]()), ("failed-no-room", ["-entitlements", "eva"]),
            ("failed-memory", ["-entitlements", "iml"]),
        ] {
            let app = launch(screen, arguments)
            XCTAssertTrue(howToFix(app).waitForExistence(timeout: 20), "\(screen) \(arguments)")
            try app.performAccessibilityAudit(for: [.sufficientElementDescription, .trait]) { issue in
                let element = issue.element.map { "\($0.label) (\($0.identifier))" } ?? "no element"
                XCTFail("\(screen) \(arguments): \(issue.compactDescription): \(element)")
                return true
            }
            app.terminate()
        }
    }

    /// A start that ended before the runtime ran the guest (the disk, the display, the runtime library): the
    /// screen says the machine could not start, whatever the cause, and the report names it.
    @MainActor
    func testAStartThatNeverReachedTheRuntimeSaysItCouldNotStartAndNamesTheCause() {
        let app = launch("failed-before-runtime")
        XCTAssertTrue(app.staticTexts["The virtual machine could not start"].waitForExistence(timeout: 20))
        XCTAssertTrue(app.staticTexts["To start it again, close Andarium in the App Switcher and open it again."].exists)
        XCTAssertTrue(text(app, containing: "it could not start (the display is not ready)").exists, "the report's cause")
        XCTAssertTrue(app.buttons["Copy report"].exists)
        XCTAssertFalse(howToFix(app).exists)
        XCTAssertFalse(app.staticTexts["The virtual machine stopped unexpectedly"].exists)
    }

    /// A signal the guest ran into names only its number.
    @MainActor
    func testARuntimeStatusSaysTheGuestStoppedAndNamesOnlyItsNumber() {
        let app = launch("failed")
        XCTAssertTrue(app.staticTexts["The virtual machine stopped unexpectedly"].waitForExistence(timeout: 20))
        XCTAssertTrue(text(app, containing: "runtime result -11").exists, "the report's status")
        XCTAssertFalse(app.staticTexts["The virtual machine could not start"].exists)
    }

    /// A guest the restart guard stopped: the headline and the report say it kept restarting.
    @MainActor
    func testARestartLoopTheGuardStoppedSaysSo() {
        let app = launch("failed-loop")
        XCTAssertTrue(app.staticTexts["The virtual machine kept restarting"].waitForExistence(timeout: 20))
        XCTAssertTrue(text(app, containing: "the virtual machine kept restarting").exists)
        XCTAssertFalse(howToFix(app).exists)
    }

    @MainActor
    func testTheEndsOfAStartThatNeverReachedTheRuntimePassTheAccessibilityAudit() throws {
        for screen in ["failed-before-runtime", "failed-loop"] {
            let app = launch(screen)
            XCTAssertTrue(app.buttons["Copy report"].waitForExistence(timeout: 20), screen)
            try app.performAccessibilityAudit(for: [.sufficientElementDescription, .trait]) { issue in
                let element = issue.element.map { "\($0.label) (\($0.identifier))" } ?? "no element"
                XCTFail("\(screen): \(issue.compactDescription): \(element)")
                return true
            }
            app.terminate()
        }
    }

    @MainActor
    func testAnotherEndOffersNoButtonWhateverTheInstallationLacks() {
        for screen in ["failed", "stopped"] {
            let app = launch(screen, ["-entitlements", "iml"])
            XCTAssertTrue(app.buttons["Copy report"].waitForExistence(timeout: 20), screen)
            XCTAssertFalse(howToFix(app).exists, "\(screen) offers How to fix")
            XCTAssertFalse(app.staticTexts["Installed without Increased Memory Limit"].exists, screen)
            app.terminate()
        }
    }
}

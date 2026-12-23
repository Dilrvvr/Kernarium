// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The cards of a start that did not happen, K01 to K14 and P2 to P5, in the Simulator preview, light and dark: the words,
/// the buttons and what they do, the order VoiceOver reads them in (which is the order they are laid out in),
/// and a picture of each, kept with the result. `-screen` names a screen of `AppEntry`, `-entitlements` what the
/// installation was signed without and `-installation` how Andarium was installed.
final class StartCardUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    private struct Page {
        let card: String
        let screen: String
        var arguments: [String] = []
        let headline: String
        let advice: String
        var howToFix = false
    }

    private struct Dialog {
        let card: String
        let screen: String
        var arguments: [String] = []
        let title: String
        let message: String
        let buttons: [String]
    }

    private static let couldNotStart = "The virtual machine could not start"
    private static let again = "To start it again, close Andarium in the App Switcher and open it again."
    private static let noRoom =
        "This device couldn’t make enough memory room for the virtual machine. Closing other apps or installing Andarium again with its memory capabilities may help. Your virtual machine is erased if you delete Andarium first."
    private static let damaged =
        "This copy of Andarium couldn’t load what it needs. Installing Andarium again may help. Your virtual machine is erased if you delete Andarium first."

    private static let pages: [Page] = [
        Page(card: "K02", screen: "failed-damaged-app", headline: couldNotStart, advice: damaged),
        Page(
            card: "K04", screen: "failed-files", headline: couldNotStart,
            advice:
                "Its files couldn’t be prepared. Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
        ),
        Page(
            card: "K06", screen: "failed-no-space", headline: "Not enough free space",
            advice:
                "Free up space in Settings › General › {device} Storage, then close Andarium in the App Switcher and open it again."
        ),
        Page(
            card: "K07", screen: "failed-memory", arguments: ["-entitlements", "iml", "-installation", "hosted"],
            headline: "Installed without Increased Memory Limit",
            advice:
                "The virtual machine couldn’t get {size} of memory inside this host app. See How to fix, or reopen the app and lower memory with Edit under Virtual machine.",
            howToFix: true),
        Page(
            card: "K08", screen: "failed-memory", arguments: ["-entitlements", "iml", "-installation", "pal"],
            headline: "Installed without Increased Memory Limit",
            advice:
                "The virtual machine couldn’t get enough memory to start. Update Andarium in AltStore PAL, or install it again. Your virtual machine is erased if you delete Andarium first."
        ),
        Page(
            card: "K09", screen: "failed-no-room", arguments: ["-entitlements", "none"], headline: couldNotStart,
            advice: noRoom),
        Page(
            card: "K09-unsigned", screen: "failed-no-room", arguments: ["-entitlements", "unknown"],
            headline: couldNotStart, advice: noRoom, howToFix: true),
        Page(
            card: "K10", screen: "failed-memory-minimum", headline: couldNotStart,
            advice:
                "This device couldn’t give it enough memory. Closing other apps, or reopening Andarium and choosing fewer processors or turning off Camera, may help."
        ),
        Page(
            card: "K11", screen: "failed-camera-memory", headline: couldNotStart,
            advice:
                "Camera and the virtual machine need more graphics memory than this device allows. Close Andarium in the App Switcher, reopen it and turn off Camera in Capabilities or lower memory with Edit under Virtual machine."
        ),
        Page(
            card: "K12", screen: "failed-root-paused", headline: couldNotStart,
            advice:
                "Root has been paused for the next start. Close Andarium in the App Switcher and open it again to choose how to start."
        ),
        Page(
            card: "K13", screen: "failed-loop", headline: "The virtual machine kept restarting",
            advice:
                "Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
        ),
        Page(card: "K14", screen: "failed-before-runtime", headline: couldNotStart, advice: again),
        Page(
            card: "P2", screen: "failed-out-of-memory", headline: couldNotStart,
            advice:
                "This device ran out of memory while starting. Close other apps, then close Andarium in the App Switcher and open it again."
        ),
        Page(
            card: "P3", screen: "failed-setup", headline: couldNotStart,
            advice: "Android couldn’t get ready to start. Close Andarium in the App Switcher and open it again."),
        Page(
            card: "P4", screen: "failed-unsupported-setup", headline: couldNotStart,
            advice:
                "This version of Andarium can’t run the virtual machine with its current setup. Update Andarium, or install it again. Your virtual machine is erased if you delete Andarium first."
        ),
        Page(
            card: "P5", screen: "failed-screen-not-ready", headline: couldNotStart,
            advice: "The screen wasn’t ready in time. Close Andarium in the App Switcher and open it again."),
        Page(
            card: "sideload", screen: "failed-memory", arguments: ["-entitlements", "iml"],
            headline: "Installed without Increased Memory Limit",
            advice:
                "Or see How to fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first.",
            howToFix: true),
    ]

    private static let dialogs: [Dialog] = [
        Dialog(
            card: "K01", screen: "home-no-system", title: "Andarium is incomplete",
            message:
                "This copy of Andarium is missing files it needs to start. Install Andarium again to fix it. Your virtual machine is erased if you delete Andarium first.",
            buttons: ["OK"]),
        Dialog(
            card: "K03", screen: "welcome-unreadable-settings", title: "Virtual machine settings can’t be read",
            message: "Repair keeps your data and writes new settings, or erase the virtual machine to start over.",
            buttons: ["Repair", "Erase Virtual Machine", "Not Now"]),
        Dialog(
            card: "K05", screen: "home-storage-refused", title: "Not enough free space",
            message:
                "Starting needs {reserve} free. Free up space in Settings › General › {device} Storage, or delete snapshots.",
            buttons: ["Manage snapshots", "OK"]),
        Dialog(
            card: "K05-no-snapshots", screen: "home-storage-refused-none", title: "Not enough free space",
            message: "Starting needs {reserve} free. Free up space in Settings › General › {device} Storage.",
            buttons: ["OK"]),
    ]

    @MainActor
    private func launch(_ screen: String, _ arguments: [String] = []) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    /// A label with its no-break spaces read as spaces.
    private func spaced(_ label: String) -> String { label.replacingOccurrences(of: "\u{00A0}", with: " ") }

    /// The first static text under `root` whose label, with no-break spaces read as spaces, `matches`.
    @MainActor
    private func text(
        _ root: XCUIElement, timeout: TimeInterval = 20, where matches: (String) -> Bool
    ) -> XCUIElement? {
        let deadline = Date().addingTimeInterval(timeout)
        repeat {
            if let found = root.staticTexts.allElementsBoundByIndex.first(where: { matches(spaced($0.label)) }) {
                return found
            }
            Thread.sleep(forTimeInterval: 0.25)
        } while Date() < deadline
        return nil
    }

    /// The words with the device's name and, for the words of a size or a reserve, any figure in their place.
    private func pattern(_ words: String) -> (String) -> Bool {
        let device = UIDevice.current.userInterfaceIdiom == .pad ? "iPad" : "iPhone"
        let filled = words.replacingOccurrences(of: "{device}", with: device)
        let expression = NSRegularExpression.escapedPattern(for: filled)
            .replacingOccurrences(of: "\\{size\\}", with: "[0-9.]+ GiB")
            .replacingOccurrences(of: "\\{reserve\\}", with: "[0-9.]+ [GM]iB")
        return { $0.range(of: expression, options: .regularExpression) != nil }
    }

    private func picture(_ name: String) {
        let attachment = XCTAttachment(screenshot: XCUIScreen.main.screenshot())
        attachment.name = name
        attachment.lifetime = .keepAlways
        add(attachment)
    }

    @MainActor
    private func checkAccessibility(_ app: XCUIApplication, _ card: String) throws {
        try app.performAccessibilityAudit(for: [.sufficientElementDescription, .trait]) { issue in
            let element = issue.element.map { "\($0.label) (\($0.identifier))" } ?? "no element"
            XCTFail("\(card): \(issue.compactDescription): \(element)")
            return true
        }
    }

    private static let appearances = ["light", "dark"]

    /// `screen` drawn in `appearance`, whatever the Simulator's own.
    @MainActor
    private func launch(_ screen: String, in appearance: String, _ arguments: [String]) -> XCUIApplication {
        launch(screen, ["-colorScheme", appearance] + arguments)
    }

    /// The failure screen's cards: headline, words, How to fix where the words name it, the report and Copy
    /// report, in that order down the screen.
    @MainActor
    func testTheFailureScreensCards() throws {
        for appearance in Self.appearances {
            for page in Self.pages {
                let app = launch(page.screen, in: appearance, page.arguments)
                let headline = try XCTUnwrap(
                    text(app, where: { $0 == page.headline }), "\(page.card): headline")
                let advice = try XCTUnwrap(
                    text(app, where: pattern(page.advice)), "\(page.card): \(app.debugDescription)")
                let copy = app.buttons["Copy report"]
                XCTAssertTrue(copy.exists, "\(page.card): Copy report")
                let fix = app.buttons["How to fix"]
                XCTAssertEqual(fix.exists, page.howToFix, "\(page.card): How to fix")
                XCTAssertLessThan(headline.frame.minY, advice.frame.minY, page.card)
                if page.howToFix {
                    XCTAssertLessThan(advice.frame.minY, fix.frame.minY, page.card)
                    XCTAssertLessThan(fix.frame.minY, copy.frame.minY, page.card)
                } else {
                    XCTAssertLessThan(advice.frame.minY, copy.frame.minY, page.card)
                }
                picture("\(page.card)-\(appearance)")
                try checkAccessibility(app, page.card)
                copy.tap()
                XCTAssertTrue(
                    app.buttons["Copied"].waitForExistence(timeout: 10), "\(page.card): Copy report does nothing")
                app.terminate()
            }
        }
    }

    /// The alerts' cards: title, words and buttons, in the order the alert lays them out.
    @MainActor
    func testTheAlertsCards() throws {
        for appearance in Self.appearances {
            for dialog in Self.dialogs {
                let app = launch(dialog.screen, in: appearance, dialog.arguments)
                let alert = app.alerts[dialog.title]
                XCTAssertTrue(alert.waitForExistence(timeout: 20), "\(dialog.card): the alert")
                XCTAssertNotNil(
                    text(alert, where: pattern(dialog.message)), "\(dialog.card): \(alert.debugDescription)")
                XCTAssertEqual(
                    alert.buttons.allElementsBoundByIndex.map(\.label), dialog.buttons, "\(dialog.card): buttons")
                picture("\(dialog.card)-\(appearance)")
                try checkAccessibility(app, dialog.card)
                app.terminate()
            }
        }
    }

    /// The Home card of a capability the installation lacks, as worded for another application and for AltStore
    /// PAL, which has no button.
    @MainActor
    func testHomesCardFollowsTheInstallation() throws {
        let cards = [
            (
                "K07-home", "hosted",
                "The app running Andarium lacks this capability, so Android gets less memory. Install Andarium on its own, or sign the host app with it.",
                true
            ),
            (
                "K08-home", "pal",
                "Android may get less memory or fail to start. Update Andarium in AltStore PAL.", false
            ),
        ]
        for appearance in Self.appearances {
            for (card, installation, words, howToFix) in cards {
                let app = launch("home-entitlements", in: appearance, ["-installation", installation])
                func shown(_ part: String) -> XCUIElement {
                    app.descendants(matching: .any).matching(NSPredicate(format: "label CONTAINS %@", part)).firstMatch
                }
                XCTAssertTrue(
                    shown("Installed without Increased Memory Limit").waitForExistence(timeout: 20), "\(card): the card"
                )
                XCTAssertTrue(shown(words).exists, "\(card): \(app.debugDescription)")
                XCTAssertEqual(app.buttons["How to fix"].exists, howToFix, "\(card): How to fix")
                XCTAssertTrue(app.buttons["Start"].isEnabled, "\(card): Start stays")
                picture("\(card)-\(appearance)")
                try checkAccessibility(app, card)
                app.terminate()
            }
        }
    }

    /// Manage snapshots opens the snapshots, OK and Not Now only close the alert.
    @MainActor
    func testTheAlertsButtonsDoWhatTheySay() {
        var app = launch("home-storage-refused")
        var alert = app.alerts["Not enough free space"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20))
        alert.buttons["Manage snapshots"].tap()
        XCTAssertTrue(app.navigationBars["Snapshots"].waitForExistence(timeout: 10), "Manage snapshots opens them")
        app.terminate()

        app = launch("home-storage-refused")
        alert = app.alerts["Not enough free space"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20))
        alert.buttons["OK"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 10))
        XCTAssertFalse(app.navigationBars["Snapshots"].exists)
        app.terminate()

        app = launch("welcome-unreadable-settings")
        alert = app.alerts["Virtual machine settings can’t be read"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20))
        alert.buttons["Not Now"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 10))
        XCTAssertTrue(app.buttons["Set up virtual machine"].exists, "Welcome is left")
        app.terminate()

        app = launch("welcome-unreadable-settings")
        alert = app.alerts["Virtual machine settings can’t be read"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20))
        alert.buttons["Erase Virtual Machine"].tap()
        XCTAssertTrue(
            app.alerts["Erase virtual machine?"].waitForExistence(timeout: 10), "erasing asks first")
    }
}

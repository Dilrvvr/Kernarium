// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import XCTest

/// Recovery's own controls in the Simulator preview: the open side keys (one column, on either
/// edge), the Recovery section of Settings and the four alerts it opens, and ADB over network with
/// the access chosen. Each screen of `AppEntry` named `recovery-*` plays what the person sees.
final class RecoveryControlsUITests: XCTestCase {
    /// The largest text size iOS offers.
    private static let largestText = ["-UIPreferredContentSizeCategoryName", "UICTContentSizeCategoryAccessibilityXXXL"]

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

    /// An element of any kind, by its label or identifier.
    @MainActor
    private func element(_ name: String, in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any)[name].firstMatch
    }

    // MARK: Side keys

    /// Power, Up, Down and Settings are one column of a key's width, each under the one before, on
    /// the edge the person put the keys; there is no Back or Home.
    @MainActor
    private func checkKeys(_ screen: String, leading: Bool) {
        let app = launch(screen)
        let power = app.buttons["Power"]
        XCTAssertTrue(power.waitForExistence(timeout: 20), "\(screen) has no Power key")
        let keys = ["Power", "Up", "Down", "Settings"].map { app.buttons[$0] }
        for key in keys { XCTAssertTrue(key.exists, "\(screen) lacks \(key.label)") }
        XCTAssertFalse(app.buttons["Back"].exists, "\(screen) has Back")
        XCTAssertFalse(app.buttons["Home"].exists, "\(screen) has Home")
        let frames = keys.map(\.frame)
        for frame in frames {
            XCTAssertEqual(frame.minX, frames[0].minX, accuracy: 1, "\(screen): the keys are not in one column")
            XCTAssertLessThanOrEqual(frame.width, 52.5, "\(screen): a key is wider than the column")
        }
        for (above, below) in zip(frames, frames.dropFirst()) {
            XCTAssertLessThanOrEqual(above.maxY, below.minY + 0.5, "\(screen): the keys are not in order down the edge")
        }
        let middle = app.windows.firstMatch.frame.midX
        XCTAssertEqual(frames[0].midX < middle, leading, "\(screen): the keys are on the wrong edge")
        // Settings is a key like the others: it takes a touch.
        XCTAssertTrue(keys[3].isHittable, "\(screen): Settings cannot be touched")
    }

    @MainActor func testTheOpenKeysAreOneColumnOnTheRightEdge() {
        checkKeys("recovery-open", leading: false)
    }

    @MainActor func testTheOpenKeysAreOneColumnOnTheLeftEdge() {
        checkKeys("recovery-open-left", leading: true)
    }

    // MARK: Settings

    /// The Recovery section: the heading, the two reboots, then Power off and Force stop, each under
    /// the one before, and no sentence under the section.
    @MainActor
    private func checkSection(_ arguments: [String]) {
        let app = launch("recovery-settings", arguments)
        let identifiers = [
            "settings-recovery-reboot-system", "settings-recovery-reboot-recovery",
            "settings-recovery-power-off", "settings-recovery-force-stop",
        ]
        let rows = identifiers.map { app.buttons[$0] }
        XCTAssertTrue(rows[0].waitForExistence(timeout: 20), "no Reboot to Android row")
        XCTAssertTrue(app.staticTexts["Recovery"].exists, "the section has no heading")
        for (identifier, row) in zip(identifiers, rows) { XCTAssertTrue(row.exists, "no \(identifier)") }
        for (above, below) in zip(rows, rows.dropFirst()) {
            XCTAssertLessThan(above.frame.minY, below.frame.minY, "the rows are not in order")
        }
        XCTAssertFalse(app.staticTexts["Stops the virtual machine at once. An update in progress will be interrupted."].exists)
        // The second group has no heading of its own, and nothing is written under the section.
        let texts = app.staticTexts.allElementsBoundByIndex.filter { $0.frame.width > 0 }
        XCTAssertFalse(
            texts.contains { $0.frame.minY > rows[1].frame.maxY && $0.frame.maxY < rows[2].frame.minY },
            "something stands between the two groups")
        let stats = app.staticTexts["Stats"]
        if stats.exists {
            XCTAssertFalse(
                texts.contains { $0.frame.minY > rows[3].frame.maxY && $0.frame.maxY < stats.frame.minY },
                "something is written under the section")
        }
        for row in rows {
            XCTAssertLessThanOrEqual(row.frame.maxX, app.windows.firstMatch.frame.maxX, "a row runs off the screen")
        }
    }

    @MainActor func testTheRecoverySectionIsTwoGroups() {
        checkSection([])
    }

    @MainActor func testTheRecoverySectionAtTheLargestTextSize() {
        checkSection(Self.largestText)
    }

    // MARK: Alerts

    /// Each control asks in an alert of the style of Stop's, with Cancel and the action: never an
    /// action sheet.
    @MainActor
    private func checkAlert(
        _ screen: String, title: String, action: String, message: String, arguments: [String] = [],
        file: StaticString = #filePath, line: UInt = #line
    ) {
        let app = launch(screen, arguments)
        let alert = app.alerts[title]
        XCTAssertTrue(alert.waitForExistence(timeout: 20), "\(screen) shows no alert \"\(title)\"", file: file, line: line)
        XCTAssertTrue(alert.buttons["Cancel"].exists, "\(title) has no Cancel", file: file, line: line)
        XCTAssertTrue(alert.buttons[action].exists, "\(title) has no \(action)", file: file, line: line)
        // By predicate: the identifier of a long text is not a query XCUITest accepts.
        XCTAssertTrue(
            alert.staticTexts.containing(NSPredicate(format: "label == %@", message)).count == 1,
            "\(title) does not say \"\(message)\"", file: file, line: line)
        XCTAssertEqual(app.sheets.count, 0, "\(title) is a sheet, not an alert", file: file, line: line)
        alert.buttons["Cancel"].tap()
        XCTAssertFalse(alert.exists, "\(title) stays after Cancel", file: file, line: line)
        app.terminate()
    }

    private let interrupted = "An update in progress will be interrupted."
    private let forceStopMessage =
        "An update in progress will be interrupted. To start the virtual machine again, close Andarium in the App Switcher and open it again."

    @MainActor func testRebootToAndroidAsksInAnAlert() {
        checkAlert("recovery-confirm-reboot", title: "Reboot to Android?", action: "Reboot to Android", message: interrupted)
    }

    @MainActor func testRebootToRecoveryAsksInAnAlert() {
        checkAlert(
            "recovery-confirm-reboot-recovery", title: "Reboot to Recovery?", action: "Reboot to Recovery",
            message: interrupted)
    }

    @MainActor func testPowerOffAsksInAnAlert() {
        checkAlert("recovery-confirm-power-off", title: "Power off Recovery?", action: "Power off", message: interrupted)
    }

    @MainActor func testForceStopAsksInAnAlertThatSaysHowToStartAgain() {
        checkAlert(
            "recovery-confirm-force-stop", title: "Force stop Recovery?", action: "Force stop", message: forceStopMessage)
    }

    @MainActor func testForceStopAsksInAnAlertAtTheLargestTextSize() {
        checkAlert(
            "recovery-confirm-force-stop", title: "Force stop Recovery?", action: "Force stop", message: forceStopMessage,
            arguments: Self.largestText)
    }

    /// A tap on the row opens the alert, as the preview's own opening does.
    @MainActor func testTappingForceStopOpensItsAlert() {
        let app = launch("recovery-settings")
        let row = app.buttons["settings-recovery-force-stop"]
        XCTAssertTrue(row.waitForExistence(timeout: 20))
        row.tap()
        XCTAssertTrue(app.alerts["Force stop Recovery?"].waitForExistence(timeout: 10))
    }

    /// What a force stop that did not end the run says, with the way out.
    @MainActor func testAForceStopThatDidNotStopSaysToCloseTheApp() {
        let app = launch("recovery-stop-unknown")
        XCTAssertTrue(app.staticTexts["Result unknown"].waitForExistence(timeout: 20))
        XCTAssertTrue(
            app.staticTexts["Recovery didn\u{2019}t stop in time. Close Andarium in the App Switcher, then open it again."]
                .exists)
    }

    // MARK: ADB over network

    private let usbLine = "A computer over USB or an app on this device can connect without confirmation."
    private let networkLine = "Any device on your network can connect without confirmation."

    /// The switch, Access, and the one line for the access chosen, in that order down the page.
    @MainActor
    private func checkAdb(
        _ screen: String, switchOn: Bool, line: String, arguments: [String] = [], listsAll: Bool = true,
        file: StaticString = #filePath, at: UInt = #line
    ) {
        let app = launch(screen, arguments)
        let toggle = app.switches["ADB over network"]
        XCTAssertTrue(toggle.waitForExistence(timeout: 20), "\(screen) has no ADB switch", file: file, line: at)
        XCTAssertEqual(toggle.value as? String, switchOn ? "1" : "0", file: file, line: at)
        let access = element("settings-recovery-adb-scope", in: app)
        let who = element("settings-recovery-adb-who", in: app)
        XCTAssertTrue(access.exists, "\(screen) has no Access", file: file, line: at)
        XCTAssertTrue(who.exists, "\(screen) has no line for the access", file: file, line: at)
        XCTAssertEqual(who.label, line, file: file, line: at)
        XCTAssertLessThan(toggle.frame.minY, access.frame.minY, "Access is above the switch", file: file, line: at)
        XCTAssertLessThan(access.frame.minY, who.frame.minY, "the line is above Access", file: file, line: at)
        // A list draws only the rows near the screen: at the largest text size the commands and the footer
        // are below it.
        guard listsAll else { return }
        let footer = "ADB over network turns off when Recovery restarts or stops."
        XCTAssertEqual(app.staticTexts[footer].exists, switchOn, "the footer is wrong while \(switchOn ? "on" : "off")", file: file, line: at)
        XCTAssertEqual(
            app.staticTexts["In an app on this device, run:"].exists, switchOn, "the commands are wrong while \(switchOn ? "on" : "off")",
            file: file, line: at)
        XCTAssertFalse(app.staticTexts["Then connect, or run on this device:"].exists, file: file, line: at)
    }

    @MainActor func testAdbOffSaysWhoCanConnectWithUsb() {
        checkAdb("recovery-settings-adb-off", switchOn: false, line: usbLine)
    }

    @MainActor func testAdbOnWithUsbGivesTheUsbAndTheDeviceCommands() {
        checkAdb("recovery-settings-adb", switchOn: true, line: usbLine)
        let app = XCUIApplication()
        XCTAssertTrue(app.staticTexts["Over USB from a computer, run:"].exists)
        XCTAssertTrue(app.staticTexts["iproxy 5555 5555"].exists)
    }

    @MainActor func testAdbOffOnTheLocalNetworkWarnsAboutIt() {
        checkAdb("recovery-settings-adb-local-off", switchOn: false, line: networkLine)
    }

    @MainActor func testAdbOnTheLocalNetworkGivesTheComputersCommand() {
        checkAdb("recovery-settings-adb-local", switchOn: true, line: networkLine)
        let app = XCUIApplication()
        XCTAssertTrue(app.staticTexts["On a computer on the same network, run:"].exists)
        XCTAssertFalse(app.staticTexts["Over USB from a computer, run:"].exists)
    }

    @MainActor func testAdbLinesWrapAtTheLargestTextSize() {
        checkAdb(
            "recovery-settings-adb-local", switchOn: true, line: networkLine, arguments: Self.largestText, listsAll: false)
        let who = element("settings-recovery-adb-who", in: XCUIApplication())
        XCTAssertGreaterThan(who.frame.height, 60, "the line did not wrap at the largest text size")
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import XCTest

/// Recovery's own controls in the Simulator preview: the open side keys (one column, on either
/// edge), the Recovery section of Settings and the four alerts it opens, and ADB over network with
/// the access chosen. Each screen of `AppEntry` named `recovery-*` plays what the person sees.
final class RecoveryControlsUITests: XCTestCase {
    /// The largest text size iOS offers.
    private static let largestText = ["-UIPreferredContentSizeCategoryName", "UICTContentSizeCategoryAccessibilityXXXL"]
    /// The largest of the ordinary sizes, which the app's text rule is measured at.
    private static let largestOrdinaryText = ["-UIPreferredContentSizeCategoryName", "UICTContentSizeCategoryXXXL"]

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
        _ screen: String, switchOn: Bool, line: String, file: StaticString = #filePath, at: UInt = #line
    ) {
        let app = launch(screen)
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

    // MARK: Commands to type

    private let commandScreens = [
        "recovery-settings-adb-commands", "recovery-settings-adb-local-commands", "settings-adb-commands",
    ]

    /// The height of each command the screen shows, by its text. A command row is its text with
    /// 16 pt of padding: the heights tell its lines apart (one, two, or more).
    @MainActor
    private func commandHeights(_ screen: String, _ arguments: [String] = []) -> [String: CGFloat] {
        let app = launch(screen, arguments)
        XCTAssertTrue(
            app.staticTexts["In an app on this device, run:"].waitForExistence(timeout: 20), "\(screen) shows no commands")
        let predicate = NSPredicate(format: "label BEGINSWITH 'adb connect' OR label BEGINSWITH 'iproxy'")
        let rows = app.staticTexts.matching(predicate).allElementsBoundByIndex
        XCTAssertFalse(rows.isEmpty, "\(screen) shows no command")
        return Dictionary(rows.map { ($0.label, $0.frame.height) }, uniquingKeysWith: max)
    }

    /// Every command of each screen is shorter than `limit`, which is more than the lines it may have
    /// and less than the lines it may not.
    @MainActor
    private func checkCommands(_ arguments: [String], shorterThan limit: CGFloat, _ what: String) {
        for screen in commandScreens {
            let heights = commandHeights(screen, arguments)
            XCTAssertNotNil(heights["adb connect 127.0.0.1:5555"], "\(screen) lacks the device command: \(heights)")
            for (command, height) in heights {
                XCTAssertLessThan(height, limit, "\(screen): `\(command)` \(what) (\(height) pt)")
            }
        }
    }

    /// A command is read to be typed, so it stands on one line at the default size, on a phone too.
    @MainActor func testACommandStandsOnOneLineAtTheDefaultTextSize() {
        checkCommands([], shorterThan: 60, "is on more than one line")
    }

    /// At the largest ordinary size a command is on one line, or two: its verb over its target.
    @MainActor func testACommandHasAtMostTwoLinesAtTheLargestOrdinaryTextSize() {
        checkCommands(Self.largestOrdinaryText, shorterThan: 100, "is on more than two lines")
    }

    /// The width in points of the dark ink in a picture of `element`: the text of a command, which its
    /// frame holds alone, on the pale row.
    @MainActor
    private func inkWidth(of element: XCUIElement) -> CGFloat? {
        let picture = element.screenshot().image
        guard let image = picture.cgImage, image.width > 0, image.height > 0 else { return nil }
        let width = image.width
        let height = image.height
        var pixels = [UInt8](repeating: 0, count: width * height * 4)
        guard
            let context = CGContext(
                data: &pixels, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
        else { return nil }
        context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
        func brightness(_ x: Int, _ y: Int) -> Int {
            let at = (y * width + x) * 4
            return (Int(pixels[at]) * 299 + Int(pixels[at + 1]) * 587 + Int(pixels[at + 2]) * 114) / 1000
        }
        // The corner is the row's own colour: padding above the text, and the line's end beyond it.
        let background = brightness(width - 1, 0)
        let inked = (0..<width).filter { x in (0..<height).contains { abs(brightness(x, $0) - background) > 90 } }
        guard let first = inked.first, let last = inked.last else { return nil }
        return CGFloat(last - first + 1) / picture.scale
    }

    /// Every command is in the one smaller size, whichever commands the screen shows and whether or not
    /// they would fit in the larger: a letter of the smaller size is 7.8 pt wide at the default text size,
    /// of the larger one 9.6 pt.
    @MainActor func testEveryCommandIsInTheSmallerSizeAtTheDefaultTextSize() {
        for screen in commandScreens + ["settings-adb-no-address"] {
            let app = launch(screen)
            XCTAssertTrue(
                app.staticTexts["In an app on this device, run:"].waitForExistence(timeout: 20), "\(screen) shows no commands")
            let predicate = NSPredicate(format: "label BEGINSWITH 'adb connect' OR label BEGINSWITH 'iproxy'")
            let rows = app.staticTexts.matching(predicate).allElementsBoundByIndex
            XCTAssertFalse(rows.isEmpty, "\(screen) shows no command")
            for row in rows {
                guard let ink = inkWidth(of: row) else {
                    XCTFail("\(screen): no picture of `\(row.label)`")
                    continue
                }
                let letter = ink / CGFloat(row.label.count)
                XCTAssertLessThan(letter, 8.6, "\(screen): `\(row.label)` is not in the smaller size (\(letter) pt a letter)")
                XCTAssertGreaterThan(letter, 6.5, "\(screen): `\(row.label)` is smaller than the smaller size (\(letter) pt a letter)")
            }
            app.terminate()
        }
    }
}

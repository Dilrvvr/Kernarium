// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Home's Bluetooth row in the Simulator preview: under Capabilities after Camera and before Haptics, off by
/// default with its note, turned on and off, and in the states iOS can put it in. A refusal shows its reason and,
/// on turning the switch on, an alert that offers Settings (a restriction explains and has only OK); a device with
/// no Bluetooth (the Simulator itself) shows the switch disabled with a note; a release that does not name Bluetooth
/// has no row. Each screen is a state of the preview (`AppEntry`). The VoiceOver hint is a property the interface
/// tests cannot read: the hosted `BluetoothRowAccessibilityTests` check it.
final class BluetoothRowUITests: XCTestCase {
    private static let identifier = "home-bluetooth-switch"
    private static let note = "Only Bluetooth Low Energy devices that don\u{2019}t need pairing."
    private static let denied = "Not allowed in Settings"
    private static let restricted = "Restricted on this device"
    private static let unavailable = "This device has no Bluetooth to share."

    override func setUp() {
        continueAfterFailure = false
    }

    /// Bluetooth LE is not available unless the launch says so (`-bluetoothLE on`, as the application's
    /// `ANDARIUM_BLUETOOTH_LE=on`): the rows of the row itself run with it.
    @MainActor
    private func launch(_ screen: String, _ arguments: [String] = [], available: Bool = true) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + (available ? ["-bluetoothLE", "on"] : [])
            + arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    /// Scrolls Home until `element` is on screen and still, clear of Start's bar (see `PerformanceUITests`).
    @MainActor
    private func reveal(_ element: XCUIElement, in app: XCUIApplication, file: StaticString = #filePath, line: UInt = #line) {
        let start = app.buttons.matching(NSPredicate(format: "label BEGINSWITH %@", "Start")).firstMatch
        let window = app.windows.firstMatch
        func clear() -> Bool {
            element.exists && element.isHittable && (!start.exists || element.frame.maxY <= start.frame.minY)
        }
        let deadline = Date().addingTimeInterval(90)
        var scrolls = 0
        while Date() < deadline, scrolls < 12 {
            if element.waitForExistence(timeout: scrolls == 0 ? 10 : 1) {
                if clear() {
                    let was = element.frame.minY
                    Thread.sleep(forTimeInterval: 0.5)
                    if clear(), abs(element.frame.minY - was) < 1 { break }
                    continue
                }
                let height = window.frame.height
                let off = max(-height * 0.7, min(height * 0.7, element.frame.midY - (window.frame.minY + height * 0.4)))
                if abs(off) >= 30 {
                    let from = window.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5 + off / 2 / height))
                    let to = window.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5 - off / 2 / height))
                    from.press(forDuration: 0.05, thenDragTo: to)
                    Thread.sleep(forTimeInterval: 0.5)
                    scrolls += 1
                    continue
                }
            }
            app.swipeUp()
            scrolls += 1
        }
        XCTAssertTrue(
            clear(),
            "\(element) is not on screen, clear of Start: exists \(element.exists), hittable \(element.isHittable), frame \(element.frame), Start \(start.frame)",
            file: file, line: line)
    }

    /// A text by its whole label: an identifier query is bounded to 128 characters.
    private func text(_ label: String, in app: XCUIApplication) -> XCUIElement {
        app.staticTexts.matching(NSPredicate(format: "label == %@", label)).firstMatch
    }

    private func value(_ element: XCUIElement) -> String {
        (element.value as? String) ?? "none"
    }

    /// Taps where the row's control is, at its trailing end (see `PerformanceUITests`).
    private func tapControl(of row: XCUIElement) {
        let width = max(row.frame.width, 1)
        row.coordinate(withNormalizedOffset: CGVector(dx: max(0.88, 1 - 42 / width), dy: 0.5)).tap()
    }

    @MainActor
    private func bluetoothSwitch(_ screen: String, in app: XCUIApplication) -> XCUIElement {
        let toggle = app.switches[Self.identifier].firstMatch
        reveal(toggle, in: app)
        return toggle
    }

    @MainActor
    func testTheRowIsAfterCameraAndBeforeHaptics() {
        let app = launch("home-capabilities")
        let bluetooth = bluetoothSwitch("home-capabilities", in: app)
        let camera = app.switches["home-camera-switch"].firstMatch
        XCTAssertTrue(camera.exists, "the Camera row is missing")
        XCTAssertLessThan(camera.frame.maxY, bluetooth.frame.minY, "Bluetooth is not below Camera")
        // An iPhone has a Taptic Engine and so a Haptics row; an iPad does not.
        let haptics = app.switches["home-haptics-switch"].firstMatch
        if haptics.exists {
            XCTAssertLessThan(bluetooth.frame.maxY, haptics.frame.minY, "Bluetooth is not above Haptics")
        }
        XCTAssertEqual(app.staticTexts.matching(identifier: "Capabilities").count, 1)
    }

    @MainActor
    func testItIsOffByDefaultWithItsNote() {
        let app = launch("home-capabilities")
        let bluetooth = bluetoothSwitch("home-capabilities", in: app)
        XCTAssertEqual(value(bluetooth), "0", "Bluetooth starts off")
        // VoiceOver hears the note and then the title, as it does for the other rows.
        XCTAssertEqual(bluetooth.label, "\(Self.note), Bluetooth LE", "the switch's label is \(bluetooth.label)")
        XCTAssertTrue(text(Self.note, in: app).exists, "the note under the title is missing")
    }

    @MainActor
    func testTurningItOnShowsItOnAndOffAgain() {
        let app = launch("home-capabilities")
        let bluetooth = bluetoothSwitch("home-capabilities", in: app)
        turnSwitch(bluetooth, to: "1", "a tap did not turn Bluetooth on") { tapControl(of: bluetooth) }
        // The note is the same on or off.
        XCTAssertTrue(text(Self.note, in: app).exists)
        turnSwitch(bluetooth, to: "0", "a tap did not turn it off again") { tapControl(of: bluetooth) }
    }

    @MainActor
    func testItShowsOnWhenItIsOn() {
        let app = launch("home-bluetooth-on")
        let bluetooth = bluetoothSwitch("home-bluetooth-on", in: app)
        XCTAssertEqual(value(bluetooth), "1")
        XCTAssertTrue(text(Self.note, in: app).exists)
    }

    @MainActor
    func testARefusalSaysSoUnderTheTitle() {
        let app = launch("home-bluetooth-denied")
        let bluetooth = bluetoothSwitch("home-bluetooth-denied", in: app)
        XCTAssertEqual(value(bluetooth), "0")
        XCTAssertTrue(text(Self.denied, in: app).exists, "the reason is missing")
        XCTAssertFalse(text(Self.note, in: app).exists, "the note stays under a refusal")
        XCTAssertEqual(bluetooth.label, "\(Self.denied), Bluetooth LE", "the switch's label is \(bluetooth.label)")
    }

    @MainActor
    func testTurningItOnAfterARefusalOffersSettingsAndTheSwitchStaysOff() {
        let app = launch("home-bluetooth-alert")
        let alert = app.alerts["Allow Bluetooth access"]
        XCTAssertTrue(alert.waitForExistence(timeout: 10), "the alert did not come up")
        XCTAssertTrue(
            alert.staticTexts[
                "iOS is not allowing Andarium to use Bluetooth. Turn on Bluetooth for Andarium in Settings, then come back to use it."
            ].exists, "the message is missing: \(alert.debugDescription)")
        XCTAssertTrue(alert.buttons["Open Settings"].exists, "Open Settings is missing")
        XCTAssertTrue(alert.buttons["Not now"].exists, "Not now is missing")
        alert.buttons["Not now"].tap()
        XCTAssertTrue(app.alerts.firstMatch.waitForNonExistence(timeout: 10), "the alert stayed")
        XCTAssertEqual(value(bluetoothSwitch("home-bluetooth-alert", in: app)), "0", "the switch is on after Not now")
    }

    @MainActor
    func testARestrictionSaysSoAndExplainsOnTurningOn() {
        let app = launch("home-bluetooth-restricted")
        let bluetooth = bluetoothSwitch("home-bluetooth-restricted", in: app)
        XCTAssertEqual(value(bluetooth), "0")
        XCTAssertTrue(text(Self.restricted, in: app).exists, "the reason is missing")
        XCTAssertEqual(bluetooth.label, "\(Self.restricted), Bluetooth LE", "the switch's label is \(bluetooth.label)")

        let explained = launch("home-bluetooth-restricted-alert")
        let alert = explained.alerts["Bluetooth is restricted"]
        XCTAssertTrue(alert.waitForExistence(timeout: 10), "the alert did not come up")
        XCTAssertTrue(
            alert.staticTexts[
                "This device\u{2019}s settings, such as Screen Time or a profile, do not let apps use Bluetooth, so Andarium cannot share it."
            ].exists, "the message is missing: \(alert.debugDescription)")
        XCTAssertTrue(alert.buttons["OK"].exists)
        XCTAssertFalse(alert.buttons["Open Settings"].exists, "a restriction offers no Settings")
        XCTAssertEqual(alert.buttons.count, 1, "OK alone: \(alert.debugDescription)")
        alert.buttons["OK"].tap()
        XCTAssertTrue(explained.alerts.firstMatch.waitForNonExistence(timeout: 10), "the alert stayed")
        XCTAssertEqual(value(bluetoothSwitch("home-bluetooth-restricted-alert", in: explained)), "0")
    }

    @MainActor
    func testADeviceWithoutBluetoothShowsTheSwitchDisabledWithItsNote() {
        let app = launch("home-bluetooth-unavailable")
        let bluetooth = bluetoothSwitch("home-bluetooth-unavailable", in: app)
        XCTAssertEqual(value(bluetooth), "0")
        XCTAssertTrue(text(Self.unavailable, in: app).exists, "the note is missing")
        XCTAssertEqual(bluetooth.label, "\(Self.unavailable), Bluetooth LE", "the switch's label is \(bluetooth.label)")
        // Disabled: a tap on its control turns nothing on and raises no alert.
        tapControl(of: bluetooth)
        Thread.sleep(forTimeInterval: 1)
        XCTAssertEqual(value(bluetooth), "0", "a tap turned the disabled switch on")
        XCTAssertFalse(app.alerts.firstMatch.exists, "a tap on the disabled switch raised an alert")
    }

    /// Every shipped build: Home has no Bluetooth row, whatever the release, the device and iOS's answer would have
    /// made of it, and nothing on it names Bluetooth LE.
    @MainActor
    func testWithBluetoothLEOffHomeHasNoBluetoothRow() {
        for screen in ["home-capabilities", "home-bluetooth-on", "home-bluetooth-denied", "home-bluetooth-unavailable"] {
            let app = launch(screen, available: false)
            XCTAssertTrue(app.staticTexts["Capabilities"].waitForExistence(timeout: 20), "\(screen): Capabilities did not open")
            let camera = app.switches["home-camera-switch"].firstMatch
            XCTAssertTrue(camera.waitForExistence(timeout: 10), "\(screen): Camera is missing")
            XCTAssertFalse(app.switches[Self.identifier].firstMatch.exists, "\(screen): the Bluetooth row is there")
            for label in ["Bluetooth LE", Self.note, Self.denied, Self.restricted, Self.unavailable] {
                XCTAssertFalse(text(label, in: app).exists, "\(screen): \(label)")
            }
            app.terminate()
        }
    }

    /// The alert that turning the switch on after a refusal raises is not raised either: nothing can turn it on.
    @MainActor
    func testWithBluetoothLEOffNoAlertAboutBluetoothComesUp() {
        for screen in ["home-bluetooth-alert", "home-bluetooth-restricted-alert"] {
            let app = launch(screen, available: false)
            XCTAssertTrue(app.staticTexts["Capabilities"].waitForExistence(timeout: 20), "\(screen): Capabilities did not open")
            Thread.sleep(forTimeInterval: 2)
            XCTAssertFalse(app.alerts.firstMatch.exists, "\(screen): an alert came up")
            app.terminate()
        }
    }

    @MainActor
    func testAReleaseWithoutBluetoothHasNoRow() {
        let app = launch("home-bluetooth-not-offered")
        XCTAssertTrue(app.staticTexts["Capabilities"].waitForExistence(timeout: 20), "Capabilities did not open")
        let camera = app.switches["home-camera-switch"].firstMatch
        XCTAssertTrue(camera.waitForExistence(timeout: 10), "Camera is missing")
        XCTAssertFalse(app.switches[Self.identifier].firstMatch.exists, "a release without Bluetooth shows the row")
        XCTAssertFalse(text(Self.note, in: app).exists)
        XCTAssertFalse(text(Self.unavailable, in: app).exists)
    }
}

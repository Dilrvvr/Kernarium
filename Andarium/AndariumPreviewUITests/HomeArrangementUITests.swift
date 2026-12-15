// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Home's arrangement (one column, or two on an iPad turned wide) while something is presented over it: the
/// Profiles sheet, the sheet and the alert on it that take a name and bring up the keyboard, docked or floating.
/// Home stays where it was drawn; only a real change of its space (the screen turning) rearranges it. The
/// arrangement is read from where three of Home's own controls are, which the accessibility tree reports
/// while a sheet stands over them.
final class HomeArrangementUITests: XCTestCase {
    private static let several = ["-machines", "Work,Games", "-machineInUse", "Default"]

    override func setUp() {
        continueAfterFailure = false
    }

    /// Where the controls of Home are: Manage, in the first column; the first switch of what the guest may use,
    /// which a second column puts beside the first; and Start.
    private struct Shape: Equatable, CustomStringConvertible {
        var manage: CGRect
        var location: CGRect
        var start: CGRect

        /// A second column puts the switch of the right-hand sections to the right of the Manage button.
        var columns: Int { location.minX >= manage.maxX ? 2 : 1 }

        var description: String { "columns \(columns): manage \(manage), location \(location), start \(start)" }

        private static func same(_ a: CGRect, _ b: CGRect) -> Bool {
            let moved = max(abs(a.minX - b.minX), abs(a.minY - b.minY))
            let resized = max(abs(a.width - b.width), abs(a.height - b.height))
            return max(moved, resized) < 1
        }

        func matches(_ other: Shape) -> Bool {
            Self.same(manage, other.manage) && Self.same(location, other.location) && Self.same(start, other.start)
        }
    }

    @MainActor
    private func shape(_ app: XCUIApplication) -> Shape? {
        let manage = app.descendants(matching: .any)["home-profiles-manage"].firstMatch
        let location = app.descendants(matching: .any)["home-location-switch"].firstMatch
        let start = app.descendants(matching: .any)["home-start"].firstMatch
        guard manage.exists, location.exists, start.exists else { return nil }
        return Shape(manage: manage.frame, location: location.frame, start: start.frame)
    }

    @MainActor
    private func launch(screen: String) throws -> XCUIApplication {
        try XCTSkipUnless(UIDevice.current.userInterfaceIdiom == .pad, "the arrangement changes on an iPad")
        addTeardownBlock { XCUIDevice.shared.orientation = .portrait }
        XCUIDevice.shared.orientation = .portrait
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + Self.several
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20))
        return app
    }

    /// Home as it is drawn, once it is on screen.
    @MainActor
    private func settledShape(_ app: XCUIApplication, file: StaticString = #filePath, line: UInt = #line) -> Shape {
        let deadline = Date().addingTimeInterval(20)
        while shape(app) == nil, Date() < deadline {
            _ = XCTWaiter.wait(for: [expectation(description: "Home draws")], timeout: 0.3)
        }
        guard let first = shape(app) else {
            XCTFail("Home's controls are not in the tree", file: file, line: line)
            return Shape(manage: .zero, location: .zero, start: .zero)
        }
        return first
    }

    /// Samples Home for `seconds`: every reading is the shape it had, so it does not flip for a moment either.
    @MainActor
    private func expectHome(
        _ expected: Shape, _ stage: String, for seconds: TimeInterval = 3, in app: XCUIApplication,
        file: StaticString = #filePath, line: UInt = #line
    ) {
        let end = Date().addingTimeInterval(seconds)
        repeat {
            guard let now = shape(app) else {
                return XCTFail("\(stage): Home's controls are not in the tree", file: file, line: line)
            }
            XCTAssertTrue(now.matches(expected), "\(stage): Home is \(now), it was \(expected)", file: file, line: line)
            _ = XCTWaiter.wait(for: [expectation(description: "sampling")], timeout: 0.4)
        } while Date() < end
    }

    @MainActor
    private func openNewProfile(_ app: XCUIApplication) {
        XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 20), "no Profiles sheet")
        app.buttons["profiles-new"].tap()
        XCTAssertTrue(app.textFields["profile-name"].waitForExistence(timeout: 10))
        XCTAssertTrue(app.keyboards.firstMatch.waitForExistence(timeout: 10), "the name field took no keyboard")
    }

    @MainActor
    private func cancelNewProfile(_ app: XCUIApplication) {
        app.buttons["Cancel"].firstMatch.tap()
        XCTAssertTrue(app.textFields["profile-name"].waitForNonExistence(timeout: 10))
        XCTAssertTrue(app.keyboards.firstMatch.waitForNonExistence(timeout: 10), "the keyboard stayed")
    }

    @MainActor
    private func openTakeAlert(_ app: XCUIApplication) {
        app.buttons["profiles-take"].tap()
        XCTAssertTrue(app.alerts.firstMatch.waitForExistence(timeout: 10), "no alert that takes a name")
        XCTAssertTrue(app.keyboards.firstMatch.waitForExistence(timeout: 10), "the alert's field took no keyboard")
    }

    @MainActor
    private func cancelTakeAlert(_ app: XCUIApplication) {
        app.alerts.firstMatch.buttons["Cancel"].tap()
        XCTAssertTrue(app.alerts.firstMatch.waitForNonExistence(timeout: 10))
        XCTAssertTrue(app.keyboards.firstMatch.waitForNonExistence(timeout: 10), "the keyboard stayed")
    }

    /// Whether the keyboard is narrower than the screen: a floating one is, a docked one spans it.
    @MainActor
    private func isFloating(_ keyboard: XCUIElement, in app: XCUIApplication) -> Bool {
        keyboard.frame.width < app.frame.width - 1
    }

    /// Drags a floating keyboard by the bar under it down to the bottom edge, where it docks.
    @MainActor
    private func dragKeyboardToTheBottom(_ keyboard: XCUIElement, in app: XCUIApplication) {
        let frame = keyboard.frame
        let origin = app.coordinate(withNormalizedOffset: .zero)
        let bar = origin.withOffset(CGVector(dx: frame.midX, dy: frame.maxY + 10))
        bar.press(
            forDuration: 0.3, thenDragTo: origin.withOffset(CGVector(dx: frame.midX, dy: app.frame.maxY - 4)))
    }

    /// Floats or docks the keyboard with the gesture the system takes for it (a pinch, and for docking a
    /// drag of the floating keyboard to the bottom edge too), a bounded number of times.
    @MainActor
    @discardableResult
    private func putKeyboard(floating: Bool, in app: XCUIApplication) -> Bool {
        let keyboard = app.keyboards.firstMatch
        for attempt in 0..<4 where keyboard.exists && isFloating(keyboard, in: app) != floating {
            // Let the keyboard settle first: a gesture aimed at one that is still moving is refused.
            _ = XCTWaiter.wait(for: [expectation(description: "the keyboard settles")], timeout: 1)
            if floating || attempt % 2 == 0 {
                keyboard.pinch(withScale: floating ? 0.4 : 2.5, velocity: floating ? -1 : 2)
            } else {
                dragKeyboardToTheBottom(keyboard, in: app)
            }
            _ = XCTWaiter.wait(for: [expectation(description: "the keyboard lands")], timeout: 2.5)
        }
        return keyboard.exists && isFloating(keyboard, in: app) == floating
    }

    // MARK: The keyboard of what is presented over Home

    @MainActor
    func testTheKeyboardOfASheetAndOfAnAlertLeavesHomeWhereItIs() throws {
        let app = try launch(screen: "profiles")
        let home = settledShape(app)
        XCTAssertEqual(home.columns, 1, "an iPad in portrait draws Home in one column: \(home)")
        expectHome(home, "the Profiles sheet alone", for: 1, in: app)
        openNewProfile(app)
        XCTAssertTrue(putKeyboard(floating: false, in: app), "the keyboard did not dock")
        expectHome(home, "the New profile sheet with the keyboard", in: app)
        cancelNewProfile(app)
        expectHome(home, "the keyboard gone", for: 2, in: app)
        openTakeAlert(app)
        expectHome(home, "the alert that takes a name, with the keyboard", in: app)
        cancelTakeAlert(app)
        expectHome(home, "the alert gone", for: 2, in: app)
    }

    @MainActor
    func testAFloatingKeyboardLeavesHomeWhereItIs() throws {
        let app = try launch(screen: "profiles")
        let home = settledShape(app)
        XCTAssertEqual(home.columns, 1, "\(home)")
        openNewProfile(app)
        // The keyboard is the Simulator's own and stays floating across launches: give it back docked.
        addTeardownBlock { [self] in
            if app.keyboards.firstMatch.exists { putKeyboard(floating: false, in: app) }
        }
        XCTAssertTrue(putKeyboard(floating: true, in: app), "the keyboard did not float")
        expectHome(home, "the New profile sheet with the keyboard floating", in: app)
        cancelNewProfile(app)
        // It stays floating: so does the keyboard of the alert.
        openTakeAlert(app)
        XCTAssertTrue(isFloating(app.keyboards.firstMatch, in: app), "the alert's keyboard is not floating")
        expectHome(home, "the alert that takes a name, with the keyboard floating", in: app)
        cancelTakeAlert(app)
        expectHome(home, "the alert gone", for: 2, in: app)
        // Docked again where it floated, in the sheet.
        openNewProfile(app)
        XCTAssertTrue(putKeyboard(floating: false, in: app), "the keyboard did not dock again")
        expectHome(home, "the keyboard docked again", in: app)
        cancelNewProfile(app)
    }

    // MARK: A real change of Home's space

    @MainActor
    func testTurningTheScreenStillRearrangesHome() throws {
        let app = try launch(screen: "home")
        let portrait = settledShape(app)
        XCTAssertEqual(portrait.columns, 1, "\(portrait)")
        XCUIDevice.shared.orientation = .landscapeLeft
        let deadline = Date().addingTimeInterval(15)
        while shape(app)?.columns != 2, Date() < deadline {
            _ = XCTWaiter.wait(for: [expectation(description: "the screen turns")], timeout: 0.4)
        }
        XCTAssertEqual(
            shape(app)?.columns, 2, "an iPad in landscape draws Home in two columns: \(String(describing: shape(app)))")
        XCUIDevice.shared.orientation = .portrait
        while shape(app)?.columns != 1, Date() < deadline.addingTimeInterval(15) {
            _ = XCTWaiter.wait(for: [expectation(description: "the screen turns back")], timeout: 0.4)
        }
        XCTAssertEqual(shape(app)?.columns, 1, "back in portrait: \(String(describing: shape(app)))")
    }
}

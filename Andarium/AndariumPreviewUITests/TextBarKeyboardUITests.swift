// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The text message bar over an iPad's keyboard in the Simulator preview: with the keyboard docked the
/// bar sits on it, and with the keyboard floating, which sits wherever the person put it and which the
/// system reports as a band at the bottom of the screen, the bar stays clear of it, so Send is never
/// under a key: wherever the keyboard is in portrait and in landscape, at its default place, the middle
/// and the top, and once the screen has turned with the keyboard parked high. The keyboard is the whole
/// of what a person sees of it, not its keys alone. `-screen sms-bar-typing` is the bar over the running
/// session with a message typed. The keyboard's state is the Simulator's own and stays across launches,
/// so each test puts it where it needs it and gives it back docked.
final class TextBarKeyboardUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(landscape: Bool = false) throws -> XCUIApplication {
        try XCTSkipUnless(UIDevice.current.userInterfaceIdiom == .pad, "only an iPad has a floating keyboard")
        addTeardownBlock { XCUIDevice.shared.orientation = .portrait }
        XCUIDevice.shared.orientation = landscape ? .landscapeLeft : .portrait
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", "sms-bar-typing"]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "the text bar did not open")
        XCTAssertTrue(app.keyboards.firstMatch.waitForExistence(timeout: 20), "the message box did not take the keyboard")
        return app
    }

    /// Whether the keyboard is narrower than the screen: a floating one is, a docked one spans it.
    @MainActor
    private func isFloating(_ keyboard: XCUIElement, in app: XCUIApplication) -> Bool {
        keyboard.frame.width < app.frame.width - 1
    }

    /// The keyboard as a person sees it. The keyboard's own frame is its keys; the row of suggestions
    /// above them and the handle under them are not in it. The Simulator's floating keyboard has the
    /// first 46 points high, the handle 63 points under the keys, and 7 points of margin at each side.
    @MainActor
    private func visibleFrame(of keyboard: XCUIElement) -> CGRect {
        let keys = keyboard.frame
        return CGRect(x: keys.minX - 7, y: keys.minY - 46, width: keys.width + 14, height: keys.height + 46 + 63)
    }

    /// The dots under a floating keyboard's keys, which the person drags it by and presses for its menu. The
    /// keyboard's frame stops above them.
    @MainActor
    private func handle(of keyboard: XCUIElement, in app: XCUIApplication) -> XCUICoordinate {
        app.coordinate(withNormalizedOffset: .zero).withOffset(CGVector(dx: keyboard.frame.midX, dy: keyboard.frame.maxY + 31))
    }

    /// Puts the keyboard where the test needs it, a bounded number of times: floating with the pinch the system
    /// takes for it, docked with the "Full" of the menu the handle opens, then with the pinch apart if the
    /// menu did not take. Whether it got there.
    @MainActor
    @discardableResult
    private func putKeyboard(floating: Bool, in app: XCUIApplication) -> Bool {
        let keyboard = app.keyboards.firstMatch
        for attempt in 0..<4 where keyboard.exists && isFloating(keyboard, in: app) != floating {
            if floating {
                keyboard.pinch(withScale: 0.4, velocity: -1)
            } else if attempt % 2 == 0 {
                handle(of: keyboard, in: app).press(forDuration: 0.8)
                let full = app.buttons["Full"].firstMatch
                if full.waitForExistence(timeout: 3) { full.tap() }
            } else {
                keyboard.pinch(withScale: 2.5, velocity: 2)
            }
            // The keyboard takes a moment to land, and the bar to follow it.
            _ = XCTWaiter.wait(for: [expectation(description: "the keyboard lands")], timeout: 2.5)
        }
        return keyboard.exists && isFloating(keyboard, in: app) == floating
    }

    /// Drags the floating keyboard by its handle until the handle is at `y` and returns once it has landed.
    @MainActor
    private func dragKeyboard(toHandleY y: CGFloat, in app: XCUIApplication) {
        let keyboard = app.keyboards.firstMatch
        let origin = app.coordinate(withNormalizedOffset: .zero)
        handle(of: keyboard, in: app).press(forDuration: 0.05, thenDragTo: origin.withOffset(CGVector(dx: keyboard.frame.midX, dy: y)))
        _ = XCTWaiter.wait(for: [expectation(description: "the keyboard lands")], timeout: 2.5)
    }

    /// The bar's controls, each of which must be where a finger can reach it.
    @MainActor
    private func controls(in app: XCUIApplication) -> [(name: String, element: XCUIElement)] {
        ["Close": "close", "From": "sender", "message": "text", "Send": "send"].sorted { $0.key < $1.key }.map { name, id in
            (name, app.descendants(matching: .any)["text-message-\(id)"].firstMatch)
        }
    }

    /// What is wrong with where the bar is now, if anything: a control under what the person sees of the
    /// keyboard, or off the screen, or above its top edge.
    @MainActor
    private func problem(in app: XCUIApplication) -> String? {
        let keyboard = app.keyboards.firstMatch
        guard keyboard.exists else { return "no keyboard" }
        let seen = visibleFrame(of: keyboard)
        let bars = app.statusBars.firstMatch
        let top = bars.exists ? bars.frame.maxY : 0
        for (name, element) in controls(in: app) {
            guard element.exists else { return "no \(name)" }
            let frame = element.frame
            if frame.intersects(seen) { return "\(name) at \(frame) is under the keyboard, which shows at \(seen)" }
            if frame.minY < top { return "\(name) at \(frame) is above the top edge at \(top)" }
            if frame.maxY > app.frame.maxY { return "\(name) at \(frame) is below the screen" }
        }
        return nil
    }

    /// The bar ends up clear of the keyboard, soon, and stays clear: the system's own frames for a keyboard
    /// that moved or a screen that turned are not the settled ones, and the bar may be moved again.
    @MainActor
    private func expectClear(_ label: String, in app: XCUIApplication, within seconds: TimeInterval = 10) {
        let deadline = Date().addingTimeInterval(seconds)
        var last = problem(in: app)
        while last != nil, Date() < deadline {
            _ = XCTWaiter.wait(for: [expectation(description: "the bar settles")], timeout: 0.5)
            last = problem(in: app)
        }
        XCTAssertNil(last, "\(label): \(last ?? "")")
        _ = XCTWaiter.wait(for: [expectation(description: "the bar stays")], timeout: 1.5)
        XCTAssertNil(problem(in: app), "\(label), a moment later: \(problem(in: app) ?? "")")
    }

    @MainActor
    func testWithTheKeyboardDockedTheBarSitsOnItAsItAlwaysDid() throws {
        let app = try launch()
        XCTAssertTrue(putKeyboard(floating: false, in: app), "the keyboard did not dock")
        let keyboard = app.keyboards.firstMatch
        for (name, element) in controls(in: app) {
            XCTAssertTrue(element.waitForExistence(timeout: 10), "no \(name)")
            XCTAssertLessThanOrEqual(element.frame.maxY, keyboard.frame.minY, "\(name) is under the docked keyboard")
        }
        // On the keyboard: Send is a short way above its top (the keyboard's shortcut bar, the bar's own
        // margins), not lifted away from it.
        let send = app.buttons["text-message-send"]
        XCTAssertLessThan(keyboard.frame.minY - send.frame.maxY, 120, "the bar left the docked keyboard")
    }

    /// The keyboard at its default place after it floats, then the middle of the screen, then the top.
    @MainActor
    private func walkTheKeyboardDownTheScreen(_ app: XCUIApplication) {
        addTeardownBlock { [self] in putKeyboard(floating: false, in: app) }
        XCTAssertTrue(putKeyboard(floating: false, in: app), "the keyboard did not dock")
        XCTAssertTrue(putKeyboard(floating: true, in: app), "the keyboard did not float")
        expectClear("at the default place", in: app)
        dragKeyboard(toHandleY: app.frame.height * 0.5, in: app)
        XCTAssertTrue(isFloating(app.keyboards.firstMatch, in: app), "the keyboard did not stay floating")
        expectClear("in the middle", in: app)
        dragKeyboard(toHandleY: 10, in: app)
        XCTAssertTrue(isFloating(app.keyboards.firstMatch, in: app), "the keyboard did not stay floating")
        expectClear("at the top", in: app)
        // And back down to the bottom edge, as far as the system lets it go.
        dragBackDownToTheBottomEdge(app)
        expectClear("dragged back down to the bottom edge", in: app)
    }

    /// Drags the keyboard by its handle to the bottom edge of the screen. The Simulator's keyboard stops short of
    /// the edge, outside the band where the reader takes the guide for the system's: a drag that ends inside the
    /// band is replayed by `UndockedKeyboardReaderTests`.
    @MainActor
    private func dragBackDownToTheBottomEdge(_ app: XCUIApplication) {
        dragKeyboard(toHandleY: app.frame.height - 34, in: app)
        XCTAssertTrue(isFloating(app.keyboards.firstMatch, in: app), "the keyboard did not stay floating")
    }

    @MainActor
    func testWithTheKeyboardFloatingInPortraitNothingOfTheBarIsUnderIt() throws {
        let app = try launch()
        walkTheKeyboardDownTheScreen(app)
    }

    @MainActor
    func testWithTheKeyboardFloatingInLandscapeNothingOfTheBarIsUnderIt() throws {
        let app = try launch(landscape: true)
        walkTheKeyboardDownTheScreen(app)
    }

    @MainActor
    func testTurningTheScreenWithTheKeyboardParkedHighLeavesTheBarClearOfIt() throws {
        let app = try launch()
        addTeardownBlock { [self] in putKeyboard(floating: false, in: app) }
        XCTAssertTrue(putKeyboard(floating: false, in: app), "the keyboard did not dock")
        XCTAssertTrue(putKeyboard(floating: true, in: app), "the keyboard did not float")
        dragKeyboard(toHandleY: 10, in: app)
        expectClear("parked high in portrait", in: app)
        // The system posts no frame for where it puts the keyboard when the screen turns.
        XCUIDevice.shared.orientation = .landscapeLeft
        expectClear("parked high, turned to landscape", in: app)
        // The frame the system answered with is the high one: dragged down to the bottom edge, the keyboard
        // is somewhere no notification says.
        dragBackDownToTheBottomEdge(app)
        expectClear("parked high, turned, dragged down to the bottom edge", in: app)
        XCUIDevice.shared.orientation = .portrait
        expectClear("turned back to portrait", in: app)
    }

    @MainActor
    func testSendIsReachableOnceTheFloatingKeyboardIsDraggedOverIt() throws {
        let app = try launch()
        addTeardownBlock { [self] in putKeyboard(floating: false, in: app) }
        // From docked, so that it floats where it floats by default and not where an earlier test left it.
        XCTAssertTrue(putKeyboard(floating: false, in: app), "the keyboard did not dock")
        XCTAssertTrue(putKeyboard(floating: true, in: app), "the keyboard did not float")
        let keyboard = app.keyboards.firstMatch
        let send = app.buttons["text-message-send"]
        XCTAssertTrue(send.waitForExistence(timeout: 10))
        // The person drags the keyboard by its handle, the dots under its keys, onto where Send is. The
        // keyboard's frame stops above the handle.
        let before = keyboard.frame
        let rest = send.frame
        let origin = app.coordinate(withNormalizedOffset: .zero)
        handle(of: keyboard, in: app).press(
            forDuration: 0.05, thenDragTo: origin.withOffset(CGVector(dx: rest.midX, dy: rest.maxY + 30)))
        _ = XCTWaiter.wait(for: [expectation(description: "the keyboard lands")], timeout: 3)
        XCTAssertTrue(isFloating(keyboard, in: app), "the keyboard did not stay floating")
        XCTAssertNotEqual(keyboard.frame, before, "the keyboard did not move")
        XCTAssertTrue(visibleFrame(of: keyboard).intersects(rest), "the drag put the keyboard at \(keyboard.frame), not over where Send was at \(rest)")
        expectClear("dragged over Send", in: app)
        // The bar is on the keyboard and no higher than its own margins.
        XCTAssertLessThan(visibleFrame(of: keyboard).minY - send.frame.maxY, 120, "the bar left the keyboard at \(keyboard.frame) for \(send.frame)")
        // A tap on Send sends: no key took it.
        send.tap()
        XCTAssertTrue(app.staticTexts["text-message-status"].waitForExistence(timeout: 10), "Send did not send")
    }
}

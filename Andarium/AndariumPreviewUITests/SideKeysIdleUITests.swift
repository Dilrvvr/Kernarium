// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import UIKit
import XCTest

/// The closed side keys' fade in the Simulator preview, whose launch arguments
/// `-sideKeysIdleOpacity <percent>` and `-sideKeysIdleDelay <seconds>` state
/// what they fade to and how long they wait. The keys are
/// white capsules on Android's screen, so what shows of them is read from the
/// share of bright pixels in the keys' own screenshot: whole, a good part of
/// the keys' area is bright; faded, little of it is. The Simulator draws on
/// the CPU and the preview's guest does not move, so the figure is steady.
final class SideKeysIdleUITests: XCTestCase {
    /// The wait the tests state: longer than the three seconds a person's keys
    /// have, because a step of a test can take seconds on a busy machine. A
    /// "whole" is read well inside it.
    private let wait = 6
    /// How long a fade surely takes: the wait and the fade of six tenths of a
    /// second, and some to spare.
    private var faded: TimeInterval { TimeInterval(wait) + 1.5 }
    /// The share of bright pixels the keys have at least while whole, and the
    /// most they have once faded to the floor (20 percent).
    private let wholeShare = 0.08
    private let fadedShare = 0.03

    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(_ screen: String, opacity: Int? = nil) -> XCUIApplication {
        let app = XCUIApplication()
        var arguments = previewTestLanguage + ["-screen", screen]
        if let opacity { arguments += ["-sideKeysIdleOpacity", String(opacity), "-sideKeysIdleDelay", String(wait)] }
        app.launchArguments = arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    @MainActor
    private func keys(in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any)["side-keys"]
    }

    /// Waits until the closed keys are on screen and take touches: they slide in
    /// with the session. A folding phone's cover and standing deck hold the keys
    /// in an always open rail that does not fade, so there a test of the closed
    /// keys has nothing to read and is skipped, once the rail's own controls
    /// are found (`SessionKeys.expected` says where that is).
    @MainActor
    private func landed(_ keys: XCUIElement, in app: XCUIApplication) throws {
        guard let found = sessionKeys(in: app) else {
            XCTFail("the session did not start")
            return
        }
        if case .alwaysOpen = found {
            XCTAssertTrue(app.buttons["Settings"].waitForExistence(timeout: 10), "the rail has no Settings")
            XCTAssertFalse(keys.exists, "there are closed keys beside the rail")
            throw XCTSkip(SessionKeys.expected == .unstated
                ? "the iPhone Duo's pose is not stated (TEST_RUNNER_ANDARIUM_FOLD_POSE), so whether its keys fade is not known"
                : "the keys are an always open rail in this pose, which does not fade")
        }
        let hittable = expectation(for: NSPredicate(format: "hittable == true"), evaluatedWith: keys)
        wait(for: [hittable], timeout: 10)
    }

    /// The share of the element's pixels that are bright.
    @MainActor
    private func share(of element: XCUIElement) -> Double {
        guard let image = element.screenshot().image.cgImage else { return -1 }
        let width = image.width
        let height = image.height
        var bytes = [UInt8](repeating: 0, count: width * height * 4)
        let drawn = bytes.withUnsafeMutableBytes { raw -> Bool in
            guard let context = CGContext(
                data: raw.baseAddress, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            else { return false }
            context.draw(image, in: CGRect(x: 0, y: 0, width: width, height: height))
            return true
        }
        guard drawn else { return -1 }
        var bright = 0
        for pixel in stride(from: 0, to: bytes.count, by: 4) {
            let luminance = 0.299 * Double(bytes[pixel]) + 0.587 * Double(bytes[pixel + 1]) + 0.114 * Double(bytes[pixel + 2])
            if luminance >= 205 { bright += 1 }
        }
        return Double(bright) / Double(width * height)
    }

    @MainActor
    private func assertWhole(_ keys: XCUIElement, _ moment: String, file: StaticString = #filePath, line: UInt = #line) {
        let seen = share(of: keys)
        print("SIDEKEYS share \(moment): \(seen)")
        XCTAssertGreaterThanOrEqual(seen, wholeShare, "the keys are not whole \(moment)", file: file, line: line)
    }

    @MainActor
    private func assertFaded(_ keys: XCUIElement, _ moment: String, file: StaticString = #filePath, line: UInt = #line) {
        let seen = share(of: keys)
        print("SIDEKEYS share \(moment): \(seen)")
        XCTAssertLessThanOrEqual(seen, fadedShare, "the keys are not faded \(moment)", file: file, line: line)
    }

    /// A touch on the guest, away from the keys: the middle of the window, which
    /// is not the application's frame on a folding phone's flat inner display.
    @MainActor
    private func touchGuest(_ app: XCUIApplication) {
        app.windows.firstMatch.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5)).tap()
    }

    // MARK: The preview's start

    /// The preview is a harness: unless a launch states an opacity its closed
    /// keys stay whole, so that no picture of them catches a fade. (What a
    /// person's launch fades to by default is the model's and the store's:
    /// `SideKeysPreferenceTests` and `LaunchEnvironmentTests`.)
    @MainActor
    func testThePreviewKeepsTheKeysWholeUnlessALaunchStatesOtherwise() throws {
        let app = launch("session")
        let keys = keys(in: app)
        try landed(keys, in: app)
        assertWhole(keys, "at the start")
        Thread.sleep(forTimeInterval: faded)
        assertWhole(keys, "after the wait, with no opacity stated")
    }

    // MARK: The fade

    @MainActor
    func testTheKeysFadeWhenLeftAloneAndComeBackWithEveryTouch() throws {
        let app = launch("session", opacity: 20)
        let keys = keys(in: app)
        try landed(keys, in: app)
        assertWhole(keys, "at the start")
        Thread.sleep(forTimeInterval: faded)
        assertFaded(keys, "after the wait")
        XCTAssertTrue(keys.isHittable, "the faded keys take no touches")

        // Opened from where they are, and closed by a touch on the guest, they
        // are whole again, and fade again once left alone.
        keys.tap()
        let power = app.descendants(matching: .any)["side-keys-power"]
        XCTAssertTrue(power.waitForExistence(timeout: 5), "a tap on the faded keys did not open them")
        touchGuest(app)
        XCTAssertTrue(power.waitForNonExistence(timeout: 5), "a touch on the guest did not close the keys")
        Thread.sleep(forTimeInterval: 0.8)
        assertWhole(keys, "just after closing")
        Thread.sleep(forTimeInterval: faded)
        assertFaded(keys, "after closing and the wait")

        // A drag moves them and shows them whole, and they fade where they are.
        let origin = keys.frame
        let from = keys.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5))
        let to = from.withOffset(CGVector(dx: 0, dy: 160))
        from.press(forDuration: 0.1, thenDragTo: to)
        Thread.sleep(forTimeInterval: 0.8)
        XCTAssertGreaterThan(keys.frame.midY, origin.midY + 100, "the drag did not move the keys")
        assertWhole(keys, "just after a drag")
        Thread.sleep(forTimeInterval: faded)
        assertFaded(keys, "after a drag and the wait")
    }

    // MARK: Settings

    /// The row's slider, scrolled to.
    @MainActor
    private func slider(in app: XCUIApplication) -> XCUIElement {
        let slider = app.sliders["sideKeysIdleOpacity"]
        var swipes = 0
        while !(slider.waitForExistence(timeout: swipes == 0 ? 10 : 1) && slider.isHittable), swipes < 12 {
            // The list is swiped by its own frame: the application's is not the
            // screen's on a folding phone's flat inner display.
            if let list = app.collectionViews.allElementsBoundByIndex.last ?? app.tables.allElementsBoundByIndex.last {
                list.swipeUp()
            } else {
                app.swipeUp()
            }
            swipes += 1
        }
        // A swipe can leave the slider under the sheet's bar (the short sheet of a folding iPhone's inner display in
        // a book), where it counts as hittable but a drag on it moves the sheet: a short slow drag of the list brings
        // it below the bar.
        let bar = app.navigationBars["Settings"]
        if slider.exists, bar.exists, slider.frame.minY < bar.frame.maxY,
           let list = app.collectionViews.allElementsBoundByIndex.last {
            let start = list.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5))
            start.press(forDuration: 0.1, thenDragTo: start.withOffset(CGVector(dx: 0, dy: 160)), withVelocity: .slow,
                        thenHoldForDuration: 0.3)
        }
        XCTAssertTrue(slider.exists && slider.isHittable, "Settings has no slider for the side keys on screen")
        return slider
    }

    @MainActor
    func testTheRowIsOneLabelledSliderInTenPercentSteps() {
        let app = launch("settings-side-keys", opacity: 60)
        let slider = slider(in: app)
        let title = "Side keys opacity when idle"
        XCTAssertEqual(slider.label, title, "the slider carries the row's title")
        XCTAssertEqual(slider.value as? String, "60%", "the value the launch stated")
        // A position between two steps snaps to one of them. (Where the drag
        // lands differs a little between an iPhone and an iPad, so the test
        // asks for a step, not for the nearest one.)
        slider.adjust(toNormalizedSliderPosition: 0.33)
        let snapped = (slider.value as? String).flatMap { Int($0.dropLast()) }
        XCTAssertNotNil(snapped, "the slider's value is no percentage")
        XCTAssertEqual((snapped ?? 1) % 10, 0, "a position between steps did not snap to one: \(snapped ?? -1)%")
        XCTAssertTrue((30...60).contains(snapped ?? 0), "the slider went to \(snapped ?? -1)%, far from where it was set")
        slider.adjust(toNormalizedSliderPosition: 0)
        XCTAssertEqual(slider.value as? String, "20%", "the slider's floor")
        slider.adjust(toNormalizedSliderPosition: 1)
        XCTAssertEqual(slider.value as? String, "100%")
    }

    /// A value below the floor, as a launch can state one, is read as the floor.
    @MainActor
    func testAValueBelowTheFloorReadsAsTheFloor() {
        let app = launch("settings-side-keys", opacity: 0)
        XCTAssertEqual(slider(in: app).value as? String, "20%")
    }

    @MainActor
    func testWhatTheSliderSetsIsWhatTheKeysFadeTo() throws {
        let app = launch("session")
        let keys = keys(in: app)
        try landed(keys, in: app)
        keys.tap()
        let settings = app.buttons["Settings"]
        XCTAssertTrue(settings.waitForExistence(timeout: 10), "the side keys have no Settings")
        settings.tap()
        slider(in: app).adjust(toNormalizedSliderPosition: 0)
        app.buttons["Done"].tap()
        XCTAssertTrue(keys.waitForExistence(timeout: 10))
        Thread.sleep(forTimeInterval: faded)
        assertFaded(keys, "after Settings chose the floor")
    }

    // MARK: The tip

    /// With the tip up the keys stay whole past the wait. (The preview shows
    /// the tip as a test forces it, which a close does not end, so what the
    /// keys do once it closes is `SideKeysFadeTests`'.)
    @MainActor
    func testTheKeysStayWholeWhileTheirTipShows() throws {
        let app = launch("session-tip", opacity: 20)
        let keys = keys(in: app)
        try landed(keys, in: app)
        XCTAssertTrue(app.buttons["Close"].firstMatch.waitForExistence(timeout: 20), "the tip did not show")
        Thread.sleep(forTimeInterval: faded)
        assertWhole(keys, "with the tip up past the wait")
    }

    // MARK: The screen's size

    /// An iPhone's preview stays upright, so the test is an iPad's.
    @MainActor
    func testARotationBringsTheKeysBackAndTheWaitStartsAgain() throws {
        try XCTSkipUnless(UIDevice.current.userInterfaceIdiom == .pad, "the preview does not rotate on an iPhone")
        let app = launch("session", opacity: 20)
        let keys = keys(in: app)
        try landed(keys, in: app)
        Thread.sleep(forTimeInterval: faded)
        assertFaded(keys, "after the wait")
        XCUIDevice.shared.orientation = .landscapeLeft
        addTeardownBlock { XCUIDevice.shared.orientation = .portrait }
        Thread.sleep(forTimeInterval: 1.2)
        XCTAssertTrue(keys.waitForExistence(timeout: 10))
        assertWhole(keys, "just after the rotation")
        Thread.sleep(forTimeInterval: faded)
        assertFaded(keys, "after the rotation and the wait")
    }
}

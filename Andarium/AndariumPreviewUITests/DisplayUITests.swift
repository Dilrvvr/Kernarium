// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Home's Display row and sheet in the Simulator preview, whose own probe reads the window: what the sheet lists
/// for a screen area is checked against what Home states once the area is saved (the application's own target
/// checks the accessibility tree too, in `DisplaySheetTests`). The screen area is on every device that has a
/// housing, a strip or corners to gain from, whether or not the mock system carries the display edges helper
/// (`-displayEdges 1`); only an iPhone with a home button has none. "120 Hz" is a row of the sheet where the
/// screen offers it, below the resolution and above the footer, and it joins the row's words when it is on.
final class DisplayUITests: XCTestCase {
    private static let homeButtonPhone = "iPhone14,6"

    override func setUp() {
        continueAfterFailure = false
    }

    private var model: String {
        ProcessInfo.processInfo.environment["SIMULATOR_MODEL_IDENTIFIER"] ?? ""
    }

    private var hasHousing: Bool {
        // An iPhone, and the Duo's cover (the sheet of the Duo's inner display is the one without): the Duo is on
        // its inner display in any pose the harness states but the cover, and a Duo starts on its cover.
        let pose = ProcessInfo.processInfo.environment["ANDARIUM_FOLD_POSE"] ?? "cover"
        return model.hasPrefix("iPhone") && (model != "iPhone19,4" || pose == "cover")
    }

    /// Home, once it is up: the Display row's Change button is on the screen.
    @MainActor
    private func launchHome(_ extra: [String] = []) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", "home"] + extra
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "Home did not open")
        XCTAssertTrue(app.buttons["home-display-change"].waitForExistence(timeout: 20), "Home has no Display row")
        return app
    }

    /// The sheet as a screen of the preview opens it, over Home.
    @MainActor
    private func launchSheet(_ screen: String, _ extra: [String] = []) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + extra
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        XCTAssertTrue(app.buttons["display-save"].waitForExistence(timeout: 20), "\(screen) has no sheet")
        return app
    }

    @MainActor
    private func openSheet(_ app: XCUIApplication) {
        // A touch in the first moments after the launch is lost: the preview is still putting its state in place.
        Thread.sleep(forTimeInterval: 2)
        app.buttons["home-display-change"].tap()
        XCTAssertTrue(app.buttons["display-save"].waitForExistence(timeout: 10), "Change did not open the sheet")
    }

    /// The pixels of the resolution ticked in the sheet, "804 by 1748".
    @MainActor
    private func tickedPixels(in app: XCUIApplication) -> String {
        let rows = app.buttons.matching(NSPredicate(format: "identifier BEGINSWITH %@", "resolution-choice-"))
        let ticked = rows.allElementsBoundByIndex.first { $0.isSelected }
        XCTAssertNotNil(ticked, "no resolution is ticked")
        return String(ticked?.label.prefix { $0 != "," } ?? "")
    }

    @MainActor
    private func assertRowSays(_ words: String, in app: XCUIApplication) {
        let row = app.descendants(matching: .any).matching(NSPredicate(format: "label == %@", words)).firstMatch
        let said = app.descendants(matching: .any).matching(NSPredicate(format: "label BEGINSWITH %@", "Display, "))
        XCTAssertTrue(
            row.waitForExistence(timeout: 10),
            "the row does not say \(words): \(said.allElementsBoundByIndex.map(\.label))")
    }

    @MainActor
    func testTheRowStandsBetweenSystemAndStorageWithAndWithoutTheHelper() {
        for extra in [[], ["-displayEdges", "1"]] {
            let app = launchHome(extra)
            let button = app.buttons["home-display-change"]
            XCTAssertEqual(button.label, "Change display settings")
            XCTAssertTrue(button.isHittable, "Change is not on the screen")
            XCTAssertGreaterThan(button.frame.minY, app.buttons["home-system-edit"].frame.minY, "the row is above CPU")
            let storage = app.buttons["home-storage-resize"]
            if storage.exists { XCTAssertLessThan(button.frame.minY, storage.frame.minY, "the row is below Storage") }
            app.terminate()
        }
    }

    @MainActor
    func testAPhoneWithAHomeButtonHasNoScreenAreaInTheSheet() throws {
        try XCTSkipUnless(model == Self.homeButtonPhone, "only a phone without a strip has no screen area")
        let app = launchHome(["-displayEdges", "1"])
        openSheet(app)
        XCTAssertFalse(app.buttons["screen-area-choice-safeArea"].exists, "a home-button phone has the choice")
        XCTAssertTrue(app.buttons["resolution-choice-0"].exists, "the sheet lists no resolution")
    }

    /// The default is "Whole screen"; the sheet picks the safe area, lists other pixels for it, and Save states in
    /// the row the area with the very pixels the sheet listed.
    @MainActor
    func testSaveStatesTheAreaWithThePixelsTheSheetListedForIt() throws {
        try XCTSkipIf(model == Self.homeButtonPhone || model.isEmpty, "a phone with a home button has no screen area")
        let app = launchHome(["-displayEdges", "1"])
        openSheet(app)
        let safe = app.buttons["screen-area-choice-safeArea"]
        XCTAssertTrue(safe.waitForExistence(timeout: 10), "the sheet lists no safe area")
        let whole = app.buttons["screen-area-choice-whole"]
        XCTAssertTrue(whole.exists, "the sheet lists no whole screen")
        XCTAssertEqual(
            app.buttons["screen-area-choice-bottom"].exists, hasHousing, "the middle choice is for a housing")
        // Nothing to save until something is picked.
        let save = app.buttons["display-save"]
        XCTAssertFalse(save.isEnabled, "Save is on before a choice")
        let wholePixels = tickedPixels(in: app)
        safe.tap()
        XCTAssertTrue(save.isEnabled, "Save is off after a choice")
        let safePixels = tickedPixels(in: app)
        XCTAssertNotEqual(safePixels, wholePixels, "the safe area is another size")
        save.tap()
        assertRowSays("Display, \(safePixels), Safe area", in: app)
        // And back to the whole screen.
        openSheet(app)
        XCTAssertEqual(tickedPixels(in: app), safePixels, "the sheet opens on the pixels the row states")
        whole.tap()
        XCTAssertEqual(tickedPixels(in: app), wholePixels, "the whole screen's pixels again")
        save.tap()
        assertRowSays("Display, \(wholePixels), Whole screen", in: app)
    }

    /// A release without the helper dims the whole screen of a display with a housing and says why.
    @MainActor
    func testTheWholeScreenOfADisplayWithAHousingNeedsTheHelper() throws {
        try XCTSkipUnless(hasHousing && model != Self.homeButtonPhone, "only a display with a housing dims it")
        let app = launchHome()
        openSheet(app)
        let whole = app.buttons["screen-area-choice-whole"]
        XCTAssertTrue(whole.waitForExistence(timeout: 10))
        XCTAssertFalse(whole.isEnabled, "the whole screen can be picked without the helper")
        XCTAssertTrue(whole.label.contains("Needs a newer Android version."), whole.label)
        app.terminate()
        let withHelper = launchHome(["-displayEdges", "1"])
        openSheet(withHelper)
        XCTAssertTrue(withHelper.buttons["screen-area-choice-whole"].waitForExistence(timeout: 10))
        XCTAssertTrue(withHelper.buttons["screen-area-choice-whole"].isEnabled)
    }

    private static let refreshNote = "Smoother motion, more battery use."

    /// The row is one element that reads its note and then its name; a touch turns the switch only at its end of
    /// the row, where its own switch is. On a short window (a folding iPhone's cover, or the popover on its inner
    /// display in a book) the row starts below the sheet's fold: the sheet is scrolled by its own frame until the
    /// switch is in it, and back until its bar with Cancel and Save, which scrolls away on the cover, is there again.
    @MainActor
    private func flip(_ row: XCUIElement, identifier: String = "display-high-refresh-switch") {
        let app = XCUIApplication()
        let list = app.scrollViews.containing(.switch, identifier: identifier).firstMatch
        let control = row.switches.firstMatch
        for _ in 0..<3 where control.frame.maxY > list.frame.maxY { list.swipeUp() }
        // By its middle's coordinate: XCUITest computes no hit point for a control in the popover of a folding
        // iPhone's inner display in a book, where a touch reaches it.
        control.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5)).tap()
        let save = app.buttons["display-save"]
        for _ in 0..<4 where !save.exists { list.swipeDown() }
    }

    /// A screen that shows 120 frames a second is offered the row below the resolution and above the footer,
    /// off, with Save waiting for a change; the switch turns it on and Save puts "120 Hz" in Home's row.
    @MainActor
    func testTheHundredAndTwentyHertzRowIsInTheSheetAndSaveStatesItInTheRow() {
        let app = launchSheet("display-sheet-120", ["-displayEdges", "1", "-displayScale", "1.5"])
        let refresh = app.switches["display-high-refresh-switch"].firstMatch
        XCTAssertTrue(refresh.waitForExistence(timeout: 10), "the sheet has no 120 Hz row")
        XCTAssertEqual(refresh.label, "\(Self.refreshNote), 120 Hz", "the row reads its note and then its name")
        XCTAssertEqual(refresh.value as? String, "0", "120 Hz starts on")
        let lastResolution = app.buttons.matching(NSPredicate(format: "identifier BEGINSWITH %@", "resolution-choice-"))
            .allElementsBoundByIndex.last
        if let lastResolution {
            XCTAssertLessThan(lastResolution.frame.maxY, refresh.frame.minY, "the row is not below the resolution")
        }
        let save = app.buttons["display-save"]
        XCTAssertFalse(save.isEnabled, "Save is on before a change")
        flip(refresh)
        XCTAssertEqual(refresh.value as? String, "1", "the switch did not turn on")
        XCTAssertTrue(save.isEnabled, "Save is off after the switch")
        save.tap()
        let said = app.descendants(matching: .any).matching(
            NSPredicate(format: "label BEGINSWITH %@ AND label ENDSWITH %@", "Display, ", ", 120 Hz"))
        XCTAssertTrue(said.firstMatch.waitForExistence(timeout: 10), "Home's row does not say 120 Hz")
    }

    /// Cancel drops the switch, like the sheet's other choices: the row stays as it was.
    @MainActor
    func testCancelDropsTheSwitch() {
        let app = launchSheet("display-sheet-120", ["-displayEdges", "1", "-displayScale", "1.5"])
        let refresh = app.switches["display-high-refresh-switch"].firstMatch
        XCTAssertTrue(refresh.waitForExistence(timeout: 10), "the sheet has no 120 Hz row")
        flip(refresh)
        XCTAssertEqual(refresh.value as? String, "1")
        app.buttons["Cancel"].tap()
        XCTAssertTrue(
            app.buttons["home-display-change"].waitForExistence(timeout: 10), "Cancel did not close the sheet")
        let said = app.descendants(matching: .any).matching(
            NSPredicate(format: "label BEGINSWITH %@ AND label ENDSWITH %@", "Display, ", ", 120 Hz"))
        XCTAssertFalse(said.firstMatch.exists, "Cancel kept 120 Hz")
    }

    /// With the preference already on, the sheet opens with the switch on and Home's row says so.
    @MainActor
    func testWithItOnTheSheetOpensOnAndTheRowSaysIt() {
        let app = launchSheet("display-sheet-120-on", ["-displayEdges", "1", "-displayScale", "1.5"])
        let refresh = app.switches["display-high-refresh-switch"].firstMatch
        XCTAssertTrue(refresh.waitForExistence(timeout: 10), "the sheet has no 120 Hz row")
        XCTAssertEqual(refresh.value as? String, "1", "120 Hz is not on")
        XCTAssertFalse(app.buttons["display-save"].isEnabled, "Save is on before a change")
    }

    /// A 13-inch iPad Pro's display (native scale 2 on 1032 by 1376 points) cannot state a 120 Hz mode at its native
    /// size, so the row follows the resolution ticked and not the one saved: none at native, there at 1.5, and gone
    /// again at native, where Save has nothing to keep. The sheet is kept in the result for a look at how it moves.
    @MainActor
    func testTheRowFollowsTheResolutionTickedOnAThirteenInchIPadPro() {
        let app = launchSheet("display-sheet-120", ["-displayNative", "2", "-displayPoints", "1032x1376"])
        let refresh = app.switches["display-high-refresh-switch"].firstMatch
        let save = app.buttons["display-save"]
        XCTAssertEqual(tickedPixels(in: app), "2064 by 2752", "native is not ticked")
        XCTAssertFalse(refresh.exists, "native has the 120 Hz row")
        keep(app, "native")

        app.buttons["resolution-choice-1"].tap()
        XCTAssertTrue(refresh.waitForExistence(timeout: 10), "1.5 has no 120 Hz row")
        XCTAssertEqual(tickedPixels(in: app), "1548 by 2064")
        XCTAssertEqual(refresh.value as? String, "0")
        keep(app, "one-and-a-half")
        flip(refresh)
        XCTAssertEqual(refresh.value as? String, "1", "the switch did not turn on")
        keep(app, "one-and-a-half-on")

        app.buttons["resolution-choice-2"].tap()
        let gone = XCTNSPredicateExpectation(predicate: NSPredicate(format: "exists == false"), object: refresh)
        XCTAssertEqual(XCTWaiter().wait(for: [gone], timeout: 10), .completed, "native keeps the 120 Hz row")
        XCTAssertEqual(tickedPixels(in: app), "2064 by 2752")
        XCTAssertFalse(save.isEnabled, "Save keeps a switch whose row is gone")
        keep(app, "native-again")

        app.buttons["resolution-choice-1"].tap()
        XCTAssertTrue(refresh.waitForExistence(timeout: 10), "1.5 has no 120 Hz row again")
        XCTAssertEqual(refresh.value as? String, "1", "the switch turned on before the row went was lost")
        XCTAssertTrue(save.isEnabled, "Save is off with the switch on at 1.5")
    }

    /// The screen, kept in the test result.
    @MainActor
    private func keep(_ app: XCUIApplication, _ name: String) {
        Thread.sleep(forTimeInterval: 0.6)
        let attachment = XCTAttachment(screenshot: app.screenshot())
        attachment.name = name
        attachment.lifetime = .keepAlways
        add(attachment)
    }

    private static let colourNote = "Rich colors, smooth gradients."

    /// "Wide color" is on to begin with where the release, the screen and the host can show it: its own section
    /// below the resolutions, a note and a switch, Save waiting for a change; the switch turns it off, Save keeps
    /// it, and the sheet opened again shows it off.
    @MainActor
    func testWideColorIsOnInItsOwnSectionAndSaveKeepsItOff() {
        let app = launchSheet("display-sheet-wide-on", ["-displayEdges", "1"])
        let colour = app.switches["display-wide-colour"].firstMatch
        XCTAssertTrue(colour.waitForExistence(timeout: 10), "the sheet has no Wide color row")
        XCTAssertEqual(colour.label, "\(Self.colourNote), Wide color", "the row reads its note and then its name")
        XCTAssertEqual(colour.value as? String, "1", "Wide color does not start on")
        XCTAssertTrue(colour.isEnabled, "the switch is dimmed")
        XCTAssertTrue(
            app.staticTexts["Color"].exists || app.otherElements["Color"].exists, "the section has no heading")
        let lastResolution = app.buttons.matching(NSPredicate(format: "identifier BEGINSWITH %@", "resolution-choice-"))
            .allElementsBoundByIndex.last
        if let lastResolution {
            XCTAssertLessThan(lastResolution.frame.maxY, colour.frame.minY, "the row is not below the resolution")
        }
        let save = app.buttons["display-save"]
        XCTAssertFalse(save.isEnabled, "Save is on before a change")
        flip(colour, identifier: "display-wide-colour")
        XCTAssertEqual(colour.value as? String, "0", "the switch did not turn off")
        XCTAssertTrue(save.isEnabled, "Save is off after the switch")
        save.tap()
        XCTAssertTrue(app.buttons["home-display-change"].waitForExistence(timeout: 10), "Save did not close the sheet")
        app.buttons["home-display-change"].tap()
        XCTAssertTrue(save.waitForExistence(timeout: 10), "Change did not open the sheet again")
        let again = app.switches["display-wide-colour"].firstMatch
        XCTAssertTrue(again.waitForExistence(timeout: 10))
        XCTAssertEqual(again.value as? String, "0", "the sheet does not show what was saved")
    }

    /// This version does not offer wide color: the sheet of a device that can show it has no "Color" section.
    @MainActor
    func testThisVersionHasNoColorSection() {
        let app = launchSheet("display-sheet", ["-displayEdges", "1"])
        XCTAssertTrue(app.buttons["display-save"].waitForExistence(timeout: 10), "the sheet did not open")
        XCTAssertFalse(app.switches["display-wide-colour"].exists, "the sheet has a Wide color row")
        XCTAssertFalse(
            app.staticTexts["Color"].exists || app.otherElements["Color"].exists, "the sheet has the heading")
    }

    /// The three reasons dim the switch, say themselves in the note's place and show the choice that is kept; the
    /// dimmed switch is no pick.
    @MainActor
    func testWideColorIsDimmedWithItsReasonWhereItCannotBeShown() {
        let cases = [
            ("display-sheet-wide-screen", "This screen only shows standard colors."),
            ("display-sheet-wide-release", "Needs a newer Android version."),
            ("display-sheet-wide-simulator", "Not available in the iOS Simulator."),
        ]
        for (screen, reason) in cases {
            let app = launchSheet(screen, ["-displayEdges", "1"])
            let colour = app.switches["display-wide-colour"].firstMatch
            XCTAssertTrue(colour.waitForExistence(timeout: 10), "\(screen) has no Wide color row")
            XCTAssertEqual(
                colour.label, "\(reason), Wide color", "\(screen): the reason is not read in the note's place")
            XCTAssertFalse(colour.isEnabled, "\(screen): the switch is not dimmed")
            XCTAssertEqual(colour.value as? String, "1", "\(screen): the kept choice is not shown")
            XCTAssertFalse(app.buttons["display-save"].isEnabled, "\(screen): Save is on with nothing to save")
            app.terminate()
        }
        // The kept choice shows too: off on a standard screen.
        let app = launchSheet("display-sheet-wide-screen-off", ["-displayEdges", "1"])
        let colour = app.switches["display-wide-colour"].firstMatch
        XCTAssertTrue(colour.waitForExistence(timeout: 10))
        XCTAssertEqual(colour.value as? String, "0", "a dimmed switch does not show the kept choice")
        XCTAssertFalse(colour.isEnabled)
    }

    /// A screen that shows 60 frames a second is not offered the row, and the sheet says nothing of it.
    @MainActor
    func testAScreenThatShowsSixtyHasNoRowInTheSheet() {
        let app = launchSheet("display-sheet", ["-displayEdges", "1"])
        XCTAssertFalse(app.switches["display-high-refresh-switch"].exists, "the sheet has the 120 Hz row")
        XCTAssertFalse(
            app.descendants(matching: .any).matching(NSPredicate(format: "label CONTAINS %@", Self.refreshNote))
                .firstMatch.exists,
            "the sheet has the 120 Hz note")
    }
}

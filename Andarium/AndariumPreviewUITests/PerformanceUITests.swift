// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Home's Performance section in the Simulator preview: JIT's status and its
/// note under one heading, no "120 Hz" switch (it is in the Display sheet,
/// `DisplayUITests`), no heading at all in a build with no JIT, and no AOT
/// control, whichever state JIT is in. The translated libraries are always on.
final class PerformanceUITests: XCTestCase {
    private static let title = "AOT"
    private static let jitNote = "JIT is experimental: faster at heavy work, but apps may start more slowly."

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

    /// Scrolls Home until `element` is on screen and still: a row below the fold of a phone is drawn from
    /// the first frame, but a scroll brings it into reach. On a small screen (a folding phone's cover) a swipe
    /// is a page, more than the whole range Home scrolls, so a row that is hittable can lie under Start's bar,
    /// where a touch starts Android, or be scrolled past (Home's rows change height with their state). The
    /// row counts when it ends above Start and has not moved for half a second; it is brought there by a
    /// drag of the distance it is off.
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
                // Not clear: drag by how far the row's middle is from the upper middle of the window.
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

    /// A text by its whole label: an identifier query is bounded to 128
    /// characters.
    private func text(_ label: String, in app: XCUIApplication) -> XCUIElement {
        app.staticTexts.matching(NSPredicate(format: "label == %@", label)).firstMatch
    }

    /// Nothing on Home is an AOT control or says what one would: no switch under the
    /// name the row had, and no text with its name or its note.
    @MainActor
    private func assertNoAotControl(in app: XCUIApplication, _ screen: String) {
        XCTAssertFalse(app.switches["home-aot-switch"].firstMatch.exists, "\(screen): an AOT switch is there")
        XCTAssertFalse(app.switches.matching(NSPredicate(format: "label BEGINSWITH %@", Self.title)).firstMatch.exists,
            "\(screen): a switch is named AOT")
        XCTAssertFalse(app.staticTexts[Self.title].exists, "\(screen): AOT is on the screen")
        XCTAssertFalse(
            app.staticTexts.matching(NSPredicate(format: "label CONTAINS %@", "Translated system libraries")).firstMatch.exists,
            "\(screen): a note of the translated libraries is on the screen")
    }

    @MainActor
    func testTheSectionHoldsJitsStatusAndItsNoteUnderOneHeadingAndNoAotGroup() {
        // At 1.5 every Simulator's display is offered 120 Hz in the Display sheet; Home's
        // section has no row of it either way.
        let app = launch("home-performance", ["-displayScale", "1.5"])
        let jit = app.descendants(matching: .any)["home-jit-status"].firstMatch
        reveal(jit, in: app)
        let jitNote = text(Self.jitNote, in: app)
        XCTAssertTrue(jitNote.exists, "the note under JIT is missing")
        XCTAssertLessThan(jit.frame.maxY, jitNote.frame.minY, "the note is not under the JIT status")
        XCTAssertFalse(app.switches["home-high-refresh-switch"].exists, "Home still has the 120 Hz switch")
        XCTAssertFalse(
            app.descendants(matching: .any).matching(NSPredicate(format: "label CONTAINS %@", "Smoother motion")).firstMatch.exists,
            "Home still has the 120 Hz note")
        XCTAssertFalse(
            app.switches.matching(NSPredicate(format: "label CONTAINS %@", "120 Hz")).firstMatch.exists,
            "Home still has a 120 Hz switch")
        // One section: a single Performance heading.
        XCTAssertEqual(app.staticTexts.matching(identifier: "Performance").count, 1)
        assertNoAotControl(in: app, "home-performance")
    }

    /// A build with no JIT has no row in the section, so no heading either, on a screen that shows 120 Hz.
    @MainActor
    func testABuildWithNoJitHasNoPerformanceSection() {
        let app = launch("home-no-performance", ["-displayScale", "1.5"])
        XCTAssertTrue(app.buttons["home-display-change"].waitForExistence(timeout: 20), "Home did not open")
        XCTAssertFalse(app.staticTexts["Performance"].exists, "an empty Performance heading is on Home")
        XCTAssertFalse(app.descendants(matching: .any)["home-jit-status"].exists, "the JIT status is on Home")
        XCTAssertFalse(app.switches["home-high-refresh-switch"].exists, "Home has the 120 Hz switch")
        assertNoAotControl(in: app, "home-no-performance")
    }

    /// The note under JIT is there in each of the states the status has, and
    /// is not a control.
    @MainActor
    func testTheNoteUnderJitIsThereInEveryStateOfTheStatus() {
        for screen in [
            "home-jit-off", "home-jit-preparing", "home-jit-active", "home-jit-reopen", "home-jit-failed",
            "home-jit-turn-on", "home-jit-waiting", "home-jit-timeout",
        ] {
            let app = launch(screen)
            let note = text(Self.jitNote, in: app)
            reveal(note, in: app)
            let status = app.descendants(matching: .any)["home-jit-status"].firstMatch
            XCTAssertTrue(status.exists, "\(screen): the status is missing")
            XCTAssertLessThan(status.frame.maxY, note.frame.minY, "\(screen): the note is not under the status")
            XCTAssertFalse(app.buttons[Self.jitNote].exists, "\(screen): the note is a button")
            assertNoAotControl(in: app, screen)
            app.terminate()
        }
    }

    @MainActor
    func testHomeHasNoAotControl() {
        for screen in ["home", "home-no-performance"] {
            let app = launch(screen)
            XCTAssertTrue(app.staticTexts["Virtual machine"].waitForExistence(timeout: 20), "\(screen): Home did not open")
            assertNoAotControl(in: app, screen)
            app.terminate()
        }
    }
}

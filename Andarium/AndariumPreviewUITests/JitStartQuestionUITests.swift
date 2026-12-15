// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The boot screen's JIT question and Home's greyed Start, in the Simulator
/// preview. `-jitStart <name>` stands the JIT where a start by a person who
/// turned JIT on finds it (`JitPreview`); `-jitWaitEnds <seconds>` ends the
/// wait for StikDebug that `home-jit-waiting` shows.
final class JitStartQuestionUITests: XCTestCase {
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

    private func element(_ app: XCUIApplication, _ identifier: String) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    /// Whatever carries `text` in its label: the panel's title and sentence are one element.
    private func saying(_ text: String, in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any).matching(NSPredicate(format: "label CONTAINS %@", text)).firstMatch
    }

    /// A start from Home, as a person's tap on Start.
    @MainActor
    private func startFromHome(_ app: XCUIApplication, file: StaticString = #filePath, line: UInt = #line) {
        let start = element(app, "home-start")
        XCTAssertTrue(start.waitForExistence(timeout: 20), "Start is not on Home", file: file, line: line)
        start.tap()
    }

    /// The question came up for the reason with its sentence, with both buttons.
    @MainActor
    private func assertAsked(
        _ app: XCUIApplication, saying sentence: String, file: StaticString = #filePath, line: UInt = #line
    ) {
        let question = element(app, "boot-jit-question")
        XCTAssertTrue(question.waitForExistence(timeout: 20), "no question", file: file, line: line)
        XCTAssertTrue(saying("Start without JIT?", in: app).exists, "no title", file: file, line: line)
        XCTAssertTrue(saying(sentence, in: app).exists, "no sentence \u{201C}\(sentence)\u{201D}", file: file, line: line)
        let start = app.buttons["boot-jit-start-without"].firstMatch
        let stop = app.buttons["boot-jit-stop"].firstMatch
        XCTAssertTrue(start.exists && start.isHittable, "Start without JIT cannot be reached", file: file, line: line)
        XCTAssertTrue(stop.exists && stop.isHittable, "Stop cannot be reached", file: file, line: line)
        XCTAssertEqual(start.label, "Start without JIT", file: file, line: line)
        XCTAssertEqual(stop.label, "Stop", file: file, line: line)
        // Stop is leading in a row and last in a stack.
        if abs(start.frame.midY - stop.frame.midY) < 4 {
            XCTAssertLessThan(stop.frame.minX, start.frame.minX, "Stop is not leading", file: file, line: line)
        } else {
            XCTAssertGreaterThan(stop.frame.minY, start.frame.minY, "Stop is not last", file: file, line: line)
        }
        // The question is a view: no alert stands over the screen.
        XCTAssertFalse(app.alerts.firstMatch.exists, "the question is an alert", file: file, line: line)
    }

    /// The boot goes on through its steps and ends: the steps leave the screen.
    @MainActor
    private func assertBootGoesOn(_ app: XCUIApplication, file: StaticString = #filePath, line: UInt = #line) {
        XCTAssertTrue(
            app.staticTexts["Startup"].firstMatch.waitForNonExistence(timeout: 60), "the boot did not end",
            file: file, line: line)
        XCTAssertFalse(element(app, "boot-jit-question").exists, "the question came back", file: file, line: line)
    }

    // MARK: Home's Start while the call to StikDebug waits

    @MainActor
    func testStartIsGreyWhileTheCallWaitsAndFreeWhenItEnds() {
        let app = launch("home-jit-waiting", ["-jitWaitEnds", "8"])
        let start = element(app, "home-start")
        XCTAssertTrue(start.waitForExistence(timeout: 20), "Start is not on Home")
        XCTAssertFalse(start.isEnabled, "Start is not grey while the call waits")
        XCTAssertTrue(element(app, "home-jit-status").exists, "no JIT status")
        // The tap on a grey Start does not start Android.
        start.tap()
        XCTAssertFalse(app.staticTexts["Startup"].firstMatch.waitForExistence(timeout: 2), "a grey Start started Android")
        let free = expectation(for: NSPredicate(format: "isEnabled == true"), evaluatedWith: start)
        wait(for: [free], timeout: 40)
        startFromHome(app)
        XCTAssertTrue(app.staticTexts["Startup"].firstMatch.waitForExistence(timeout: 20), "Start did not start Android")
    }

    // MARK: The question, by its reason

    @MainActor
    func testTheQuestionForADebuggerThatLeft() {
        let app = launch("home", ["-jitStart", "no-debugger"])
        startFromHome(app)
        assertAsked(app, saying: "StikDebug disconnected before JIT was ready.")
    }

    @MainActor
    func testTheQuestionForAPreparationThatFailed() {
        let app = launch("home", ["-jitStart", "failed"])
        startFromHome(app)
        assertAsked(app, saying: "StikDebug could not prepare JIT.")
    }

    @MainActor
    func testTheQuestionForSettingsThatChangedAfterThePreparation() {
        let app = launch("home", ["-jitStart", "other-settings"])
        startFromHome(app)
        assertAsked(app, saying: "The CPU or memory changed after JIT was prepared.")
    }

    @MainActor
    func testTheQuestionForACopyThatCannotUseJit() {
        let app = launch("home", ["-jitStart", "unsupported"])
        startFromHome(app)
        assertAsked(app, saying: "This copy of Andarium cannot use JIT.")
    }

    @MainActor
    func testTheQuestionWhileAPreparationGoesOnSaysPreparingWithBothButtons() {
        let app = launch("home", ["-jitStart", "preparing"])
        startFromHome(app)
        assertAsked(app, saying: "Preparing JIT")
        XCTAssertTrue(app.activityIndicators.firstMatch.exists, "no spinner")
    }

    // MARK: What stays reachable behind the panel

    /// The boot screen replaces Home as a phase, so Home is not in the
    /// accessibility tree behind the panel: no Start, no JIT row, and no
    /// control but the panel's own two buttons, for VoiceOver or for touch.
    @MainActor
    func testOnlyThePanelsButtonsAreReachableWhileTheQuestionShows() {
        for reason in ["no-debugger", "preparing"] {
            let app = launch("home", ["-jitStart", reason])
            startFromHome(app)
            let question = element(app, "boot-jit-question")
            XCTAssertTrue(question.waitForExistence(timeout: 20), "no question for \(reason)")
            // Home leaves with the phase's fade.
            XCTAssertTrue(
                element(app, "home-start").waitForNonExistence(timeout: 10), "Start is still reachable (\(reason))")
            XCTAssertFalse(element(app, "home-jit-status").exists, "Home's JIT row is reachable (\(reason))")
            XCTAssertEqual(
                app.buttons.allElementsBoundByIndex.map(\.identifier).sorted(),
                ["boot-jit-start-without", "boot-jit-stop"], "the buttons reachable behind the panel (\(reason))")
            for (kind, count) in [
                ("switches", app.switches.count), ("links", app.links.count), ("text fields", app.textFields.count),
                ("secure text fields", app.secureTextFields.count), ("sliders", app.sliders.count),
                ("steppers", app.steppers.count), ("pickers", app.pickers.count), ("cells", app.cells.count),
                ("menus", app.menus.count), ("tab bars", app.tabBars.count), ("toolbars", app.toolbars.count),
            ] {
                XCTAssertEqual(count, 0, "\(kind) are reachable behind the panel (\(reason))")
            }
            app.terminate()
        }
    }

    // MARK: The answers

    @MainActor
    func testStopGivesHomeBackWithTheJitStatusInView() {
        let app = launch("home", ["-jitStart", "no-debugger"])
        startFromHome(app)
        assertAsked(app, saying: "StikDebug disconnected before JIT was ready.")
        app.buttons["boot-jit-stop"].firstMatch.tap()
        XCTAssertTrue(element(app, "boot-jit-question").waitForNonExistence(timeout: 10), "the question stayed")
        XCTAssertTrue(element(app, "home-start").waitForExistence(timeout: 20), "Home did not come back")
        XCTAssertTrue(element(app, "home-jit-status").waitForExistence(timeout: 10), "the JIT status is not in view")
        XCTAssertFalse(app.staticTexts["Startup"].firstMatch.exists, "the boot went on after Stop")
    }

    @MainActor
    func testStartWithoutJitLetsTheBootGoOn() {
        let app = launch("home", ["-jitStart", "failed"])
        startFromHome(app)
        assertAsked(app, saying: "StikDebug could not prepare JIT.")
        app.buttons["boot-jit-start-without"].firstMatch.tap()
        XCTAssertTrue(element(app, "boot-jit-question").waitForNonExistence(timeout: 10), "the question stayed")
        assertBootGoesOn(app)
    }

    @MainActor
    func testAPreparationThatEndsWhileTheQuestionShowsLetsTheBootGoOnItsOwn() {
        let app = launch("home", ["-jitStart", "prepares"])
        startFromHome(app)
        assertAsked(app, saying: "Preparing JIT")
        // Nobody answered: the preparation ended and the question went.
        XCTAssertTrue(element(app, "boot-jit-question").waitForNonExistence(timeout: 20), "the question stayed")
        assertBootGoesOn(app)
    }

    @MainActor
    func testAStartWithNoJitIntentIsNeverAsked() {
        let app = launch("home")
        startFromHome(app)
        XCTAssertTrue(app.staticTexts["Startup"].firstMatch.waitForExistence(timeout: 20), "the boot did not begin")
        XCTAssertFalse(element(app, "boot-jit-question").exists, "a start with no JIT intent was asked")
    }
}

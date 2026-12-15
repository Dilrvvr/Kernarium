// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The Simulator preview with the engine of its mock run (`-runEngine jit` or
/// `gadgets`): the statistics capsule and Settings' CPU row say, in words, that
/// the session runs on JIT ("JIT on") or without it ("JIT off"), and say
/// nothing where the run's engine is not known (a build with no JIT). The
/// capsule says it after the CPU figure, Settings' CPU row between its title
/// and its figure. The Simulator has no VoiceOver: the words are read from the
/// accessibility tree.
final class JitRunMarkUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(_ screen: String, engine: String?) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen, "-statsReadings", "10"]
            + (engine.map { ["-runEngine", $0] } ?? [])
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    /// The elements whose label begins with `prefix`.
    private func elements(in app: XCUIApplication, labelled prefix: String) -> XCUIElementQuery {
        app.descendants(matching: .any).matching(NSPredicate(format: "label BEGINSWITH %@", prefix))
    }

    /// The capsule's label: the CPU figure, then `state`, then the other figures.
    private func capsule(in app: XCUIApplication, saying state: String) -> XCUIElementQuery {
        app.descendants(matching: .any).matching(
            NSPredicate(format: "label BEGINSWITH %@ AND label CONTAINS %@", "CPU ", ", \(state), memory"))
    }

    /// The elements whose label holds `text` anywhere.
    private func elements(in app: XCUIApplication, containing text: String) -> XCUIElementQuery {
        app.descendants(matching: .any).matching(NSPredicate(format: "label CONTAINS %@", text))
    }

    @MainActor
    func testTheCapsuleSaysItIsOnJitAfterTheCpuFigure() {
        let app = launch("session-stats", engine: "jit")
        XCTAssertTrue(
            capsule(in: app, saying: "JIT on").firstMatch.waitForExistence(timeout: 20),
            "the capsule does not say the session is on JIT")
        XCTAssertFalse(elements(in: app, containing: "JIT off").firstMatch.exists)
    }

    @MainActor
    func testTheCapsuleSaysItIsWithoutJitAfterTheCpuFigure() {
        let app = launch("session-stats", engine: "gadgets")
        XCTAssertTrue(
            capsule(in: app, saying: "JIT off").firstMatch.waitForExistence(timeout: 20),
            "the capsule does not say the session is without JIT")
    }

    @MainActor
    func testTheCapsuleSaysNothingOfTheEngineWhereNoneIsKnown() {
        let app = launch("session-stats", engine: nil)
        XCTAssertTrue(
            elements(in: app, labelled: "CPU").firstMatch.waitForExistence(timeout: 20), "the capsule is not up")
        XCTAssertEqual(elements(in: app, containing: "JIT").count, 0, "the capsule says something of JIT")
    }

    @MainActor
    func testTheRecoveryCapsuleSaysItsEngineToo() {
        let on = launch("recovery-stats", engine: "jit")
        XCTAssertTrue(
            capsule(in: on, saying: "JIT on").firstMatch.waitForExistence(timeout: 20),
            "the recovery capsule does not say the session is on JIT")
        let off = launch("recovery-stats", engine: "gadgets")
        XCTAssertTrue(
            capsule(in: off, saying: "JIT off").firstMatch.waitForExistence(timeout: 20),
            "the recovery capsule does not say the session is without JIT")
    }

    @MainActor
    func testSettingsCpuRowSaysItIsOnJit() {
        let app = launch("settings-stats", engine: "jit")
        XCTAssertTrue(
            elements(in: app, containing: "JIT on").firstMatch.waitForExistence(timeout: 20),
            "Settings' CPU row does not say the session is on JIT")
        XCTAssertFalse(elements(in: app, containing: "JIT off").firstMatch.exists)
    }

    @MainActor
    func testSettingsCpuRowSaysItIsWithoutJit() {
        let app = launch("settings-stats", engine: "gadgets")
        XCTAssertTrue(
            elements(in: app, containing: "JIT off").firstMatch.waitForExistence(timeout: 20),
            "Settings' CPU row does not say the session is without JIT")
    }

    @MainActor
    func testSettingsCpuRowSaysNothingOfTheEngineWhereNoneIsKnown() {
        let app = launch("settings-stats", engine: nil)
        XCTAssertTrue(
            elements(in: app, labelled: "CPU").firstMatch.waitForExistence(timeout: 20), "Settings' CPU row is not up")
        XCTAssertEqual(elements(in: app, containing: "JIT").count, 0, "Settings says something of JIT")
    }
}

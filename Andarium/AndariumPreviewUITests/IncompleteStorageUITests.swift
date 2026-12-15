// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Set Up refused over files that are already there, in the Simulator preview
/// (`-screen create -setUpRefusal incompleteStorage`): the alert that follows
/// the Create sheet's dismissal, and its hand-off to the Erase confirmation.
/// A refusal that reached the model while the sheet was going away, or an
/// alert that was dropped for the next, would leave the model holding a
/// refusal with nothing on the screen.
final class IncompleteStorageUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(_ refusal: String = "incompleteStorage") -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", "create", "-setUpRefusal", refusal]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "the Create sheet did not open")
        return app
    }

    @MainActor
    private func create(in app: XCUIApplication) {
        let sheet = app.navigationBars["New virtual machine"]
        XCTAssertTrue(sheet.waitForExistence(timeout: 20), "the Create sheet did not open")
        app.buttons["Create"].tap()
        XCTAssertTrue(sheet.waitForNonExistence(timeout: 10), "the Create sheet stays after Create")
    }

    @MainActor
    func testTheRefusalAlertShowsAfterTheCreateSheetIsDismissed() {
        let app = launch()
        create(in: app)
        let alert = app.alerts["Virtual Machine Settings Missing"]
        XCTAssertTrue(alert.waitForExistence(timeout: 10), "no alert after the Create sheet went away")
        XCTAssertTrue(alert.buttons["Repair"].exists)
        XCTAssertTrue(alert.buttons["Erase Virtual Machine"].exists)
        XCTAssertTrue(alert.buttons["Not Now"].exists)
        alert.buttons["Not Now"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 10), "the alert stays after Not Now")
    }

    @MainActor
    func testEraseGivesWayToTheConfirmation() {
        let app = launch()
        create(in: app)
        let alert = app.alerts["Virtual Machine Settings Missing"]
        XCTAssertTrue(alert.waitForExistence(timeout: 10), "no alert after the Create sheet went away")
        alert.buttons["Erase Virtual Machine"].tap()
        let confirmation = app.alerts["Erase virtual machine?"]
        XCTAssertTrue(confirmation.waitForExistence(timeout: 10), "Erase did not ask to be confirmed")
        XCTAssertFalse(alert.exists, "the refusal alert stays beside the confirmation")
        XCTAssertTrue(confirmation.buttons["Erase virtual machine"].exists)
        confirmation.buttons["Cancel"].tap()
        XCTAssertTrue(confirmation.waitForNonExistence(timeout: 10), "the confirmation stays after Cancel")
        XCTAssertFalse(alert.exists, "Cancel brought the refusal alert back")
    }
}

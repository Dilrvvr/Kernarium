// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Pictures of the profile screens in the Simulator preview, light and dark,
/// kept as attachments of the test report. Each test waits for what its screen
/// is about, so it fails where a launch state no longer shows it.
final class ProfilesCaptureUITests: XCTestCase {
    private static let several = ["-machines", "Work,Games", "-machineInUse", "Default"]
    /// Under the root of the profile chosen for the next start.
    private static let chosenStays = "Can\u{2019}t be deleted while chosen. Choose another profile first."

    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    func testTheHomeRowWithAChoicePending() {
        capture("home-row", "home", Self.several + ["-machineNext", "Work"]) { app in
            XCTAssertTrue(app.buttons["home-profiles-manage"].waitForExistence(timeout: 20))
        }
    }

    @MainActor
    func testTheSheetWithSeveralProfiles() {
        capture("sheet-several", "profiles", Self.several) { app in
            XCTAssertTrue(self.root(app, "Default").waitForExistence(timeout: 20))
        }
    }

    @MainActor
    func testTheSheetWithTheOrdinaryOneAloneAndNoSnapshot() {
        capture("sheet-default-alone", "profiles-none", ["-machines", ",", "-machineInUse", "Default"]) { app in
            XCTAssertTrue(self.element(app, "profiles-take").waitForExistence(timeout: 20))
            XCTAssertEqual(app.descendants(matching: .any).matching(identifier: "profiles-root").count, 1)
        }
    }

    @MainActor
    func testTheSheetWithLongNames() {
        let first = "Travel and work testing", second = "出差和旅行时使用的工作资料"
        capture("sheet-long-names", "profiles-none", ["-machines", "\(first),\(second)", "-machineInUse", first]) { app in
            XCTAssertTrue(self.root(app, first).waitForExistence(timeout: 20))
        }
    }

    @MainActor
    func testTheSheetWithListsThatFold() {
        capture("sheet-many", "profiles-many", ["-machines", "Work,Games,Music", "-machineInUse", "Default"]) { app in
            XCTAssertTrue(self.root(app, "Default").waitForExistence(timeout: 20))
        }
    }

    @MainActor
    func testTheEndOfALongListInTheSheet() {
        capture("sheet-many-show-all", "profiles-many", ["-machines", "Work,Games,Music", "-machineInUse", "Default"]) { app in
            XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 20))
            let showAll = app.buttons["Show all 14 snapshots"]
            // Small steps, until the row is in the middle of the screen: a
            // whole swipe carries a short iPad sheet past it.
            let height = app.windows.firstMatch.frame.height
            let placed = { showAll.exists && (0.4 * height...0.75 * height).contains(showAll.frame.midY) }
            let at = { app.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: $0)) }
            for _ in 0..<40 where !placed() {
                at(0.7).press(forDuration: 0.05, thenDragTo: at(0.55), withVelocity: .slow, thenHoldForDuration: 0.3)
            }
            XCTAssertTrue(placed(), "the list of the profile in use does not fold")
        }
    }

    @MainActor
    func testTheSheetWhereNoSnapshotCanBeTaken() {
        capture("sheet-take-refused", "profiles-take-refused", Self.several) { app in
            let take = self.element(app, "profiles-take")
            XCTAssertTrue(take.waitForExistence(timeout: 20))
            XCTAssertFalse(take.isEnabled)
        }
    }

    @MainActor
    func testTheSheetWithAChoicePending() {
        capture("sheet-pending", "profiles", Self.several + ["-machineNext", "Work"]) { app in
            XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 20), "no Profiles sheet")
            XCTAssertTrue(self.root(app, "Default").waitForExistence(timeout: 5))
            XCTAssertFalse(self.root(app, "Default").label.contains(Self.chosenStays), self.root(app, "Default").label)
            // The list makes a tree further down only when it is scrolled to.
            let row = self.root(app, "Work")
            for _ in 0..<4 where !row.isHittable { app.swipeUp() }
            XCTAssertTrue(row.waitForExistence(timeout: 5), "no root for Work")
            // The one chosen offers nothing: no button. Its line says why and what comes first; the one in use
            // says only "In use".
            XCTAssertFalse(row.elementType == .button, "the root of the profile chosen is a button")
            XCTAssertTrue(row.label.contains(Self.chosenStays), row.label)
        }
    }

    @MainActor
    func testTheDialogOfTheProfileInUseWhileAChoiceIsPending() {
        capture("dialog-in-use", "profiles", Self.several + ["-machineNext", "Work"]) { app in
            self.open(app, root: "Default")
            XCTAssertTrue(app.staticTexts["The profile in use can\u{2019}t be deleted."].waitForExistence(timeout: 10))
            XCTAssertTrue(app.buttons["Choose for next start"].exists)
        }
    }

    @MainActor
    func testTheDialogOfAnotherProfile() {
        capture("dialog-other", "profiles", Self.several) { app in
            self.open(app, root: "Work")
            XCTAssertTrue(app.buttons["Delete profile\u{2026}"].waitForExistence(timeout: 10))
        }
    }

    @MainActor
    func testTheNameSheetWithATakenName() {
        capture("name-sheet-refusal", "profiles", Self.several) { app in
            XCTAssertTrue(app.buttons["profiles-new"].waitForExistence(timeout: 20))
            app.buttons["profiles-new"].tap()
            let field = app.textFields["profile-name"]
            XCTAssertTrue(field.waitForExistence(timeout: 10))
            XCTAssertTrue(app.keyboards.firstMatch.waitForExistence(timeout: 5))
            field.typeText("Work")
            XCTAssertFalse(app.buttons["profile-create"].isEnabled)
        }
    }

    @MainActor
    func testTheCardAfterAnIconOfAnotherProfile() {
        capture("icon-card", "profiles-icon", Self.several) { app in
            XCTAssertTrue(app.buttons["profile-icon-choose"].waitForExistence(timeout: 20))
        }
    }

    @MainActor
    func testTheCardOfAnIconWhoseProfileIsChosenAlready() {
        // The profile of the icon is the last of the list: Work.
        capture("icon-card-chosen", "profiles-icon", Self.several + ["-machineNext", "Work"]) { app in
            // The card's text is exactly this sentence, after the title that names the app and its profile.
            let card = app.descendants(matching: .any).matching(
                NSPredicate(format: "label BEGINSWITH %@ AND label ENDSWITH %@",
                            "\u{201C}Maps\u{201D} is in \u{201C}Work\u{201D}",
                            ", Already chosen for the next start. Close and reopen Andarium.")).firstMatch
            XCTAssertTrue(card.waitForExistence(timeout: 20), "no card that names the app and its chosen profile")
            XCTAssertFalse(card.label.contains("Choose"), card.label)
            XCTAssertFalse(app.buttons["profile-icon-choose"].exists)
            XCTAssertFalse(app.buttons["Choose \u{201C}Work\u{201D}"].exists)
            // The note under the Profiles row still says its own sentence, once.
            XCTAssertEqual(app.staticTexts.matching(
                NSPredicate(format: "label == %@", "Close and reopen Andarium to start \u{201C}Work\u{201D}.")).count, 1)
        }
    }

    @MainActor
    func testTheQuestionBeforeASnapshotOfAnotherProfileIsDeleted() {
        capture("question-other-snapshot", "profiles-deleting", Self.several) { app in
            XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 20))
            let row = app.buttons.matching(identifier: "profiles-other-snapshot").firstMatch
            for _ in 0..<4 where !row.isHittable { app.swipeUp() }
            XCTAssertTrue(row.waitForExistence(timeout: 10))
            row.tap()
            XCTAssertTrue(app.buttons["Delete\u{2026}"].waitForExistence(timeout: 10))
            app.buttons["Delete\u{2026}"].tap()
            let alert = app.alerts.firstMatch
            XCTAssertTrue(alert.waitForExistence(timeout: 10))
            // It names the snapshot and the profile it is in: the first of the others, Games.
            XCTAssertTrue(alert.label.hasPrefix("Delete \u{201C}"), alert.label)
            XCTAssertTrue(alert.label.hasSuffix(" from \u{201C}Games\u{201D}?"), alert.label)
        }
    }

    @MainActor
    func testASnapshotOfAnotherProfileWhileItIsDeleted() {
        capture("sheet-deleting-snapshot", "profiles-deleting", Self.several) { app in
            XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 20))
            let row = app.buttons.matching(identifier: "profiles-other-snapshot").firstMatch
            for _ in 0..<4 where !row.isHittable { app.swipeUp() }
            XCTAssertTrue(row.waitForExistence(timeout: 10))
            row.tap()
            XCTAssertTrue(app.buttons["Delete\u{2026}"].waitForExistence(timeout: 10))
            app.buttons["Delete\u{2026}"].tap()
            let alert = app.alerts.firstMatch
            XCTAssertTrue(alert.waitForExistence(timeout: 10))
            alert.buttons["Delete"].tap()
            XCTAssertTrue(alert.waitForNonExistence(timeout: 10))
            XCTAssertTrue(
                app.descendants(matching: .any).matching(NSPredicate(format: "value == %@", "Deleting")).firstMatch
                    .waitForExistence(timeout: 10))
        }
    }

    @MainActor
    func testTheCapsuleOfTheFirstLaunchScreen() {
        capture("welcome-capsule", "welcome", ["-machines", "Work", "-machineInUse", "Default"]) { app in
            XCTAssertTrue(app.buttons["welcome-profile"].waitForExistence(timeout: 20))
        }
    }

    /// Launches `screen` in each appearance, lets `reach` bring up what the
    /// picture is of, and attaches it once the presentation has settled.
    @MainActor
    private func capture(
        _ name: String, _ screen: String, _ arguments: [String], reach: @MainActor (XCUIApplication) -> Void
    ) {
        for scheme in ["light", "dark"] {
            let app = XCUIApplication()
            app.launchArguments = previewTestLanguage + ["-screen", screen, "-colorScheme", scheme] + arguments
            app.launch()
            XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20))
            reach(app)
            _ = app.wait(for: .notRunning, timeout: 1.5)
            let attachment = XCTAttachment(screenshot: XCUIScreen.main.screenshot())
            attachment.name = "\(name)-\(scheme)"
            attachment.lifetime = .keepAlways
            add(attachment)
            app.terminate()
        }
    }

    private func element(_ app: XCUIApplication, _ identifier: String) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    /// The root of the profile `name` in the sheet.
    private func root(_ app: XCUIApplication, _ name: String) -> XCUIElement {
        app.descendants(matching: .any).matching(identifier: "profiles-root")
            .matching(NSPredicate(format: "label == %@ OR label BEGINSWITH %@", name, name + ",")).firstMatch
    }

    @MainActor
    private func open(_ app: XCUIApplication, root name: String) {
        XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 20), "no Profiles sheet")
        let row = root(app, name)
        _ = row.waitForExistence(timeout: 5)
        // The list makes a tree further down only when it is scrolled to.
        for _ in 0..<4 where !row.isHittable { app.swipeUp() }
        XCTAssertTrue(row.waitForExistence(timeout: 5), "no root for \(name)")
        row.tap()
    }
}

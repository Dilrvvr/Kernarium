// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The profiles of Home (the Profiles row and its sheet) and of the
/// first-launch screen (a capsule that opens the same sheet) in the Simulator
/// preview: the row says which profile is in use and which is chosen for the
/// next start, choosing another asks to close and reopen Andarium (and the
/// choice can be taken back), a profile that is in use or chosen cannot be
/// deleted and its dialog says why, and a new profile is named in a sheet of
/// its own. `-machines`, `-machineInUse` and `-machineNext` state what the
/// preview has.
final class VirtualMachinesUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(inUse: String = "Default", next: String? = nil, machines: String = "Work,Games") -> XCUIApplication {
        let app = XCUIApplication()
        var arguments = previewTestLanguage + ["-screen", "home", "-machines", machines, "-machineInUse", inUse]
        if let next { arguments += ["-machineNext", next] }
        app.launchArguments = arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "Home did not open")
        XCTAssertTrue(app.buttons["home-profiles-manage"].waitForExistence(timeout: 20), "no Profiles row")
        return app
    }

    private func element(_ app: XCUIApplication, _ identifier: String) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    private func starting(_ query: XCUIElementQuery, _ words: String) -> XCUIElement {
        query.matching(NSPredicate(format: "label BEGINSWITH %@", words)).firstMatch
    }

    /// The row's words, as VoiceOver reads them.
    private func row(_ app: XCUIApplication) -> XCUIElement {
        starting(app.descendants(matching: .any), "Profiles, ")
    }

    @MainActor
    private func openSheet(_ app: XCUIApplication) {
        app.buttons["home-profiles-manage"].tap()
        XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 10), "the Profiles sheet did not open")
    }

    /// The root of the profile `name`: its actions open from it where it has any, and it is then a button.
    private func root(_ app: XCUIApplication, _ name: String) -> XCUIElement {
        app.descendants(matching: .any).matching(identifier: "profiles-root")
            .matching(NSPredicate(format: "label == %@ OR label BEGINSWITH %@", name, name + ",")).firstMatch
    }

    private func profilesList(_ app: XCUIApplication) -> XCUIElement {
        app.collectionViews.containing(.any, identifier: "profiles-root").firstMatch
    }

    @MainActor
    private func open(_ app: XCUIApplication, root name: String) {
        let row = root(app, name)
        _ = row.waitForExistence(timeout: 5)
        // The list makes a tree further down only when it is scrolled to. It is swiped by its own frame: the
        // window's middle is beside the sheet on a folding iPhone's inner display in a book.
        for _ in 0..<4 where !row.isHittable { profilesList(app).swipeUp() }
        XCTAssertTrue(row.waitForExistence(timeout: 5), "no root for \(name)")
        row.tap()
    }

    @MainActor
    private func closeDialog(_ app: XCUIApplication) {
        let cancel = app.buttons["Cancel"].firstMatch
        if cancel.exists {
            cancel.tap()
        } else {
            // A dialog shown as a popover has no Cancel: a tap outside closes it.
            app.coordinate(withNormalizedOffset: CGVector(dx: 0.05, dy: 0.95)).tap()
        }
    }

    @MainActor
    func testTheRowNamesTheOneInUseAndHasNoChoicePending() {
        let app = launch()
        XCTAssertTrue(row(app).waitForExistence(timeout: 10))
        XCTAssertTrue(row(app).label.hasPrefix("Profiles, Default\u{00A0}\u{00B7} "), row(app).label)
        XCTAssertFalse(row(app).label.contains("Next start"), "a next start is shown where none differs")
        XCTAssertFalse(app.buttons["home-snapshots-manage"].exists, "Snapshots has a row of its own")
        XCTAssertTrue(
            app.staticTexts["Each profile has its own apps, accounts and files."].exists,
            "the section does not say what a profile has of its own")
    }

    @MainActor
    func testChoosingAnotherAsksToReopenNamingBothAndTheRowShowsTheChoice() {
        let app = launch()
        openSheet(app)
        open(app, root: "Work")
        app.buttons["Choose for next start"].tap()
        let alert = app.alerts["Close and reopen Andarium"]
        XCTAssertTrue(alert.waitForExistence(timeout: 5), "choosing another says nothing")
        XCTAssertTrue(alert.staticTexts.containing(NSPredicate(format: "label CONTAINS 'Work' AND label CONTAINS 'Default'")).firstMatch.exists, alert.debugDescription)
        // Nothing ends the application: only OK is offered.
        XCTAssertEqual(alert.buttons.count, 1)
        alert.buttons["OK"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 5))
        XCTAssertEqual(app.state, .runningForeground)
        XCTAssertTrue(root(app, "Work").label.contains("Chosen for next start"), root(app, "Work").label)
        // On a folding iPhone's cover the sheet's bar scrolls away with the list; it is back at the top.
        let done = app.buttons["profiles-done"]
        for _ in 0..<8 where !done.exists { profilesList(app).swipeDown() }
        done.tap()
        XCTAssertTrue(row(app).waitForExistence(timeout: 5))
        XCTAssertTrue(row(app).label.contains("Next start: Work"), row(app).label)
        XCTAssertTrue(app.staticTexts["Close and reopen Andarium to start “Work”."].exists)
    }

    @MainActor
    func testTheRootInUseTakesAPendingChoiceBackWithoutADialog() {
        let app = launch(next: "Work")
        XCTAssertTrue(row(app).label.contains("Next start: Work"), row(app).label)
        openSheet(app)
        open(app, root: "Default")
        app.buttons["Choose for next start"].tap()
        XCTAssertFalse(app.alerts.firstMatch.waitForExistence(timeout: 2), "taking the choice back asked something")
        app.buttons["profiles-done"].tap()
        XCTAssertTrue(row(app).waitForExistence(timeout: 5))
        XCTAssertFalse(row(app).label.contains("Next start"), row(app).label)
    }

    @MainActor
    func testARootsDialogSaysWhyItsProfileCannotBeDeleted() {
        let app = launch(inUse: "Work", next: "Games", machines: "Work,Games,Music")
        openSheet(app)
        // The profile in use says only "In use"; the one chosen has a line of its own, below.
        let reason = "Can\u{2019}t be deleted while chosen. Choose another profile first."
        XCTAssertTrue(root(app, "Work").waitForExistence(timeout: 5))
        XCTAssertFalse(root(app, "Work").label.contains(reason), root(app, "Work").label)
        // The one in use can take the choice back, and its dialog says why it is not deleted.
        open(app, root: "Work")
        XCTAssertTrue(app.staticTexts["The profile in use can\u{2019}t be deleted."].waitForExistence(timeout: 5))
        XCTAssertFalse(app.buttons["Delete profile\u{2026}"].exists)
        XCTAssertTrue(app.buttons["Choose for next start"].exists)
        closeDialog(app)
        // The one chosen offers nothing: its root is no button and opens no dialog.
        let games = root(app, "Games")
        _ = games.waitForExistence(timeout: 5)
        for _ in 0..<4 where !games.isHittable { profilesList(app).swipeUp() }
        XCTAssertTrue(games.waitForExistence(timeout: 5), "no root for Games")
        XCTAssertFalse(games.elementType == .button, "the root of the profile chosen is a button")
        games.tap()
        XCTAssertFalse(app.buttons["Cancel"].waitForExistence(timeout: 1.5), "a root that offers nothing opened a dialog")
        // Its line says why, and what comes first.
        XCTAssertTrue(games.label.contains(reason), games.label)
        open(app, root: "Music")
        XCTAssertTrue(app.buttons["Delete profile\u{2026}"].waitForExistence(timeout: 5))
        XCTAssertTrue(app.buttons["Choose for next start"].exists)
    }

    @MainActor
    func testADeleteAsksAndSaysItsSnapshotsGoToo() {
        let app = launch(machines: "Work")
        openSheet(app)
        open(app, root: "Work")
        app.buttons["Delete profile\u{2026}"].tap()
        let alert = app.alerts.firstMatch
        XCTAssertTrue(alert.waitForExistence(timeout: 5))
        XCTAssertTrue(alert.label.contains("Work"), alert.label)
        XCTAssertTrue(alert.staticTexts["All its data and its snapshots are deleted. This can\u{2019}t be undone."].exists)
        alert.buttons["Cancel"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 5))
        XCTAssertTrue(root(app, "Work").exists, "the profile is deleted after Cancel")
        // Confirmed, its tree goes.
        open(app, root: "Work")
        app.buttons["Delete profile\u{2026}"].tap()
        XCTAssertTrue(alert.waitForExistence(timeout: 5))
        alert.buttons["Delete"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 5))
        XCTAssertTrue(root(app, "Work").waitForNonExistence(timeout: 10), "the deleted profile is still shown")
    }

    @MainActor
    private func openNameSheet(_ app: XCUIApplication) -> XCUIElement {
        app.buttons["profiles-new"].tap()
        let field = app.textFields["profile-name"]
        XCTAssertTrue(field.waitForExistence(timeout: 5), "no name sheet")
        return field
    }

    @MainActor
    func testANewProfileIsNamedInASheetAndIsChosenForTheNextStart() {
        let app = launch()
        openSheet(app)
        let field = openNameSheet(app)
        let create = app.buttons["profile-create"]
        XCTAssertFalse(create.isEnabled, "Create is on for an empty name")
        XCTAssertTrue(app.keyboards.firstMatch.waitForExistence(timeout: 5), "no keyboard rose")
        field.typeText("Music")
        XCTAssertTrue(create.isEnabled)
        create.tap()
        XCTAssertTrue(field.waitForNonExistence(timeout: 5))
        let alert = app.alerts["Close and reopen Andarium"]
        XCTAssertTrue(alert.waitForExistence(timeout: 5), "the new profile is not said to be chosen")
        alert.buttons["OK"].tap()
        XCTAssertTrue(root(app, "Music").waitForExistence(timeout: 5))
        XCTAssertTrue(root(app, "Music").label.contains("Chosen for next start"), root(app, "Music").label)
    }

    @MainActor
    func testTheNameSheetSaysWhyANameCannotBeUsedAsItIsTyped() {
        let app = launch()
        openSheet(app)
        var field = openNameSheet(app)
        let create = app.buttons["profile-create"]
        let limit = app.staticTexts["A name can have up to 24 characters."]
        XCTAssertTrue(limit.exists, app.debugDescription)
        field.typeText("abcdefghijklmnopqrstuvwx")
        XCTAssertTrue(create.isEnabled, "24 characters are refused")
        field.typeText("yz")
        XCTAssertFalse(create.isEnabled, "26 characters are accepted")
        XCTAssertEqual(field.value as? String, "abcdefghijklmnopqrstuvwxyz", "the field shows something else than was typed")
        app.buttons["Cancel"].firstMatch.tap()
        XCTAssertTrue(field.waitForNonExistence(timeout: 5))

        field = openNameSheet(app)
        XCTAssertEqual(field.value as? String, "Name", "a cancelled name came back")
        field.typeText("work")
        XCTAssertFalse(create.isEnabled, "a taken name is accepted")
        XCTAssertTrue(
            starting(app.descendants(matching: .any), "A profile with that name already exists.").exists,
            app.debugDescription)
    }

    @MainActor
    func testStartIsInViewTogetherWithTheRowWithoutScrolling() {
        let app = launch(inUse: Self.longName, next: Self.otherLongName, machines: "\(Self.longName),\(Self.otherLongName)")
        let start = app.buttons["home-start"]
        XCTAssertTrue(start.waitForExistence(timeout: 10))
        let window = app.windows.firstMatch.frame
        for element in [row(app), app.buttons["home-profiles-manage"]] {
            XCTAssertTrue(element.isHittable, "\(element.label) is not in view")
            XCTAssertTrue(window.contains(element.frame), "\(element.label) \(element.frame) is outside \(window)")
        }
        XCTAssertTrue(window.contains(start.frame), "Start \(start.frame) is outside \(window)")
        XCTAssertLessThan(row(app).frame.maxY, start.frame.minY, "the row runs under Start")
        // `isHittable` does not say whether Start is in view: on a small phone with iOS 27.2 a row lies behind Start,
        // and XCUITest answers with that row, which VoiceOver reads after Start. A finger there starts Android.
        start.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5)).tap()
        XCTAssertTrue(start.waitForNonExistence(timeout: 20), "a finger on Start does not reach it")
    }

    // MARK: The first-launch screen

    /// Two names of the greatest length: the name in use over two lines, and "Next start: ..." beneath.
    private static let longName = "Weekend games and tests!"
    private static let otherLongName = "Another long name here!"

    private static let languages: [[String]] = [
        ["en", "en_US"], ["zh-Hans", "zh_CN"], ["zh-Hant", "zh_TW"], ["ja", "ja_JP"], ["es", "es_ES"], ["ar", "ar_AE"],
        ["pt-BR", "pt_BR"],
        ["ru", "ru_RU"],
        ["tr", "tr_TR"],
        ["uk", "uk_UA"],
        ["de", "de_DE"],
        ["fr", "fr_FR"],
        ["vi", "vi_VN"],
        ["pl", "pl_PL"],
        ["ko", "ko_KR"],
    ]

    @MainActor
    private func launchWelcome(
        language: [String] = ["en", "en_US"], machines: String? = nil, inUse: String? = nil, next: String? = nil
    ) -> XCUIApplication {
        let app = XCUIApplication()
        var arguments = ["-AppleLanguages", "(\(language[0]))", "-AppleLocale", language[1], "-screen", "welcome"]
        if let machines { arguments += ["-machines", machines] }
        if let inUse { arguments += ["-machineInUse", inUse] }
        if let next { arguments += ["-machineNext", next] }
        app.launchArguments = arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "the welcome screen did not open")
        return app
    }

    private func overlap(_ a: CGRect, _ b: CGRect) -> Bool {
        let both = a.intersection(b)
        return !both.isNull && both.width > 1 && both.height > 1
    }

    /// The first-launch screen is the way back from a profile with no virtual machine yet. With a long
    /// name in use and another chosen, on the smallest iPhone too (the gate runs this on the iPhone SE,
    /// 3rd generation), the capsule is within the screen's width and no two texts of the screen overlap,
    /// in each language; tapping it opens the Profiles sheet.
    @MainActor
    func testTheWelcomeScreensCapsuleHoldsALongNameAndOpensTheSheet() {
        for language in Self.languages {
            let app = launchWelcome(
                language: language, machines: "\(Self.longName),\(Self.otherLongName),Work",
                inUse: Self.longName, next: Self.otherLongName)
            let capsule = app.buttons["welcome-profile"]
            XCTAssertTrue(capsule.waitForExistence(timeout: 20), "\(language[0]): no capsule")
            let window = app.windows.firstMatch.frame
            XCTAssertGreaterThanOrEqual(capsule.frame.minX, window.minX, "\(language[0])")
            XCTAssertLessThanOrEqual(capsule.frame.maxX, window.maxX, "\(language[0])")
            let texts = app.staticTexts.allElementsBoundByIndex.filter { $0.frame.width > 1 && $0.frame.height > 1 }
            XCTAssertGreaterThan(texts.count, 2, "\(language[0]): the screen is missing its texts")
            for (index, first) in texts.enumerated() {
                for second in texts[(index + 1)...] {
                    // The capsule holds the name it draws.
                    if capsule.frame.contains(first.frame), capsule.frame.contains(second.frame) { continue }
                    XCTAssertFalse(
                        overlap(first.frame, second.frame),
                        "\(language[0]): \(first.label) \(first.frame) overlaps \(second.label) \(second.frame)")
                }
            }
            capsule.tap()
            XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 10), "\(language[0]): no sheet")
            app.terminate()
        }
    }

    /// Without profiles (a harness's launch) the column fits and keeps its place: everything on the
    /// screen, in order, and no capsule.
    @MainActor
    func testTheWelcomeScreenWithoutProfilesFitsAndKeepsItsPlace() {
        let app = launchWelcome()
        let setUp = app.buttons["Set up virtual machine"]
        XCTAssertTrue(setUp.waitForExistence(timeout: 20))
        XCTAssertFalse(app.buttons["welcome-profile"].exists)
        let window = app.windows.firstMatch.frame
        let title = app.staticTexts["No virtual machine yet"]
        let free = app.staticTexts.containing(NSPredicate(format: "label CONTAINS 'free on this'")).firstMatch
        for item in [title, setUp, free] {
            XCTAssertTrue(item.isHittable, "\(item.label) is not in view")
            XCTAssertTrue(window.contains(item.frame), "\(item.label) \(item.frame) is outside \(window)")
        }
        XCTAssertLessThan(title.frame.maxY, setUp.frame.minY)
        XCTAssertLessThan(setUp.frame.maxY, free.frame.minY)
    }

    /// The row, the capsule and the sheet pass Apple's audit for element descriptions and traits, with
    /// a choice pending (the screens the audit of `AccessibilityUITests` lists carry none of them).
    @MainActor
    func testTheProfileScreensPassTheDescriptionAndTraitAudit() throws {
        for (screen, opener) in [("home", "home-profiles-manage"), ("welcome", "welcome-profile")] {
            let app = XCUIApplication()
            app.launchArguments = previewTestLanguage + [
                "-screen", screen, "-machines", "Work,Games", "-machineInUse", "Work", "-machineNext", "Games",
            ]
            app.launch()
            XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20))
            XCTAssertTrue(app.buttons[opener].waitForExistence(timeout: 20), "\(screen): no \(opener)")
            try audit(app, screen)
            app.buttons[opener].tap()
            XCTAssertTrue(app.buttons["profiles-done"].waitForExistence(timeout: 10))
            try audit(app, "\(screen), sheet")
            app.terminate()
        }
    }

    @MainActor
    private func audit(_ app: XCUIApplication, _ screen: String) throws {
        try app.performAccessibilityAudit(for: [.sufficientElementDescription, .trait]) { issue in
            let element = issue.element.map { "\($0.label) (\($0.identifier))" } ?? "no element"
            XCTFail("\(screen): \(issue.compactDescription): \(element)")
            return true
        }
    }
}

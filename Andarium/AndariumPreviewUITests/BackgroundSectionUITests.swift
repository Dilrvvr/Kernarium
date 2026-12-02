// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Home's Background section in the Simulator preview: one row, "When you
/// leave", whose menu offers the choices that work on the device and the image
/// (Pause Android, Keep media playing on an image that passes Android's media
/// through, Picture in Picture on an iPhone or an iPad) with the choice in
/// force under the title and its note under the panel; and, in the session's
/// Settings, the same row and notes (the choice can change while Android runs).
final class BackgroundSectionUITests: XCTestCase {
    private static let identifier = "home-background-menu"
    private static let pauseNote = "Android pauses while you are away."
    private static let mediaNote = "Music and podcasts keep playing after you leave. Other apps pause."
    private static let pictureNote = "Android keeps running in a small window. Close it to pause Android."

    override func setUp() {
        continueAfterFailure = false
    }

    /// The two modes that keep Android running are offered unless the launch
    /// turns them off (`-backgroundModes off`, as the application's
    /// `ANDARIUM_BACKGROUND_MODES=off`): the rows of the section run with them.
    @MainActor
    private func launch(_ screen: String, modes: Bool = true) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + (modes ? [] : ["-backgroundModes", "off"])
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    private func row(_ app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any)[Self.identifier]
    }

    private func settingsRow(_ app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any)["settings-background-menu"]
    }

    private func text(_ label: String, in app: XCUIApplication) -> XCUIElement {
        app.staticTexts.matching(NSPredicate(format: "label == %@", label)).firstMatch
    }

    /// Scrolls Home until `element` can be tapped, clear of the Start bar.
    @MainActor
    private func reveal(_ element: XCUIElement, in app: XCUIApplication) {
        let start = app.buttons.matching(NSPredicate(format: "label BEGINSWITH %@", "Start")).firstMatch
        var swipes = 0
        func clear() -> Bool {
            element.exists && element.isHittable && (!start.exists || element.frame.maxY <= start.frame.minY)
        }
        while !clear(), swipes < 12 {
            _ = element.waitForExistence(timeout: swipes == 0 ? 10 : 1)
            if clear() { break }
            app.swipeUp()
            swipes += 1
        }
        XCTAssertTrue(clear(), "\(element) is not on screen, clear of Start")
    }

    private func value(_ element: XCUIElement) -> String { (element.value as? String) ?? "none" }

    /// A choice of the open menu, whatever element type UIKit gives it.
    private func choice(_ title: String, in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any).matching(NSPredicate(format: "label BEGINSWITH %@", title)).firstMatch
    }

    @MainActor
    func testTheRowShowsTheDefaultChoiceAndItsNote() {
        let app = launch("home-background")
        let row = row(app)
        reveal(row, in: app)
        XCTAssertEqual(row.label, "When you leave")
        XCTAssertEqual(value(row), "Keep media playing")
        XCTAssertTrue(text(Self.mediaNote, in: app).waitForExistence(timeout: 5), "the note for Keep media playing")
        XCTAssertFalse(text(Self.pauseNote, in: app).exists)
    }

    @MainActor
    func testTheMenuOffersWhatWorksAndAChoiceChangesTheRowAndItsNote() {
        let app = launch("home-background")
        let row = row(app)
        reveal(row, in: app)
        row.tap()
        let pause = choice("Pause Android", in: app)
        XCTAssertTrue(pause.waitForExistence(timeout: 10), "the menu did not open")
        // All three choices, on a device that supports them and an image that has the reader.
        XCTAssertTrue(choice("Keep media playing", in: app).exists)
        XCTAssertTrue(choice("Picture in Picture", in: app).exists)
        pause.tap()
        let paused = row.waitForExistence(timeout: 10) && waitForValue("Pause Android", of: row)
        XCTAssertTrue(paused, "the row says \(value(row))")
        XCTAssertTrue(text(Self.pauseNote, in: app).waitForExistence(timeout: 5), "the note for Pause Android")
        row.tap()
        let media = choice("Keep media playing", in: app)
        XCTAssertTrue(media.waitForExistence(timeout: 10))
        media.tap()
        XCTAssertTrue(waitForValue("Keep media playing", of: row), "the row says \(value(row))")
        XCTAssertTrue(text(Self.mediaNote, in: app).waitForExistence(timeout: 5))
        row.tap()
        let picture = choice("Picture in Picture", in: app)
        XCTAssertTrue(picture.waitForExistence(timeout: 10))
        picture.tap()
        XCTAssertTrue(waitForValue("Picture in Picture", of: row), "the row says \(value(row))")
        XCTAssertTrue(text(Self.pictureNote, in: app).waitForExistence(timeout: 5), "the note for Picture in Picture")
    }

    @MainActor
    func testTheChoiceOfPictureInPictureShowsItsNote() {
        let app = launch("home-background-picture")
        let row = row(app)
        reveal(row, in: app)
        XCTAssertEqual(value(row), "Picture in Picture")
        XCTAssertTrue(text(Self.pictureNote, in: app).waitForExistence(timeout: 5))
    }

    /// The offer follows the system's answer: a Mac whose system says it cannot
    /// show a Picture in Picture window has the two choices there were. (The
    /// mock gives the answer; no Mac was asked.)
    @MainActor
    func testAMacThatCannotShowAWindowOffersPauseAndKeepMediaPlayingOnly() {
        let app = launch("home-background-mac")
        let row = row(app)
        reveal(row, in: app)
        row.tap()
        XCTAssertTrue(choice("Pause Android", in: app).waitForExistence(timeout: 10), "the menu did not open")
        XCTAssertTrue(choice("Keep media playing", in: app).exists)
        XCTAssertFalse(choice("Picture in Picture", in: app).exists)
    }

    /// A Mac whose system says it can show the window is offered it.
    @MainActor
    func testAMacThatCanShowAWindowOffersPictureInPicture() {
        let app = launch("home-background-mac-picture")
        let row = row(app)
        reveal(row, in: app)
        row.tap()
        XCTAssertTrue(choice("Pause Android", in: app).waitForExistence(timeout: 10), "the menu did not open")
        XCTAssertTrue(choice("Keep media playing", in: app).exists)
        XCTAssertTrue(choice("Picture in Picture", in: app).exists)
    }

    @MainActor
    func testTheChoiceInForceOfAGuestThatPausesIsPause() {
        let app = launch("home-background-pause")
        let row = row(app)
        reveal(row, in: app)
        XCTAssertEqual(value(row), "Pause Android")
        XCTAssertTrue(text(Self.pauseNote, in: app).waitForExistence(timeout: 5))
    }

    /// An image without the media reader has no Keep media playing, and a
    /// guest that chose it is in force as Pause; the other choice needs no
    /// image.
    @MainActor
    func testAnImageThatCannotPassMediaThroughOffersNoMediaChoice() {
        let app = launch("home-background-no-bridge")
        let row = row(app)
        reveal(row, in: app)
        XCTAssertEqual(value(row), "Pause Android")
        XCTAssertTrue(text(Self.pauseNote, in: app).waitForExistence(timeout: 5))
        row.tap()
        XCTAssertTrue(choice("Pause Android", in: app).waitForExistence(timeout: 10), "the menu did not open")
        XCTAssertFalse(choice("Keep media playing", in: app).exists)
        XCTAssertTrue(choice("Picture in Picture", in: app).exists)
    }

    // MARK: The session's Settings

    /// The row is not the first thing in Settings: it has a Background section
    /// of its own, titled as Home's is, below the others, with the choice's note
    /// under it.
    @MainActor
    func testSettingsHasABackgroundSectionOfItsOwnBelowTheOthers() {
        let app = launch("settings-background-media")
        let row = settingsRow(app)
        XCTAssertTrue(row.waitForExistence(timeout: 20), "no Background row in Settings")
        let title = app.staticTexts.matching(NSPredicate(format: "label ==[c] %@", "Background")).firstMatch
        XCTAssertTrue(title.waitForExistence(timeout: 5), "the section has no title")
        XCTAssertLessThanOrEqual(title.frame.maxY, row.frame.minY, "the title is under the row")
        // Android's Accessibility, the last of the others, is above it.
        let above = app.staticTexts.matching(NSPredicate(format: "label ==[c] %@", "Accessibility")).firstMatch
        XCTAssertTrue(above.waitForExistence(timeout: 5), "no section above the Background section")
        XCTAssertLessThan(above.frame.maxY, title.frame.minY, "Accessibility is not above the Background section")
        // The note of the choice is the section's footer, under the row.
        let note = text(Self.mediaNote, in: app)
        var swipes = 0
        while !note.exists, swipes < 4 {
            app.swipeUp()
            swipes += 1
        }
        XCTAssertTrue(note.waitForExistence(timeout: 5), "the note for Keep media playing")
        XCTAssertLessThanOrEqual(row.frame.maxY, note.frame.minY, "the note is not under the row")
    }

    /// The row is Home's: the same title, the same three choices and notes.
    @MainActor
    func testSettingsHasHomesRowWithTheSameChoicesAndNotes() {
        let app = launch("settings-background-media")
        let row = settingsRow(app)
        XCTAssertTrue(row.waitForExistence(timeout: 20), "no Background row in Settings")
        XCTAssertEqual(row.label, "When you leave")
        XCTAssertEqual(value(row), "Keep media playing")
        XCTAssertTrue(text(Self.mediaNote, in: app).waitForExistence(timeout: 5), "the note for Keep media playing")
        row.tap()
        XCTAssertTrue(choice("Pause Android", in: app).waitForExistence(timeout: 10), "the menu did not open")
        XCTAssertTrue(choice("Keep media playing", in: app).exists)
        XCTAssertTrue(choice("Picture in Picture", in: app).exists)
        choice("Picture in Picture", in: app).tap()
        XCTAssertTrue(waitForValue("Picture in Picture", of: row), "the row says \(value(row))")
        XCTAssertTrue(text(Self.pictureNote, in: app).waitForExistence(timeout: 5), "the note for Picture in Picture")
    }

    @MainActor
    func testSettingsShowsTheChoiceOfAGuestThatPauses() {
        let app = launch("settings-background-pause")
        let row = settingsRow(app)
        XCTAssertTrue(row.waitForExistence(timeout: 20))
        XCTAssertEqual(value(row), "Pause Android")
        XCTAssertTrue(text(Self.pauseNote, in: app).waitForExistence(timeout: 5), "the note for Pause Android")
    }

    @MainActor
    func testSettingsShowsThePictureInPictureChoice() {
        let app = launch("settings-background-picture")
        let row = settingsRow(app)
        XCTAssertTrue(row.waitForExistence(timeout: 20))
        XCTAssertEqual(value(row), "Picture in Picture")
        XCTAssertTrue(text(Self.pictureNote, in: app).waitForExistence(timeout: 5), "the note for Picture in Picture")
    }

    // MARK: The launch can turn the modes off

    /// With the modes off Home has no Background section, whatever the image,
    /// the device and the guest's stored choice would have made of it, and
    /// nothing on it names the modes.
    @MainActor
    func testWithTheModesOffHomeHasNoBackgroundSection() {
        for screen in ["home-background", "home-background-picture", "home-background-mac-picture"] {
            let app = launch(screen, modes: false)
            let start = app.buttons.matching(NSPredicate(format: "label BEGINSWITH %@", "Start")).firstMatch
            XCTAssertTrue(start.waitForExistence(timeout: 20), "\(screen): Home did not open")
            for _ in 0..<8 { app.swipeUp() }
            XCTAssertFalse(row(app).exists, "\(screen): the Background row is there")
            for label in ["When you leave", "Keep media playing", "Picture in Picture", "Pause Android"] {
                XCTAssertFalse(text(label, in: app).exists, "\(screen): \(label)")
            }
            for note in [Self.pauseNote, Self.mediaNote, Self.pictureNote] {
                XCTAssertFalse(text(note, in: app).exists, "\(screen): \(note)")
            }
            app.terminate()
        }
    }

    /// The session's Settings has no Background section either.
    @MainActor
    func testWithTheModesOffSettingsHasNoBackgroundSection() {
        let app = launch("settings-background-media", modes: false)
        XCTAssertTrue(app.navigationBars["Settings"].waitForExistence(timeout: 20), "Settings did not open")
        for _ in 0..<6 { app.swipeUp() }
        // Settings has drawn to its end: Android's Accessibility, the last of the others, is there.
        let above = app.staticTexts.matching(NSPredicate(format: "label ==[c] %@", "Accessibility")).firstMatch
        XCTAssertTrue(above.waitForExistence(timeout: 10), "Settings did not scroll to its last section")
        XCTAssertFalse(settingsRow(app).exists, "the Background row is in Settings")
        XCTAssertFalse(text("When you leave", in: app).exists)
        XCTAssertFalse(text(Self.mediaNote, in: app).exists)
    }

    private func waitForValue(_ expected: String, of element: XCUIElement, timeout: TimeInterval = 15) -> Bool {
        let deadline = Date().addingTimeInterval(timeout)
        while Date() < deadline {
            if value(element) == expected { return true }
            usleep(200_000)
        }
        return value(element) == expected
    }
}

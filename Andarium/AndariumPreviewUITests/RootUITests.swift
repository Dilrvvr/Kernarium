// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// The root switch in the Simulator preview: the Root section is on Home only
/// where the release carries root, the switch asks before it turns root on and
/// turns it off at once, and the line under it says a pause. `-screen` names
/// a screen of `AppEntry` (`RootPreview`).
final class RootUITests: XCTestCase {
    override func setUp() {
        continueAfterFailure = false
    }

    @MainActor
    private func launch(_ screen: String) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen]
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    private func rootSwitch(_ app: XCUIApplication) -> XCUIElement {
        app.switches["home-root-switch"].firstMatch
    }

    /// The row carries the switch's identifier; the control is the switch itself or its child.
    private func flip(_ toggle: XCUIElement) {
        let control = toggle.switches.firstMatch
        (control.exists ? control : toggle).tap()
    }

    @MainActor
    func testAReleaseWithoutRootHasNoRootSection() {
        let app = launch("home")
        XCTAssertTrue(app.staticTexts["Virtual machine"].waitForExistence(timeout: 20))
        XCTAssertFalse(rootSwitch(app).exists, "the Root row is on Home for a release that has no root")
        XCTAssertFalse(app.staticTexts["Root access"].exists)
    }

    @MainActor
    func testTheSectionSitsBetweenCapabilitiesAndBackupAndStartsOff() {
        let app = launch("home-root")
        let toggle = rootSwitch(app)
        XCTAssertTrue(toggle.waitForExistence(timeout: 20), "no Root row")
        XCTAssertEqual(toggle.value as? String, "0")
        // The whole sentence is past the 128 characters an identifier query may have.
        XCTAssertTrue(
            app.staticTexts.matching(NSPredicate(format: "label ENDSWITH %@", "not with Magisk\u{2019}s Uninstall.")).firstMatch.exists,
            "the note does not say to turn root off here")
        XCTAssertFalse(app.buttons["home-root-reinstall"].exists, "a guest that found nothing absent has the Magisk app row")
        XCTAssertFalse(app.staticTexts["Paused after a failed start"].exists)
        // Capabilities is above it and Backup below it, in the order VoiceOver reads.
        let capabilities = app.staticTexts["Capabilities"].firstMatch
        let root = app.staticTexts["Root"].firstMatch
        let backup = app.staticTexts["Backup"].firstMatch
        XCTAssertTrue(capabilities.exists && root.exists && backup.exists)
        XCTAssertLessThan(capabilities.frame.minY, root.frame.minY)
        XCTAssertLessThan(root.frame.minY, backup.frame.minY)
    }

    @MainActor
    func testTurningRootOnAsksFirstAndCancelLeavesItOff() {
        let app = launch("home-root")
        let toggle = rootSwitch(app)
        XCTAssertTrue(toggle.waitForExistence(timeout: 20))
        flip(toggle)
        XCTAssertTrue(app.alerts["Turn on root access?"].waitForExistence(timeout: 10), "no warning")
        XCTAssertTrue(app.alerts.staticTexts.containing(NSPredicate(format: "label CONTAINS 'You can turn root off whenever the virtual machine is stopped'")).firstMatch.exists)
        app.alerts.buttons["Cancel"].tap()
        XCTAssertTrue(app.alerts.firstMatch.waitForNonExistence(timeout: 5))
        XCTAssertEqual(toggle.value as? String, "0", "Cancel turned root on")
    }

    @MainActor
    func testTurnOnTurnsRootOnAndTheSwitchTurnsItOffAtOnce() {
        let app = launch("home-root")
        let toggle = rootSwitch(app)
        XCTAssertTrue(toggle.waitForExistence(timeout: 20))
        flip(toggle)
        XCTAssertTrue(app.alerts["Turn on root access?"].waitForExistence(timeout: 10))
        app.alerts.buttons["Turn On"].firstMatch.tap()
        XCTAssertTrue(app.alerts.firstMatch.waitForNonExistence(timeout: 5))
        XCTAssertEqual(toggle.value as? String, "1", "Turn On left root off")
        // Off applies at once, with nothing asked.
        flip(toggle)
        XCTAssertFalse(app.alerts.firstMatch.waitForExistence(timeout: 2), "turning root off asked something")
        XCTAssertEqual(toggle.value as? String, "0")
    }

    @MainActor
    func testARootStateOpensWithTheSwitchOn() {
        let app = launch("home-root-on")
        XCTAssertEqual(rootSwitch(app).waitForExistence(timeout: 20) ? rootSwitch(app).value as? String : nil, "1")
    }

    @MainActor
    func testTheWarningIsTheOneThePreviewAsksFor() {
        let app = launch("home-root-warning")
        XCTAssertTrue(app.alerts["Turn on root access?"].waitForExistence(timeout: 20))
        XCTAssertTrue(app.alerts.buttons["Turn On"].exists && app.alerts.buttons["Cancel"].exists)
    }

    @MainActor
    func testAPausedRootSaysSoUnderTheSwitchWhichStaysOn() {
        let app = launch("home-root-paused")
        let toggle = rootSwitch(app)
        XCTAssertTrue(toggle.waitForExistence(timeout: 20))
        XCTAssertEqual(toggle.value as? String, "1")
        XCTAssertTrue(app.staticTexts["Paused after a failed start"].exists)
    }

    @MainActor
    func testTheBootScreenOfAStartThatInstallsTheAppHasAFifthStep() {
        let app = launch("boot-root")
        let step = app.staticTexts["Magisk app"].firstMatch
        XCTAssertTrue(step.waitForExistence(timeout: 20), "no Magisk app step")
        XCTAssertTrue(app.staticTexts["Installs the official Magisk app"].exists)
        // The step comes after Startup, the last of the four.
        let startup = app.staticTexts["Startup"].firstMatch
        XCTAssertTrue(startup.exists)
        XCTAssertLessThan(startup.frame.minY, step.frame.minY)
    }

    @MainActor
    func testAStartWithoutRootKeepsTheFourSteps() {
        let app = launch("boot")
        XCTAssertTrue(app.staticTexts["Startup"].firstMatch.waitForExistence(timeout: 20))
        XCTAssertFalse(app.staticTexts["Magisk app"].exists, "a start without root has the Magisk app step")
    }

    @MainActor
    func testTheAlertSaysTheMagiskAppCouldNotBeInstalled() {
        let app = launch("home-root-app-alert")
        let alert = app.alerts["Magisk app not installed"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20), "no alert")
        XCTAssertTrue(alert.staticTexts.containing(NSPredicate(format: "label CONTAINS 'tries again at the next start'")).firstMatch.exists)
        alert.buttons["OK"].tap()
        XCTAssertTrue(app.alerts.firstMatch.waitForNonExistence(timeout: 5))
    }

    @MainActor
    func testThePausedCardOffersTryAgainAndTurnOffAndTryAgainStartsAndroid() {
        let app = launch("home-root-notice-paused")
        XCTAssertTrue(app.staticTexts["Root is paused"].firstMatch.waitForExistence(timeout: 20), "no paused card")
        XCTAssertTrue(app.buttons["Turn off root"].firstMatch.exists)
        app.buttons["Try with root again"].firstMatch.tap()
        // The pause ends and the start leaves Home for the boot screen, as Start does.
        XCTAssertTrue(app.staticTexts["Root is paused"].firstMatch.waitForNonExistence(timeout: 10), "the card stayed")
        XCTAssertTrue(app.staticTexts["Startup"].firstMatch.waitForExistence(timeout: 20), "Android did not start")
    }

    /// The card shows its text and both buttons as one block; the second
    /// button must still be a control of its own that an assistive technology
    /// can reach and activate, with its own name.
    @MainActor
    func testThePausedCardsSecondButtonIsAControlOfItsOwnWithItsOwnLabel() {
        let app = launch("home-root-notice-paused")
        XCTAssertTrue(app.staticTexts["Root is paused"].firstMatch.waitForExistence(timeout: 20), "no paused card")
        let tryAgain = app.buttons["Try with root again"].firstMatch
        let turnOff = app.buttons["Turn off root"].firstMatch
        XCTAssertTrue(tryAgain.exists, "no Try with root again button")
        XCTAssertTrue(turnOff.exists, "no Turn off root button")
        XCTAssertTrue(tryAgain.isHittable, "Try with root again cannot be reached")
        XCTAssertTrue(turnOff.isHittable, "Turn off root cannot be reached")
        XCTAssertEqual(turnOff.label, "Turn off root")
        XCTAssertNotEqual(tryAgain.label, turnOff.label, "the two buttons share one name")
        XCTAssertNotEqual(tryAgain.frame, turnOff.frame, "the two buttons are one control")
    }

    @MainActor
    func testTurnOffRootOnThePausedCardTurnsTheSwitchOff() {
        let app = launch("home-root-notice-paused")
        XCTAssertTrue(app.staticTexts["Root is paused"].firstMatch.waitForExistence(timeout: 20))
        app.buttons["Turn off root"].firstMatch.tap()
        XCTAssertTrue(app.staticTexts["Root is paused"].firstMatch.waitForNonExistence(timeout: 5))
        let toggle = rootSwitch(app)
        app.swipeUp()
        XCTAssertTrue(toggle.waitForExistence(timeout: 10))
        XCTAssertEqual(toggle.value as? String, "0")
    }

    @MainActor
    func testTheTurnedOffCardInformsAndCanBeDismissed() {
        let app = launch("home-root-notice-turned-off")
        let title = app.staticTexts["Root turned off"].firstMatch
        XCTAssertTrue(title.waitForExistence(timeout: 20), "no card")
        XCTAssertTrue(app.staticTexts.containing(NSPredicate(format: "label CONTAINS 'Turn it on again under Root'")).firstMatch.exists)
        app.buttons["Dismiss"].firstMatch.tap()
        XCTAssertTrue(title.waitForNonExistence(timeout: 5))
    }

    @MainActor
    func testAStoppedStartOffersAStartWithoutRootWhichStartsTheMachine() {
        let app = launch("home-root-notice-stopped")
        XCTAssertTrue(app.staticTexts["Start was stopped"].firstMatch.waitForExistence(timeout: 20), "no card")
        app.buttons["Start without root"].firstMatch.tap()
        // The start leaves Home, and a start without root has no Magisk app step.
        XCTAssertTrue(app.staticTexts["Start was stopped"].firstMatch.waitForNonExistence(timeout: 10), "the card stayed")
        XCTAssertFalse(app.staticTexts["Magisk app"].exists)
    }

    // MARK: Start in safe mode

    @MainActor
    func testAReleaseWithoutTheSafeStartOffersNoButtonForIt() {
        for screen in ["home-root-notice-stopped", "home-root-notice-paused"] {
            let app = launch(screen)
            XCTAssertTrue(app.buttons["Start without root"].firstMatch.waitForExistence(timeout: 20)
                || app.buttons["Try with root again"].firstMatch.waitForExistence(timeout: 20), "\(screen): no card")
            XCTAssertFalse(app.buttons["Start in safe mode"].exists, "\(screen) offers a start the release cannot make")
            app.terminate()
        }
    }

    @MainActor
    func testTheStoppedCardOffersTheSafeStartBesideStartWithoutRoot() {
        let app = launch("home-root-safe-stopped")
        XCTAssertTrue(app.staticTexts["Start was stopped"].firstMatch.waitForExistence(timeout: 20), "no card")
        let safe = app.buttons["Start in safe mode"].firstMatch
        let without = app.buttons["Start without root"].firstMatch
        XCTAssertTrue(safe.exists && safe.isHittable, "Start in safe mode cannot be reached")
        XCTAssertTrue(without.exists && without.isHittable, "Start without root cannot be reached")
        XCTAssertTrue(app.staticTexts.containing(NSPredicate(format: "label CONTAINS 'start in safe mode'")).firstMatch.exists,
                      "the card does not say when to pick which")
        XCTAssertTrue(app.buttons["Dismiss"].firstMatch.exists)
    }

    @MainActor
    func testThePausedCardsThreeButtonsAreControlsOfTheirOwn() {
        let app = launch("home-root-safe-paused")
        XCTAssertTrue(app.staticTexts["Root is paused"].firstMatch.waitForExistence(timeout: 20), "no paused card")
        let buttons = ["Start in safe mode", "Try with root again", "Turn off root"].map { app.buttons[$0].firstMatch }
        for button in buttons {
            XCTAssertTrue(button.exists && button.isHittable, "\(button.label) cannot be reached")
        }
        XCTAssertEqual(Set(buttons.map { $0.label }).count, 3, "two of the buttons share a name")
        XCTAssertEqual(Set(buttons.map { $0.frame.debugDescription }).count, 3, "two of the buttons are one control")
    }

    @MainActor
    func testTheSafeStartAsksFirstAndCancelChangesNothing() {
        let app = launch("home-root-safe-stopped")
        XCTAssertTrue(app.staticTexts["Start was stopped"].firstMatch.waitForExistence(timeout: 20))
        app.buttons["Start in safe mode"].firstMatch.tap()
        let alert = app.alerts["Start in safe mode?"]
        XCTAssertTrue(alert.waitForExistence(timeout: 10), "no alert")
        XCTAssertTrue(alert.buttons["Start"].exists)
        alert.buttons["Cancel"].tap()
        XCTAssertTrue(alert.waitForNonExistence(timeout: 5))
        XCTAssertTrue(app.staticTexts["Start was stopped"].firstMatch.exists, "Cancel changed the card")
        XCTAssertFalse(app.staticTexts["Startup"].exists, "Cancel started Android")
    }

    @MainActor
    func testTheAlertsStartBeginsAndroidAndAnswersTheStoppedCard() {
        let app = launch("home-root-safe-alert")
        let alert = app.alerts["Start in safe mode?"]
        XCTAssertTrue(alert.waitForExistence(timeout: 20), "no alert")
        XCTAssertTrue(alert.staticTexts.containing(NSPredicate(format: "label CONTAINS 'Zygisk'")).firstMatch.exists,
                      "the alert does not say what stays off")
        alert.buttons["Start"].tap()
        XCTAssertTrue(app.staticTexts["Start was stopped"].firstMatch.waitForNonExistence(timeout: 10), "the card stayed")
        XCTAssertTrue(app.staticTexts["Startup"].firstMatch.waitForExistence(timeout: 20), "Android did not start")
        // Android's safe mode does not open the Magisk app: the boot has four steps.
        XCTAssertFalse(app.staticTexts["Magisk app"].exists)
    }

    @MainActor
    func testTheUnfinishedUpdateCardOffersTheSafeStartBesideRestore() {
        let app = launch("home-root-safe-unfinished")
        XCTAssertTrue(app.staticTexts["System image update didn’t finish"].firstMatch.waitForExistence(timeout: 20))
        let safe = app.buttons["Start in safe mode"].firstMatch
        let restore = app.buttons["Restore"].firstMatch
        XCTAssertTrue(safe.exists && safe.isHittable, "no safe start on the update card")
        XCTAssertTrue(restore.exists && restore.isHittable, "Restore went")
        XCTAssertTrue(app.staticTexts["Start in safe mode tries it again with Magisk modules turned off."].firstMatch.exists)
    }

    @MainActor
    func testTheSafeStartIsOnTheStoppedCardAloneWhenBothAreUp() {
        let app = launch("home-root-safe-unfinished-stopped")
        XCTAssertTrue(app.staticTexts["Start was stopped"].firstMatch.waitForExistence(timeout: 20))
        XCTAssertEqual(app.buttons.matching(identifier: "root-notice-safe-start").count, 1)
        XCTAssertFalse(app.buttons["home-update-safe-start"].exists, "the update card offers it too")
        XCTAssertTrue(app.buttons["Restore"].firstMatch.exists)
    }

    @MainActor
    func testAnUnfinishedUpdateWithoutTheSupportKeepsTodaysCard() {
        let app = launch("home-update-failed")
        XCTAssertTrue(app.staticTexts["System image update didn’t finish"].firstMatch.waitForExistence(timeout: 20))
        XCTAssertFalse(app.buttons["Start in safe mode"].exists)
        XCTAssertTrue(app.buttons["Restore"].firstMatch.exists)
    }

    @MainActor
    func testTheRootedUpdateCardSitsUnderTheUpdateCardAndAsksForASnapshot() {
        let app = launch("home-root-update-notice")
        let update = app.staticTexts["System image updated"].firstMatch
        XCTAssertTrue(update.waitForExistence(timeout: 20), "no update card")
        let title = app.staticTexts["Root is on"].firstMatch
        XCTAssertTrue(title.exists, "no Root is on card")
        XCTAssertLessThan(update.frame.minY, title.frame.minY, "the card is not under the update card")
        let take = app.buttons["Take snapshot…"].firstMatch
        XCTAssertTrue(take.exists && take.isHittable, "Take snapshot… cannot be reached")
        take.tap()
        // The Snapshots sheet opens with its own Take prompt raised.
        let prompt = app.alerts["Take snapshot"]
        XCTAssertTrue(prompt.waitForExistence(timeout: 20), "the sheet did not raise the Take prompt")
        XCTAssertTrue(prompt.buttons["Cancel"].exists)
        prompt.buttons["Cancel"].tap()
        XCTAssertTrue(prompt.waitForNonExistence(timeout: 5))
        // Cancelling takes nothing: the card is still there once the sheet is closed.
        app.buttons["snapshots-done"].firstMatch.tap()
        XCTAssertTrue(app.staticTexts["Root is on"].firstMatch.waitForExistence(timeout: 10), "the card went without a snapshot")
    }

    @MainActor
    func testTakingTheSnapshotThePromptAsksForClosesTheCard() {
        let app = launch("home-root-update-notice")
        XCTAssertTrue(app.staticTexts["Root is on"].firstMatch.waitForExistence(timeout: 20))
        app.buttons["Take snapshot…"].firstMatch.tap()
        let prompt = app.alerts["Take snapshot"]
        XCTAssertTrue(prompt.waitForExistence(timeout: 20))
        prompt.buttons["Take"].tap()
        XCTAssertTrue(prompt.waitForNonExistence(timeout: 10))
        let done = app.buttons["snapshots-done"].firstMatch
        XCTAssertTrue(done.waitForExistence(timeout: 10))
        done.tap()
        XCTAssertTrue(app.staticTexts["Root is on"].firstMatch.waitForNonExistence(timeout: 10), "the card stayed after a snapshot")
        XCTAssertTrue(app.staticTexts["System image updated"].firstMatch.exists, "the update card went with it")
    }

    @MainActor
    func testTheRootedUpdateCardCanBeClosedAndTheUpdateCardStays() {
        let app = launch("home-root-update-notice")
        let title = app.staticTexts["Root is on"].firstMatch
        XCTAssertTrue(title.waitForExistence(timeout: 20))
        app.buttons["Dismiss"].firstMatch.tap()
        XCTAssertTrue(title.waitForNonExistence(timeout: 5), "the close button left the card")
        XCTAssertTrue(app.staticTexts["System image updated"].firstMatch.exists)
    }

    @MainActor
    func testAnUpdateOfAGuestWithoutRootHasNoRootCard() {
        let app = launch("home-update")
        XCTAssertTrue(app.staticTexts["System image updated"].firstMatch.waitForExistence(timeout: 20))
        XCTAssertFalse(app.staticTexts["Root is on"].exists)
        XCTAssertFalse(app.buttons["Take snapshot…"].exists)
    }

    @MainActor
    func testTheMagiskAppRowOffersReinstallAndReinstallStartsAndroid() {
        let app = launch("home-root-reinstall")
        let reinstall = app.buttons["home-root-reinstall"].firstMatch
        XCTAssertTrue(reinstall.waitForExistence(timeout: 20), "no Reinstall button")
        XCTAssertTrue(app.staticTexts["Not in Android"].exists)
        XCTAssertEqual(reinstall.label, "Reinstall Magisk app", "VoiceOver names the button for the app")
        XCTAssertTrue(reinstall.isHittable)
        // The row is under the switch.
        XCTAssertLessThan(rootSwitch(app).frame.minY, reinstall.frame.minY)
        reinstall.tap()
        XCTAssertTrue(app.staticTexts["Startup"].firstMatch.waitForExistence(timeout: 20), "Android did not start")
    }

    /// A row of the acknowledgements list, found by its name whatever the row
    /// puts together with it (the license beneath).
    private func acknowledgement(_ name: String, in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any).matching(NSPredicate(format: "label BEGINSWITH %@", name)).firstMatch
    }

    @MainActor
    func testTheAcknowledgementsListMagiskAndBusyBoxOnlyWhereTheReleaseCarriesRoot() {
        let with = launch("info-acknowledgements-root")
        XCTAssertTrue(acknowledgement("Linux", in: with).waitForExistence(timeout: 20), "the list did not open")
        XCTAssertTrue(acknowledgement("Magisk", in: with).exists, "no Magisk where the release carries root")
        XCTAssertTrue(acknowledgement("BusyBox", in: with).exists, "no BusyBox where the release carries root")
        with.terminate()
        let without = launch("info-acknowledgements")
        XCTAssertTrue(acknowledgement("Linux", in: without).waitForExistence(timeout: 20), "the list did not open")
        XCTAssertFalse(acknowledgement("Magisk", in: without).exists, "Magisk is listed for a release without root")
        XCTAssertFalse(acknowledgement("BusyBox", in: without).exists, "BusyBox is listed for a release without root")
    }
}

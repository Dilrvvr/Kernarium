// SPDX-License-Identifier: GPL-2.0-or-later
import XCTest

/// Settings > Developer > Port forwarding in the Simulator preview, where `ScriptedPortForwarding` plays the
/// runtime: the entry's states, the list, a forward's page, the add sheet and the empty page. The forwards are
/// the preview's sample: a web server open to other devices (TCP 8080), a game server that is off (TCP and UDP
/// 19132), SSH on port 2222 on this device, which another app holds, and a UDP forward with no name (5353 in
/// Android, 5354 on this device). A launch argument changes one thing each (`AppEntry.playPortForwarding`).
/// Each test that shows a state also attaches its picture.
final class PortForwardingUITests: XCTestCase {
    private static let webServer = "portForward-tcp-8080"
    private static let gameServer = "portForward-tcpAndUdp-19132"
    private static let ssh = "portForward-tcp-2222"
    private static let unnamed = "portForward-udp-5354"
    private static let wifi = "198.51.100.23"

    override func setUp() {
        continueAfterFailure = false
    }

    // MARK: Launching

    /// A screen of the preview with the launch arguments that shape it; `-portForwardOpen` is the forward's
    /// index in the list, `-portForwardAdd YES` opens the add sheet.
    @MainActor
    private func launch(_ screen: String = "settings-port-forwarding-page", _ arguments: [String] = []) -> XCUIApplication {
        let app = XCUIApplication()
        app.launchArguments = previewTestLanguage + ["-screen", screen] + arguments
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    /// The page of the forward at `index` in the sample, with the apply button on it.
    @MainActor
    private func launchForm(_ index: Int, _ arguments: [String] = []) -> XCUIApplication {
        let app = launch("settings-port-forwarding-page", ["-portForwardOpen", String(index)] + arguments)
        XCTAssertTrue(app.buttons["portForward-apply"].waitForExistence(timeout: 30), "forward \(index)'s page did not open")
        return app
    }

    @MainActor
    private func launchList(_ arguments: [String] = []) -> XCUIApplication {
        let app = launch("settings-port-forwarding-page", arguments)
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 30), "the list did not open")
        return app
    }

    @MainActor
    private func launchSheet(_ arguments: [String] = []) -> XCUIApplication {
        let app = launch("settings-port-forwarding-page", ["-portForwardAdd", "YES"] + arguments)
        XCTAssertTrue(app.buttons["portForwardAdd-add"].waitForExistence(timeout: 30), "the add sheet did not open")
        return app
    }

    // MARK: Reading

    private func any(_ identifier: String, in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any)[identifier]
    }

    /// Whatever shows `text` in its label (a footer, a reason, a row).
    private func showing(_ text: String, in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any).matching(NSPredicate(format: "label CONTAINS %@", text)).firstMatch
    }

    private func value(_ element: XCUIElement) -> String {
        (element.value as? String) ?? "none"
    }

    @MainActor
    private func expect(_ element: XCUIElement, value: String, timeout: TimeInterval = 10) {
        let holds = expectation(for: NSPredicate(format: "value == %@", value), evaluatedWith: element)
        wait(for: [holds], timeout: timeout)
    }

    @MainActor
    private func expect(_ element: XCUIElement, enabled: Bool, timeout: TimeInterval = 10) {
        let holds = expectation(for: NSPredicate(format: "isEnabled == %@", NSNumber(value: enabled)), evaluatedWith: element)
        wait(for: [holds], timeout: timeout)
    }

    /// Attaches what the screen shows now, to read the result from the report.
    @MainActor
    private func attachPicture(_ name: String) {
        let attachment = XCTAttachment(screenshot: XCUIScreen.main.screenshot())
        attachment.name = name
        attachment.lifetime = .keepAlways
        add(attachment)
    }

    // MARK: Acting

    /// Types into a number or name field, replacing what it holds. The fields are right-aligned, so a tap at
    /// their right end puts the caret behind the text and the deletes take it all.
    @MainActor
    private func type(_ text: String, into field: XCUIElement) {
        XCTAssertTrue(field.waitForExistence(timeout: 10), "\(field) is not there")
        field.coordinate(withNormalizedOffset: CGVector(dx: 0.98, dy: 0.5)).tap()
        let held = (field.value as? String) ?? ""
        field.typeText(String(repeating: XCUIKeyboardKey.delete.rawValue, count: max(held.count, 12)) + text)
    }

    /// Types digits into the focused field with the keys on the screen, as a person does, once its keyboard
    /// has risen. A Simulator that takes its keyboard from the Mac raises none, and with it no number pad to
    /// put away: the test is skipped rather than passed without testing anything.
    @MainActor
    private func tapKeys(_ digits: String, in app: XCUIApplication) throws {
        func shown(_ label: String) -> XCUIElement? {
            let keys = app.keys.matching(NSPredicate(format: "label == %@", label))
            return keys.allElementsBoundByIndex.first(where: \.isHittable)
        }
        guard poll(within: 5, until: { shown("0") != nil }) else { throw XCTSkip("no on-screen keyboard rose") }
        for digit in digits {
            guard let key = shown(String(digit)) else { return XCTFail("no key \(digit) on the screen") }
            key.tap()
        }
    }

    /// Whether `condition` holds before `seconds` pass, asked about every 0.2 s.
    @MainActor
    private func poll(within seconds: TimeInterval, until condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(seconds)
        while !condition() {
            if Date() >= deadline { return false }
            RunLoop.current.run(until: Date().addingTimeInterval(0.2))
        }
        return true
    }

    /// Flips a switch with a tap on it.
    @MainActor
    private func flip(_ toggle: XCUIElement) {
        let control = toggle.switches.firstMatch
        (control.exists ? control : toggle).tap()
    }

    /// Swipes up on the list the sheet draws, by its own frame (see `AccessibilityUITests`).
    @MainActor
    private func swipeListUp(in app: XCUIApplication) {
        guard let list = app.collectionViews.allElementsBoundByIndex.last ?? app.tables.allElementsBoundByIndex.last else {
            app.swipeUp()
            return
        }
        list.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5)).press(
            forDuration: 0.05, thenDragTo: list.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.15)),
            withVelocity: .default, thenHoldForDuration: 0.3)
    }

    /// Scrolls the sheet's list until `element` can be tapped.
    @MainActor
    private func reveal(_ element: XCUIElement, in app: XCUIApplication) {
        var swipes = 0
        while !(element.waitForExistence(timeout: swipes == 0 ? 10 : 1) && element.isHittable), swipes < 8 {
            swipeListUp(in: app)
            swipes += 1
        }
        XCTAssertTrue(element.exists && element.isHittable, "\(element) is not on screen")
    }

    /// Answers a confirmation dialog with one of its buttons.
    @MainActor
    private func answer(_ label: String, in app: XCUIApplication) {
        let buttons = app.buttons.matching(NSPredicate(format: "label == %@", label))
        XCTAssertTrue(buttons.firstMatch.waitForExistence(timeout: 10), "the dialog has no \(label)")
        let all = buttons.allElementsBoundByIndex
        (all.last(where: \.isHittable) ?? all[all.count - 1]).tap()
    }

    /// Cancels a confirmation dialog. iOS draws it as a popover from the button that asks and leaves the cancel
    /// button out, so the way to cancel is a tap outside; a dialog that has the button is answered with it.
    @MainActor
    private func cancelDialog(_ label: String, in app: XCUIApplication) {
        let popover = app.popovers.firstMatch
        XCTAssertTrue(popover.waitForExistence(timeout: 10), "no dialog is asking")
        let button = popover.buttons[label]
        if button.exists {
            button.tap()
        } else {
            app.otherElements["PopoverDismissRegion"].firstMatch.coordinate(withNormalizedOffset: CGVector(dx: 0.97, dy: 0.45)).tap()
        }
        XCTAssertTrue(popover.waitForNonExistence(timeout: 10), "the dialog stays")
    }

    /// What VoiceOver reads for a row: its name, then its value.
    private func reading(_ element: XCUIElement) -> String {
        [element.label, (element.value as? String) ?? ""].joined(separator: ", ")
    }

    /// A swipe from the left edge of the page, which leaves a pushed page. On a phone the page is the screen;
    /// on an iPad Settings is a sheet, and the edge is the sheet's own.
    @MainActor
    private func swipeBack(in app: XCUIApplication) {
        let bar = app.navigationBars.firstMatch
        XCTAssertTrue(bar.waitForExistence(timeout: 10))
        let origin = app.windows.firstMatch.coordinate(withNormalizedOffset: CGVector(dx: 0, dy: 0.5))
        let start = origin.withOffset(CGVector(dx: bar.frame.minX + 3, dy: 0))
        let end = origin.withOffset(CGVector(dx: bar.frame.minX + bar.frame.width * 0.85, dy: 0))
        start.press(forDuration: 0.1, thenDragTo: end, withVelocity: .slow, thenHoldForDuration: 0)
    }

    /// A drag of the sheet down from its navigation bar, which closes Settings unless it holds a draft.
    @MainActor
    private func dragSettingsDown(in app: XCUIApplication) {
        let bar = app.navigationBars.element(boundBy: 0)
        XCTAssertTrue(bar.waitForExistence(timeout: 10))
        bar.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.5)).press(
            forDuration: 0.05, thenDragTo: app.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: 0.98)),
            withVelocity: .fast, thenHoldForDuration: 0)
    }

    // MARK: The entry

    @MainActor
    private func entry(_ arguments: [String], file: StaticString = #filePath, line: UInt = #line) -> (XCUIApplication, XCUIElement) {
        let app = launch("settings-port-forwarding", arguments)
        let row = app.buttons["settings-port-forwarding"]
        XCTAssertTrue(row.waitForExistence(timeout: 30), "Settings has no Port forwarding entry", file: file, line: line)
        return (app, row)
    }

    @MainActor
    func testTheEntryCountsWhatDoesNotWorkAndWhoCanConnect() {
        let (app, row) = entry([])
        XCTAssertTrue(row.label.contains("Port forwarding"), row.label)
        XCTAssertTrue(row.label.contains("1 not working"), row.label)
        XCTAssertTrue(row.label.contains("1 open to other devices"), row.label)
        attachPicture("entry")
        row.tap()
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10))
    }

    @MainActor
    func testTheEntryCountsTheForwardsThatAreOn() {
        let (_, row) = entry(["-portForwardSample", "healthy"])
        XCTAssertTrue(row.label.contains("3 on"), row.label)
        XCTAssertTrue(row.label.contains("1 open to other devices"), row.label)
        XCTAssertFalse(row.label.contains("not working"), row.label)
    }

    @MainActor
    func testTheEntryNamesThisDeviceWhenNoForwardIsOpenToOthers() {
        let (_, row) = entry(["-portForwardSample", "private"])
        XCTAssertTrue(row.label.contains("This device only"), row.label)
        XCTAssertFalse(row.label.contains("open to other devices"), row.label)
    }

    @MainActor
    func testTheEntrySaysNoneWithNoForwardAndOffWithTheSwitchOff() {
        let (_, none) = entry(["-portForwardSample", "none"])
        XCTAssertTrue(none.label.contains("None"), none.label)
        XCTAssertFalse(none.label.contains("This device only"), none.label)
        let (_, off) = entry(["-portForwardAllOff", "YES"])
        XCTAssertTrue(off.label.contains("Off"), off.label)
        XCTAssertFalse(off.label.contains("open to other devices"), off.label)
    }

    @MainActor
    func testSettingsHasNoEntryWhereTheRuntimeDoesNotCarryPortForwarding() {
        let app = launch("settings-text-message")
        XCTAssertTrue(app.navigationBars["Settings"].waitForExistence(timeout: 30))
        XCTAssertFalse(app.buttons["settings-port-forwarding"].waitForExistence(timeout: 3))
    }

    // MARK: The list

    @MainActor
    func testTheListShowsEachForwardWithItsRuleAndWhyOneDoesNotWork() {
        let app = launchList()
        XCTAssertEqual(value(app.switches["portForwarding-all"]), "1")
        let web = app.buttons[Self.webServer]
        XCTAssertTrue(web.waitForExistence(timeout: 10))
        XCTAssertTrue(web.label.contains("Web server"), web.label)
        XCTAssertTrue(web.label.contains("TCP, port 8080 to port 8080"), web.label)
        let game = app.buttons[Self.gameServer]
        XCTAssertTrue(game.label.contains("Game server"), game.label)
        XCTAssertTrue(game.label.contains("TCP and UDP, port 19132 to port 19132"), game.label)
        let ssh = app.buttons[Self.ssh]
        XCTAssertTrue(ssh.label.contains("SSH"), ssh.label)
        XCTAssertTrue(ssh.label.contains("TCP port 2222 is already in use on this device."), ssh.label)
        let unnamed = app.buttons[Self.unnamed]
        XCTAssertTrue(unnamed.label.contains("Port 5354"), unnamed.label)
        XCTAssertTrue(unnamed.label.contains("UDP, port 5354 to port 5353"), unnamed.label)
        XCTAssertEqual(value(app.switches["\(Self.webServer)-switch"]), "1")
        XCTAssertEqual(value(app.switches["\(Self.gameServer)-switch"]), "0")
        XCTAssertTrue(app.buttons["portForwarding-add"].isEnabled)
        attachPicture("list")
    }

    @MainActor
    func testTheListExplainsTheMarkWithTheWifiAddress() {
        let app = launchList()
        XCTAssertTrue(
            showing("Other devices can connect to forwards with this mark at \(Self.wifi) on Wi-Fi.", in: app).waitForExistence(timeout: 10))
        XCTAssertTrue(showing("including VPN and Personal Hotspot.", in: app).waitForExistence(timeout: 10))
    }

    @MainActor
    func testTheListExplainsTheMarkWithoutAWifiAddress() {
        let app = launchList(["-portForwardNoWifi", "YES"])
        XCTAssertTrue(
            showing("Other devices can connect to forwards with this mark from any network this device is on", in: app)
                .waitForExistence(timeout: 10))
        XCTAssertFalse(showing("on Wi-Fi.", in: app).exists)
    }

    @MainActor
    func testTheListHasNoMarkExplanationWithNoForwardOpenToOthers() {
        let app = launchList(["-portForwardSample", "private"])
        XCTAssertFalse(showing("forwards with this mark", in: app).waitForExistence(timeout: 3))
    }

    @MainActor
    func testTheSwitchForAllTurnsEveryForwardOffAndOn() {
        let app = launchList()
        let all = app.switches["portForwarding-all"]
        let web = app.switches["\(Self.webServer)-switch"]
        flip(all)
        expect(all, value: "0")
        expect(web, enabled: false)
        XCTAssertTrue(
            showing("Port forwarding is off. Each forward keeps its own setting when you turn it back on.", in: app)
                .waitForExistence(timeout: 10))
        flip(all)
        expect(all, value: "1")
        expect(web, enabled: true)
        XCTAssertEqual(value(web), "1", "a forward keeps its own setting")
    }

    @MainActor
    func testAForwardsOwnSwitchActsAtOnce() {
        let app = launchList()
        let web = app.switches["\(Self.webServer)-switch"]
        flip(web)
        expect(web, value: "0")
        flip(app.switches["\(Self.gameServer)-switch"])
        expect(app.switches["\(Self.gameServer)-switch"], value: "1")
    }

    @MainActor
    func testASwipeDeletesAForward() {
        let app = launchList()
        let ssh = app.buttons[Self.ssh]
        XCTAssertTrue(ssh.waitForExistence(timeout: 10))
        // A swipe that passes the row's full-swipe point deletes at once without offering Delete; `swipeLeft()`
        // passes it on a narrow row (a folding iPhone's cover), so the drag here stops short of it.
        let end = ssh.coordinate(withNormalizedOffset: CGVector(dx: 1, dy: 0.5))
        end.press(forDuration: 0.1, thenDragTo: end.withOffset(CGVector(dx: -140, dy: 0)), withVelocity: .slow,
                  thenHoldForDuration: 0.1)
        let delete = app.buttons["Delete"]
        XCTAssertTrue(delete.waitForExistence(timeout: 10))
        delete.tap()
        let gone = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: ssh)
        wait(for: [gone], timeout: 10)
        XCTAssertTrue(app.buttons[Self.webServer].exists)
    }

    /// The swipe's own-switch action, found by its title whatever case the system draws it in.
    @MainActor
    private func swipeTurnOff(in app: XCUIApplication) -> XCUIElement {
        let web = app.buttons[Self.webServer]
        XCTAssertTrue(web.waitForExistence(timeout: 10))
        web.swipeLeft()
        let turn = app.buttons.matching(NSPredicate(format: "label ==[c] %@", "Turn off")).firstMatch
        XCTAssertTrue(turn.waitForExistence(timeout: 10), "the swipe offers the forward's own switch")
        return turn
    }

    @MainActor
    func testASwipeTurnsAForwardOff() {
        let app = launchList()
        swipeTurnOff(in: app).tap()
        expect(app.switches["\(Self.webServer)-switch"], value: "0")
    }

    @MainActor
    func testASwipeCannotTurnAForwardOffWhileTheSwitchForAllIsOff() {
        let app = launchList(["-portForwardAllOff", "YES"])
        let own = app.switches["\(Self.webServer)-switch"]
        swipeTurnOff(in: app).tap()
        let flipped = expectation(for: NSPredicate(format: "value == %@", "0"), evaluatedWith: own)
        flipped.isInverted = true
        wait(for: [flipped], timeout: 3)
        XCTAssertEqual(value(own), "1", "the swipe action does nothing while the switch for all is off, as in the context menu")
    }

    @MainActor
    func testTheLimitStopsAdd() {
        let app = launchList(["-portForwardSample", "many"])
        let add = app.buttons["portForwarding-add"]
        expect(add, enabled: false)
        let footer = showing("You can have up to 16 forwards.", in: app)
        var swipes = 0
        while !footer.waitForExistence(timeout: 1), swipes < 10 {
            swipeListUp(in: app)
            swipes += 1
        }
        XCTAssertTrue(footer.waitForExistence(timeout: 10), "the list says why Add is off, under the last forward")
    }

    @MainActor
    func testARowOpensItsPage() {
        let app = launchList()
        app.buttons[Self.webServer].tap()
        XCTAssertTrue(app.buttons["portForward-apply"].waitForExistence(timeout: 10))
        XCTAssertTrue(app.navigationBars["Web server"].exists)
    }

    // MARK: A forward's page

    @MainActor
    func testTheCheckmarkIsOffUntilTheDraftDiffersAndTypingChangesNothingBeforeIt() {
        let app = launchForm(0)
        let apply = app.buttons["portForward-apply"]
        XCTAssertEqual(apply.label, "Apply")
        XCTAssertFalse(apply.isEnabled)
        XCTAssertEqual(value(app.switches["portForward-on"]), "1")
        XCTAssertTrue(reading(any("portForward-address", in: app)).contains("\(Self.wifi):8080"))
        XCTAssertFalse(app.buttons["portForward-back"].exists, "the page's own Back shows while there is no draft")
        attachPicture("page-clean")
        type("Edge", into: app.textFields["portForward-name"])
        expect(apply, enabled: true)
        XCTAssertTrue(app.navigationBars["Web server"].exists, "the title follows the stored name, not the draft")
        XCTAssertEqual(value(app.switches["portForward-on"]), "1")
        XCTAssertTrue(app.buttons["portForward-back"].exists, "the page's own Back asks while there is a draft")
        attachPicture("page-changed")
        apply.tap()
        XCTAssertTrue(app.navigationBars["Edge"].waitForExistence(timeout: 10), "a name alone is saved by the checkmark")
        expect(apply, enabled: false)
    }

    @MainActor
    func testAnAppliedChangeShowsInTheAddressRowAndTheStatus() {
        let app = launchForm(0)
        type("8090", into: app.textFields["portForward-android-port"])
        let apply = app.buttons["portForward-apply"]
        expect(apply, enabled: true)
        apply.tap()
        let address = any("portForward-address", in: app)
        let moved = expectation(for: NSPredicate(format: "value CONTAINS %@", "\(Self.wifi):8090"), evaluatedWith: address)
        wait(for: [moved], timeout: 10)
        expect(apply, enabled: false)
    }

    @MainActor
    func testARefusedApplyKeepsTheDraftWithItsReasonAndTheStoredForward() {
        let app = launchForm(0, ["-portForwardBusyPorts", "8090"])
        type("8090", into: app.textFields["portForward-device-port"])
        let apply = app.buttons["portForward-apply"]
        expect(apply, enabled: true)
        apply.tap()
        let problem = any("portForward-device-port-problem", in: app)
        XCTAssertTrue(problem.waitForExistence(timeout: 10), "a refusal shows under its field")
        XCTAssertTrue(problem.label.contains("TCP port 8090 is already in use on this device."), problem.label)
        XCTAssertTrue(showing("Not applied. The forward keeps its previous settings.", in: app).waitForExistence(timeout: 10))
        XCTAssertTrue(apply.isEnabled, "the draft stays")
        XCTAssertEqual(value(app.textFields["portForward-device-port"]), "8090")
        XCTAssertTrue(reading(any("portForward-address", in: app)).contains("\(Self.wifi):8080"), "the status rows show the stored forward")
        XCTAssertEqual(value(app.switches["portForward-on"]), "1")
        attachPicture("page-refused")
        type("8091", into: app.textFields["portForward-device-port"])
        let cleared = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: problem)
        wait(for: [cleared], timeout: 10)
        XCTAssertFalse(showing("Not applied.", in: app).exists, "the next edit takes the reason away")
    }

    @MainActor
    func testATypedPortOutOfRangeIsRefusedUnderItsField() {
        let app = launchForm(0)
        type("70000", into: app.textFields["portForward-android-port"])
        app.buttons["portForward-apply"].tap()
        let problem = any("portForward-android-port-problem", in: app)
        XCTAssertTrue(problem.waitForExistence(timeout: 10))
        XCTAssertTrue(problem.label.contains("Enter a port from 1 to 65535."), problem.label)
    }

    @MainActor
    func testAnExpiredRequestReadsAsCouldNotBeOpened() {
        let app = launchForm(0, ["-portForwardExpire", "YES"])
        type("8081", into: app.textFields["portForward-android-port"])
        app.buttons["portForward-apply"].tap()
        let problem = any("portForward-device-port-problem", in: app)
        XCTAssertTrue(problem.waitForExistence(timeout: 10))
        XCTAssertTrue(problem.label.contains("TCP port 8081 could not be opened."), problem.label)
        XCTAssertTrue(reading(any("portForward-address", in: app)).contains("\(Self.wifi):8080"))
    }

    @MainActor
    func testAForwardThatDoesNotWorkShowsItsReasonInPlaceOfTheAddress() {
        let app = launchForm(2)
        let reason = any("portForward-reason", in: app)
        XCTAssertTrue(reason.waitForExistence(timeout: 10))
        XCTAssertTrue(reason.label.contains("TCP port 2222 is already in use on this device."), reason.label)
        XCTAssertFalse(any("portForward-address", in: app).exists)
    }

    // Back

    @MainActor
    func testBackAsksAndKeepEditingKeepsTheDraft() {
        let app = launchForm(0)
        type("Edge", into: app.textFields["portForward-name"])
        app.buttons["portForward-back"].tap()
        XCTAssertTrue(showing("Apply changes?", in: app).waitForExistence(timeout: 10))
        cancelDialog("Keep Editing", in: app)
        XCTAssertTrue(app.buttons["portForward-apply"].waitForExistence(timeout: 10))
        XCTAssertEqual(value(app.textFields["portForward-name"]), "Edge")
        XCTAssertTrue(app.buttons["portForward-apply"].isEnabled)
    }

    @MainActor
    func testBackDiscardChangesLeavesWithTheStoredForward() {
        let app = launchForm(0)
        type("Edge", into: app.textFields["portForward-name"])
        app.buttons["portForward-back"].tap()
        answer("Discard Changes", in: app)
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10))
        XCTAssertTrue(app.buttons[Self.webServer].label.contains("Web server"))
    }

    @MainActor
    func testBackApplyChangesAppliesAndLeaves() {
        let app = launchForm(0)
        type("Edge", into: app.textFields["portForward-name"])
        app.buttons["portForward-back"].tap()
        answer("Apply Changes", in: app)
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10))
        XCTAssertTrue(app.buttons[Self.webServer].label.contains("Edge"), app.buttons[Self.webServer].label)
    }

    @MainActor
    func testBackApplyChangesThatAreRefusedStaysOnThePage() {
        let app = launchForm(0, ["-portForwardBusyPorts", "8090"])
        type("8090", into: app.textFields["portForward-device-port"])
        app.buttons["portForward-back"].tap()
        answer("Apply Changes", in: app)
        XCTAssertTrue(any("portForward-device-port-problem", in: app).waitForExistence(timeout: 10))
        XCTAssertTrue(app.buttons["portForward-apply"].exists, "the page stays")
    }

    // Leaving without a question

    @MainActor
    func testASwipeFromTheLeftEdgeDoesNotLeaveWhileThereIsADraft() {
        let app = launchForm(0)
        type("Edge", into: app.textFields["portForward-name"])
        swipeBack(in: app)
        XCTAssertFalse(app.switches["portForwarding-all"].waitForExistence(timeout: 3), "the page was left with a draft")
        XCTAssertTrue(app.buttons["portForward-apply"].exists)
    }

    @MainActor
    func testASwipeFromTheLeftEdgeLeavesWithNoDraft() {
        let app = launchForm(0)
        swipeBack(in: app)
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10), "the page was not left")
    }

    @MainActor
    func testSettingsCannotBeSwipedClosedWithADraft() {
        let app = launchForm(0)
        type("Edge", into: app.textFields["portForward-name"])
        dragSettingsDown(in: app)
        XCTAssertFalse(app.buttons["portForward-apply"].waitForNonExistence(timeout: 3), "Settings closed with a draft")
    }

    @MainActor
    func testSettingsCanBeSwipedClosedWithNoDraft() {
        let app = launchForm(0)
        dragSettingsDown(in: app)
        XCTAssertTrue(app.buttons["portForward-apply"].waitForNonExistence(timeout: 10), "Settings did not close")
    }

    // The switches

    @MainActor
    func testTheOnSwitchActsAtOnce() {
        let app = launchForm(0)
        let on = app.switches["portForward-on"]
        flip(on)
        expect(on, value: "0")
        XCTAssertFalse(app.buttons["portForward-apply"].isEnabled, "the switch is not part of the draft")
        flip(on)
        expect(on, value: "1")
    }

    @MainActor
    func testOnIsOffWhileTheSwitchForAllIsOff() {
        let app = launchForm(0, ["-portForwardAllOff", "YES"])
        expect(app.switches["portForward-on"], enabled: false)
        XCTAssertTrue(showing("Port forwarding is off. This forward keeps its own setting.", in: app).waitForExistence(timeout: 10))
    }

    @MainActor
    func testOtherDevicesTurnedOnWaitsForTheCheckmark() {
        let app = launchForm(3)
        let others = app.switches["portForward-other-devices"]
        reveal(others, in: app)
        XCTAssertEqual(value(others), "0")
        XCTAssertTrue(showing("Only apps on this device can connect.", in: app).waitForExistence(timeout: 10))
        XCTAssertTrue(reading(any("portForward-address", in: app)).contains("127.0.0.1:5354"))
        flip(others)
        expect(others, value: "1")
        XCTAssertTrue(
            showing("After you apply, other devices can reach this port in Android", in: app).waitForExistence(timeout: 10),
            "the waiting footer shows")
        XCTAssertTrue(reading(any("portForward-address", in: app)).contains("127.0.0.1:5354"), "the Address row is the stored forward's")
        XCTAssertFalse(reading(any("portForward-address", in: app)).contains(Self.wifi))
        XCTAssertTrue(showing("Applying changes ends open connections.", in: app).exists, "the forward is served, so applying restarts it")
        let apply = app.buttons["portForward-apply"]
        expect(apply, enabled: true)
        attachPicture("page-waiting")
        apply.tap()
        let widened = expectation(
            for: NSPredicate(format: "value CONTAINS %@", "\(Self.wifi):5354"), evaluatedWith: any("portForward-address", in: app))
        wait(for: [widened], timeout: 10)
        XCTAssertTrue(reading(any("portForward-address", in: app)).contains("On this device: 127.0.0.1:5354"))
        XCTAssertTrue(showing("Other devices can reach this port in Android from any network this device is on", in: app).exists)
    }

    /// The page's port fields are the add sheet's (`testTheFirstTapAfterTypingAPortReachesTheSwitch`).
    @MainActor
    func testTheFirstTapAfterTypingAPortOnThePageReachesTheSwitch() throws {
        try XCTSkipUnless(UIDevice.current.userInterfaceIdiom == .pad, "a phone's number pad is docked")
        let app = launchForm(3)
        let others = app.switches["portForward-other-devices"]
        reveal(others, in: app)
        app.textFields["portForward-android-port"].tap()
        try tapKeys("0", in: app)
        flip(others)
        expect(others, value: "1")
        flip(others)
        expect(others, value: "0")
        XCTAssertEqual(app.state, .runningForeground)
    }

    @MainActor
    func testOtherDevicesTurnedOffDropsAPendingTurnOn() {
        let app = launchForm(3)
        let others = app.switches["portForward-other-devices"]
        reveal(others, in: app)
        flip(others)
        expect(others, value: "1")
        flip(others)
        expect(others, value: "0")
        expect(app.buttons["portForward-apply"], enabled: false)
        XCTAssertTrue(showing("Only apps on this device can connect.", in: app).exists)
    }

    @MainActor
    func testOtherDevicesTurnedOffActsAtOnceWithTheStoredPorts() {
        let app = launchForm(0)
        type("9000", into: app.textFields["portForward-android-port"])
        let others = app.switches["portForward-other-devices"]
        reveal(others, in: app)
        flip(others)
        expect(others, value: "0")
        let address = any("portForward-address", in: app)
        let narrowed = expectation(for: NSPredicate(format: "value CONTAINS %@", "127.0.0.1:8080"), evaluatedWith: address)
        wait(for: [narrowed], timeout: 10)
        XCTAssertFalse(reading(address).contains(Self.wifi))
        XCTAssertFalse(reading(address).contains("On this device"))
        XCTAssertEqual(value(app.textFields["portForward-android-port"]), "9000", "the typed port stays in the draft")
        XCTAssertTrue(app.buttons["portForward-apply"].isEnabled)
    }

    @MainActor
    func testARefusedTurnOnOfOtherDevicesShowsUnderItsSwitch() {
        let app = launchForm(3, ["-portForwardExpire", "YES"])
        let others = app.switches["portForward-other-devices"]
        reveal(others, in: app)
        flip(others)
        expect(others, value: "1")
        app.buttons["portForward-apply"].tap()
        XCTAssertTrue(showing("UDP port 5354 could not be opened.", in: app).waitForExistence(timeout: 10))
        XCTAssertEqual(value(others), "1", "the draft stays")
        XCTAssertTrue(reading(any("portForward-address", in: app)).contains("127.0.0.1:5354"))
    }

    // The restart rule

    @MainActor
    func testAChangeThatRestartsAServedForwardSaysItEndsConnections() {
        let app = launchForm(0)
        XCTAssertFalse(showing("Applying changes ends open connections.", in: app).exists)
        type("Edge", into: app.textFields["portForward-name"])
        XCTAssertFalse(showing("Applying changes ends open connections.", in: app).exists, "a name alone restarts nothing")
        type("8081", into: app.textFields["portForward-android-port"])
        XCTAssertTrue(showing("Applying changes ends open connections.", in: app).waitForExistence(timeout: 10))
    }

    @MainActor
    func testAForwardThatIsOffEndsNoConnections() {
        let app = launchForm(1)
        type("19133", into: app.textFields["portForward-android-port"])
        XCTAssertTrue(app.buttons["portForward-apply"].isEnabled)
        XCTAssertFalse(showing("Applying changes ends open connections.", in: app).waitForExistence(timeout: 3))
    }

    @MainActor
    func testARefusedChangeReplacesTheRestartLineWithTheNotAppliedLine() {
        let app = launchForm(0, ["-portForwardBusyPorts", "8090"])
        type("8090", into: app.textFields["portForward-device-port"])
        XCTAssertTrue(showing("Applying changes ends open connections.", in: app).waitForExistence(timeout: 10))
        app.buttons["portForward-apply"].tap()
        XCTAssertTrue(showing("Not applied. The forward keeps its previous settings.", in: app).waitForExistence(timeout: 10))
        XCTAssertFalse(showing("Applying changes ends open connections.", in: app).exists)
    }

    // The Address row

    @MainActor
    func testTheAddressRowHasASecondLineAndACopyItemForEachAddress() {
        let app = launchForm(0)
        let address = any("portForward-address", in: app)
        XCTAssertTrue(reading(address).contains("\(Self.wifi):8080"), reading(address))
        XCTAssertTrue(reading(address).contains("On this device: 127.0.0.1:8080"), reading(address))
        address.press(forDuration: 1.2)
        XCTAssertTrue(app.buttons["Copy \(Self.wifi):8080"].waitForExistence(timeout: 10))
        XCTAssertTrue(app.buttons["Copy 127.0.0.1:8080"].exists)
    }

    @MainActor
    func testTheAddressRowOfAForwardForThisDeviceOnlyHasOneLineAndOneCopyItem() {
        let app = launchForm(3)
        let address = any("portForward-address", in: app)
        XCTAssertTrue(reading(address).contains("127.0.0.1:5354"), reading(address))
        XCTAssertFalse(reading(address).contains("On this device"), reading(address))
        address.press(forDuration: 1.2)
        XCTAssertTrue(app.buttons["Copy 127.0.0.1:5354"].waitForExistence(timeout: 10))
    }

    @MainActor
    func testTheAddressRowWithNoWifiIsTheLoopbackAddress() {
        let app = launchForm(0, ["-portForwardNoWifi", "YES"])
        let address = any("portForward-address", in: app)
        XCTAssertTrue(reading(address).contains("127.0.0.1:8080"), reading(address))
        XCTAssertFalse(reading(address).contains("On this device"), reading(address))
    }

    // Delete

    @MainActor
    func testDeleteAsksAndCancelKeepsTheForward() {
        let app = launchForm(0)
        let delete = app.buttons["portForward-delete"]
        reveal(delete, in: app)
        delete.tap()
        cancelDialog("Cancel", in: app)
        XCTAssertTrue(app.buttons["portForward-apply"].waitForExistence(timeout: 10))
        XCTAssertTrue(app.navigationBars["Web server"].exists)
    }

    @MainActor
    func testDeleteRemovesTheForwardAndLeaves() {
        let app = launchForm(0)
        let delete = app.buttons["portForward-delete"]
        reveal(delete, in: app)
        delete.tap()
        answer("Delete Port Forward", in: app)
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10))
        let gone = expectation(for: NSPredicate(format: "exists == false"), evaluatedWith: app.buttons[Self.webServer])
        wait(for: [gone], timeout: 10)
        XCTAssertTrue(app.buttons[Self.ssh].exists)
    }

    // MARK: The add sheet

    @MainActor
    func testAddIsOffUntilThePortInAndroidIsAPort() {
        let app = launchSheet()
        let add = app.buttons["portForwardAdd-add"]
        XCTAssertFalse(add.isEnabled)
        XCTAssertTrue(app.navigationBars["Add Port Forward"].exists)
        attachPicture("add-sheet")
        type("9100", into: app.textFields["portForward-android-port"])
        expect(add, enabled: true)
        type("0", into: app.textFields["portForward-android-port"])
        expect(add, enabled: false)
    }

    /// An iPad's number pad would float as a popover that the first tap outside only puts away, and UIKit
    /// ended the app as the next tap brought the floating keyboard back. A port takes the keyboard's number
    /// keys there, so the first tap after the typing reaches the switch.
    @MainActor
    func testTheFirstTapAfterTypingAPortReachesTheSwitch() throws {
        try XCTSkipUnless(UIDevice.current.userInterfaceIdiom == .pad, "a phone's number pad is docked")
        let app = launchSheet()
        app.textFields["portForward-android-port"].tap()
        try tapKeys("8000", in: app)
        let others = app.switches["portForward-other-devices"]
        flip(others)
        expect(others, value: "1")
        flip(others)
        expect(others, value: "0")
        XCTAssertEqual(app.state, .runningForeground)
    }

    @MainActor
    func testAddCreatesTheForwardOnAndClosesTheSheet() {
        let app = launchSheet()
        type("9100", into: app.textFields["portForward-android-port"])
        app.buttons["portForwardAdd-add"].tap()
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10))
        let added = app.buttons["portForward-tcp-9100"]
        XCTAssertTrue(added.waitForExistence(timeout: 10))
        XCTAssertTrue(added.label.contains("Port 9100"), added.label)
        XCTAssertEqual(value(app.switches["portForward-tcp-9100-switch"]), "1")
    }

    @MainActor
    func testARefusalKeepsTheSheetOpenAndCreatesNothing() {
        let app = launchSheet(["-portForwardBusyPorts", "9000"])
        type("9000", into: app.textFields["portForward-android-port"])
        app.buttons["portForwardAdd-add"].tap()
        let problem = any("portForward-device-port-problem", in: app)
        XCTAssertTrue(problem.waitForExistence(timeout: 10))
        XCTAssertTrue(problem.label.contains("TCP port 9000 is already in use on this device."), problem.label)
        XCTAssertTrue(app.buttons["portForwardAdd-add"].exists, "the sheet stays")
        app.buttons["portForwardAdd-cancel"].tap()
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10))
        XCTAssertFalse(app.buttons["portForward-tcp-9000"].exists)
    }

    @MainActor
    func testARuleOfTheListRefusesAPortAnotherForwardHolds() {
        let app = launchSheet()
        type("2222", into: app.textFields["portForward-android-port"])
        app.buttons["portForwardAdd-add"].tap()
        let problem = any("portForward-device-port-problem", in: app)
        XCTAssertTrue(problem.waitForExistence(timeout: 10))
        XCTAssertTrue(problem.label.contains("SSH"), problem.label)
        XCTAssertTrue(problem.label.contains("already uses TCP port 2222 on this device."), problem.label)
    }

    @MainActor
    func testCancelCreatesNothing() {
        let app = launchSheet()
        type("9100", into: app.textFields["portForward-android-port"])
        app.buttons["portForwardAdd-cancel"].tap()
        XCTAssertTrue(app.switches["portForwarding-all"].waitForExistence(timeout: 10))
        XCTAssertFalse(app.buttons["portForward-tcp-9100"].exists)
    }

    // MARK: The empty page

    @MainActor
    func testTheEmptyPageShowsAnExampleAndTheWayToAdd() {
        let app = launch("settings-port-forwarding-page", ["-portForwardSample", "none"])
        let add = app.buttons["portForwarding-empty-add"]
        XCTAssertTrue(add.waitForExistence(timeout: 30))
        XCTAssertTrue(showing("Safari on this device", in: app).exists)
        XCTAssertTrue(showing("Port 8080 on this device", in: app).exists)
        XCTAssertTrue(showing("A web server in Android", in: app).exists)
        XCTAssertTrue(showing("Works while Android stays running.", in: app).exists)
        XCTAssertFalse(app.switches["portForwarding-all"].exists, "there is no switch for all with no forward")
        attachPicture("empty")
        add.tap()
        XCTAssertTrue(app.buttons["portForwardAdd-add"].waitForExistence(timeout: 10))
    }
}

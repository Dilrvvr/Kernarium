// SPDX-License-Identifier: GPL-2.0-or-later
import CoreGraphics
import UIKit
import XCTest

/// The key bar in the Simulator preview (`-voiceOver YES` stands in for VoiceOver, which the Simulator
/// never has). The accessibility tree is read as VoiceOver reads it: the keys in their order, their
/// labels, traits and values, and their frames, which the layout rule fixes (`KeyBar`): keys 56 points
/// tall on an iPhone and 68 on an iPad, 4 points below Android's screen, 12 above the band the home
/// indicator keeps, Power last with 12 points before it. XCTest ignores the overlay's sort priority, so
/// the order VoiceOver follows is the tree's and the keys' frames; the device round confirmed it.
final class KeyBarUITests: XCTestCase {
    private static let order = ["back", "home", "overview", "volume", "settings", "power"]
    private static let labels = ["Back", "Home", "Overview", "Volume", "Settings", "Power"]
    private var pad: Bool { UIDevice.current.userInterfaceIdiom == .pad }
    private var keyHeight: CGFloat { pad ? 68 : 56 }

    override func setUp() {
        continueAfterFailure = false
        // A test that turned the iPad on its side must not leave it there for the next.
        XCUIDevice.shared.orientation = .portrait
    }

    @MainActor
    private func launch(_ screen: String = "session", voiceOver: Bool = true, extra: [String] = []) -> XCUIApplication {
        let app = XCUIApplication()
        var arguments = previewTestLanguage + ["-screen", screen, "-talkBack", "on"] + extra
        if voiceOver { arguments += ["-voiceOver", "YES"] }
        app.launchArguments = arguments
        app.launchEnvironment["KERNARIUM_AUDIO_OUTPUT"] = "null"
        app.launch()
        XCTAssertTrue(app.wait(for: .runningForeground, timeout: 20), "\(screen) did not open")
        return app
    }

    @MainActor
    private func any(_ identifier: String, in app: XCUIApplication) -> XCUIElement {
        app.descendants(matching: .any)[identifier].firstMatch
    }

    /// Android's screen as the session shows it, and the window.
    @MainActor
    private func guest(in app: XCUIApplication) -> CGRect {
        let display = any("guest-display", in: app)
        XCTAssertTrue(display.waitForExistence(timeout: 20), "no Android screen")
        return display.frame
    }

    /// The band the home indicator keeps. An iPhone's preview lays Android's screen out in the safe area,
    /// so a launch without the bar measures it. An iPad's picture is aspect-filled and reaches past the
    /// safe area, so its frame measures nothing: the band is the iPad's twenty points.
    @MainActor
    private func band(in app: XCUIApplication) -> CGFloat {
        pad ? 20 : app.windows.firstMatch.frame.maxY - guest(in: app).maxY
    }

    /// The tree, in the order XCTest's snapshot gives it, as (identifier, label, value, element type, frame).
    private struct Entry {
        var identifier: String
        var label: String
        var value: String
        var type: XCUIElement.ElementType
        var frame: CGRect
    }

    @MainActor
    private func tree(_ app: XCUIApplication) -> [Entry] {
        guard let root = try? app.snapshot() else { return [] }
        var entries: [Entry] = []
        func walk(_ node: XCUIElementSnapshot) {
            if !node.identifier.isEmpty {
                entries.append(
                    Entry(
                        identifier: node.identifier, label: node.label, value: (node.value as? String) ?? "",
                        type: node.elementType, frame: node.frame))
            }
            for child in node.children { walk(child) }
        }
        walk(root)
        return entries
    }

    private func entry(_ identifier: String, in tree: [Entry]) -> Entry? {
        tree.first { $0.identifier == identifier }
    }

    // MARK: The bar replaces the side keys

    @MainActor
    func testTheBarReplacesTheSideKeysWhileVoiceOverRuns() {
        let app = launch()
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        XCTAssertFalse(any("side-keys", in: app).exists, "the closed side keys are still there")
        XCTAssertFalse(any("side-keys-power", in: app).exists, "the open side keys are still there")
        let tree = tree(app)
        for (name, label) in zip(Self.order, Self.labels) {
            let key = entry("key-bar-\(name)", in: tree)
            XCTAssertNotNil(key, "no \(name) key")
            XCTAssertEqual(key?.label, label, "\(name) is named wrongly")
        }
    }

    @MainActor
    func testTheKeysAreInOrderLeftToRightWithPowerLast() {
        let app = launch()
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        let tree = tree(app)
        let keys = Self.order.compactMap { entry("key-bar-\($0)", in: tree) }
        XCTAssertEqual(keys.count, 6)
        for (left, right) in zip(keys, keys.dropFirst()) {
            XCTAssertLessThan(
                left.frame.minX, right.frame.minX, "\(left.identifier) is not left of \(right.identifier)")
        }
        // The tree, which VoiceOver follows after Android's screen, lists them the same way.
        let indexes = (["guest-display"] + Self.order.map { "key-bar-\($0)" }).map { id in
            tree.firstIndex { $0.identifier == id } ?? -1
        }
        XCTAssertFalse(indexes.contains(-1), "an element is missing from the tree: \(indexes)")
        XCTAssertEqual(indexes, indexes.sorted(), "the tree's order is not Android's screen, then the keys in order")
        XCTAssertEqual(keys.last?.identifier, "key-bar-power", "Power is not the last key")
    }

    @MainActor
    func testTheKeysAreAsTallAsTheRuleSaysAndSitAboveTheHomeIndicatorsBand() {
        // The band comes from a launch without VoiceOver.
        let plain = launch(voiceOver: false)
        let band = band(in: plain)
        let fullGuest = guest(in: plain)
        plain.terminate()

        let app = launch()
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        let tree = tree(app)
        let window = app.windows.firstMatch.frame
        for name in Self.order {
            guard let key = entry("key-bar-\(name)", in: tree) else { return XCTFail("no \(name) key") }
            XCTAssertEqual(key.frame.height, keyHeight, accuracy: 0.5, "\(name) is not \(keyHeight) points tall")
            XCTAssertEqual(
                key.frame.maxY, window.maxY - band - 12, accuracy: 0.5, "\(name) is not 12 points above the band")
        }
        XCTAssertGreaterThanOrEqual(window.maxY - band - (entry("key-bar-power", in: tree)?.frame.maxY ?? 0), 12)
        // Android's screen ends 4 points above the keys: it gave way by the bar's room.
        let screen = guest(in: app)
        guard !pad else {
            // The iPad's picture is no rectangle to measure; `KeyBar.guest` holds the exact figure.
            return XCTAssertLessThan(screen.height, fullGuest.height - 60, "Android's screen did not give way")
        }
        XCTAssertEqual(
            screen.maxY, window.maxY - band - 12 - keyHeight - 4, accuracy: 0.5, "Android's screen did not give way")
        XCTAssertEqual(screen.minY, fullGuest.minY, accuracy: 0.5, "Android's screen moved at the top")
        XCTAssertLessThanOrEqual(screen.width, window.width + 0.5, "Android's screen is wider than the window")
    }

    @MainActor
    func testTheKeysShareTheWidthAndPowerStandsApart() {
        let app = launch()
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        let tree = tree(app)
        let keys = Self.order.compactMap { entry("key-bar-\($0)", in: tree)?.frame }
        XCTAssertEqual(keys.count, 6)
        for key in keys { XCTAssertEqual(key.width, keys[0].width, accuracy: 1, "the keys are not equally wide") }
        for index in 1..<keys.count {
            let between = keys[index].minX - keys[index - 1].maxX
            let expected: CGFloat = index == keys.count - 1 ? 12 : 4
            XCTAssertEqual(between, expected, accuracy: 0.5, "the gap before \(Self.order[index]) is not \(expected)")
        }
        let window = app.windows.firstMatch.frame
        XCTAssertEqual(keys[0].minX, 8, accuracy: 1, "the bar does not start 8 points in")
        XCTAssertEqual(window.maxX - keys[5].maxX, 8, accuracy: 1, "the bar does not end 8 points in")
    }

    // MARK: What each key says

    @MainActor
    func testTheKeysAreButtonsAndVolumeAdjusts() {
        let app = launch()
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        for name in ["back", "home", "overview", "settings", "power"] {
            XCTAssertTrue(app.buttons["key-bar-\(name)"].exists, "\(name) is not a button")
        }
        // Volume is one element that is not a button. XCTest cannot read traits: that it is adjustable
        // (and steps Android's volume) is asserted in the hosted `KeyBarAccessibilityTests`.
        let volume = any("key-bar-volume", in: app)
        XCTAssertTrue(volume.exists, "no Volume key")
        XCTAssertFalse(app.buttons["key-bar-volume"].exists, "Volume is a plain button")
        XCTAssertEqual(
            app.descendants(matching: .any).matching(identifier: "key-bar-volume").count, 1,
            "Volume is more than one element")
    }

    @MainActor
    func testVolumeSaysAndroidsLevel() {
        let app = launch()
        let volume = any("key-bar-volume", in: app)
        XCTAssertTrue(volume.waitForExistence(timeout: 20), "no Volume key")
        // The preview's Android starts at 9 of 15.
        let says = expectation(for: NSPredicate(format: "value == %@", "60%"), evaluatedWith: volume)
        wait(for: [says], timeout: 20)
    }

    // MARK: Without VoiceOver

    @MainActor
    func testWithoutVoiceOverTheSideKeysAndTheFullScreenStay() {
        let app = launch(voiceOver: false)
        XCTAssertTrue(any("side-keys", in: app).waitForExistence(timeout: 20), "no side keys")
        XCTAssertFalse(any("key-bar", in: app).exists, "the bar shows without VoiceOver")
        let window = app.windows.firstMatch.frame
        let screen = guest(in: app)
        // Nothing but the home indicator's band is taken from the guest's foot (an iPad's picture reaches
        // past it, so only an iPhone's frame says so).
        if !pad { XCTAssertGreaterThanOrEqual(screen.maxY, window.maxY - 40, "Android's screen gave way") }
        XCTAssertGreaterThan(screen.height, window.height * 0.8)
    }

    // MARK: Kept for the run

    @MainActor
    func testTheSpaceIsKeptWhenVoiceOverStops() {
        // The stand-in stops VoiceOver six seconds in.
        let app = launch(extra: ["-keyBarVoiceOverFlips", "6"])
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        let before = guest(in: app)
        sleep(9)
        XCTAssertTrue(any("key-bar", in: app).exists, "the bar went away with VoiceOver")
        XCTAssertFalse(any("side-keys", in: app).exists, "the side keys came back")
        XCTAssertEqual(guest(in: app), before, "Android's screen was resized when VoiceOver stopped")
    }

    @MainActor
    func testARunThatBeganWithoutVoiceOverIsResizedOnceAndThenKeepsTheSpace() {
        // VoiceOver starts ten seconds in and stops again ten seconds later.
        let app = launch(voiceOver: false, extra: ["-keyBarVoiceOverFlips", "10,20"])
        XCTAssertTrue(any("side-keys", in: app).waitForExistence(timeout: 20), "no side keys")
        let full = guest(in: app)
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 25), "the bar did not come with VoiceOver")
        let given = guest(in: app)
        XCTAssertLessThan(given.height, full.height - 60, "Android's screen did not give way")
        if !pad { XCTAssertEqual(given.minY, full.minY, accuracy: 0.5, "Android's screen moved at the top") }
        sleep(14)
        XCTAssertTrue(any("key-bar", in: app).exists, "the bar went away with VoiceOver")
        XCTAssertEqual(guest(in: app), given, "Android's screen was resized again")
    }

    // MARK: Recovery

    @MainActor
    func testRecoverysBarIsPowerUpDownAndSettings() {
        let app = launch("recovery")
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        let tree = tree(app)
        let wanted = [("power", "Power"), ("up", "Up"), ("down", "Down"), ("settings", "Settings")]
        let keys = wanted.compactMap { entry("key-bar-\($0.0)", in: tree) }
        XCTAssertEqual(keys.map(\.label), wanted.map(\.1))
        for (left, right) in zip(keys, keys.dropFirst()) {
            XCTAssertLessThan(left.frame.minX, right.frame.minX)
        }
        for name in ["back", "home", "overview", "volume"] {
            XCTAssertNil(entry("key-bar-\(name)", in: tree), "Recovery has \(name)")
        }
        // Power is first here, with the wide gap after it.
        XCTAssertEqual(keys[1].frame.minX - keys[0].frame.maxX, 12, accuracy: 0.5)
        XCTAssertEqual(keys[0].frame.height, keyHeight, accuracy: 0.5)
    }

    // MARK: How the keys look

    @MainActor
    func testTheKeysDrawTheirNamesOnOneBaseline() {
        let app = launch()
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        // The symbols differ in height; the names are under them in one line all the same.
        var names: [CGRect] = []
        for (name, label) in zip(Self.order, Self.labels) {
            let text = any("key-bar-\(name)", in: app).staticTexts[label]
            XCTAssertTrue(text.exists, "\(name) draws no name")
            names.append(text.frame)
        }
        XCTAssertEqual(names.count, 6)
        for frame in names.dropFirst() {
            XCTAssertEqual(frame.minY, names[0].minY, accuracy: 0.5, "the names are not on one baseline")
            XCTAssertEqual(frame.height, names[0].height, accuracy: 0.5, "the names are not as tall")
        }
    }

    @MainActor
    func testTheBarsPictureOfAndroidHasItsPillAndNoButtonRow() {
        let bar = launch()
        XCTAssertTrue(any("key-bar", in: bar).waitForExistence(timeout: 20), "no key bar")
        XCTAssertTrue(any("android-navigation-gestures", in: bar).exists, "Android's pill is missing")
        XCTAssertFalse(any("android-navigation-buttons", in: bar).exists, "Android shows its button row")
        bar.terminate()
        let sideKeys = launch(voiceOver: false)
        XCTAssertTrue(any("side-keys", in: sideKeys).waitForExistence(timeout: 20), "no side keys")
        XCTAssertTrue(any("android-navigation-buttons", in: sideKeys).exists, "Android's buttons are missing")
    }

    // MARK: Volume without VoiceOver

    /// The level Volume says, as a percentage.
    @MainActor
    private func level(_ volume: XCUIElement) -> Int? {
        (volume.value as? String).flatMap { Int($0.trimmingCharacters(in: CharacterSet(charactersIn: "% "))) }
    }

    @MainActor
    private func slide(_ volume: XCUIElement, from: CGFloat, to: CGFloat) {
        volume.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: from))
            .press(forDuration: 0.05, thenDragTo: volume.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: to)))
    }

    /// A slide of `up` points (negative: down). Steps are counted in points, and the iPad's key is taller.
    @MainActor
    private func slide(_ volume: XCUIElement, from: CGFloat, up points: CGFloat) {
        let start = volume.coordinate(withNormalizedOffset: CGVector(dx: 0.5, dy: from))
        start.press(forDuration: 0.05, thenDragTo: start.withOffset(CGVector(dx: 0, dy: -points)))
    }

    @MainActor
    private func waitForLevel(_ volume: XCUIElement, _ condition: @escaping (Int) -> Bool, _ message: String) {
        let deadline = Date().addingTimeInterval(15)
        while Date() < deadline {
            if let level = level(volume), condition(level) { return }
            Thread.sleep(forTimeInterval: 0.25)
        }
        XCTFail("\(message): Volume says \(volume.value as? String ?? "nothing")")
    }

    /// The level Android's own volume panel shows ("9 of 15"), while it is up.
    @MainActor
    private func panelLevel(in app: XCUIApplication) -> Int? {
        let panel = any("guest-volume-panel", in: app)
        guard panel.exists else { return nil }
        return (panel.value as? String).flatMap { $0.split(separator: " ").first.flatMap { Int($0) } }
    }

    @MainActor
    private func waitForPanel(
        in app: XCUIApplication, _ condition: @escaping (Int) -> Bool, _ message: String
    ) -> Int {
        let deadline = Date().addingTimeInterval(15)
        while Date() < deadline {
            if let level = panelLevel(in: app), condition(level) { return level }
            Thread.sleep(forTimeInterval: 0.25)
        }
        XCTFail("\(message): the panel says \(panelLevel(in: app).map(String.init) ?? "nothing")")
        return 0
    }

    @MainActor
    func testWithoutVoiceOverASlideOnVolumePressesTheKeyDevicesVolumeKey() {
        // VoiceOver is on as the run begins and stops two seconds in: the run keeps the bar.
        let app = launch(extra: ["-keyBarVoiceOverFlips", "2"])
        let volume = any("key-bar-volume", in: app)
        XCTAssertTrue(volume.waitForExistence(timeout: 20), "no Volume key")
        waitForLevel(volume, { $0 == 60 }, "the preview's Android starts at 9 of 15")
        sleep(4)
        XCTAssertTrue(any("key-bar", in: app).exists, "the bar went away with VoiceOver")
        XCTAssertNil(panelLevel(in: app), "Android's volume panel is up before any key")
        // A slide up is a press of the volume key: Android shows its own panel, louder. The further it goes
        // the more presses.
        slide(volume, from: 0.9, to: 0.7)
        let raised = waitForPanel(in: app, { $0 > 9 }, "a short slide up did not raise Android's volume")
        slide(volume, from: 0.1, to: 0.9)
        _ = waitForPanel(in: app, { $0 < raised }, "a slide down did not lower Android's volume")
        // The key's own value is the channel's, and the channel was not used: it keeps what it last read.
        XCTAssertEqual(level(volume), 60, "the key reads a level that nothing read back")
    }

    @MainActor
    func testAQuickSlideMovesAndroidByAsManyStepsAsItCounts() {
        // The preview's Android drops volume keys as Android does: those that find its panel hidden and the
        // ones that come in the half second after.
        let app = launch(extra: ["-keyBarVoiceOverFlips", "2", "-keyBarVolumeDrops", "YES"])
        let volume = any("key-bar-volume", in: app)
        XCTAssertTrue(volume.waitForExistence(timeout: 20), "no Volume key")
        waitForLevel(volume, { $0 == 60 }, "the preview's Android starts at 9 of 15")
        sleep(4)
        // 78 points up are five steps (8 for the first, 16 for each after it), from 9 of 15.
        slide(volume, from: 0.9, up: 78)
        _ = waitForPanel(in: app, { $0 == 14 }, "a quick slide of five steps did not come to 14 of 15")
        // 50 points down are three.
        slide(volume, from: 0.1, up: -50)
        _ = waitForPanel(in: app, { $0 == 11 }, "a slide of three steps down did not come to 11 of 15")
    }

    @MainActor
    func testWhileSomethingPlaysASlidesStepsGoAsTheyAreCounted() {
        // The app is told that something plays while the preview's Android drops keys all the same: steps that are
        // sent as they are counted are lost, where the paced way would bring all five.
        let app = launch(extra: [
            "-keyBarVoiceOverFlips", "2", "-keyBarVolumeDrops", "YES", "-keyBarAndroidPlays", "YES",
        ])
        let volume = any("key-bar-volume", in: app)
        XCTAssertTrue(volume.waitForExistence(timeout: 20), "no Volume key")
        waitForLevel(volume, { $0 == 60 }, "the preview's Android starts at 9 of 15")
        sleep(4)
        slide(volume, from: 0.9, up: 78)
        var seen: Set<Int> = []
        let deadline = Date().addingTimeInterval(3)
        while Date() < deadline {
            if let level = panelLevel(in: app) { seen.insert(level) }
            Thread.sleep(forTimeInterval: 0.25)
        }
        XCTAssertEqual(seen, [9], "the steps waited for the panel")
    }

    @MainActor
    func testWithVoiceOverASlideOnVolumeDoesNothing() {
        let app = launch()
        let volume = any("key-bar-volume", in: app)
        XCTAssertTrue(volume.waitForExistence(timeout: 20), "no Volume key")
        waitForLevel(volume, { $0 == 60 }, "the preview's Android starts at 9 of 15")
        slide(volume, from: 0.9, to: 0.1)
        sleep(3)
        XCTAssertEqual(level(volume), 60, "a slide moved Volume while VoiceOver runs")
    }

    // MARK: The keyboard

    @MainActor
    func testTheBarStaysWhereItIsWhileTheKeyboardIsUp() throws {
        let app = launch("sms-bar-typing")
        guard app.keyboards.firstMatch.waitForExistence(timeout: 20) else {
            throw XCTSkip("the Simulator shows no software keyboard (a hardware keyboard is connected)")
        }
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        let window = app.windows.firstMatch.frame
        let power = try XCTUnwrap(entry("key-bar-power", in: tree(app)))
        // Riding the keyboard they would sit at its top, a third of the screen higher; they stay at the foot, above
        // the home indicator's band alone.
        XCTAssertGreaterThan(
            power.frame.maxY, window.maxY - 60, "the keys rose with the keyboard to \(power.frame.maxY)")
    }

    // MARK: iPad on its side

    @MainActor
    func testAnIPadOnItsSideKeepsTheRule() throws {
        guard pad else { throw XCTSkip("an iPhone's interface stays portrait") }
        XCUIDevice.shared.orientation = .landscapeLeft
        addTeardownBlock {
            XCUIDevice.shared.orientation = .portrait
            // The next test starts upright only once the rotation has settled.
            Thread.sleep(forTimeInterval: 2)
        }
        let app = launch()
        XCTAssertTrue(any("key-bar", in: app).waitForExistence(timeout: 20), "no key bar")
        let band = band(in: app)
        let window = app.windows.firstMatch.frame
        XCTAssertGreaterThan(window.width, window.height, "the iPad is not on its side")
        let tree = tree(app)
        let keys = Self.order.compactMap { entry("key-bar-\($0)", in: tree)?.frame }
        XCTAssertEqual(keys.count, 6)
        for key in keys {
            XCTAssertEqual(key.height, 68, accuracy: 0.5)
            XCTAssertEqual(key.maxY, window.maxY - band - 12, accuracy: 0.5)
        }
        // How far Android's screen gives way on its side is `KeyBar.guest`'s, which the core and the
        // hosted tests hold: the preview's picture is no rectangle to measure there.
    }
}

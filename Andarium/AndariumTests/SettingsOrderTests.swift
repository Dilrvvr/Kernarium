// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The session's Settings starts with what a new person came for: Install APK
/// and the file browser, in that order, above the statistics, Performance, the
/// developer options and the diagnostics. Each keeps its own condition; what is not
/// offered leaves the view starting with what comes next.
@MainActor
@Suite(.serialized)
struct SettingsOrderTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    /// The rows that stand for each section, as the view labels them, in the
    /// order Settings draws the sections.
    private enum Row: String, CaseIterable {
        case install = "Install APK"
        case files = "Internal storage"
        case recoveryReboot = "Reboot to Android\u{2026}"
        case stats = "CPU"
        case performance = "When hot"
        case developer = "ADB over network"
        case portForwarding = "Port forwarding"
        case localDiscovery = "Find devices on Wi-Fi"
        case diagnostics = "Create bug report"
        case recoveryLog = "Save recovery log"
    }

    private func model(
        capabilities: Capabilities = .device, browser: Bool = true, mode: StartMode = .normal,
        portForwarding: Bool = false,
        localDiscovery: Bool = false
    ) -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: capabilities, createRequirementBytes: 1
        )
        model.driver = StubDriver(plan: .normal)
        if portForwarding { model.scriptedPortForwarding = ScriptedPortForwarding() }
        if localDiscovery { model.scriptedLocalDiscovery = ScriptedLocalDiscovery() }
        model.refreshPlan()
        if browser {
            model.fileBrowser = FileBrowserModel(backend: FileBrowserModelTests.ScriptedBackend(), center: NotificationCenter())
        }
        model.start(mode)
        model.finishBoot(mode == .recovery ? .recovery : .normal)
        return model
    }

    /// An accessibility element as Settings draws it.
    private typealias Element = (
        label: String, value: String?, frame: CGRect, button: Bool, element: Bool, node: NSObject
    )

    private static func elements(in root: UIView) -> [Element] {
        var found: [Element] = []
        for node in ScreenTree.distinctNodes(in: root) {
            if let label = node.accessibilityLabel, !label.isEmpty {
                found.append((
                    label, node.accessibilityValue, node.accessibilityFrame, node.accessibilityTraits.contains(.button),
                    node.isAccessibilityElement, node))
            }
        }
        return found
    }

    /// Settings drawn in a view tall enough to draw every section, for as long
    /// as `body` runs.
    private func hosted<Result>(
        _ model: AppModel, voiceOver: Bool = false, _ body: (UIView) async throws -> Result
    ) async throws -> Result {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let settings = UIHostingController(
            rootView: SessionSettingsSheet(large: true, voiceOver: voiceOver).environment(model))
        container.addChild(settings)
        settings.view.frame = CGRect(x: 0, y: 0, width: 390, height: 2600)
        container.view.addSubview(settings.view)
        settings.didMove(toParent: container)
        defer {
            settings.willMove(toParent: nil)
            settings.view.removeFromSuperview()
            settings.removeFromParent()
        }
        return try await body(settings.view)
    }

    /// What `view` draws once it has settled: each accessibility element with
    /// its label, frame and whether it is a button, top to bottom.
    private func settledElements(of view: UIView, within seconds: Int = 10) async throws -> [Element] {
        var found: [Element] = []
        var steady = 0
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline, steady < 4 {
            try await Task.sleep(for: .milliseconds(250))
            view.setNeedsLayout()
            view.layoutIfNeeded()
            let elements = Self.elements(in: view).sorted { $0.frame.minY < $1.frame.minY }
            // The view has settled when it draws the same elements four times running.
            steady = !elements.isEmpty && elements.map(\.label) == found.map(\.label) ? steady + 1 : 0
            found = elements
        }
        return found
    }

    /// What Settings draws once it has settled.
    private func settled(of model: AppModel) async throws -> [Element] {
        try await hosted(model) { try await settledElements(of: $0) }
    }

    /// The rows Settings draws, top to bottom.
    private func rows(of model: AppModel) async throws -> [Row] {
        var found: [Row] = []
        for element in try await settled(of: model) {
            guard let row = Row.allCases.first(where: { element.label.contains($0.rawValue) }), !found.contains(row)
            else { continue }
            found.append(row)
        }
        return found
    }

    @Test func installApkAndTheFileBrowserComeFirstInThatOrder() async throws {
        let order = try await rows(of: model())
        #expect(order == [.install, .files, .stats, .performance, .developer, .diagnostics], "Settings draws \(order)")
    }

    @Test func theViewStartsWithWhatIsOfferedWhenASectionIsNot() async throws {
        var noInstall = Capabilities.device
        noInstall.apkInstall = false
        #expect(try await rows(of: model(capabilities: noInstall)) == [.files, .stats, .performance, .developer, .diagnostics])
        var noFiles = Capabilities.device
        noFiles.guestFiles = false
        #expect(try await rows(of: model(capabilities: noFiles)) == [.install, .stats, .performance, .developer, .diagnostics])
        // No browser available: the file browser's section is not drawn.
        #expect(try await rows(of: model(browser: false)) == [.install, .stats, .performance, .developer, .diagnostics])
        var neither = Capabilities.device
        neither.apkInstall = false
        neither.guestFiles = false
        #expect(try await rows(of: model(capabilities: neither)) == [.stats, .performance, .developer, .diagnostics])
    }

    /// While VoiceOver runs, the screen reader's switch follows the sections of the apps and files,
    /// a few flicks in. Without it the switch stays below the diagnostics.
    @Test(arguments: [true, false])
    func theScreenReadersSwitchFollowsTheFirstSectionsWhileVoiceOverRuns(voiceOver: Bool) async throws {
        let labels = try await hosted(model(), voiceOver: voiceOver) { try await settledElements(of: $0) }.map(\.label)
        func index(_ text: String) throws -> Int {
            try #require(labels.firstIndex { $0.contains(text) }, "no \(text) in \(labels)")
        }
        let files = try index(Row.files.rawValue)
        let reader = try index(ScreenReaderWords.title)
        let stats = try index(Row.stats.rawValue)
        let diagnostics = try index(Row.diagnostics.rawValue)
        #expect(voiceOver ? files < reader && reader < stats : diagnostics < reader, "Settings draws \(labels)")
    }

    /// Port forwarding is the first row of the developer options' second group,
    /// below ADB over network and above the diagnostics, and only where the
    /// run's runtime carries it.
    @Test func thePortForwardingEntryStandsBelowAdbOverNetworkWhereTheRuntimeCarriesIt() async throws {
        let offered = try await rows(of: model(portForwarding: true))
        #expect(
            offered == [.install, .files, .stats, .performance, .developer, .portForwarding, .diagnostics], "Settings draws \(offered)")
        let none = try await rows(of: model())
        #expect(!none.contains(.portForwarding), "a runtime without port forwarding is offered none: \(none)")
        // Without ADB over network the group still opens with the entry, under its own header.
        var noAdb = Capabilities.device
        noAdb.adbOverNetwork = false
        let alone = try await rows(of: model(capabilities: noAdb, portForwarding: true))
        #expect(alone.contains(.portForwarding) && !alone.contains(.developer), "Settings draws \(alone)")
    }

    /// The device search's switch stands below port forwarding in the developer
    /// options' second group, and only where the run's runtime carries the
    /// search.
    @Test func theDeviceSearchStandsBelowPortForwardingWhereTheRuntimeCarriesIt() async throws {
        let offered = try await rows(of: model(portForwarding: true, localDiscovery: true))
        #expect(
            offered == [
                .install, .files, .stats, .performance, .developer, .portForwarding, .localDiscovery, .diagnostics,
            ],
            "Settings draws \(offered)")
        let none = try await rows(of: model(portForwarding: true))
        #expect(!none.contains(.localDiscovery), "a runtime without the search is offered none: \(none)")
        var noAdb = Capabilities.device
        noAdb.adbOverNetwork = false
        let alone = try await rows(of: model(capabilities: noAdb, localDiscovery: true))
        #expect(alone.contains(.localDiscovery) && !alone.contains(.developer), "Settings draws \(alone)")
    }

    /// ADB over network, on, shows the command for an app on the device itself
    /// whether or not the device has a Wi-Fi address; the computer's command
    /// needs the address, and with none the row says so.
    @Test func theCommandForAnAppOnTheDeviceShowsWheneverTheSwitchIsOn() async throws {
        func labels(adb: Bool, address: String?) async throws -> [String] {
            let model = model()
            let driver = try #require(model.driver as? StubDriver)
            driver.address = address
            model.session.adb = adb
            model.session.adbAddress = adb ? address : nil
            return try await settled(of: model).map(\.label)
        }
        func has(_ labels: [String], _ text: String) -> Bool { labels.contains { $0.contains(text) } }
        for address in ["192.0.2.23", nil] {
            let on = try await labels(adb: true, address: address)
            #expect(has(on, "In an app on this device, run:"), "address \(address ?? "none"): \(on)")
            #expect(has(on, "adb connect 127.0.0.1:5555"), "address \(address ?? "none"): \(on)")
            #expect(has(on, "On a computer on the same network, run:") == (address != nil))
            #expect(has(on, "adb connect \(address ?? "-"):5555") == (address != nil))
            #expect(has(on, "Only apps on this device can connect") == (address == nil))
        }
        let off = try await labels(adb: false, address: "192.0.2.23")
        #expect(!has(off, "adb connect"), "the commands are shown only while the switch is on: \(off)")
        #expect(!has(off, "In an app on this device, run:"))
    }

    /// Start with Android is drawn while ADB over network is off and a press
    /// changes it, whichever way it stands.
    @Test func startWithAndroidCanBeChangedWhileAdbOverNetworkIsOff() async throws {
        for keep in [false, true] {
            let model = model()
            model.guest?.keepAdbOverNetwork = keep
            model.session.usbDebugging = true
            try await hosted(model) { view in
                let drawn = try await settledElements(of: view)
                let toggle = try #require(
                    drawn.first { $0.label == "Start with Android" && $0.element }, "\(drawn.map(\.label))")
                #expect(!toggle.node.accessibilityTraits.contains(.notEnabled))
                #expect(toggle.node.accessibilityActivate(), "the press did nothing")
                try await Task.sleep(for: .milliseconds(300))
                #expect(model.keepsAdbOverNetwork == !keep && !model.session.adb)
            }
        }
    }

    /// Start with Android stands directly under ADB over network, above the
    /// commands, so that the half-height sheet of the alert's button shows both.
    @Test func startWithAndroidStandsAboveTheCommands() async throws {
        let model = model()
        model.session.adb = true
        model.session.adbAddress = "192.0.2.23"
        let labels = try await settled(of: model).map(\.label)
        #expect(readingOrder(["ADB over network", "Start with Android", "run:"], in: labels) != nil, "\(labels)")
    }

    /// With Start with Android set, the words under ADB over network say, on and
    /// off, what ends the turning on at each start.
    @Test(arguments: [true, false]) func theWordsUnderAdbSayWhatEndsStartWithAndroid(on: Bool) async throws {
        let model = model()
        model.guest?.keepAdbOverNetwork = true
        model.session.usbDebugging = true
        model.session.adb = on
        let first =
            on
            ? "Android asks before a new computer or app connects."
            : "Lets a computer on your network, or an app on this device, connect with adb."
        let words =
            first
            + " ADB over network turns on each time Android starts until USB debugging or Start with Android is turned off."
        let labels = try await settled(of: model).map(\.label)
        #expect(labels.contains(words), "\(labels)")
    }

    /// Recovery has no boot of Android for the choice to act at.
    @Test func recoveryHasNoStartWithAndroidSwitch() async throws {
        let recoveryModel = model(mode: .recovery)
        recoveryModel.guest?.keepAdbOverNetwork = true
        recoveryModel.setAdbOverNetwork(true)
        let labels = try await settled(of: recoveryModel).map(\.label)
        #expect(
            labels.contains("ADB over network") && !labels.contains { $0.contains("Start with Android") }, "\(labels)")
    }

    /// Each command row has its own copy button: pressing one shows Copied on
    /// that row alone, and the other still offers Copy command. The buttons
    /// are told apart by the command each carries as its value.
    @Test func copyingOneCommandShowsCopiedOnThatRowOnly() async throws {
        let model = model()
        let driver = try #require(model.driver as? StubDriver)
        driver.address = "192.0.2.23"
        model.session.adb = true
        model.session.adbAddress = "192.0.2.23"
        let onDevice = "adb connect 127.0.0.1:5555"
        let computer = "adb connect 192.0.2.23:5555"
        try await hosted(model) { view in
            // Read at once: the feedback lasts 1.6 seconds, and settling takes about one.
            @MainActor func buttons() -> [Element] {
                Self.elements(in: view).filter { $0.button && [onDevice, computer].contains($0.value ?? "") }
            }
            func labels(_ buttons: [Element]) -> [String: String] {
                Dictionary(buttons.map { ($0.value ?? "", $0.label) }, uniquingKeysWith: { _, last in last })
            }
            _ = try await settledElements(of: view)
            let before = buttons()
            #expect(labels(before) == [onDevice: "Copy command", computer: "Copy command"], "\(labels(before))")
            let device = try #require(before.first { $0.value == onDevice })
            #expect(device.node.accessibilityActivate(), "the press did nothing")
            try await Task.sleep(for: .milliseconds(300))
            let after = labels(buttons())
            #expect(after == [onDevice: "Copied", computer: "Copy command"], "\(after)")
            // Pressing the other one moves the feedback; it does not show on both.
            let other = try #require(buttons().first { $0.value == computer })
            #expect(other.node.accessibilityActivate())
            try await Task.sleep(for: .milliseconds(300))
            let moved = labels(buttons())
            #expect(moved == [onDevice: "Copy command", computer: "Copied"], "\(moved)")
            // And it ends by itself.
            try await Task.sleep(for: .seconds(2))
            let ended = labels(buttons())
            #expect(ended == [onDevice: "Copy command", computer: "Copy command"], "\(ended)")
        }
    }

    /// In Recovery with the USB access, `adb connect 127.0.0.1:5555` stands under two headings, "Over USB
    /// from a computer" and "In an app on this device". A press of Copy on one ticks that row, not both.
    @Test func copyingACommandThatStandsUnderTwoHeadingsTicksOnlyTheRowPressed() async throws {
        let recoveryModel = model(mode: .recovery)
        recoveryModel.setAdbOverNetwork(true)
        let command = "adb connect 127.0.0.1:5555"
        try await hosted(recoveryModel) { view in
            // The rows top to bottom; read at once, as the feedback lasts 1.6 seconds.
            @MainActor func rows() -> [Element] {
                Self.elements(in: view).filter { $0.button && $0.value == command }
                    .sorted { $0.frame.minY < $1.frame.minY }
            }
            @MainActor func labels() -> [String] { rows().map(\.label) }
            _ = try await settledElements(of: view)
            #expect(labels() == ["Copy command", "Copy command"], "\(labels())")
            #expect(rows()[0].node.accessibilityActivate(), "the press did nothing")
            try await Task.sleep(for: .milliseconds(300))
            #expect(labels() == ["Copied", "Copy command"], "pressing the first row: \(labels())")
            #expect(rows()[1].node.accessibilityActivate(), "the second press did nothing")
            try await Task.sleep(for: .milliseconds(300))
            #expect(labels() == ["Copy command", "Copied"], "pressing the second row: \(labels())")
        }
    }

    /// Recovery offers Recovery actions, Stats (without Frame rate), Developer
    /// (ADB over network, defaulting to loopback with opt-in local-network
    /// access), and Save recovery log, while omitting Install APK, file
    /// browser, Performance, Create bug report, and Send feedback.
    @Test func recoveryOffersRecoverySectionsInOrder() async throws {
        let recoveryModel = model(mode: .recovery)
        let order = try await rows(of: recoveryModel)
        #expect(
            order == [.recoveryReboot, .stats, .developer, .recoveryLog],
            "Settings draws \(order)")
        let labels = try await settled(of: recoveryModel).map(\.label)
        #expect(!labels.contains { $0.contains("Frame rate") }, "Recovery omits Frame rate: \(labels)")
        #expect(!labels.contains { $0.contains("Sideload ZIP") }, "Recovery omits Sideload ZIP: \(labels)")
        #expect(!labels.contains { $0.contains("Send feedback") }, "Recovery omits Send feedback: \(labels)")

        // Switching ADB over network on in Recovery defaults to loopback-only.
        recoveryModel.setAdbOverNetwork(true)
        let loopbackLabels = try await settled(of: recoveryModel).map(\.label)
        #expect(loopbackLabels.contains { $0.contains("iproxy 5555 5555") }, "\(loopbackLabels)")
        #expect(loopbackLabels.contains { $0.contains("adb connect 127.0.0.1:5555") }, "\(loopbackLabels)")
        #expect(!loopbackLabels.contains { $0.contains("adb connect 192.0.2.23:5555") }, "\(loopbackLabels)")

        // Switching to local network shows the disclosure and LAN command.
        recoveryModel.setRecoveryAdbScope(.allInterfaces)
        let lanLabels = try await settled(of: recoveryModel).map(\.label)
        #expect(lanLabels.contains { $0.contains("without confirmation") }, "\(lanLabels)")
        #expect(lanLabels.contains { $0.contains("adb connect 192.0.2.23:5555") }, "\(lanLabels)")
    }

    /// Where each of `fragments` first comes in `labels` after the one before it, or nil for the first that does
    /// not come: the order VoiceOver reads them in, whatever else (the copy buttons) lies between.
    private func readingOrder(_ fragments: [String], in labels: [String]) -> [Int]? {
        var found: [Int] = []
        var from = 0
        for fragment in fragments {
            guard let index = labels[from...].firstIndex(where: { $0.contains(fragment) }) else { return nil }
            found.append(index)
            from = index + 1
        }
        return found
    }

    /// The Recovery section is two groups under one heading: the reboots, then Power off and Force stop,
    /// with no heading for the second group and no sentence under the section; Stats follows at once.
    @Test func theRecoverySectionIsTwoGroupsAndNothingIsWrittenUnderIt() async throws {
        let elements = try await settled(of: model(mode: .recovery))
        // The hosted list's own scroll bar is not part of the screen.
        let labels = elements.map(\.label).filter { !$0.hasPrefix("Vertical scroll bar") }
        let titles = ["Reboot to Android\u{2026}", "Reboot to Recovery\u{2026}", "Power off\u{2026}", "Force stop\u{2026}"]
        let heading = try #require(elements.first { $0.label == "Recovery" }, "no heading in \(labels)")
        #expect(heading.node.accessibilityTraits.contains(.header))
        let start = try #require(labels.firstIndex(of: "Recovery"))
        #expect(Array(labels[start...].prefix(6)) == ["Recovery"] + titles + ["Stats"], "Settings reads \(labels)")
        for title in titles {
            let row = try #require(elements.first { $0.label == title })
            #expect(row.button && row.element, "\(title) is not a button")
        }
        #expect(labels.filter { $0 == "Recovery" }.count == 1)
    }

    /// ADB over network in Recovery, switched on with the default access: the switch, Access, the one line
    /// for that access, a heading for each place and its commands, and the footer that says when it ends.
    @Test func recoveryAdbReadsSwitchAccessLineCommandsAndFooterInThatOrder() async throws {
        let recoveryModel = model(mode: .recovery)
        recoveryModel.setAdbOverNetwork(true)
        let labels = try await settled(of: recoveryModel).map(\.label)
        let order = readingOrder(
            [
                "ADB over network", "Access", "A computer over USB or an app on this device can connect without confirmation.",
                "Over USB from a computer, run:", "iproxy 5555 5555", "adb connect 127.0.0.1:5555",
                "In an app on this device, run:", "adb connect 127.0.0.1:5555",
                "ADB over network turns off when Recovery restarts or stops.",
            ], in: labels)
        #expect(order != nil, "Settings reads \(labels)")
        #expect(!labels.contains { $0.contains("Any device on your network") })
        #expect(!labels.contains { $0.contains("Then connect") })
    }

    /// Switched off, the section still says who can connect with the access chosen, and has no commands or
    /// footer. The Local network line is the one of the choice made, not the one of the default.
    @Test(arguments: [AdbBindScope.loopbackOnly, .allInterfaces])
    func recoveryAdbOffSaysWhoCanConnectAndNothingElse(scope: AdbBindScope) async throws {
        let recoveryModel = model(mode: .recovery)
        recoveryModel.session.recoveryAdbScope = scope
        let labels = try await settled(of: recoveryModel).map(\.label)
        let line = scope == .allInterfaces
            ? "Any device on your network can connect without confirmation."
            : "A computer over USB or an app on this device can connect without confirmation."
        #expect(readingOrder(["ADB over network", "Access", line], in: labels) != nil, "Settings reads \(labels)")
        #expect(!labels.contains { $0.contains("run:") || $0.contains("adb connect") || $0.contains("iproxy") })
        #expect(!labels.contains { $0.contains("turns off when Recovery restarts or stops") })
    }

    /// With Local network on, the computer's command is the one with the device's address, and the
    /// loopback group of the USB access is gone.
    @Test func recoveryAdbOnTheLocalNetworkNamesTheComputerAndTheDevice() async throws {
        let recoveryModel = model(mode: .recovery)
        recoveryModel.setRecoveryAdbScope(.allInterfaces)
        recoveryModel.setAdbOverNetwork(true)
        let labels = try await settled(of: recoveryModel).map(\.label)
        let order = readingOrder(
            [
                "ADB over network", "Access", "Any device on your network can connect without confirmation.",
                "On a computer on the same network, run:", "adb connect 192.0.2.23:5555",
                "In an app on this device, run:", "adb connect 127.0.0.1:5555",
                "ADB over network turns off when Recovery restarts or stops.",
            ], in: labels)
        #expect(order != nil, "Settings reads \(labels)")
        #expect(!labels.contains { $0.contains("iproxy") || $0.contains("Over USB from a computer") })
    }

    // MARK: Performance

    private let cools = "Games run at a lower frame rate while this device is hot."
    private let warning =
        "This device gets hotter, the battery drains faster, and iOS may close Andarium."
    private let hotLimited = "This device is hot. The frame rate is limited until it cools."
    private let hotUnlimited = "This device is hot. The frame rate is not limited."

    /// The footnote of Performance in its four states, in the English the
    /// suite runs in: what the limit does while it is on, the warning while it
    /// is off, and while the device is held hot (the heat is stated to the
    /// model, no device is heated) what is happening to the frame rate.
    @Test func theFootnoteSaysWhatTheLimitDoesAndWarnsWhileItIsOff() async throws {
        let on = model()
        let limited = try await settled(of: on).map(\.label)
        #expect(limited.contains(cools), "limit on: \(limited)")
        #expect(!limited.contains(warning))

        let off = model()
        off.setHeatLimit(false)
        let unlimited = try await settled(of: off).map(\.label)
        #expect(unlimited.contains(warning), "limit off: \(unlimited)")
        #expect(!unlimited.contains(cools))
    }

    @Test func whileTheDeviceIsHeldHotTheFootnoteSaysWhatTheFrameRateIs() async throws {
        let on = model()
        on.deviceHeatChanged(hot: true)
        let limited = try await settled(of: on).map(\.label)
        #expect(limited.contains(hotLimited), "hot, limit on: \(limited)")
        #expect(!limited.contains(cools) && !limited.contains(warning))

        let off = model()
        off.setHeatLimit(false)
        off.deviceHeatChanged(hot: true)
        let unlimited = try await settled(of: off).map(\.label)
        #expect(unlimited.contains(hotUnlimited), "hot, limit off: \(unlimited)")
        #expect(unlimited.contains(warning), "the warning stays while the limit is off and the device is hot")
        #expect(!unlimited.contains(hotLimited))
    }

    /// "120 Hz" is in the Display sheet on Home (`DisplaySheetTests`), so that
    /// the guest's configuration is in one place: Settings, which a run opens,
    /// has no row of it on any screen, and its footnote is gone with it.
    @Test func settingsHasNoHundredAndTwentyHertzRowOnAnyScreen() async throws {
        for maximum in [60, 120] {
            let model = model()
            model.screenDidChange(nativeScale: 3, maximumFramesPerSecond: maximum)
            let labels = try await settled(of: model).map(\.label)
            #expect(labels.contains("When hot"), "Performance is still there at \(maximum) Hz: \(labels)")
            #expect(
                !labels.contains { $0.hasPrefix("120 Hz") || $0.contains("Smoother motion") },
                "Settings still has the 120 Hz row at \(maximum) Hz: \(labels)")
        }
    }

    /// The Location switch is on Home, between runs and in a run alike: the
    /// session's Settings has no row of it, not while Android asks for the
    /// location either (the notice over the session has the Turn On).
    @Test func settingsHasNoLocationRowEvenWhileAndroidAsksForTheLocation() async throws {
        let model = model()
        model.locationReceiverChanged(true)
        #expect(model.locationBanner == .off, "Android is asking and the host does not answer")
        let labels = try await settled(of: model).map(\.label)
        #expect(labels.contains("When hot"), "Settings is drawn: \(labels)")
        #expect(
            !labels.contains { $0.hasPrefix("Location") || $0 == "Capabilities" || $0.contains("asking for the location") },
            "Settings has a Location row: \(labels)")
    }

    /// The side keys' row is one stop for VoiceOver: the slider, which carries
    /// the row's title and its value; the line above it adds no second stop.
    /// Settings is hosted twice, because a hide that holds the first time must
    /// hold when the sheet is hosted again, as it is every time Settings opens.
    @Test func theSideKeysRowIsOneStopThatCarriesItsTitleAndValue() async throws {
        let title = "Side keys opacity when idle"
        let model = model()
        model.sideKeysIdleOpacity = 0.4
        for hosting in 1...2 {
            let elements = try await settled(of: model)
            let named = elements.filter { $0.label == title }
            let stops = named.filter(\.element)
            #expect(stops.count == 1, "hosting \(hosting): the row has \(stops.count) stops: \(named)")
            #expect(stops.first?.value == "40%", "hosting \(hosting)")
            #expect(
                !elements.contains { $0.element && $0.label == "40%" },
                "hosting \(hosting): the value is a stop of its own: \(elements)")
        }
    }

    @Test func theRowReadsItsNameAndItsValueAndFollowsTheChoice() async throws {
        let model = model()
        let on = try await settled(of: model)
        let row = try #require(on.first { $0.label == "When hot" }, "no When hot row")
        #expect(row.value == "Limit frame rate", "the row says \(row.value ?? "nothing")")
        model.setHeatLimit(false)
        let off = try await settled(of: model)
        let after = try #require(off.first { $0.label == "When hot" })
        #expect(after.value == "Full frame rate", "the row says \(after.value ?? "nothing")")
    }
}

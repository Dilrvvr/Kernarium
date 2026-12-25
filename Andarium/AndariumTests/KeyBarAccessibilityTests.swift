// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// What VoiceOver is told by the key bar (`SideKeysBar`): the keys in order, each a button, Volume one
/// adjustable element, Power's hint and its "Power menu" action, and what each key does. XCUITest cannot
/// read hints, traits or actions, so they are asserted here, on the bar hosted at a real width. SwiftUI
/// publishes its accessibility elements only while application accessibility is on (the Simulator
/// preference `ApplicationAccessibilityEnabled`, as `Kernarium/scripts/run-ios-simulator-tests.sh` sets
/// it); without it the bar has no elements and these tests fail, saying why.
@MainActor
struct KeyBarAccessibilityTests {
    private final class Log {
        var calls: [String] = []
    }

    private func actions(_ log: Log) -> SideKeyActions {
        SideKeyActions(
            power: { log.calls.append("power") }, powerHold: { log.calls.append("powerHold") },
            volumeUp: { log.calls.append("volumeUp") }, volumeDown: { log.calls.append("volumeDown") },
            back: { log.calls.append("back") }, home: { log.calls.append("home") },
            settings: { log.calls.append("settings") }, overview: { log.calls.append("overview") })
    }

    /// The bar's elements, in tree order, once SwiftUI has published them; nil if it never does.
    private func elements(
        recovery: Bool, log: Log, volume: KeyBarVolume? = nil, model: AppModel? = nil, in lease: HostWindow.Lease
    ) async -> [NSObject]? {
        let bar = SideKeysBar(recovery: recovery, actions: actions(log), volume: volume).frame(width: 390, height: 300)
        let controller = UIHostingController(
            rootView: AnyView(model.map { AnyView(bar.environment($0)) } ?? AnyView(bar)))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let expected = KeyBar.keys(recovery: recovery).count
        return await ScreenTree.eventually {
            let found = ScreenTree.nodes(in: controller.view).filter {
                $0.isAccessibilityElement && !($0.accessibilityLabel ?? "").isEmpty
            }
            return found.count >= expected ? found : nil
        }
    }

    private func labels(_ keys: [KeyBar.Key]) -> [String] { keys.map(\.label) }

    /// A running session's model, for the covers the text message bar tells the key bar of.
    private func running() -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
            createRequirementBytes: 1)
        model.phase = .running(.normal)
        return model
    }

    /// The names of the keys in the tree, in tree order. XCUITest lists hidden elements too, so this is read here.
    private func published(in view: UIView) -> [String] {
        let names = Set(labels(KeyBar.keys(recovery: false)))
        return ScreenTree.nodes(in: view).filter(\.isAccessibilityElement)
            .compactMap(\.accessibilityLabel).filter(names.contains)
    }

    /// Where the middle of each key lies across `window`.
    private func middles(in view: UIView, of window: UIWindow) -> [String: CGFloat] {
        ScreenTree.nodes(in: view).filter(\.isAccessibilityElement).reduce(into: [:]) { found, node in
            guard let name = node.accessibilityLabel else { return }
            found[name] = window.convert(node.accessibilityFrame, from: window.screen.coordinateSpace).midX
        }
    }

    @Test func aKeyUnderACoverIsNotInTheTree() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running()
        let bar = SideKeysBar(recovery: false, actions: actions(Log()), volume: nil).frame(width: 390, height: 300)
        let controller = ScreenTree.host(bar, model: model, in: lease)
        let all = labels(KeyBar.keys(recovery: false))
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view) == all })
        // Up to between the second and third key, so that Back and Home are under it. The keys are asked where
        // they are: a safe area can put the bar off the window's middle.
        let window = lease.window.bounds
        let places = middles(in: controller.view, of: lease.window)
        let second = try #require(places[all[1]])
        let third = try #require(places[all[2]])
        model.session.textMessage.open(sender: "Andarium")
        model.session.textBarCovers = [CGRect(x: 0, y: 0, width: (second + third) / 2, height: window.height)]
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view) == Array(all.dropFirst(2)) })
        model.session.textBarCovers = [window]
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view).isEmpty })
        model.session.textBarCovers = []
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view) == all })
        // A message bar that is closed covers nothing, whatever it left behind.
        model.session.textBarCovers = [window]
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view).isEmpty })
        #expect(model.session.openTextBarCovers == [window])
        _ = model.session.textMessage.close()
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view) == all })
        #expect(model.session.textBarCovers == [window])
        #expect(model.session.openTextBarCovers.isEmpty)
    }

    @Test func theOpenMessageBarTakesTheKeysUnderItOutOfTheTree() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running()
        // As the session screen lays the two out: the message bar over the key bar.
        let screen = SideKeysBar(recovery: false, actions: actions(Log()), volume: nil)
            .overlay(alignment: .bottom) { TextMessageBarOverlay() }
            .frame(width: 390, height: 700)
        let controller = ScreenTree.host(screen, model: model, in: lease)
        let all = labels(KeyBar.keys(recovery: false))
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view) == all })
        model.session.textMessage.open(sender: "Andarium")
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view).isEmpty })
        _ = model.session.textMessage.close()
        #expect(await ScreenTree.eventuallyTrue { model.session.textBarCovers.isEmpty })
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view) == all })
    }

    /// The keyboard notification of a keyboard at `frame` (the screen's space), as the system posts it.
    private func postKeyboard(_ frame: CGRect, on screen: UIScreen) {
        NotificationCenter.default.post(
            name: UIResponder.keyboardWillChangeFrameNotification, object: screen,
            userInfo: [
                UIResponder.keyboardFrameBeginUserInfoKey: NSValue(cgRect: .zero),
                UIResponder.keyboardFrameEndUserInfoKey: NSValue(cgRect: frame),
                UIResponder.keyboardIsLocalUserInfoKey: true,
            ])
    }

    /// While an iPad's keyboard is not docked the system may still end the message bar's space a keyboard's height
    /// short, with the keys in plain view under that line (`KeyBar.textBarCovers`). The band here is the padding
    /// under the bar's overlay, and the keyboard is the notification that the system posts.
    @Test func theBandAnUndockedKeyboardLeavesTakesNoKeyOutOfTheTree() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running()
        // Paused, so that no field takes the focus and no keyboard of the Simulator's own comes up.
        model.guestPausingForSpace(freeBytes: 100_000_000)
        model.session.textMessage.open(sender: "Andarium")
        let window = lease.window.bounds
        let foot = window.height - lease.window.safeAreaInsets.bottom
        let height: CGFloat = 300
        let band = height - lease.window.safeAreaInsets.bottom
        let screen = SideKeysBar(recovery: false, actions: actions(Log()), volume: nil)
            .overlay(alignment: .bottom) { TextMessageBarOverlay().padding(.bottom, band) }
        let controller = ScreenTree.host(screen, model: model, in: lease)
        let all = labels(KeyBar.keys(recovery: false))
        // With no undocked keyboard the space ends on a docked one, and the keys are under it.
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view).isEmpty })
        // A floating keyboard over the bar's place, clear of the keys: the bar goes above it, over none of them.
        let low = CGRect(x: window.midX - 150, y: foot - 90 - height, width: 300, height: height)
        postKeyboard(low, on: lease.window.screen)
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view) == all })
        // Floating high up, the bar rests at the bottom, over the keys.
        postKeyboard(CGRect(x: window.midX - 150, y: 80, width: 300, height: height), on: lease.window.screen)
        #expect(await ScreenTree.eventuallyTrue { published(in: controller.view).isEmpty })
    }

    @Test func theKeysAreReadInOrderWithPowerLast() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        guard let found = await elements(recovery: false, log: log, in: lease) else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        #expect(
            found.compactMap(\.accessibilityLabel) == labels([.back, .home, .overview, .volume, .settings, .power]))
        #expect(found.compactMap(\.accessibilityLabel).last == KeyBar.Key.power.label)
    }

    @Test func fiveKeysAreButtonsAndVolumeIsOneAdjustableElement() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        guard let found = await elements(recovery: false, log: log, in: lease) else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        for key in KeyBar.keys(recovery: false) {
            guard let node = found.first(where: { $0.accessibilityLabel == key.label }) else {
                Issue.record("no element for \(key.label)")
                continue
            }
            if key == .volume {
                #expect(node.accessibilityTraits.contains(.adjustable), "Volume is not adjustable")
                #expect(!node.accessibilityTraits.contains(.button), "Volume is also a button")
            } else {
                #expect(node.accessibilityTraits.contains(.button), "\(key.label) is not a button")
                #expect(!node.accessibilityTraits.contains(.adjustable), "\(key.label) is adjustable")
            }
        }
        #expect(
            found.filter { $0.accessibilityLabel == KeyBar.Key.volume.label }.count == 1,
            "Volume is more than one element")
    }

    @Test func eachKeyDoesItsOwnThing() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        guard let found = await elements(recovery: false, log: log, in: lease) else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        let expected: [(KeyBar.Key, String)] = [
            (.back, "back"), (.home, "home"), (.overview, "overview"), (.settings, "settings"), (.power, "power"),
        ]
        for (key, call) in expected {
            guard let node = found.first(where: { $0.accessibilityLabel == key.label }) else {
                Issue.record("no element for \(key.label)")
                continue
            }
            log.calls = []
            #expect(node.accessibilityActivate(), "\(key.label) did not take the double tap")
            #expect(log.calls == [call], "\(key.label) did \(log.calls)")
        }
    }

    @Test func volumeStepsUpAndDownByTheSwipes() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        guard let found = await elements(recovery: false, log: log, in: lease),
            let volume = found.first(where: { $0.accessibilityLabel == KeyBar.Key.volume.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        volume.accessibilityIncrement()
        volume.accessibilityIncrement()
        volume.accessibilityDecrement()
        #expect(log.calls == ["volumeUp", "volumeUp", "volumeDown"])
    }

    /// What the guest says of its screen reader, for a key that asks before it acts.
    enum Reader: CaseIterable, Sendable {
        case off, on, absent, unread
    }

    private func running(reader: Reader, voiceOver: Bool) -> AppModel {
        let model = running()
        model.voiceOverRunning = { voiceOver }
        let talkBack = ScreenReader.services[0]
        let state: ScreenReaderState? =
            switch reader {
            case .off: ScreenReaderState(installedService: talkBack, enabledServices: [])
            case .on: ScreenReaderState(installedService: talkBack, enabledServices: [talkBack])
            case .absent: ScreenReaderState(installedService: nil, enabledServices: [])
            case .unread: nil
            }
        if let state { model.session.reader.apply(read: state, model.session.reader.beginRead()) }
        // What was answered to the card before does not matter to a person who asks for the menu.
        model.session.reader.declined = true
        return model
    }

    /// Under VoiceOver, while Android's screen reader is off, the Power menu action brings the card that offers it
    /// in place of a menu that nothing would read; in every other case the menu opens.
    @Test(arguments: Reader.allCases, [true, false])
    func thePowerMenuAsksForTheReaderFirst(_ reader: Reader, voiceOver: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        let model = running(reader: reader, voiceOver: voiceOver)
        guard let found = await elements(recovery: false, log: log, model: model, in: lease),
            let power = found.first(where: { $0.accessibilityLabel == KeyBar.Key.power.label }),
            let menu = power.accessibilityCustomActions?.first(where: { $0.name == String(localized: "Power menu") })
        else {
            Issue.record("Power has no Power menu action: is ApplicationAccessibilityEnabled set?")
            return
        }
        #expect(menu.actionHandler?(menu) == true)
        let asks = reader == .off && voiceOver
        #expect(model.session.reader.card == (asks ? .ask : nil), "\(reader), VoiceOver \(voiceOver)")
        #expect(log.calls == (asks ? [] : ["powerHold"]), "\(reader), VoiceOver \(voiceOver)")
    }

    /// The side keys' Power asks the same way, and the open keys step aside for the card.
    @Test(arguments: [Reader.off, .on])
    func theSideKeysPowerMenuAsksForTheReaderFirst(_ reader: Reader) async throws {
        @MainActor final class Keys { var open = true }
        let keys = Keys()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        let model = running(reader: reader, voiceOver: true)
        let overlay = SideKeysOverlay(
            mode: .normal, lit: true, open: Binding(get: { keys.open }, set: { keys.open = $0 }),
            tip: SideKeysTip(offersInstall: false), actions: actions(log)
        )
        .frame(width: 390, height: 700)
        let controller = ScreenTree.host(overlay, model: model, in: lease)
        let found = await ScreenTree.eventually {
            ScreenTree.first(in: controller.view) {
                $0.accessibilityCustomActions?.contains { $0.name == String(localized: "Power menu") } == true
            }
        }
        let power = try #require(found, "no Power menu action: is ApplicationAccessibilityEnabled set?")
        let menu = try #require(power.accessibilityCustomActions?.first { $0.name == String(localized: "Power menu") })
        #expect(menu.actionHandler?(menu) == true)
        #expect(model.session.reader.card == (reader == .off ? .ask : nil), "\(reader)")
        #expect(log.calls == (reader == .off ? [] : ["powerHold"]), "\(reader)")
        #expect(!keys.open, "\(reader): the keys stayed open")
    }

    /// While VoiceOver runs the Settings key switches Android's screen reader from where it is.
    @Test(arguments: Reader.allCases, [true, false])
    func theSettingsKeySwitchesTheReader(_ reader: Reader, voiceOver: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running(reader: reader, voiceOver: voiceOver)
        model.followVoiceOver()
        guard let found = await elements(recovery: false, log: Log(), model: model, in: lease),
            let settings = found.first(where: { $0.accessibilityLabel == KeyBar.Key.settings.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        let switches = voiceOver && (reader == .off || reader == .on)
        let actions = settings.accessibilityCustomActions ?? []
        #expect(
            actions.map(\.name) == (switches ? [ScreenReaderWords.actionName(turningOn: reader == .off)] : []),
            "\(reader), VoiceOver \(voiceOver)")
        guard switches, let action = actions.first else { return }
        #expect(action.actionHandler?(action) == true)
        #expect(model.session.reader.changing == (reader == .off), "\(reader)")
    }

    /// The open side keys for the test, over the binding a session gives them: `keys.open` follows what they do.
    private final class Keys { var open = true }

    /// Returns once the keys have appeared, which they report to the session with their edge: a change before that
    /// is not one to them.
    private func openKeys(_ keys: Keys, model: AppModel, in lease: HostWindow.Lease) async -> UIViewController {
        let overlay = SideKeysOverlay(
            mode: .normal, lit: true, open: Binding(get: { keys.open }, set: { keys.open = $0 }),
            tip: SideKeysTip(offersInstall: false), actions: actions(Log())
        )
        .frame(width: 390, height: 700)
        model.session.keysOnAnEdge = false
        let controller = ScreenTree.host(overlay, model: model, in: lease)
        #expect(await ScreenTree.eventuallyTrue { model.session.keysOnAnEdge }, "the keys never appeared")
        return controller
    }

    /// The same on the Settings key of the side keys, which then step aside: VoiceOver's focus would stay in them.
    @Test func theSideKeysSettingsKeySwitchesTheReader() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running(reader: .off, voiceOver: true)
        // The key bar's sentence has been spoken; what comes before the change is being spoken.
        model.runStartAnnouncer = { _, finished in finished(true) }
        model.followVoiceOver()
        var said: [String] = []
        model.handOverAnnouncer = { text, _ in said.append(text) }
        let keys = Keys()
        let controller = await openKeys(keys, model: model, in: lease)
        let name = ScreenReaderWords.actionName(turningOn: true)
        let found = await ScreenTree.eventually {
            ScreenTree.first(in: controller.view) {
                $0.accessibilityCustomActions?.contains { $0.name == name } == true
            }
        }
        let settings = try #require(found, "no screen reader action: is ApplicationAccessibilityEnabled set?")
        #expect(settings.accessibilityLabel == "Settings")
        let action = try #require(settings.accessibilityCustomActions?.first { $0.name == name })
        #expect(action.actionHandler?(action) == true)
        #expect(model.session.reader.changing == true)
        #expect(!keys.open, "the keys stayed open")
        // What VoiceOver says of the place it goes to as the keys close does not cut this off.
        #expect(await ScreenTree.eventuallyTrue { !said.isEmpty })
        #expect(said == [ScreenReaderWords.turningOn])
    }

    /// What VoiceOver was told, and whether at high priority.
    private final class Said {
        struct Line: Equatable {
            var words: String
            var high: Bool
        }
        var lines: [Line] = []
    }

    /// Each notice that comes up over Android by itself is told to VoiceOver with its own words, once, and is not cut
    /// off by what VoiceOver says as the open side keys close for it.
    @Test func everyNoticeIsToldToVoiceOver() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running(reader: .off, voiceOver: true)
        let said = Said()
        model.announcer = { said.lines.append(.init(words: $0, high: $2)) }
        _ = ScreenTree.host(SessionNoticesOverlay(), model: model, in: lease)
        let network = "\(NetworkWords.title(for: .cellular)). \(NetworkWords.text(for: .cellular))"
        let notices: [(String, @MainActor () -> Void)] = [
            (network, { model.previewNetworkNotice(.cellular) }),
            (ThermalNotice.text, { model.previewThermalNotice() }),
            (CameraWords.noticeTitle(for: .pausedForOtherApps), { model.previewCameraNotice() }),
            ("\(GraphicsNotice.title). \(GraphicsNotice.detail)", { model.previewGraphicsNotice() }),
        ]
        for (words, raise) in notices {
            said.lines = []
            raise()
            _ = await ScreenTree.eventuallyTrue { !said.lines.isEmpty }
            #expect(said.lines == [.init(words: words, high: true)])
        }
    }

    /// What comes up over Android while the keys are open.
    enum Arrival: CaseIterable, Sendable {
        case readersCard, networkNotice, heatNotice

        @MainActor func raise(on model: AppModel) {
            switch self {
            case .readersCard: model.session.reader.card = .ask
            case .networkNotice: model.previewNetworkNotice(.wifi)
            case .heatNotice: model.previewThermalNotice()
            }
        }
    }

    /// A notice or card that comes up could not be reached from the open keys: under VoiceOver they close for it,
    /// and without VoiceOver they stay.
    @Test(arguments: Arrival.allCases, [true, false])
    func theOpenSideKeysCloseForWhatComesUp(_ arrival: Arrival, voiceOver: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running(reader: .off, voiceOver: voiceOver)
        model.followVoiceOver()
        let keys = Keys()
        let controller = await openKeys(keys, model: model, in: lease)
        _ = try #require(
            await ScreenTree.eventually { ScreenTree.element(labelled: "Power", in: controller.view) },
            "no keys: is ApplicationAccessibilityEnabled set?")
        #expect(keys.open)
        arrival.raise(on: model)
        if voiceOver {
            #expect(await ScreenTree.eventuallyTrue { !keys.open }, "\(arrival): the keys stayed open")
        } else {
            try await Task.sleep(for: .milliseconds(500))
            #expect(keys.open, "\(arrival): the keys closed without VoiceOver")
        }
    }

    /// Besides the escape gesture the open keys have an element that closes them, for VoiceOver alone.
    @Test(arguments: [true, false])
    func theOpenSideKeysHaveAWayOutUnderVoiceOver(voiceOver: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = running(reader: .off, voiceOver: voiceOver)
        model.followVoiceOver()
        let keys = Keys()
        let controller = await openKeys(keys, model: model, in: lease)
        _ = try #require(
            await ScreenTree.eventually { ScreenTree.element(labelled: "Power", in: controller.view) },
            "no keys: is ApplicationAccessibilityEnabled set?")
        let close = ScreenTree.element(labelled: "Close", in: controller.view)
        guard voiceOver else {
            #expect(close == nil)
            return
        }
        let element = try #require(close, "no Close element")
        #expect(element.accessibilityTraits.contains(.button))
        #expect(element.accessibilityActivate())
        #expect(await ScreenTree.eventuallyTrue { !keys.open }, "the keys stayed open")
    }

    @Test func powerSaysWhatItDoesAndOffersThePowerMenu() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        guard let found = await elements(recovery: false, log: log, in: lease),
            let power = found.first(where: { $0.accessibilityLabel == KeyBar.Key.power.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        #expect(power.accessibilityHint == KeyBarWords.powerHint)
        #expect(!KeyBarWords.powerHint.isEmpty)
        let menu = power.accessibilityCustomActions?.first { $0.name == String(localized: "Power menu") }
        #expect(menu != nil, "Power has no Power menu action")
        #expect(menu?.actionHandler?(menu!) == true)
        #expect(log.calls == ["powerHold"])
        // The other keys carry no hint and no action.
        for key in KeyBar.keys(recovery: false) where key != .power {
            let node = found.first { $0.accessibilityLabel == key.label }
            #expect((node?.accessibilityHint ?? "").isEmpty, "\(key.label) has a hint")
            #expect(node?.accessibilityCustomActions?.isEmpty ?? true, "\(key.label) has custom actions")
        }
    }

    @Test func recoverysBarHasItsOwnKeysAndNoPowerMenu() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let log = Log()
        guard let found = await elements(recovery: true, log: log, in: lease) else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        #expect(found.compactMap(\.accessibilityLabel) == labels([.power, .up, .down, .settings]))
        let power = found.first { $0.accessibilityLabel == KeyBar.Key.power.label }
        #expect(power?.accessibilityHint == String(localized: "Chooses the highlighted item"))
        #expect(power?.accessibilityCustomActions?.isEmpty ?? true, "Recovery's Power offers a menu")
        for key in [KeyBar.Key.up, .down] {
            let node = found.first { $0.accessibilityLabel == key.label }
            #expect(node?.accessibilityTraits.contains(.button) == true, "\(key.label) is not a button")
        }
    }

    // MARK: Volume's value

    /// Android's level once it is `level`, or what it still is after ten seconds.
    private func reaches(_ level: Int, on android: Android) async -> Int {
        let deadline = ContinuousClock.now + .seconds(10)
        var now = await android.level
        while now != level && ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(20))
            now = await android.level
        }
        return now
    }

    /// Android's media volume as a guest shell answers for it, and the commands it was given.
    private actor Android {
        var level = 9
        var commands: [String] = []
        var fails = false

        func setFails(_ fails: Bool) { self.fails = fails }
        func set(level: Int) { self.level = level }
        var commandCount: Int { commands.count }

        func run(_ command: String) throws -> String {
            commands.append(command)
            if fails { throw CancellationError() }
            var text = ""
            for part in command.split(separator: ";").map({ $0.trimmingCharacters(in: .whitespaces) }) {
                if part.hasSuffix("RAISE") { level = min(15, level + 1) }
                if part.hasSuffix("LOWER") { level = max(0, level - 1) }
                if part == VolumeLevel.readCommand { text = "volume is \(level) in range [0..15]\n" }
            }
            return text
        }
    }

    private final class Spoken {
        var events: [KeyBarVolume.Event] = []
    }

    private func value(of volume: NSObject) -> String { volume.accessibilityValue ?? "" }

    @Test func volumeSaysAndroidsLevelAsAPercentAndFollowsTheSwipes() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let android = Android()
        let channel = KeyBarVolume { command, _ in try await android.run(command) }
        guard let found = await elements(recovery: false, log: Log(), volume: channel, in: lease),
            let volume = found.first(where: { $0.accessibilityLabel == KeyBar.Key.volume.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        // The key reads Android as it appears: 9 of 15.
        let read = await ScreenTree.eventuallyTrue { value(of: volume) == KeyBarWords.volumeValue(9.0 / 15) }
        #expect(read, "Volume says \(value(of: volume)) not \(KeyBarWords.volumeValue(9.0 / 15))")
        // A swipe up says its step at once, and Android takes it.
        volume.accessibilityIncrement()
        #expect(value(of: volume) == KeyBarWords.volumeValue(10.0 / 15))
        let settled = await ScreenTree.eventuallyTrue { channel.shown?.level == 10 }
        #expect(settled)
        let tenth = await reaches(10, on: android)
        #expect(tenth == 10)
        // Quick swipes lose no step.
        for _ in 0..<5 { volume.accessibilityDecrement() }
        let down = await ScreenTree.eventuallyTrue { channel.shown?.level == 5 }
        #expect(down)
        let final = await reaches(5, on: android)
        #expect(final == 5, "Android is at \(final)")
        #expect(value(of: volume) == KeyBarWords.volumeValue(5.0 / 15))
    }

    @Test func aGuestThatDoesNotAnswerLeavesTheLastLevelAndIsSaidOnce() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let android = Android()
        let channel = KeyBarVolume { command, _ in try await android.run(command) }
        let spoken = Spoken()
        channel.report = { spoken.events.append($0) }
        guard let found = await elements(recovery: false, log: Log(), volume: channel, in: lease),
            let volume = found.first(where: { $0.accessibilityLabel == KeyBar.Key.volume.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        let read = await ScreenTree.eventuallyTrue { value(of: volume) == KeyBarWords.volumeValue(9.0 / 15) }
        #expect(read)
        await android.setFails(true)
        volume.accessibilityIncrement()
        volume.accessibilityIncrement()
        let said = await ScreenTree.eventuallyTrue { channel.isUnanswered }
        #expect(said)
        #expect(value(of: volume) == KeyBarWords.volumeValue(9.0 / 15), "the key shows a level Android never confirmed")
        #expect(spoken.events == [.unanswered])
        #expect(!KeyBarWords.volumeUnanswered.isEmpty)
    }

    // MARK: VoiceOver comes to Volume

    /// What VoiceOver posts as it lands on `element`.
    private func land(on element: NSObject) {
        NotificationCenter.default.post(
            name: UIAccessibility.elementFocusedNotification, object: nil,
            userInfo: [UIAccessibility.focusedElementUserInfoKey: element])
    }

    /// The notice that the system posts with no element, as VoiceOver lets go of the one it had.
    private func landOnNothing() {
        NotificationCenter.default.post(name: UIAccessibility.elementFocusedNotification, object: nil, userInfo: [:])
    }

    @Test func voiceOverLandingOnVolumeReadsAndroidsLevelAndNoOtherKeyDoes() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let android = Android()
        let channel = KeyBarVolume { command, _ in try await android.run(command) }
        let spoken = Spoken()
        channel.report = { spoken.events.append($0) }
        guard let found = await elements(recovery: false, log: Log(), volume: channel, in: lease),
            let volume = found.first(where: { $0.accessibilityLabel == KeyBar.Key.volume.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        // The notice carries the element SwiftUI made, which reports no identifier (as on the phone): the
        // key is known by its label.
        let first = await ScreenTree.eventuallyTrue { value(of: volume) == KeyBarWords.volumeValue(9.0 / 15) }
        #expect(first)
        // Android's level changes without the key's knowing; a landing on another key reads nothing.
        await android.set(level: 3)
        let reads = await android.commandCount
        for key in KeyBar.keys(recovery: false) where key != .volume {
            guard let other = found.first(where: { $0.accessibilityLabel == key.label }) else { continue }
            land(on: other)
        }
        for _ in 0..<20 { await Task.yield() }
        #expect(await android.commandCount == reads, "a landing on another key asked Android")
        #expect(value(of: volume) == KeyBarWords.volumeValue(9.0 / 15))
        // A landing on Volume reads it, and says the level it finds.
        land(on: volume)
        let read = await ScreenTree.eventuallyTrue { value(of: volume) == KeyBarWords.volumeValue(3.0 / 15) }
        #expect(read, "Volume says \(value(of: volume)) after a landing, with Android at 3 of 15")
        #expect(spoken.events == [.changed(VolumeLevel(level: 3, maximum: 15))])
    }

    // MARK: The bar tells the model where VoiceOver landed

    private func model() -> AppModel {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        return AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
            createRequirementBytes: 1)
    }

    @Test func theLandingsTheBarSeesAreTheModelsAndEndTheRequestForTheSettingsKey() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = model()
        guard let found = await elements(recovery: false, log: Log(), model: model, in: lease),
            let volume = found.first(where: { $0.accessibilityLabel == KeyBar.Key.volume.label }),
            let settings = found.first(where: { $0.accessibilityLabel == KeyBar.Key.settings.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        // The landing on Volume is the model's, and so is the one on another key, which ends it.
        land(on: volume)
        #expect(model.session.keyBarFocusOnVolume)
        land(on: settings)
        #expect(!model.session.keyBarFocusOnVolume)
        // Settings closed over the bar: the request is made, and the bar names the key. The notice with no
        // element, which the system posts before every landing, is no landing; a landing on Android's screen
        // after the ask is the person's, and ends it.
        let display = NSObject()
        display.accessibilityLabel = ScreenReaderWords.displayLabel
        func ask() {
            model.session.reader.focusReturn.closing(canAsk: true)
            #expect(model.session.reader.focusReturn.closed(canAsk: true) == .ask)
        }
        ask()
        #expect(
            await ScreenTree.eventuallyTrue { model.session.reader.focusReturn.state == .named },
            "the bar did not name the key")
        landOnNothing()
        #expect(model.session.reader.focusReturn.asking)
        land(on: display)
        #expect(!model.session.reader.focusReturn.asking)
        // Another close, ended by the key's own landing. The bar, which saw no update in between, is named here.
        ask()
        model.settingsKeyAsked()
        land(on: settings)
        #expect(!model.session.reader.focusReturn.asking)
        // And the person's landing on another key ends one as well.
        ask()
        model.settingsKeyAsked()
        land(on: volume)
        #expect(!model.session.reader.focusReturn.asking)
        #expect(model.session.keyBarFocusOnVolume)
    }

    @Test func aSwipeOnVolumeIsMadeOnTheKeyWhereverTheLastLandingWas() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let android = Android()
        let channel = KeyBarVolume { command, _ in try await android.run(command) }
        let model = model()
        guard let found = await elements(recovery: false, log: Log(), volume: channel, model: model, in: lease),
            let volume = found.first(where: { $0.accessibilityLabel == KeyBar.Key.volume.label })
        else {
            Issue.record("the bar published no accessibility elements: is ApplicationAccessibilityEnabled set?")
            return
        }
        #expect(!model.session.keyBarFocusOnVolume)
        volume.accessibilityIncrement()
        #expect(model.session.keyBarFocusOnVolume)
    }
}

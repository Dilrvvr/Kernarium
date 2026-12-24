// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Network
import os
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The switch for finding devices on the Wi-Fi, in Home's Capabilities and as
/// the model plays it, with a played stand-in for the runtime's half: off hands the runtime no service type
/// and looks for nothing, on hands it the list of the Info.plist, the choice is
/// saved and handed over at the next start, and a refusal of the local network
/// is what the row shows. That an empty list runs nothing in the runtime, and
/// that an unlisted type is not answered, are the bridge's own tests.
@Suite(.serialized)
@MainActor
struct LocalDiscoveryModelTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")

    private func model(_ guest: Guest) -> AppModel {
        AppModel(guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
    }

    /// Home, before a start, with the played runtime half.
    private func home(on: Bool = false) -> (AppModel, StubDriver, ScriptedLocalDiscovery) {
        var guest = Guest.fresh(on: host)
        guest.localDiscovery = on
        let model = model(guest)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        let source = ScriptedLocalDiscovery()
        model.scriptedLocalDiscovery = source
        return (model, driver, source)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    private func switches(in view: UIView) -> [UISwitch] {
        var found: [UISwitch] = []
        if let control = view as? UISwitch { found.append(control) }
        for child in view.subviews { found += switches(in: child) }
        return found
    }

    /// Home's Capabilities section on the application's window at a phone's
    /// width, once it has drawn `count` switches.
    private func capabilities(_ model: AppModel, switches count: Int, in lease: HostWindow.Lease) async throws
        -> UIViewController
    {
        let controller = UIHostingController(rootView: CapabilitiesSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let drawn = await eventually {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            return switches(in: controller.view).count == count
        }
        try #require(drawn, "the section drew \(switches(in: controller.view).count) switches, not \(count)")
        return controller
    }

    private func flip(_ toggle: UISwitch, _ on: Bool) {
        toggle.setOn(on, animated: false)
        toggle.sendActions(for: .valueChanged)
    }

    /// Location, Microphone, Camera, Clipboard where the release offers it,
    /// this switch, then Haptics.
    @Test(arguments: [false, true])
    func homeHasTheSwitchOffBetweenClipboardAndHaptics(clipboard: Bool) async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, driver, source) = home()
        model.hapticsAvailable = true
        model.clipboardOffered = clipboard
        model.clipboardSyncOffered = clipboard
        let count = clipboard ? 6 : 5
        let controller = try await capabilities(model, switches: count, in: lease)
        let toggle = switches(in: controller.view)[count - 2]
        #expect(!toggle.isOn, "a new guest has it off")
        #expect(source.watched.isEmpty, "iOS is not asked for the local network")
        flip(toggle, true)
        #expect(await eventually { model.guest?.localDiscovery == true })
        #expect(driver.savedGuest?.localDiscovery == true)
        #expect(source.handed == [LocalDiscovery.serviceTypes], "with no run yet")
        #expect(await eventually { source.watching }, "Home asks iOS, with no runtime loaded")
        #expect(model.permissionPrompt == nil, "iOS's own question is the only one")
        lease.window.rootViewController = UIViewController()
        #expect(await eventually { !source.watching }, "nothing is looked for once Home is gone")
    }

    @Test func aRefusalShowsTheSwitchOffSaysSoAndOffersSettings() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let (model, _, source) = home(on: true)
        source.refuses = true
        let controller = try await capabilities(model, switches: 4, in: lease)
        let toggle = switches(in: controller.view)[3]
        #expect(await eventually { !toggle.isOn }, "off, as the neighbours are once iOS refuses")
        let spoken = "\(LocationWords.denied), \(LocalDiscoveryWords.title)"
        #expect(await eventually { ScreenTree.labels(in: controller.view).contains(spoken) })
        let hint = "Andarium is not allowed to use the local network. Turning this on offers to open Settings."
        let row = ScreenTree.nodes(in: controller.view).first { $0.accessibilityLabel == spoken }
        #expect(row?.accessibilityHint == hint, "\(row?.accessibilityHint ?? "nil")")
        #expect(model.permissionPrompt == nil)
        flip(toggle, true)
        #expect(await eventually { model.permissionPrompt != nil }, "the tap offers Settings")
        #expect(model.guest?.localDiscovery == true, "the choice stays for when iOS allows it")
        // Allowed in Settings, then back.
        source.answer(refused: false)
        #expect(await eventually { toggle.isOn })
        let allowed = "\(LocalDiscoveryWords.about), \(LocalDiscoveryWords.title)"
        #expect(
            await eventually {
                ScreenTree.nodes(in: controller.view).contains {
                    $0.accessibilityLabel == allowed && ($0.accessibilityHint ?? "").isEmpty
                }
            }, "no hint once iOS allows it")
    }

    @Test func theLineUnderTheNameIsTheApprovedOne() {
        #expect(LocalDiscoveryWords.about == "On your local network")
    }

    @Test func theListIsTheApplicationsOwnBonjourServices() {
        #expect(LocalDiscovery.serviceTypes.count >= 30)
        #expect(LocalDiscovery.serviceTypes.contains("_ipp._tcp"))
        #expect(
            LocalDiscovery.serviceTypes
                == (Bundle.main.object(forInfoDictionaryKey: "NSBonjourServices") as? [String]))
    }

    @Test func offHandsTheRuntimeNoServiceTypeAndLooksForNothing() {
        let (model, _, source) = home()
        #expect(!model.findsLocalDevices, "a new guest has it off")
        model.handLocalDiscoveryToRuntime()
        model.localDiscoveryRowAppeared()
        model.localDiscoveryBecameActive()
        #expect(source.handed == [[]])
        #expect(source.watched.isEmpty && !source.watching, "iOS is not asked for the local network")
    }

    @Test func onSavesTheChoiceHandsTheListedTypesAndLooksForTheFirstOfThem() {
        let (model, driver, source) = home()
        model.localDiscoveryRowAppeared()
        model.setLocalDiscovery(true)
        #expect(model.findsLocalDevices && driver.savedGuest?.localDiscovery == true)
        #expect(source.handed == [LocalDiscovery.serviceTypes], "it applies at once")
        #expect(source.watched == Array(LocalDiscovery.serviceTypes.prefix(1)) && source.watching)
        #expect(!model.session.localNetworkRefused)
    }

    @Test func offAgainHandsNoneAndEndsTheWatchAndTheRefusal() {
        let (model, driver, source) = home(on: true)
        source.refuses = true
        model.localDiscoveryRowAppeared()
        #expect(model.session.localNetworkRefused)
        model.setLocalDiscovery(false)
        #expect(driver.savedGuest?.localDiscovery == false)
        #expect(source.handed.last == [])
        #expect(!source.watching && !model.session.localNetworkRefused)
    }

    @Test func aRefusalStaysOnTheRowAndGoesWhenTheAccessIsGiven() {
        let (model, _, source) = home(on: true)
        model.localDiscoveryRowAppeared()
        source.answer(refused: true)
        #expect(model.session.localNetworkRefused)
        #expect(model.findsLocalDevices, "the choice stays for when the access is given")
        model.localDiscoveryRowDisappeared()
        #expect(!source.watching && model.session.localNetworkRefused, "nothing is watched off the screen")
        model.localDiscoveryRowAppeared()
        // The person allowed it in Settings and came back.
        source.refuses = false
        model.localDiscoveryBecameActive()
        #expect(source.watching && !model.session.localNetworkRefused)
    }

    /// Records each hand-over and how many runs had begun by then.
    private final class Recording: LocalDiscoverySource {
        private let driver: StubDriver
        private(set) var handed: [[String]] = []
        private(set) var beganWhenHanded: [Int] = []
        init(driver: StubDriver) { self.driver = driver }
        func setLocalDiscovery(types: [String]) {
            handed.append(types)
            beganWhenHanded.append(driver.begun.count)
        }
        func watchLocalNetwork(type: String, refused: @escaping @MainActor (Bool) -> Void) {
            Issue.record("a start looks for nothing of its own")
        }
        func stopWatchingLocalNetwork() {}
    }

    @Test(arguments: [false, true])
    func aStartHandsTheRuntimeTheStoredChoiceBeforeTheRunBegins(on: Bool) throws {
        var stored = Guest.fresh(on: host)
        stored.localDiscovery = on
        // What an earlier launch of the app saved.
        let guest = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(stored))
        let model = model(guest)
        let driver = StubDriver(plan: .normal)
        let source = Recording(driver: driver)
        driver.localDiscovery = source
        model.driver = driver
        model.refreshPlan()
        model.start(.normal)
        #expect(source.handed == [on ? LocalDiscovery.serviceTypes : []])
        #expect(source.beganWhenHanded == [0], "the runtime holds the list before the run begins")
        #expect(driver.begun.count == 1)
    }

    /// The runtime's call, played: what it was handed, from whatever queue
    /// makes it.
    private nonisolated final class Runtime: Sendable {
        private let state = OSAllocatedUnfairLock(initialState: (handed: [String](), loaded: false))
        /// Signalled when the search the call switches off has ended.
        let searchEnded: DispatchSemaphore?
        init(searchEnded: DispatchSemaphore? = nil) { self.searchEnded = searchEnded }
        var handed: [String] { state.withLock { $0.handed } }
        func load() { state.withLock { $0.loaded = true } }
        func hand(_ types: String) -> Int32 {
            if types.isEmpty, let searchEnded { _ = searchEnded.wait(timeout: .now() + 5) }
            return state.withLock {
                $0.handed.append(types)
                return $0.loaded || searchEnded != nil ? 0 : -ENODEV
            }
        }
    }

    @Test func aRuntimeLoadedLaterIsHandedTheLastList() {
        let runtime = Runtime()
        let calls = DispatchQueue(label: "local-discovery-test")
        let live = LiveLocalDiscovery(hand: { runtime.hand($0) }, calls: calls)
        live.runtimeLoaded()
        calls.sync {}
        #expect(runtime.handed.isEmpty, "nothing was handed over yet")
        live.setLocalDiscovery(types: ["_ipp._tcp", "_smb._tcp"])
        calls.sync {}
        runtime.load()
        live.runtimeLoaded()
        calls.sync {}
        #expect(runtime.handed == ["_ipp._tcp,_smb._tcp", "_ipp._tcp,_smb._tcp"])
        live.setLocalDiscovery(types: [])
        calls.sync {}
        #expect(runtime.handed.last?.isEmpty == true, "an empty list switches the search off")
    }

    @Test func aChangeDoesNotWaitForTheRuntimeAndArrivesInTheOrderAsked() {
        // Switching off, the runtime waits for its search to end.
        let searchEnded = DispatchSemaphore(value: 0)
        let runtime = Runtime(searchEnded: searchEnded)
        let calls = DispatchQueue(label: "local-discovery-test")
        let live = LiveLocalDiscovery(hand: { runtime.hand($0) }, calls: calls)
        let began = ContinuousClock.now
        live.setLocalDiscovery(types: ["_ipp._tcp"])
        live.setLocalDiscovery(types: [])
        live.setLocalDiscovery(types: ["_smb._tcp"])
        #expect(ContinuousClock.now - began < .seconds(2), "the main actor goes on")
        searchEnded.signal()
        calls.sync {}
        #expect(runtime.handed == ["_ipp._tcp", "", "_smb._tcp"])
    }

    @Test func nothingIsWatchedInTheBackgroundAndTheRowTellsTheTruthOnTheReturn() {
        let (model, _, source) = home(on: true)
        source.refuses = true
        model.localDiscoveryRowAppeared()
        #expect(model.session.localNetworkRefused)
        model.applicationActive = false
        #expect(source.watching, "iOS's own question takes the focus, and the search that asked it stays")
        model.localDiscoveryEnteredBackground()
        #expect(!source.watching, "nothing looks for devices behind the screen")
        model.localDiscoveryRowDisappeared()
        model.localDiscoveryRowAppeared()
        #expect(!source.watching, "nor does a row that is drawn there")
        // Allowed in Settings, then back.
        source.refuses = false
        model.applicationActive = true
        #expect(source.watching && !model.session.localNetworkRefused)
    }

    /// The browsers a played iOS has been asked for.
    @MainActor
    private final class Browsers {
        private(set) var types: [String] = []
        private(set) var states: [@Sendable (NWBrowser.State) -> Void] = []
        private(set) var ended = 0
        func live() -> LiveLocalDiscovery {
            LiveLocalDiscovery(
                hand: { _ in 0 },
                browse: { type, state in
                    self.types.append(type)
                    self.states.append(state)
                    return { self.ended += 1 }
                })
        }
    }

    /// What a browser's thread says reaches the main actor in its turn.
    private func delivered() async {
        for _ in 0..<4 { await Task.yield() }
    }

    @Test func anAnswerCountsOnlyFromTheSearchInForce() async {
        let browsers = Browsers()
        let live = browsers.live()
        var answers: [Bool] = []
        live.watchLocalNetwork(type: "_ipp._tcp") { answers.append($0) }
        live.watchLocalNetwork(type: "_ipp._tcp") { answers.append($0) }
        #expect(browsers.types == ["_ipp._tcp", "_ipp._tcp"] && browsers.ended == 1)
        // The replaced browser had its refusal on the way.
        browsers.states[0](.waiting(.dns(-65570)))
        await delivered()
        #expect(answers.isEmpty)
        browsers.states[1](.ready)
        await delivered()
        #expect(answers == [false])
        live.stopWatchingLocalNetwork()
        browsers.states[1](.waiting(.dns(-65570)))
        await delivered()
        #expect(answers == [false] && browsers.ended == 2, "a stopped search says nothing")
    }

    @Test func theSearchEndsWithItsSource() async {
        let browsers = Browsers()
        var live: LiveLocalDiscovery? = browsers.live()
        live?.watchLocalNetwork(type: "_ipp._tcp") { _ in }
        live = nil
        await delivered()
        #expect(browsers.ended == 1)
    }

    /// The runtime's contract (API 73): no list switches the search off.
    @Test func theLoaderTakesNoList() {
        #expect([0, -ENODEV].contains(kernarium_runtime_loader_set_local_discovery(nil)))
    }

    @Test func iOSsRefusalIsReadFromTheBrowsersState() {
        let denied = NWError.dns(-65570)
        #expect(LiveLocalDiscovery.refusal(.waiting(denied)) == true)
        #expect(LiveLocalDiscovery.refusal(.failed(denied)) == true)
        #expect(LiveLocalDiscovery.refusal(.ready) == false)
        #expect(LiveLocalDiscovery.refusal(.waiting(.posix(.ENETDOWN))) == nil, "no network is no refusal")
        #expect(LiveLocalDiscovery.refusal(.setup) == nil)
        #expect(LiveLocalDiscovery.refusal(.cancelled) == nil)
    }
}

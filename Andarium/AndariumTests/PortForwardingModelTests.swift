// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Port forwarding as the model plays it, with the scripted stand-in for the
/// runtime's half: the model saves exactly what the runtime reports applied,
/// sends the return check at every activation, reads the Wi-Fi address again
/// at every path report, and hands the runtime the stored forwards when a run
/// starts. What a forward's rules and words are is `AndariumCore`'s
/// (`PortForwardTests`); nothing here waits on a clock but the scripted delay.
private extension Guest {
    func portForward(_ id: UUID) -> PortForward? { portForwards.first { $0.id == id } }
}

@Suite(.serialized)
@MainActor
struct PortForwardingModelTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")

    private let web = PortForward(name: "Web server", transport: .tcp, androidPort: 8080, otherDevices: true)
    private let ssh = PortForward(name: "SSH", transport: .tcp, androidPort: 22, devicePort: 2222)
    private let game = PortForward(name: "Game", transport: .udp, androidPort: 19132, on: false)

    /// A session that runs, with the stored forwards, and the scripted runtime
    /// half that holds the same list.
    private func running(
        _ forwards: [PortForward]? = nil, allOn: Bool = true, phase: Phase = .running(.normal)
    ) -> (AppModel, StubDriver, ScriptedPortForwarding) {
        let stored = forwards ?? [web, ssh, game]
        var guest = Guest.fresh(on: host)
        guest.portForwards = stored
        guest.portForwardingOn = allOn
        let model = AppModel(guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        model.driver = driver
        model.phase = phase
        let source = ScriptedPortForwarding(forwards: stored, allOn: allOn)
        source.delay = .milliseconds(1)
        model.scriptedPortForwarding = source
        return (model, driver, source)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    private func draft(_ forward: PortForward, _ edit: (inout PortForwardDraft) -> Void) -> PortForwardDraft {
        var draft = PortForwardDraft(forward)
        edit(&draft)
        return draft
    }

    // MARK: Where the entry is offered

    @Test func settingsOffersTheEntryInANormalRunWhoseRuntimeCarriesIt() {
        let (model, driver, source) = running()
        #expect(model.offersPortForwarding)
        // The runtime's own route: the driver carries it, with nothing played in its place.
        model.scriptedPortForwarding = nil
        #expect(!model.offersPortForwarding, "a driver without port forwarding offers none")
        driver.portForwarding = source
        #expect(model.offersPortForwarding)
        model.phase = .running(.recovery)
        #expect(!model.offersPortForwarding, "Recovery has no network for it")
        model.phase = .home
        #expect(!model.offersPortForwarding)
    }

    // MARK: Saving only what was applied

    @Test func anAppliedChangeIsSavedWithTheWholeForwardInOneRequest() async throws {
        let (model, driver, source) = running()
        let edited = draft(web) { $0.devicePortText = "9090"; $0.name = "Site" }
        #expect(await model.applyPortForward(edited, to: web) == .applied)
        let stored = try #require(model.portForward(web.id))
        #expect(stored.devicePort == 9090 && stored.name == "Site" && stored.androidPort == 8080)
        #expect(driver.savedGuest?.portForward(web.id)?.devicePort == 9090, "the record is written")
        #expect(source.requests.count == 1)
        guard case .forward(let before, let after)? = source.requests.first?.change else {
            Issue.record("the request is not a forward's")
            return
        }
        #expect(before == web && after == stored, "the request carries the stored forward and the whole draft")
        #expect(source.forwards.first { $0.id == web.id } == stored, "the runtime holds what the record does")
    }

    @Test func aRefusedChangeSavesNothingAndNamesTheReasonUnderTheField() async throws {
        let (model, driver, source) = running()
        source.outcomeOverride = .refused(.inUse(.tcp))
        let edited = draft(web) { $0.devicePortText = "9090" }
        let result = try #require(await model.applyPortForward(edited, to: web))
        guard case .refused(let problem) = result else {
            Issue.record("the change was applied")
            return
        }
        #expect(problem.place == .devicePort)
        #expect(problem.text == PortForwardWords.reason(.inUse(.tcp), devicePort: 9090))
        #expect(model.portForward(web.id) == web, "the stored forward is as it was")
        #expect(driver.savedGuest == nil, "nothing was written")
        #expect(model.session.portForwarding.busy == false)
    }

    @Test func anExpiredChangeIsShownAsARefusalWithTheCouldNotBeOpenedReason() async throws {
        let (model, driver, source) = running()
        source.outcomeOverride = .expired
        let edited = draft(web) { $0.transport = .udp }
        let result = try #require(await model.applyPortForward(edited, to: web))
        guard case .refused(let problem) = result else {
            Issue.record("the change was applied")
            return
        }
        #expect(problem.text == PortForwardWords.reason(.other(.udp), devicePort: 8080))
        #expect(model.portForward(web.id) == web)
        #expect(driver.savedGuest == nil)
    }

    @Test func aNameAloneIsSavedAndReachesNoRuntime() async throws {
        let (model, driver, source) = running()
        let edited = draft(web) { $0.name = "Home page" }
        #expect(await model.applyPortForward(edited, to: web) == .applied)
        #expect(source.requests.isEmpty, "a name-only apply sends no request")
        #expect(model.portForward(web.id)?.name == "Home page")
        #expect(driver.savedGuest?.portForward(web.id)?.name == "Home page")
    }

    @Test func aChangeThatFailsTheChecksNeverReachesTheRuntime() async throws {
        let (model, driver, source) = running()
        let taken = draft(web) { $0.devicePortText = "2222" }
        guard case .refused(let problem)? = await model.applyPortForward(taken, to: web) else {
            Issue.record("a port another forward holds was accepted")
            return
        }
        #expect(problem.place == .devicePort)
        let reserved = draft(web) { $0.devicePortText = "5555" }
        #expect(await model.applyPortForward(reserved, to: web) != .applied)
        let empty = draft(web) { $0.androidPortText = "" }
        #expect(await model.applyPortForward(empty, to: web) != .applied)
        #expect(source.requests.isEmpty)
        #expect(driver.savedGuest == nil)
    }

    @Test func anAddedForwardIsSavedOnAndARefusedOneCreatesNothing() async throws {
        let (model, driver, source) = running([ssh])
        var added = PortForwardDraft()
        added.androidPortText = "8080"
        added.otherDevices = true
        #expect(added.canAdd)
        source.busyPorts[8080] = .tcp
        guard case .refused(let problem)? = await model.addPortForward(added) else {
            Issue.record("a bind another app holds was accepted")
            return
        }
        #expect(problem.text == PortForwardWords.reason(.inUse(.tcp), devicePort: 8080))
        #expect(model.portForwards == [ssh] && driver.savedGuest == nil, "a refused Add creates nothing")
        source.busyPorts = [:]
        #expect(await model.addPortForward(added) == .applied)
        let forward = try #require(model.portForwards.last)
        #expect(model.portForwards.count == 2 && forward.on && forward.otherDevices && forward.devicePort == 8080)
        #expect(driver.savedGuest?.portForwards.count == 2)
        #expect(source.forwards.contains(forward))
    }

    @Test func aTurnedOffSwitchIsSavedOnlyWhenTheRuntimeAppliedIt() async throws {
        let (model, driver, source) = running()
        source.outcomeOverride = .refused(.other(.tcp))
        await model.setPortForward(web.id, on: false)
        #expect(model.portForward(web.id)?.on == true && driver.savedGuest == nil)
        let alert = try #require(model.alert, "a switch that was not applied says so")
        #expect(alert.title == "Web server")
        #expect(alert.message == PortForwardWords.reason(.other(.tcp), devicePort: 8080))
        model.alert = nil
        source.outcomeOverride = nil
        await model.setPortForward(web.id, on: false)
        #expect(model.portForward(web.id)?.on == false)
        #expect(driver.savedGuest?.portForward(web.id)?.on == false)
        #expect(model.alert == nil)
    }

    @Test func aSwitchTurnedOnThatCannotBindIsAppliedAndReadsItsReason() async throws {
        let (model, _, source) = running()
        source.busyPorts[19132] = .udp
        await model.setPortForward(game.id, on: true)
        let stored = try #require(model.portForward(game.id))
        #expect(stored.on, "a turn-on is applied, and its reason is read")
        #expect(model.portForwardStatus(stored).failure == .inUse(.udp))
        #expect(model.portForwardingSummary.value == .notWorking(1))
    }

    @Test func turningOtherDevicesOffIsAppliedEvenWhenItsLoopbackBindIsRefused() async throws {
        let (model, driver, source) = running()
        source.busyPorts[8080] = .tcp
        guard case .applied? = await model.narrowPortForward(web.id) else {
            Issue.record("the narrowing was not applied")
            return
        }
        let stored = try #require(model.portForward(web.id))
        #expect(!stored.otherDevices)
        #expect(driver.savedGuest?.portForward(web.id)?.otherDevices == false)
        #expect(model.portForwardStatus(stored).failure == .inUse(.tcp), "it shows its reason, and nothing binds wider")
    }

    @Test func aWideningTheRuntimeRefusesIsShownUnderItsOwnSwitch() async throws {
        let (model, _, source) = running()
        source.busyPorts[2222] = .tcp
        let widened = draft(ssh) { $0.otherDevices = true }
        guard case .refused(let problem)? = await model.applyPortForward(widened, to: ssh) else {
            Issue.record("the widening was applied")
            return
        }
        #expect(problem.place == .otherDevices)
        #expect(model.portForward(ssh.id) == ssh)
    }

    @Test func aDeletedForwardGoesFromTheRecordOnlyWhenTheRuntimeAppliedIt() async throws {
        let (model, driver, source) = running()
        source.outcomeOverride = .expired
        #expect(await model.deletePortForward(web.id) == false)
        #expect(model.portForward(web.id) != nil && model.alert?.title == "Web server")
        model.alert = nil
        source.outcomeOverride = nil
        #expect(await model.deletePortForward(web.id))
        #expect(model.portForward(web.id) == nil && model.portForwards == [ssh, game])
        #expect(driver.savedGuest?.portForwards == [ssh, game])
        guard case .forward(let before, let after)? = source.requests.last?.change else {
            Issue.record("the request is not a forward's")
            return
        }
        #expect(before == web && after == nil)
    }

    @Test func theSwitchForAllIsSavedWhenAppliedAndSilentWhenNot() async throws {
        let (model, driver, source) = running()
        source.outcomeOverride = .expired
        await model.setPortForwardingAll(on: false)
        #expect(model.portForwardingAllOn && model.alert == nil && driver.savedGuest == nil)
        source.outcomeOverride = nil
        await model.setPortForwardingAll(on: false)
        #expect(!model.portForwardingAllOn && driver.savedGuest?.portForwardingOn == false)
        #expect(model.portForwards == [web, ssh, game], "each forward keeps its own setting")
        #expect(model.portForwardStatus(web).state == .notServed)
    }

    @Test func aSavingThatFailsTellsThePersonAfterTheRuntimeAppliedTheChange() async throws {
        let (model, driver, source) = running()
        driver.saveError = InstanceError.refused("The disk is full.")
        await model.setPortForward(web.id, on: false)
        #expect(model.alert?.title == "Settings not saved", "the person is told, as for every setting")
        #expect(source.forwards.first { $0.id == web.id }?.on == false, "the runtime applied it")
    }

    // MARK: One request at a time, and a run that ends

    @Test func aSecondRequestWhileOneIsOutSendsNothing() async throws {
        let (model, _, source) = running()
        source.delay = .milliseconds(300)
        let first = Task { await model.setPortForward(web.id, on: false) }
        #expect(await eventually { model.session.portForwarding.busy })
        let edited = draft(ssh) { $0.name = "Shell" }
        #expect(await model.applyPortForward(edited, to: ssh) == nil, "a name waits for the request out as well")
        var added = PortForwardDraft()
        added.androidPortText = "3000"
        #expect(await model.addPortForward(added) == nil)
        await model.setPortForward(game.id, on: true)
        await first.value
        #expect(source.requests.count == 1, "only the first request was sent")
        #expect(model.portForward(game.id)?.on == false && model.portForward(ssh.id)?.name == "SSH")
        #expect(!model.session.portForwarding.busy)
    }

    @Test func aRunThatEndsWhileARequestIsOutStillSavesWhatTheRuntimeApplied() async throws {
        let (model, driver, source) = running()
        source.delay = .milliseconds(200)
        let request = Task { await model.setPortForward(web.id, on: false) }
        #expect(await eventually { model.session.portForwarding.busy })
        model.session = SessionState()
        await request.value
        #expect(model.portForward(web.id)?.on == false, "the runtime holds the change, so the record does")
        #expect(driver.savedGuest?.portForward(web.id)?.on == false)
        #expect(model.alert == nil)
    }

    @Test func aRestartWhileARequestIsOutSavesItAndKeepsTheNewSessionBusyUntilItsAnswer() async throws {
        let (model, driver, source) = running()
        source.delay = .milliseconds(300)
        let request = Task { await model.setPortForward(web.id, on: false) }
        #expect(await eventually { model.session.portForwarding.busy })
        model.restart()
        #expect(model.session.portForwarding.busy, "the answer is still out")
        await model.setPortForward(game.id, on: true)
        #expect(source.requests.count == 1, "nothing is sent while the answer is out")
        await request.value
        #expect(model.portForward(web.id)?.on == false && driver.savedGuest?.portForward(web.id)?.on == false)
        #expect(!model.session.portForwarding.busy)
        await model.setPortForward(game.id, on: true)
        #expect(source.requests.count == 2, "the next request goes out once the answer is in")
    }

    @Test func aHandOverWaitsForTheAnswerOutAndThenCarriesTheSavedList() async throws {
        let (model, _, source) = running()
        source.delay = .milliseconds(300)
        let request = Task { await model.setPortForward(web.id, on: false) }
        #expect(await eventually { model.session.portForwarding.busy })
        model.handPortForwardsToRuntime()
        #expect(source.handed.isEmpty, "the runtime's list is not replaced under a request that is out")
        await request.value
        #expect(source.handed.count == 1)
        #expect(source.handed.first?.forwards.first { $0.id == web.id }?.on == false, "the list is the saved one")
    }

    // MARK: Reading what the runtime does

    @Test func theStatesAreReadAtEveryRequestAndNotPolled() async throws {
        let (model, _, source) = running()
        model.refreshPortForwarding()
        #expect(model.portForwardStatus(web).state == .listening)
        source.busyPorts[2222] = .tcp
        try await Task.sleep(for: .milliseconds(150))
        #expect(model.portForwardStatus(ssh).state == .listening, "nothing polls the runtime")
        await model.setPortForward(game.id, on: true)
        #expect(model.portForwardStatus(ssh).failure == .inUse(.tcp), "a request reads them again")
    }

    // MARK: The return to the front

    @Test func everyReturnToTheFrontSendsOneCheckWhileAndroidRunsOrBoots() async throws {
        let (model, _, source) = running()
        for round in 1...3 {
            model.applicationActive = false
            model.applicationActive = true
            await model.portForwardingCheck?.value
            #expect(source.checks == round, "round \(round): \(source.checks) checks")
        }
        // The states are read after the check.
        source.busyPorts[8080] = .tcp
        model.applicationActive = false
        model.applicationActive = true
        await model.portForwardingCheck?.value
        #expect(model.portForwardStatus(web).failure == .inUse(.tcp))
        model.phase = .booting(.normal)
        model.applicationActive = false
        model.applicationActive = true
        await model.portForwardingCheck?.value
        #expect(source.checks == 5, "a boot is a run too")
    }

    @Test func aCheckIsSentWhateverTheGuestHoldsAndNoneWithoutARun() async throws {
        let (model, _, source) = running([])
        model.applicationActive = false
        model.applicationActive = true
        await model.portForwardingCheck?.value
        #expect(source.checks == 1, "one request at every return whatever the guest holds")
        model.phase = .home
        model.applicationActive = false
        model.applicationActive = true
        await model.portForwardingCheck?.value
        #expect(source.checks == 1, "Home has no run to check")
    }

    @Test func leavingTheFrontSendsNothingAndChangesNothing() async throws {
        let (model, driver, source) = running()
        model.applicationActive = false
        #expect(source.checks == 0 && source.requests.isEmpty && driver.savedGuest == nil)
    }

    // MARK: The Settings row, the list and a page appearing

    /// Records the order of the reads and the check, and settles a failed
    /// forward when it is asked to check.
    @MainActor private final class Sequencing: PortForwardingSource {
        var events: [String] = []
        var states: [UUID: PortForwardState] = [:]
        var afterCheck: [UUID: PortForwardState] = [:]
        func setPortForwards(_ forwards: [PortForward], on: Bool) {}
        func portForwardStates() -> [UUID: PortForwardState] {
            events.append("read")
            return states
        }
        func requestPortForward(_ request: PortForwardRequest) async -> PortForwardOutcome { .applied }
        func checkPortForwards() async -> Bool {
            events.append("check")
            states = afterCheck
            return true
        }
    }

    @Test func theListOrAPageAppearingChecksAndThenReadsAgainWhatTheCheckSettled() async throws {
        let (model, driver, _) = running()
        let source = Sequencing()
        source.states = [web.id: .failed(.inUse(.tcp))]
        source.afterCheck = [web.id: .listening]
        model.scriptedPortForwarding = nil
        driver.portForwarding = source
        model.portForwardingPageAppeared()
        #expect(model.portForwardStatus(web).failure == .inUse(.tcp), "what the runtime says now is shown at once")
        await model.portForwardingCheck?.value
        #expect(source.events == ["read", "check", "read"], "the check is sent, and the states read after it")
        #expect(model.portForwardStatus(web).state == .listening, "the retry's result is what the page shows")
    }

    @Test func aPageAppearingWithoutARunReadsAndSendsNoCheck() async throws {
        let (model, _, source) = running(phase: .home)
        model.portForwardingPageAppeared()
        await model.portForwardingCheck?.value
        #expect(source.checks == 0, "Home has no run to check")
        #expect(model.portForwardStatus(web).state == .listening, "the states are still read")
    }

    @Test func theSettingsRowReadsTheStatesWhenItAppearsAndSendsNoCheck() async throws {
        let (model, _, source) = running()
        model.refreshPortForwarding()
        #expect(model.portForwardingSummary.value == .on(2))
        source.busyPorts[2222] = .tcp
        #expect(model.portForwardingSummary.value == .on(2), "nothing polls the runtime")
        model.portForwardingEntryAppeared()
        #expect(model.portForwardingSummary.value == .notWorking(1), "the row reads again when it appears")
        #expect(source.checks == 0, "Settings only reads")
    }

    // MARK: The Wi-Fi address

    @Test func theAddressFollowsEveryPathReportAndEveryReturn() async throws {
        let (model, _, source) = running()
        let paths = ScriptedNetworkPathSource()
        model.networkWatcher = NetworkAccessWatcher(source: paths)
        let state = model.session.portForwarding
        source.wifiAddress = "192.0.2.7"
        paths.send(NetworkPathReport(status: .satisfied))
        #expect(state.wifiAddress == "192.0.2.7")
        source.wifiAddress = nil
        paths.send(NetworkPathReport(status: .satisfied))
        #expect(state.wifiAddress == nil, "a lost address switches the row and the footer to their no-Wi-Fi forms")
        source.wifiAddress = "198.51.100.9"
        paths.send(NetworkPathReport(status: .unsatisfied, reason: .notAvailable))
        #expect(state.wifiAddress == "198.51.100.9", "every report is read, a change of the notice or not")
        source.wifiAddress = "192.0.2.8"
        model.applicationActive = false
        model.applicationActive = true
        await model.portForwardingCheck?.value
        #expect(state.wifiAddress == "192.0.2.8", "a return reads it again")
    }

    // MARK: The start

    /// Records how many runs had begun when the runtime was handed the forwards.
    @MainActor private final class Recording: PortForwardingSource {
        var beganWhenHanded: [Int] = []
        var handed: [(forwards: [PortForward], on: Bool)] = []
        let driver: StubDriver
        init(driver: StubDriver) { self.driver = driver }
        func setPortForwards(_ forwards: [PortForward], on: Bool) {
            handed.append((forwards, on))
            beganWhenHanded.append(driver.begun.count)
        }
        func portForwardStates() -> [UUID: PortForwardState] { [:] }
        func requestPortForward(_ request: PortForwardRequest) async -> PortForwardOutcome { .applied }
        func checkPortForwards() async -> Bool { true }
    }

    @Test func aStartHandsTheRuntimeTheStoredForwardsBeforeTheRunBegins() throws {
        var guest = Guest.fresh(on: host)
        guest.portForwards = [web, game]
        guest.portForwardingOn = false
        let model = AppModel(guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        let source = Recording(driver: driver)
        driver.portForwarding = source
        model.driver = driver
        model.refreshPlan()
        model.start(.normal)
        #expect(source.handed.count == 1)
        #expect(source.handed.first?.forwards == [web, game] && source.handed.first?.on == false)
        #expect(source.beganWhenHanded == [0], "the runtime holds the list before the first run begins")
        #expect(driver.begun.count == 1)
    }
}

/// The Settings row as it is drawn: the value is the row's, centred like the
/// chevron beside both lines, and goes under the title where they leave it no
/// room.
@Suite(.serialized)
@MainActor
struct PortForwardingRowTests {
    /// The row drawn on white: the boxes of its ink from left to right, parted
    /// by more than a word's space, with its size and spoken label.
    private struct Drawn {
        let parts: [CGRect]
        let size: CGSize
        let label: String
    }

    /// The row with one forward on, to this device only.
    private func drawn(width: CGFloat, textSize: DynamicTypeSize) async throws -> Drawn {
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000)
        let forward = PortForward(name: "SSH", transport: .tcp, androidPort: 22, devicePort: 2222)
        var guest = Guest.fresh(on: host)
        guest.portForwards = [forward]
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        let model = AppModel(guest: guest, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.phase = .running(.normal)
        model.scriptedPortForwarding = ScriptedPortForwarding(forwards: [forward])

        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let row = UIHostingController(
            rootView: PortForwardingRow {}
                .environment(model)
                .dynamicTypeSize(textSize)
                .frame(width: width)
                .background(Color.white))
        row.overrideUserInterfaceStyle = .light
        row.safeAreaRegions = []
        let size = row.sizeThatFits(in: CGSize(width: width, height: 1000))
        container.addChild(row)
        row.view.frame = CGRect(origin: CGPoint(x: 0, y: 100), size: size)
        container.view.addSubview(row.view)
        row.didMove(toParent: container)
        defer {
            row.willMove(toParent: nil)
            row.view.removeFromSuperview()
            row.removeFromParent()
        }
        var label: String?
        let deadline = ContinuousClock.now + .seconds(10)
        repeat {
            try await Task.sleep(for: .milliseconds(250))
            row.view.layoutIfNeeded()
            label = Self.spokenRow(in: row.view)
        } while label == nil && ContinuousClock.now < deadline

        let format = UIGraphicsImageRendererFormat()
        format.scale = 3
        format.opaque = true
        let image = UIGraphicsImageRenderer(bounds: row.view.bounds, format: format).image { _ in
            _ = row.view.drawHierarchy(in: row.view.bounds, afterScreenUpdates: true)
        }
        return Drawn(parts: try Self.parts(of: image), size: size, label: try #require(label))
    }

    private static func spokenRow(in root: UIView) -> String? {
        var seen = Set<ObjectIdentifier>()
        func find(_ node: NSObject) -> String? {
            guard seen.insert(ObjectIdentifier(node)).inserted else { return nil }
            if node.isAccessibilityElement, let label = node.accessibilityLabel, label.contains("Port forwarding") {
                return label
            }
            var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
            if let view = node as? UIView { children += view.subviews }
            // A plain loop: a lazy `compactMap` would call `find` twice for a child.
            for child in children {
                if let label = find(child) { return label }
            }
            return nil
        }
        return find(root)
    }

    /// `apart` is more than the space in "1 on" at the larger size and less
    /// than the row's own spacing.
    private static func parts(of image: UIImage, apart: CGFloat = 10) throws -> [CGRect] {
        let picture = try #require(image.cgImage)
        let width = picture.width, height = picture.height
        var pixels = [UInt8](repeating: 255, count: width * height * 4)
        pixels.withUnsafeMutableBytes { buffer in
            let context = CGContext(
                data: buffer.baseAddress, width: width, height: height, bitsPerComponent: 8, bytesPerRow: width * 4,
                space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)
            context?.draw(picture, in: CGRect(x: 0, y: 0, width: width, height: height))
        }
        var boxes: [CGRect] = []
        for x in 0..<width {
            let inked = (0..<height).filter { y in
                let pixel = (y * width + x) * 4
                return pixels[pixel..<pixel + 3].contains { $0 < 235 }
            }
            guard let top = inked.first, let bottom = inked.last else { continue }
            let column = CGRect(x: x, y: top, width: 1, height: bottom - top + 1)
            if let last = boxes.last, column.minX - last.maxX <= apart * image.scale {
                boxes[boxes.count - 1] = last.union(column)
            } else {
                boxes.append(column)
            }
        }
        return boxes.map { $0.applying(CGAffineTransform(scaleX: 1 / image.scale, y: 1 / image.scale)) }
    }

    @Test(arguments: [DynamicTypeSize.large, .xxxLarge])
    func theValueIsCentredBesideBothLinesAsTheChevronIs(textSize: DynamicTypeSize) async throws {
        let row = try await drawn(width: 330, textSize: textSize)
        try #require(row.parts.count == 4, "the icon, the two lines, the value and the chevron: \(row.parts)")
        let value = row.parts[2], chevron = row.parts[3]
        #expect(abs(value.midY - chevron.midY) <= 1, "value \(value), chevron \(chevron), row \(row.size)")
        #expect(row.label == "Port forwarding, 1 on, This device only")
    }

    @Test func theValueGoesUnderTheTitleInANarrowRow() async throws {
        let wide = try await drawn(width: 330, textSize: .large)
        let narrow = try await drawn(width: 200, textSize: .large)
        #expect(narrow.parts.count == 3, "the icon, the three lines and the chevron: \(narrow.parts)")
        #expect(narrow.size.height > wide.size.height + 12, "\(narrow.size) against \(wide.size)")
        #expect(narrow.label == "Port forwarding, 1 on, This device only")
    }
}

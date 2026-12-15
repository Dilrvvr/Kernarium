// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

@MainActor
@Suite(.serialized)
struct RecoverySettingsTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    private func makeModel(withDriver: Bool = true) -> (AppModel, StubDriver?) {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18",
                architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        let driver = withDriver ? StubDriver(plan: .normal) : nil
        model.driver = driver
        model.refreshPlan()
        model.start(.recovery)
        model.finishBoot(.recovery)
        return (model, driver)
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        for _ in 0..<200 {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(10))
        }
        return condition()
    }

    @Test func adbOverNetworkInRecoveryAuthenticatesWithHostKeyAndTurnsOffOnRestartOrEnd() throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        driver.debugging = nil

        #expect(model.adbOverNetworkAvailable)
        #expect(model.session.recoveryAdbScope == .loopbackOnly)
        model.setAdbOverNetwork(true)
        #expect(model.session.adb)
        #expect(driver.lastAdbAuthenticatedWithHostKey)
        #expect(driver.lastAdbLoopbackOnly)
        #expect(model.session.adbAddress == nil)

        // Switching to allInterfaces restarts on LAN while keeping host-key auth.
        model.setRecoveryAdbScope(.allInterfaces)
        #expect(model.session.adb)
        #expect(driver.lastAdbAuthenticatedWithHostKey)
        #expect(!driver.lastAdbLoopbackOnly)
        #expect(model.session.adbAddress == "192.0.2.23")

        // Switching back to loopbackOnly closes LAN connections and drops adbAddress.
        model.setRecoveryAdbScope(.loopbackOnly)
        #expect(model.session.adb)
        #expect(driver.lastAdbLoopbackOnly)
        #expect(model.session.adbAddress == nil)

        // Re-enable allInterfaces then verify restart resets both adb and scope.
        model.setRecoveryAdbScope(.allInterfaces)
        model.restart()
        #expect(!model.session.adb)
        #expect(model.session.adbAddress == nil)
        #expect(model.session.recoveryAdbScope == .loopbackOnly)

        model.finishBoot(.normal)
        model.session.usbDebugging = true
        model.setAdbOverNetwork(true)
        #expect(model.session.adb)
        #expect(!driver.lastAdbAuthenticatedWithHostKey)
        #expect(!driver.lastAdbLoopbackOnly)

        model.runEnded(RunEnd(result: 0), uptimeSeconds: 10)
        #expect(!model.session.adb)
        #expect(model.session.adbAddress == nil)
    }

    @Test func recoveryControlsSerializeAndWaitForRestartOrStop() async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        model.recoveryControlWaitLimit = .milliseconds(80)
        model.recoveryDropWaitLimit = .milliseconds(80)

        var rebootGate: CheckedContinuation<RecoveryControlOutcome, Error>?
        driver.onReboot = { _ in
            try await withCheckedThrowingContinuation { rebootGate = $0 }
        }

        // Start a reboot; while busy is up, other Recovery actions are ignored.
        model.rebootRecovery(to: .system)
        #expect(model.busy?.title == "Rebooting to Android")
        model.rebootRecovery(to: .recovery)
        model.powerOffRecovery()
        model.forceStopRecovery()
        model.saveRecoveryLog()
        #expect(await eventually { rebootGate != nil })
        #expect(driver.recoveryReboots == [.system])
        #expect(driver.recoveryPowerOffs == 0)
        #expect(driver.guestStops == 0)

        // When the driver acknowledges and the restart event arrives, busy clears.
        rebootGate?.resume(returning: .acknowledged)
        rebootGate = nil
        model.restart()
        #expect(model.busy == nil)
        #expect(model.alert == nil)
        model.finishBoot(.recovery)

        // A connection drop followed by restart also ends cleanly with no warning.
        driver.onReboot = nil
        driver.rebootOutcome = .connectionDropped
        model.rebootRecovery(to: .recovery)
        #expect(await eventually { driver.recoveryReboots == [.system, .recovery] })
        model.restart()
        #expect(model.busy == nil)
        #expect(model.alert == nil)
        model.finishBoot(.recovery)

        // Force stop runs non-cancellable through busy and clears on runEnded.
        model.sessionSettingsOpen = true
        model.forceStopRecovery()
        #expect(!model.sessionSettingsOpen)
        #expect(model.busy?.title == "Stopping Recovery")
        #expect(model.busy?.cancel == nil)
        model.powerOffRecovery()
        #expect(await eventually { driver.guestStops == 1 })
        #expect(driver.recoveryPowerOffs == 0)
        model.runEnded(RunEnd(result: -5, stoppedByUser: true), uptimeSeconds: nil)
        #expect(model.busy == nil)

        // Preview mode (no driver) handles actions directly on the model.
        let (preview, _) = makeModel(withDriver: false)
        preview.rebootRecovery(to: .recovery)
        #expect(preview.phase == .booting(.restart))
        #expect(preview.bootTracker.recovery)
        preview.finishBoot(.restart)
        #expect(preview.phase == .running(.recovery))

        preview.powerOffRecovery()
        #expect(preview.phase == .home)
    }

    @Test func droppedOrUnansweredControlReportsUnknownAndSuppressesLateFailureAcrossBoot() async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        model.recoveryControlWaitLimit = .milliseconds(50)
        model.recoveryDropWaitLimit = .milliseconds(50)

        // Connection dropped with no restart reports Result unknown (.warning).
        driver.rebootOutcome = .connectionDropped
        model.rebootRecovery(to: .system)
        #expect(await eventually { model.busy?.result != nil })
        #expect(model.busy?.title == "Result unknown")
        #expect(model.busy?.result?.style == .warning)
        model.busy = nil

        // Acknowledged power off that never stops reports Result unknown (.warning).
        driver.powerOffOutcome = .acknowledged
        model.powerOffRecovery()
        #expect(await eventually { model.busy?.result != nil })
        #expect(model.busy?.title == "Result unknown")
        #expect(model.busy?.result?.style == .warning)
        model.busy = nil

        // Failure tied to an earlier boot must not alert in a later Recovery boot.
        var lateGate: CheckedContinuation<RecoveryControlOutcome, Error>?
        driver.onReboot = { _ in
            try await withCheckedThrowingContinuation { lateGate = $0 }
        }
        model.rebootRecovery(to: .recovery)
        #expect(await eventually { lateGate != nil })
        model.restart()
        model.finishBoot(.recovery)
        lateGate?.resume(throwing: AdbFailure(message: "stale failure"))
        try await Task.sleep(for: .milliseconds(50))
        #expect(model.alert == nil)
        #expect(model.busy == nil)
    }

    @Test func aForceStopOvertakenByARestartStopsNothing() async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        model.forceStopRecovery()
        // Before the operation's task runs.
        model.restart()
        try await Task.sleep(for: .milliseconds(100))
        #expect(driver.guestStops == 0)
        #expect(model.busy == nil)
    }

    /// Once a reboot or a power off is on the wire nothing can recall it: the card has no Cancel and the
    /// other controls stay held until the restart or stop event, or the "Result unknown" card.
    @Test(arguments: [false, true])
    func aSentRebootOrPowerOffHasNoCancelAndHoldsTheControls(powerOff: Bool) async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        model.recoveryControlWaitLimit = .milliseconds(300)

        var gate: CheckedContinuation<RecoveryControlOutcome, Error>?
        driver.onReboot = { _ in try await withCheckedThrowingContinuation { gate = $0 } }
        driver.onPowerOff = { try await withCheckedThrowingContinuation { gate = $0 } }
        if powerOff { model.powerOffRecovery() } else { model.rebootRecovery(to: .system) }
        #expect(model.busy != nil)
        #expect(model.busy?.cancel == nil)

        // Dispatched, not yet answered.
        #expect(await eventually { gate != nil })
        #expect(model.busy?.cancel == nil)

        // Answered, and waiting for Recovery to restart or stop.
        gate?.resume(returning: .acknowledged)
        gate = nil
        try await Task.sleep(for: .milliseconds(50))
        #expect(model.busy?.result == nil)
        #expect(model.busy?.cancel == nil)

        func tryTheOtherControls() {
            model.rebootRecovery(to: .recovery)
            model.powerOffRecovery()
            model.forceStopRecovery()
        }
        tryTheOtherControls()
        try await Task.sleep(for: .milliseconds(20))
        #expect(driver.recoveryReboots.count == (powerOff ? 0 : 1))
        #expect(driver.recoveryPowerOffs == (powerOff ? 1 : 0))
        #expect(driver.guestStops == 0)

        // Neither came: the warning card holds the controls until it is closed.
        #expect(await eventually { model.busy?.result != nil })
        #expect(model.busy?.title == "Result unknown")
        tryTheOtherControls()
        try await Task.sleep(for: .milliseconds(20))
        #expect(driver.recoveryReboots.count == (powerOff ? 0 : 1))
        #expect(driver.recoveryPowerOffs == (powerOff ? 1 : 0))
        #expect(driver.guestStops == 0)
    }

    /// A record as the runtime writes it, which must parse before it can say anything about the binding.
    private func recordText(state: String, restarts: Int, output: String) throws -> String {
        let pid = ProcessInfo.processInfo.processIdentifier
        var text = "uml-session 7\nstate \(state)\nend \(state == "running" ? "running" : "stopped")\n"
        text += "status 0\npid \(pid)\nstarted 1700000100\n"
        if state != "running" { text += "ended 1700000105\n" }
        text += "boot unfinished\nrestarts \(restarts)\nkernel-output\n\(output)\n"
        _ = try #require(SessionRecord(text: text))
        return text
    }

    @Test func saveRecoveryLogOnlyReadsSessionRecordAcceptedForCurrentBoot() async throws {
        let dir = FileManager.default.temporaryDirectory
            .appendingPathComponent("recovery-log-test-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: dir) }

        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        model.diagnosticsDirectory = dir
        let recordURL = dir.appendingPathComponent(BugReportAttachments.sessionRecord)

        func savedLog() async throws -> String {
            var body: String?
            model.presentShare = { url, finished in
                body = try? String(contentsOf: url, encoding: .utf8)
                finished()
                return true
            }
            model.saveRecoveryLog()
            #expect(await eventually { body != nil })
            return try #require(body)
        }

        // An ended record of this boot and a running one of another restart count are not its record.
        for refused in [
            try recordText(state: "ended", restarts: 0, output: "stale ended line"),
            try recordText(state: "running", restarts: 1, output: "other restart line"),
        ] {
            try Data(refused.utf8).write(to: recordURL)
            let body = try await savedLog()
            #expect(!body.contains("== Host Session Record =="))
            #expect(!body.contains("stale ended line"))
            #expect(!body.contains("other restart line"))
        }

        // The running record of this boot is, with its current fields.
        try Data(recordText(state: "running", restarts: 0, output: "current recovery line").utf8)
            .write(to: recordURL)
        let fromFile = try await savedLog()
        #expect(fromFile.contains("== Host Session Record =="))
        #expect(fromFile.contains("state: running"))
        #expect(fromFile.contains("current recovery line"))
        #expect(!fromFile.contains("previous session"))

        // With no file, the runtime's own record is.
        try FileManager.default.removeItem(at: recordURL)
        driver.sessionRecord = SessionRecord(
            text: try recordText(state: "running", restarts: 0, output: "driver record line"))
        let fromDriver = try await savedLog()
        #expect(fromDriver.contains("driver record line"))
        #expect(!fromDriver.contains("previous session"))
    }

    @Test func recoverySideKeysLayoutsExposeSettingsWithoutBackOrHome() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }

        func labels(for rootView: some View) async throws -> [String] {
            let controller = UIHostingController(rootView: rootView)
            lease.window.rootViewController = controller
            controller.view.frame = CGRect(x: 0, y: 0, width: 400, height: 600)
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            try await Task.sleep(for: .milliseconds(250))

            var found: [String] = []
            var seen = Set<ObjectIdentifier>()
            func walk(_ node: NSObject) {
                guard seen.insert(ObjectIdentifier(node)).inserted else { return }
                if let label = node.accessibilityLabel, !label.isEmpty { found.append(label) }
                var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
                if let view = node as? UIView { children += view.subviews }
                children.forEach(walk)
            }
            walk(controller.view)
            return found
        }

        let actions = SideKeyActions(
            power: {}, powerHold: {}, volumeUp: {}, volumeDown: {}, back: {}, home: {}, settings: {})
        let tip = SideKeysTip(offersInstall: false)

        for view in [
            AnyView(SideKeysOverlay(mode: .recovery, lit: true, open: .constant(true), tip: tip, actions: actions)),
            AnyView(KeyRail(mode: .recovery, lit: true, actions: actions)),
            AnyView(KeyDeck(mode: .recovery, lit: true, actions: actions)),
        ] {
            let found = try await labels(for: view)
            #expect(found.contains("Settings"), "missing Settings in \(found)")
            #expect(!found.contains("Back"), "unexpected Back in \(found)")
            #expect(!found.contains("Home"), "unexpected Home in \(found)")
        }
    }
}

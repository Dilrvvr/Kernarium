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
        // The operation's task has not run yet: the restart takes the operation over first, and
        // the test waits for the task itself, not for a time.
        let operation = try #require(model.operation)
        model.restart()
        await operation.value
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

    /// The runtime's own record is bound to the boot as the file's is: one of another restart is
    /// not this boot's record, whichever way it comes.
    @Test func saveRecoveryLogRefusesTheRuntimesRecordOfAnotherRestart() async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        driver.sessionRecord = SessionRecord(
            text: try recordText(state: "running", restarts: 1, output: "other restart line"))
        var body: String?
        model.presentShare = { url, finished in
            body = try? String(contentsOf: url, encoding: .utf8)
            finished()
            return true
        }
        model.saveRecoveryLog()
        #expect(await eventually { body != nil })
        let text = try #require(body)
        #expect(text.contains("Andarium Recovery Log"))
        #expect(!text.contains("== Host Session Record =="))
        #expect(!text.contains("other restart line"))
    }

    /// What the log's work did, as a test's own stager records it.
    private final class StagingCalls: @unchecked Sendable {
        private let lock = NSLock()
        private var onMain: [Bool] = []
        func record(onMainThread: Bool) { lock.withLock { onMain.append(onMainThread) } }
        var calls: [Bool] { lock.withLock { onMain } }
    }

    /// A collection that a restart overtakes is masked and written for nobody.
    @Test func aCollectionThatOutlastsARestartIsNeitherMaskedNorWritten() async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        let staging = StagingCalls()
        model.stageRecoveryLog = { inputs in
            staging.record(onMainThread: Thread.isMainThread)
            return try RecoveryLogStaging.stage(inputs)
        }
        var shared = 0
        model.presentShare = { _, finished in
            shared += 1
            finished()
            return true
        }
        var held: CheckedContinuation<Void, Never>?
        driver.onRecoveryGuestLogs = { await withCheckedContinuation { held = $0 } }
        model.saveRecoveryLog()
        let operation = try #require(model.operation)
        #expect(await eventually { held != nil })

        model.restart()
        held?.resume()
        await operation.value

        #expect(staging.calls.isEmpty, "the cancelled collection was masked and written")
        #expect(shared == 0)
        #expect(model.busy == nil)
    }

    /// Masking a full Recovery log and writing it is not the main actor's work, and the person
    /// who asked gets the whole of it.
    @Test func theLogIsMaskedAndWrittenOffTheMainThread() async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        let folder = FileManager.default.temporaryDirectory
            .appendingPathComponent("recovery-log-test-\(UUID().uuidString)", isDirectory: true)
        defer { try? FileManager.default.removeItem(at: folder) }
        let staging = StagingCalls()
        model.stageRecoveryLog = { inputs in
            staging.record(onMainThread: Thread.isMainThread)
            var inputs = inputs
            inputs.folder = folder
            return try RecoveryLogStaging.stage(inputs)
        }
        // The size of a full log: the most the collection keeps of Recovery's own.
        let line = "[  12.345678] healthd: battery l=95 fe80::1ff:fe23:4567:890a, 192.0.2.77; ok\n"
        driver.recoveryLogs = RecoveryGuestLogs(
            commandLine: "console=ttyAMA0", lastInstall: "ok",
            recoveryLog: String(String(repeating: line, count: 300_000 / line.count).prefix(300_000)))
        var written: URL?
        var body: String?
        model.presentShare = { url, finished in
            written = url
            body = try? String(contentsOf: url, encoding: .utf8)
            finished()
            return true
        }
        model.saveRecoveryLog()
        #expect(await eventually { body != nil })

        #expect(staging.calls == [false], "the log was staged on \(staging.calls.map { $0 ? "main" : "a worker" })")
        #expect(written?.deletingLastPathComponent().standardizedFileURL == folder.standardizedFileURL)
        let text = try #require(body)
        #expect(text.contains("Andarium Recovery Log"))
        #expect(text.utf8.count > 200_000, "the log was cut to \(text.utf8.count) bytes")
        #expect(!text.contains("fe80::1ff:fe23:4567:890a"), "an address of the guest stayed in the log")
    }

    /// The identifiers the log is masked with are read once, as the person asks.
    @Test func theLogReadsTheGuestsIdentifiersOnce() async throws {
        let (model, maybeDriver) = makeModel()
        let driver = try #require(maybeDriver)
        driver.sessionRecord = SessionRecord(
            text: try recordText(state: "running", restarts: 0, output: "current recovery line"))
        var body: String?
        model.presentShare = { url, finished in
            body = try? String(contentsOf: url, encoding: .utf8)
            finished()
            return true
        }
        let before = driver.identifierReads
        model.saveRecoveryLog()
        #expect(await eventually { body != nil })
        #expect(try #require(body).contains("== Host Session Record =="))
        #expect(driver.identifierReads - before == 1)
    }

    /// A key as VoiceOver finds it: its label and where it is on the screen.
    private typealias KeyElement = (label: String, frame: CGRect)

    /// The keys of `rootView` in the order VoiceOver reads them, once it has settled at `size`. The
    /// labels not in `labels` (the overlay's own) are left out, and a key that the tree names twice
    /// is one.
    private func keys(
        of rootView: some View, labelled labels: [String], size: CGSize = CGSize(width: 400, height: 600)
    ) async throws -> [KeyElement] {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(rootView: rootView)
        lease.window.rootViewController = controller
        controller.view.frame = CGRect(origin: .zero, size: size)
        var found: [KeyElement] = []
        var steady = 0
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline, steady < 4 {
            try await Task.sleep(for: .milliseconds(250))
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            var seen = Set<String>()
            let keys = ScreenTree.distinctNodes(in: controller.view).compactMap { node -> KeyElement? in
                guard let label = node.accessibilityLabel, labels.contains(label), seen.insert(label).inserted
                else { return nil }
                return (label, node.accessibilityFrame)
            }
            steady = !keys.isEmpty && keys.map(\.label) == found.map(\.label)
                && zip(keys, found).allSatisfy({ $0.frame == $1.frame }) ? steady + 1 : 0
            found = keys
        }
        return found
    }

    private let sideKeyActions = SideKeyActions(
        power: {}, powerHold: {}, volumeUp: {}, volumeDown: {}, back: {}, home: {}, settings: {})
    private let allKeyLabels = ["Power", "Up", "Down", "Settings", "Back", "Home", "Volume up", "Volume down"]

    /// Recovery's open keys are one column of the width main's are, on either edge: Power, Up and
    /// Down, and Settings under Down, with no Back or Home.
    @Test(arguments: [false, true])
    func recoveryKeysAreOneColumnWithSettingsUnderDownOnEitherEdge(leading: Bool) async throws {
        let tip = SideKeysTip(offersInstall: false)
        let found = try await keys(
            of: SideKeysOverlay(
                mode: .recovery, lit: true, open: .constant(true), leading: leading, tip: tip, actions: sideKeyActions),
            labelled: allKeyLabels)
        #expect(found.map(\.label) == ["Power", "Up", "Down", "Settings"], "VoiceOver reads \(found)")
        guard found.count == 4 else { return }
        // One column: the same left edge and the width of a key, each below the one before.
        for key in found {
            #expect(abs(key.frame.minX - found[0].frame.minX) < 1, "\(key) is not in the column of \(found[0])")
            #expect(key.frame.width <= 52.5, "\(key) is wider than a key")
        }
        for (above, below) in zip(found, found.dropFirst()) {
            #expect(above.frame.maxY <= below.frame.minY + 0.5, "\(below) is not under \(above)")
        }
        // On the edge asked for.
        #expect((found[0].frame.midX < 200) == leading, "the column is at \(found[0].frame)")
    }

    /// The rail reads Power, Up, Down, Settings in a column; the deck reads Settings, Up, Down, Power
    /// across, with Settings where Android's deck has it.
    @Test func recoveryRailAndDeckKeepTheKeysInOrderWithoutBackOrHome() async throws {
        let rail = try await keys(
            of: KeyRail(mode: .recovery, lit: true, actions: sideKeyActions), labelled: allKeyLabels)
        #expect(rail.map(\.label) == ["Power", "Up", "Down", "Settings"], "the rail reads \(rail)")
        for (above, below) in zip(rail, rail.dropFirst()) {
            #expect(above.frame.maxY <= below.frame.minY + 0.5, "\(below) is not under \(above) on the rail")
        }

        let deck = try await keys(
            of: KeyDeck(mode: .recovery, lit: true, actions: sideKeyActions), labelled: allKeyLabels)
        #expect(deck.map(\.label) == ["Settings", "Up", "Down", "Power"], "the deck reads \(deck)")
        for (before, after) in zip(deck, deck.dropFirst()) {
            #expect(before.frame.maxX <= after.frame.minX + 0.5, "\(after) is not after \(before) on the deck")
        }
        let android = try await keys(
            of: KeyDeck(mode: .normal, lit: true, actions: sideKeyActions), labelled: allKeyLabels)
        let androidSettings = try #require(android.first { $0.label == "Settings" })
        let recoverySettings = try #require(deck.first { $0.label == "Settings" })
        #expect(abs(androidSettings.frame.minX - recoverySettings.frame.minX) < 1, "Settings moved on the deck")
    }
}

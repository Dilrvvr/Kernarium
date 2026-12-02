// SPDX-License-Identifier: GPL-2.0-or-later
#if ANDARIUM_BLUETOOTH && DEBUG

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
@testable import Andarium

/// A development build's console report of the run's Bluetooth
/// (`BluetoothReportConsole`, `Andarium/README.md#automation`), on a clock the
/// test turns by hand, and on the real runtime for the calls that drive it.
@MainActor @Suite(.serialized)
struct BluetoothReportConsoleTests {
    /// Holds the loop at its wait until a test lets it go, and records how long
    /// each wait was.
    @MainActor
    private final class Hand {
        private(set) var waits: [Duration] = []
        private var held: CheckedContinuation<Void, Never>?

        func sleep(_ duration: Duration) async {
            waits.append(duration)
            await withTaskCancellationHandler {
                await withCheckedContinuation { held = $0 }
            } onCancel: {
                Task { @MainActor in self.release() }
            }
        }

        var isWaiting: Bool { held != nil }

        func release() {
            let continuation = held
            held = nil
            continuation?.resume()
        }
    }

    /// What the console printed, and the report text the run gives.
    @MainActor
    private final class Room {
        var groups: [String] = []
        var text: String? = "bluetooth switch: on\nlinks now: 1\n"
    }

    private let period = Duration.seconds(30)

    private func console(period: Duration?, hand: Hand, room: Room) -> BluetoothReportConsole {
        let console = BluetoothReportConsole(period: period)
        console.report = { room.text }
        console.emit = { room.groups.append($0) }
        console.sleep = { await hand.sleep($0) }
        return console
    }

    private func until(_ seconds: Double = 8, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition() && ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(5)) }
        return condition()
    }

    /// A moment in which nothing is expected to happen.
    private func settle() async {
        try? await Task.sleep(for: .milliseconds(150))
    }

    private let firstGroup = """
        Andarium bluetooth report: bluetooth switch: on
        Andarium bluetooth report: links now: 1
        """

    // MARK: The loop's rule

    @Test func aLaunchThatStatesNoPeriodHasNoLoopAndPrintsNothing() async {
        let hand = Hand()
        let room = Room()
        let console = console(period: nil, hand: hand, room: room)
        console.update(normalRun: true)
        await settle()
        #expect(hand.waits.isEmpty)
        #expect(!hand.isWaiting)
        console.end()
        console.update(normalRun: false)
        #expect(room.groups.isEmpty)
    }

    @Test func aNormalRunPrintsOneGroupEveryPeriodAndNothingBeforeTheFirst() async {
        let hand = Hand()
        let room = Room()
        let console = console(period: period, hand: hand, room: room)
        console.update(normalRun: true)
        #expect(await until { hand.isWaiting })
        #expect(hand.waits == [period])
        #expect(room.groups.isEmpty)
        // The run goes on, and is told so again and again: one loop.
        console.update(normalRun: true)
        console.update(normalRun: true)
        await settle()
        #expect(hand.waits.count == 1)

        hand.release()
        #expect(await until { room.groups.count == 1 && hand.isWaiting })
        #expect(room.groups == [firstGroup])
        room.text = "bluetooth switch: on\nlinks now: 2\n"
        hand.release()
        #expect(await until { room.groups.count == 2 && hand.isWaiting })
        #expect(
            room.groups.last == """
                Andarium bluetooth report: bluetooth switch: on
                Andarium bluetooth report: links now: 2
                """)
        #expect(hand.waits == [period, period, period])
        console.end()
    }

    @Test func theLoopStopsWhenNoNormalRunGoesOnAndStartsAgainWithTheNextOne() async {
        let hand = Hand()
        let room = Room()
        let console = console(period: period, hand: hand, room: room)
        console.update(normalRun: true)
        #expect(await until { hand.isWaiting })
        // The run is not a normal one (any more): the wait is cancelled, and nothing is printed for it.
        console.update(normalRun: false)
        #expect(await until { !hand.isWaiting })
        await settle()
        #expect(room.groups.isEmpty)
        console.end()
        #expect(room.groups.isEmpty, "a run the loop did not serve prints nothing at its end")

        console.update(normalRun: true)
        #expect(await until { hand.isWaiting && hand.waits.count == 2 })
        hand.release()
        #expect(await until { room.groups.count == 1 })
        console.end()
    }

    @Test func theRunsEndPrintsTheReportOnceMoreAndStopsTheLoop() async {
        let hand = Hand()
        let room = Room()
        let console = console(period: period, hand: hand, room: room)
        console.update(normalRun: true)
        #expect(await until { hand.isWaiting })
        hand.release()
        #expect(await until { room.groups.count == 1 && hand.isWaiting })

        room.text = "bluetooth switch: on\nlinks now: 4\n"
        console.end()
        #expect(room.groups.count == 2)
        #expect(
            room.groups[1] == """
                Andarium bluetooth report: bluetooth switch: on
                Andarium bluetooth report: links now: 4
                """)
        // Nothing is left to print: the wait that was under way ended with the run.
        #expect(await until { !hand.isWaiting })
        await settle()
        #expect(room.groups.count == 2)
        // A second end, or a later update that says no run, prints nothing more.
        console.end()
        console.update(normalRun: false)
        #expect(room.groups.count == 2)
    }

    @Test func aNormalRunThatEndsBeforeItsFirstPeriodStillPrintsItsLastReport() async {
        let hand = Hand()
        let room = Room()
        let console = console(period: period, hand: hand, room: room)
        console.update(normalRun: true)
        #expect(await until { hand.isWaiting })
        console.end()
        #expect(room.groups == [firstGroup])
    }

    @Test func aReportTheRunCannotGiveIsNoLineAndDoesNotStopTheLoop() async {
        let hand = Hand()
        let room = Room()
        room.text = nil
        let console = console(period: period, hand: hand, room: room)
        console.update(normalRun: true)
        #expect(await until { hand.isWaiting })
        hand.release()
        #expect(await until { hand.waits.count == 2 && hand.isWaiting })
        #expect(room.groups.isEmpty)
        room.text = ""
        hand.release()
        #expect(await until { hand.waits.count == 3 && hand.isWaiting })
        #expect(room.groups.isEmpty, "an empty report is no line")
        room.text = "links now: 1\n"
        hand.release()
        #expect(await until { room.groups.count == 1 })
        console.end()
    }

    @Test func theLoopNeverKeepsTheConsoleAliveAndEndsWithIt() async {
        let hand = Hand()
        let room = Room()
        weak var weakConsole: BluetoothReportConsole?
        do {
            let console = console(period: period, hand: hand, room: room)
            weakConsole = console
            console.update(normalRun: true)
            #expect(await until { hand.isWaiting })
        }
        // The owner let go while the run went on: the console goes, and its wait ends with it.
        #expect(await until { weakConsole == nil })
        #expect(await until { !hand.isWaiting })
        await settle()
        #expect(room.groups.isEmpty)
        #expect(hand.waits.count == 1)
    }

    // MARK: The runtime's calls

    private struct Rig {
        let model: AppModel
        let runtime: LiveRuntime
        let directory: URL
    }

    /// An application model on a real runtime over empty storage, started with `environment`.
    private func rig(environment: [String: String]) throws -> Rig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        // The report of a launch that offers Bluetooth LE, as the rows below read it.
        model.bluetoothLE = .on
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")),
            environment: environment)
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.prepareFilesOverride = { _ in }
        return Rig(model: model, runtime: runtime, directory: directory)
    }

    private func layOut(_ runtime: LiveRuntime) {
        let view = GuestMetalView(frame: .zero, device: nil)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
    }

    /// The runtime's run: it begins when the test starts the guest and ends, with result 0, when the test lets it.
    private nonisolated final class Run: @unchecked Sendable {
        private let lock = NSLock()
        private var began = false
        private let gate = DispatchSemaphore(value: 0)
        func body() -> Int32 {
            lock.withLock { began = true }
            gate.wait()
            return 0
        }
        var hasBegun: Bool { lock.withLock { began } }
        func end() { gate.signal() }
    }

    @Test func aRunThatStatesThePeriodPrintsWhileItGoesOnAndOnceMoreAtItsEnd() async throws {
        let rig = try rig(environment: ["ANDARIUM_BLUETOOTH_REPORT_SECONDS": "30"])
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let hand = Hand()
        let room = Room()
        let console = rig.runtime.bluetoothReportConsole
        console.emit = { room.groups.append($0) }
        console.sleep = { await hand.sleep($0) }
        let run = Run()
        rig.runtime.guestRunOverride = { run.body() }
        defer { run.end() }
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { run.hasBegun }, "the run never began")

        // The normal run has the loop, whose first wait is the stated period; nothing has been printed yet.
        try #require(await until { hand.isWaiting })
        #expect(hand.waits == [.seconds(30)])
        #expect(room.groups.isEmpty)
        hand.release()
        try #require(await until { room.groups.count == 1 && hand.isWaiting })
        let periodic = try #require(room.groups.first)
        let lines = periodic.split(separator: "\n").map(String.init)
        #expect(lines.first?.hasPrefix("Andarium bluetooth report: bluetooth switch: ") == true)
        #expect(lines.allSatisfy { $0.hasPrefix("Andarium bluetooth report: ") })
        #expect(lines.contains("Andarium bluetooth report: this run asked for bluetooth: no"))
        // Every group holds exactly what the bug report's entry holds (the Simulator makes no Bluetooth session).
        let entry = try #require(rig.runtime.bluetoothReportEntry())
        let expected = ConsoleReport.bluetooth(String(decoding: entry.data, as: UTF8.self))
        #expect(periodic == expected)

        // The run ends: one more group, from the same entry the bug report uses, and no wait is left.
        run.end()
        try #require(await until { room.groups.count == 2 })
        #expect(room.groups[1] == expected)
        #expect(await until { !hand.isWaiting })
        await settle()
        #expect(room.groups.count == 2)
    }

    @Test func aLaunchThatStatesNoPeriodRunsWithoutALoopOrALine() async throws {
        let rig = try rig(environment: [:])
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let hand = Hand()
        let room = Room()
        let console = rig.runtime.bluetoothReportConsole
        console.emit = { room.groups.append($0) }
        console.sleep = { await hand.sleep($0) }
        let run = Run()
        rig.runtime.guestRunOverride = { run.body() }
        defer { run.end() }
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { run.hasBegun }, "the run never began")
        await settle()
        #expect(hand.waits.isEmpty)
        run.end()
        try #require(await until { rig.runtime.runStartedAt == nil }, "the run never ended")
        await settle()
        #expect(room.groups.isEmpty)
    }

    @Test func aRecoveryRunHasNoLoopAndPrintsNothingAtItsEnd() async throws {
        let rig = try rig(environment: ["ANDARIUM_BLUETOOTH_REPORT_SECONDS": "30"])
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let hand = Hand()
        let room = Room()
        let console = rig.runtime.bluetoothReportConsole
        console.emit = { room.groups.append($0) }
        console.sleep = { await hand.sleep($0) }
        let run = Run()
        rig.runtime.guestRunOverride = { run.body() }
        defer { run.end() }
        rig.model.start(.recovery)
        layOut(rig.runtime)
        try #require(await until { run.hasBegun }, "the run never began")
        await settle()
        #expect(hand.waits.isEmpty)
        run.end()
        try #require(await until { rig.runtime.runStartedAt == nil }, "the run never ended")
        await settle()
        #expect(room.groups.isEmpty)
    }
}

#endif

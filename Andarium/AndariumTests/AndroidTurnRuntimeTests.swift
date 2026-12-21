// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit

@testable import Andarium

/// What the real runtime does to learn how Android has turned its screen: one events stream for a run, opened only
/// when Android is up, the guest can be asked and the interface does not rotate itself; one read of the display for
/// the stream's opening and for each line that asks; the stream closed while the guest cannot be asked, in the
/// background, as Android restarts or shuts down, and when the run ends; a lost stream opened again after the
/// watch's waits; and the views upright when it is over. The guest the run starts and the stream and the display it
/// answers are stand-ins.
@MainActor
@Suite(.serialized)
final class AndroidTurnRuntimeTests {
    // The model of a test adopts the process's App Intent hub, which the suites of Add to Home Screen replace: these
    // take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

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

    /// The guest as the stream and the read see it: what was asked of it is counted, and what it answers is the
    /// test's.
    private nonisolated final class TurnGuest: @unchecked Sendable {
        private let lock = NSLock()
        private var opened = 0
        private var closed = 0
        private var reads = 0
        private var openedCalls: [@Sendable () -> Void] = []
        private var lineCalls: [@Sendable () -> Void] = []
        private var endings: [Int: Error?] = [:]
        private var answers: [Int?] = []
        private var held: [CheckedContinuation<Void, Never>] = []
        private var holdsReads = false
        private var waits: [Duration] = []
        private var cancelledWaits = 0
        private var stubborn: Set<Int> = []
        private var instantWaits = false

        var streamsOpened: Int { lock.withLock { opened } }
        var streamsClosed: Int { lock.withLock { closed } }
        var readsMade: Int { lock.withLock { reads } }
        var waited: [Duration] { lock.withLock { waits } }
        /// The waits that were cancelled before they were over.
        var waitsCancelled: Int { lock.withLock { cancelledWaits } }
        var readsHeld: Int { lock.withLock { held.count } }

        func answer(_ turns: Int?...) { lock.withLock { answers += turns } }
        /// The next reads wait until `releaseReads`.
        func holdReads() { lock.withLock { holdsReads = true } }
        func releaseReads() {
            let waiting = lock.withLock {
                holdsReads = false
                defer { held = [] }
                return held
            }
            for read in waiting { read.resume() }
        }
        /// The waits between tries are over as soon as they begin.
        func waitsAreInstant() { lock.withLock { instantWaits = true } }
        /// The stream numbered `index` (from 0) does not hear that it is cancelled, as one that is stuck.
        func stream(_ index: Int, hearsNoCancel: Bool) {
            lock.withLock { if hearsNoCancel { stubborn.insert(index) } else { stubborn.remove(index) } }
        }

        /// adbd took the command of the stream numbered `index`.
        func streamOpened(_ index: Int = 0) { call(index, \.openedCalls) }
        /// A line of the stream numbered `index` asks for a read.
        func line(_ index: Int = 0) { call(index, \.lineCalls) }
        /// The stream numbered `index` ends, with `error` where it was lost.
        func end(_ index: Int = 0, with error: Error? = nil) { lock.withLock { endings[index] = .some(error) } }

        private func call(_ index: Int, _ list: KeyPath<TurnGuest, [@Sendable () -> Void]>) {
            let call = lock.withLock { () -> (@Sendable () -> Void)? in
                let calls = self[keyPath: list]
                return index < calls.count ? calls[index] : nil
            }
            call?()
        }

        var surroundings: AndroidTurnRunner.Surroundings {
            AndroidTurnRunner.Surroundings(
                stream: { [self] opened, line in try await hold(opened: opened, line: line) },
                read: { [self] in await read() },
                sleep: { [self] duration in try await wait(duration) })
        }

        private func hold(opened: @escaping @Sendable () -> Void, line: @escaping @Sendable () -> Void) async throws {
            let index = lock.withLock { () -> Int in
                self.opened += 1
                openedCalls.append(opened)
                lineCalls.append(line)
                return self.opened - 1
            }
            defer { lock.withLock { closed += 1 } }
            while true {
                if let ending = lock.withLock({ endings[index] }) {
                    if let error = ending { throw error }
                    return
                }
                if !lock.withLock({ stubborn.contains(index) }), Task.isCancelled { throw CancellationError() }
                try? await Task.sleep(for: .milliseconds(2))
            }
        }

        private func read() async -> Int? {
            let answer = lock.withLock { () -> Int? in
                reads += 1
                return answers.isEmpty ? nil : answers.removeFirst()
            }
            if lock.withLock({ holdsReads }) {
                await withCheckedContinuation { continuation in
                    lock.withLock { held.append(continuation) }
                }
            }
            return answer
        }

        private func wait(_ duration: Duration) async throws {
            let instant = lock.withLock { () -> Bool in
                waits.append(duration)
                return instantWaits
            }
            if instant { return }
            do {
                try await Task.sleep(for: .seconds(3600))
            } catch {
                lock.withLock { cancelledWaits += 1 }
                throw error
            }
        }
    }

    private struct Rig {
        let model: AppModel
        let runtime: LiveRuntime
        let directory: URL
        let guest: TurnGuest
    }

    /// A model on a real runtime whose run asks a stand-in guest how Android has turned.
    private func rig() throws -> Rig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity,
            releaseDirectory: systemDirectory)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 41_000_000_000)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(version: "17", release: "r33", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")))
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.prepareFilesOverride = { _ in }
        let guest = TurnGuest()
        runtime.androidTurnSurroundings = guest.surroundings
        return Rig(model: model, runtime: runtime, directory: directory, guest: guest)
    }

    private func layOut(_ runtime: LiveRuntime) {
        let view = GuestMetalView(frame: .zero, device: nil)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
    }

    private func until(_ seconds: Double = 30, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition(), ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(5)) }
        return condition()
    }

    /// Nothing happens in this time that should not: the time a negative check is given.
    private func quiet() async { try? await Task.sleep(for: .milliseconds(150)) }

    private func begin(_ rig: Rig, _ run: Run, mode: StartMode = .normal) async throws {
        rig.runtime.guestRunOverride = { run.body() }
        rig.model.start(mode)
        layOut(rig.runtime)
        try #require(await until { run.hasBegun }, "the run never began")
    }

    private func finish(_ rig: Rig, _ run: Run) async {
        run.end()
        _ = await until { rig.model.phase == .home || rig.model.phase == .failed }
        try? FileManager.default.removeItem(at: rig.directory)
    }

    private func completeBoot(_ rig: Rig) {
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
    }

    /// The boot is complete, the stream is open and the first read is answered: the state a run is in for most of its
    /// life.
    private func settled(_ rig: Rig, firstAnswer: Int = 0) async throws {
        rig.guest.answer(firstAnswer)
        completeBoot(rig)
        try #require(await until { rig.guest.streamsOpened == 1 }, "no stream was opened")
        rig.guest.streamOpened()
        try #require(await until { rig.guest.readsMade == 1 }, "the opening of the stream asked for no read")
    }

    // MARK: When the stream is open

    @Test func noStreamIsOpenedBeforeAndroidIsUp() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        await quiet()
        #expect(rig.guest.streamsOpened == 0)
        #expect(rig.runtime.androidTurnRunner?.streamIsUp == false)
        completeBoot(rig)
        #expect(await until { rig.guest.streamsOpened == 1 })
        await finish(rig, run)
    }

    @Test func aRunOfTheHostsOwnRotationAsksNothing() async throws {
        let rig = try rig()
        rig.model.hostDrivesGuestRotation = true
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        await quiet()
        #expect(rig.guest.streamsOpened == 0, "an interface that turns itself shows the guest as it is")
        #expect(rig.guest.readsMade == 0)
        await finish(rig, run)
    }

    @Test func aRecoveryRunAsksNothing() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run, mode: .recovery)
        completeBoot(rig)
        await quiet()
        #expect(rig.guest.streamsOpened == 0, "Recovery is no Android to ask")
        #expect(rig.guest.readsMade == 0)
        #expect(rig.model.androidTurn == .upright)
        await finish(rig, run)
    }

    @Test func aRotationOfTheInterfaceMidRunClosesTheStreamAndAnotherOpensIt() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        try await settled(rig, firstAnswer: 1)
        try #require(await until { rig.model.androidTurn == .left })
        rig.model.hostDrivesGuestRotation = true
        #expect(await until { rig.guest.streamsClosed == 1 }, "the interface turns now: no stream is wanted")
        #expect(rig.model.androidTurn == .upright)
        rig.model.hostDrivesGuestRotation = false
        #expect(await until { rig.guest.streamsOpened == 2 })
        await finish(rig, run)
    }

    // MARK: Over the run

    @Test func oneStreamServesEveryTurnOfTheRunAndNothingElseIsAsked() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        try await settled(rig, firstAnswer: 0)
        #expect(rig.model.androidTurn == .upright)
        for (answer, turn) in [(1, AndroidTurn.left), (0, .upright), (3, .right), (2, .upsideDown)] {
            let reads = rig.guest.readsMade
            rig.guest.answer(answer)
            rig.guest.line()
            #expect(await until { rig.model.androidTurn == turn }, "the line did not turn the views to \(turn)")
            #expect(rig.guest.readsMade == reads + 1, "a line is one read")
        }
        await quiet()
        #expect(rig.guest.streamsOpened == 1, "one stream for the run")
        #expect(rig.runtime.androidTurnRunner?.streamsOpened == 1)
        #expect(rig.guest.waited.isEmpty, "nothing waits and nothing polls while the stream is quiet")
        await finish(rig, run)
    }

    @Test func aBurstOfLinesIsOneReadMoreThanTheOneUnderWay() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        rig.guest.answer(1, 2)
        rig.guest.holdReads()
        completeBoot(rig)
        try #require(await until { rig.guest.streamsOpened == 1 })
        rig.guest.streamOpened()
        try #require(await until { rig.guest.readsHeld == 1 }, "the first read is under way")
        for _ in 0..<5 { rig.guest.line() }
        await quiet()
        #expect(rig.guest.readsMade == 1, "no read is made while one is under way")
        rig.guest.releaseReads()
        #expect(await until { rig.model.androidTurn == .upsideDown }, "the second read is the one that shows")
        await quiet()
        #expect(rig.guest.readsMade == 2, "five lines in a burst are one read more")
        await finish(rig, run)
    }

    @Test func theRunsEndClosesTheStreamAndLeavesTheViewsUpright() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        try await settled(rig, firstAnswer: 1)
        try #require(await until { rig.model.androidTurn == .left })
        await finish(rig, run)
        #expect(await until { rig.guest.streamsClosed == 1 }, "the stream ends with the run")
        #expect(rig.model.androidTurn == .upright)
        #expect(rig.runtime.androidTurnRunner == nil)
        await quiet()
        #expect(rig.guest.streamsOpened == 1)
    }

    // MARK: While the guest cannot be asked

    @Test func theStreamIsClosedWhileTheGuestCannotBeAskedAndTheViewsKeepTheirTurn() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        try await settled(rig, firstAnswer: 1)
        try #require(await until { rig.model.androidTurn == .left })
        let pause = rig.runtime.pause
        pause.guestDidEnd()
        #expect(await until { rig.guest.streamsClosed == 1 }, "a guest that cannot be asked is not asked")
        #expect(rig.model.androidTurn == .left, "what was last read stays")
        #expect(rig.runtime.androidTurnRunner?.streamIsUp == false)
        rig.guest.answer(0)
        pause.guestDidStart()
        #expect(await until { rig.guest.streamsOpened == 2 })
        rig.guest.streamOpened(1)
        #expect(await until { rig.model.androidTurn == .upright }, "read again once the guest can be asked")
        await finish(rig, run)
    }

    @Test func theStreamIsClosedInTheBackgroundAndOpenedWhenTheApplicationIsBack() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        try await settled(rig)
        NotificationCenter.default.post(name: UIApplication.didEnterBackgroundNotification, object: nil)
        #expect(await until { rig.guest.streamsClosed == 1 }, "no stream stays open behind the application")
        await quiet()
        #expect(rig.guest.streamsOpened == 1)
        NotificationCenter.default.post(name: UIApplication.willEnterForegroundNotification, object: nil)
        #expect(await until { rig.guest.streamsOpened == 2 })
        await finish(rig, run)
    }

    // MARK: As Android goes down and comes up

    @Test func aRestartOfAndroidClosesTheStreamAndTheNextBootOpensOne() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        try await settled(rig, firstAnswer: 3)
        try #require(await until { rig.model.androidTurn == .right })
        rig.runtime.guestRestarted(.began(restart: 1))
        #expect(await until { rig.guest.streamsClosed == 1 })
        #expect(rig.model.androidTurn == .upright, "a screen that restarts is upright")
        await quiet()
        #expect(rig.guest.streamsOpened == 1, "none while Android boots")
        rig.guest.answer(1)
        completeBoot(rig)
        #expect(await until { rig.guest.streamsOpened == 2 })
        await finish(rig, run)
    }

    @Test func androidGoingDownClosesTheStream() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        try await settled(rig, firstAnswer: 1)
        try #require(await until { rig.model.androidTurn == .left })
        rig.runtime.androidGoingDown()
        #expect(
            await until { rig.guest.streamsClosed == 1 }, "adb goes first, and no failure of the stream is the run's")
        #expect(rig.model.androidTurn == .upright)
        await quiet()
        #expect(rig.guest.streamsOpened == 1)
        await finish(rig, run)
    }

    // MARK: A stream that is lost

    @Test func aLostStreamIsOpenedAgainAfterTheWatchsWaitsAndAfterTheLastItIsLeftAlone() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        rig.guest.waitsAreInstant()
        rig.guest.answer(1)
        completeBoot(rig)
        try #require(await until { rig.guest.streamsOpened == 1 })
        for index in 0..<4 {
            rig.guest.end(index, with: POSIXError(.ECONNRESET))
            #expect(
                await until { rig.guest.streamsOpened == index + 2 }, "the stream \(index + 1) was not opened again")
        }
        rig.guest.end(4, with: POSIXError(.ECONNRESET))
        #expect(await until { rig.guest.streamsClosed == 5 })
        await quiet()
        #expect(rig.guest.streamsOpened == 5, "after the last wait the watch leaves it to the next lifecycle event")
        #expect(rig.guest.waited == [.seconds(1), .seconds(2), .seconds(4), .seconds(8)])
        // The lifecycle says the guest can be asked again: the watch begins anew.
        rig.runtime.pause.guestDidEnd()
        rig.runtime.pause.guestDidStart()
        #expect(await until { rig.guest.streamsOpened == 6 })
        await finish(rig, run)
    }

    @Test func theEndOfAStreamThatWasClosedIsNotTheEndOfTheOneThatReplacedIt() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        rig.guest.stream(0, hearsNoCancel: true)
        try await settled(rig)
        rig.runtime.pause.guestDidEnd()
        rig.guest.answer(0)
        rig.runtime.pause.guestDidStart()
        try #require(await until { rig.guest.streamsOpened == 2 })
        rig.guest.streamOpened(1)
        try #require(await until { rig.guest.readsMade == 2 })
        await quiet()
        // The first stream, which never heard it was cancelled, ends now.
        rig.guest.end(0, with: POSIXError(.ECONNRESET))
        #expect(await until { rig.guest.streamsClosed == 1 })
        await quiet()
        #expect(rig.guest.waited.isEmpty, "the old stream's end is not a loss of the new one")
        #expect(rig.runtime.androidTurnRunner?.streamIsUp == true)
        #expect(rig.guest.streamsOpened == 2)
        await finish(rig, run)
    }

    @Test func theOpeningAndTheLinesOfAStreamThatWasReplacedAreNotHeard() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        rig.guest.stream(0, hearsNoCancel: true)
        try await settled(rig)
        rig.runtime.pause.guestDidEnd()
        rig.guest.answer(0)
        rig.runtime.pause.guestDidStart()
        try #require(await until { rig.guest.streamsOpened == 2 })
        // The new stream is not open yet: the old one's opening, late, is not its opening.
        rig.guest.streamOpened(0)
        await quiet()
        #expect(rig.guest.readsMade == 1, "an old stream's opening read the display")
        rig.guest.streamOpened(1)
        try #require(await until { rig.guest.readsMade == 2 })
        rig.guest.line(0)
        await quiet()
        #expect(rig.guest.readsMade == 2, "a line of the old stream asked for a read")
        rig.guest.answer(1)
        rig.guest.line(1)
        #expect(await until { rig.model.androidTurn == .left }, "a line of the stream that serves the run is heard")
        #expect(rig.guest.readsMade == 3)
        await finish(rig, run)
    }

    @Test func aReadThatWasUnderWayWhenTheGuestWasHeldIsNotTheAnswerToTheReadAfterIt() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        // The first read says left and is held; the one after the hold says upright.
        rig.guest.answer(1, 0)
        rig.guest.holdReads()
        completeBoot(rig)
        try #require(await until { rig.guest.streamsOpened == 1 })
        rig.guest.streamOpened()
        try #require(await until { rig.guest.readsHeld == 1 })
        rig.runtime.pause.guestDidEnd()
        try #require(await until { rig.guest.streamsClosed == 1 })
        rig.runtime.pause.guestDidStart()
        try #require(await until { rig.guest.streamsOpened == 2 })
        rig.guest.streamOpened(1)
        try #require(await until { rig.guest.readsHeld == 2 })
        rig.guest.releaseReads()
        try #require(await until { rig.guest.readsMade == 2 })
        await quiet()
        #expect(rig.model.androidTurn == .upright, "the old read's answer, which came first, is not the new one's")
        await finish(rig, run)
    }

    @Test func aWaitBeforeAnotherTryIsCancelledWhenTheGuestCannotBeAsked() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        try #require(await until { rig.guest.streamsOpened == 1 })
        rig.guest.end(0, with: POSIXError(.ECONNRESET))
        try #require(await until { rig.guest.waited == [.seconds(1)] }, "no wait began")
        #expect(rig.guest.waitsCancelled == 0)
        rig.runtime.pause.guestDidEnd()
        #expect(await until { rig.guest.waitsCancelled == 1 }, "a wait for a try that is not wanted went on")
        await quiet()
        #expect(rig.guest.streamsOpened == 1)
        await finish(rig, run)
    }
}

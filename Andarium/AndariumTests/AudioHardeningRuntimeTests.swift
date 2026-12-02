// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
import UIKit
@testable import Andarium

/// What the real runtime does about Android's audio hardening (`AudioHardeningOff`, whose attempts the package's
/// tests hold on a virtual clock): a run sends the command once at each boot that completes, in every background
/// setting and in every start, and again after the guest restarts inside the run; a guest the host holds still is
/// asked at its resume; a run that has ended sends nothing. The guest's shell is a stand-in that records what the
/// runtime asked, and the wait between two attempts is the test's.
@MainActor
@Suite(.serialized)
final class AudioHardeningRuntimeTests {
    // The model of a test adopts the process's App Intent hub, which the suites of Add to Home Screen replace: these
    // take turns with them (`AndroidAppsHubLock`).
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private nonisolated static let call = Data("calling AudioManager.setHardeningOverride(HARDENING_DISABLE)\n".utf8)
    private nonisolated static let applied = ShellResult(stdout: call, exitCode: 0)
    /// A refusal as the shell gives it: the call's line on stdout, the exception on stderr, status 255.
    private nonisolated static let refused = ShellResult(
        stdout: call, stderr: Data("Exception occurred while executing 'set-hardening':\n".utf8), exitCode: 255)
    /// The same streams with a status of zero: only the exception tells.
    private nonisolated static let refusedWithZero = ShellResult(
        stdout: call, stderr: Data("Exception occurred while executing 'set-hardening':\n".utf8), exitCode: 0)

    /// The guest's shell for the hardening command: each command takes the next step (the last repeats), counted. It
    /// is the runtime's override, so it runs off the main actor, as the runtime's own does.
    private nonisolated final class Shell: @unchecked Sendable {
        enum Step: Sendable {
            case answer(ShellResult)
            /// Waits as a connect does on a guest that stands still, until the command is cancelled.
            case hangs
        }

        private let lock = NSLock()
        private var steps: [Step]
        private var asked = 0
        private var ended = 0

        init(_ steps: [Step]) { self.steps = steps }

        var count: Int { lock.withLock { asked } }
        var cancelled: Int { lock.withLock { ended } }

        func run(_ command: String, _ limit: Duration) async throws -> ShellResult {
            let step = lock.withLock { () -> Step in
                asked += 1
                return steps.count > 1 ? steps.removeFirst() : steps[0]
            }
            switch step {
            case let .answer(result):
                return result
            case .hangs:
                do { try await Task.sleep(for: .seconds(3600)) } catch {
                    lock.withLock { ended += 1 }
                    throw error
                }
                return ShellResult(exitCode: 1)
            }
        }
    }

    private struct Rig {
        let model: AppModel
        let runtime: LiveRuntime
        let directory: URL
        let shell: Shell
    }

    /// An application model on a real runtime over empty storage, whose guest has `background`, whose hardening
    /// command goes through `steps`, and whose wait between two attempts is `wait`: by default it never ends, so
    /// the state after an answer is the state the test reads.
    private func rig(
        background: BackgroundMode = .default, _ steps: [Shell.Step] = [.answer(applied)],
        wait: @escaping @Sendable (Duration) async throws -> Void = { _ in try await Task.sleep(for: .seconds(3600)) }
    ) throws -> Rig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000)
        var guest = Guest.fresh(on: host)
        guest.background = background
        let model = AppModel(
            guest: guest, host: host,
            system: SystemInfo(version: "17", release: "r31", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")))
        model.driver = runtime
        model.snapshotDriver = runtime
        runtime.prepareFilesOverride = { _ in }
        let shell = Shell(steps)
        runtime.audioHardeningShellOverride = { command, limit in try await shell.run(command, limit) }
        runtime.audioHardeningSleep = wait
        return Rig(model: model, runtime: runtime, directory: directory, shell: shell)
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

    private func until(_ seconds: Double = 30, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition(), ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(5)) }
        return condition()
    }

    /// A moment in which nothing is expected to happen.
    private func settle() async {
        try? await Task.sleep(for: .milliseconds(200))
    }

    /// Blocks the thread it is called on, which is the main actor's when a test calls it: the time a busy main actor
    /// takes.
    private nonisolated static func blockUntil(_ signal: DispatchSemaphore, seconds: Int) -> Bool {
        signal.wait(timeout: .now() + .seconds(seconds)) == .success
    }

    /// Starts the rig's guest as `mode` and returns once the run has begun.
    private func begin(_ rig: Rig, _ run: Run, mode: StartMode = .normal) async throws {
        rig.runtime.guestRunOverride = { run.body() }
        rig.model.start(mode)
        layOut(rig.runtime)
        try #require(await until { run.hasBegun }, "the run never began")
    }

    private func finish(_ rig: Rig, _ run: Run, clean: Bool = true) async {
        run.end()
        _ = await until { rig.model.phase == .home || rig.model.phase == .failed }
        if clean { try? FileManager.default.removeItem(at: rig.directory) }
    }

    private func completeBoot(_ rig: Rig) {
        rig.runtime.reached([], bootCompleted: true, recoveryStarted: false)
    }

    @Test func aNormalRunAsksOnceAtEachBootThatCompletesAndAgainAfterEachRestartOfTheGuest() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        #expect(rig.shell.count == 0, "nothing is asked before Android says its boot is done")
        #expect(rig.runtime.audioHardening?.phase == .waiting)

        completeBoot(rig)
        try #require(await until { rig.shell.count == 1 && rig.runtime.audioHardening?.phase == .off })
        // The same boot reported again, and a console that says nothing new, ask nothing more.
        completeBoot(rig)
        rig.runtime.reached([], bootCompleted: false, recoveryStarted: false)
        await settle()
        #expect(rig.shell.count == 1)

        // The guest restarts itself in place: Android's memory is new, and so is the question.
        rig.runtime.guestRestarted(.began(restart: 1))
        #expect(rig.runtime.audioHardening?.phase == .waiting)
        rig.runtime.guestRestarted(.booted(restart: 1))
        await settle()
        #expect(rig.shell.count == 1, "the restarted guest is asked when it completes its boot, not before")
        completeBoot(rig)
        try #require(await until { rig.shell.count == 2 && rig.runtime.audioHardening?.phase == .off })
        #expect(rig.runtime.audioHardening?.boots == 2)
        await finish(rig, run)
    }

    @Test func everyBackgroundSettingAsksAtTheBootThatCompletes() async throws {
        for mode in BackgroundMode.allCases {
            let rig = try rig(background: mode)
            let run = Run()
            try await begin(rig, run)
            completeBoot(rig)
            #expect(await until { rig.shell.count == 1 && rig.runtime.audioHardening?.phase == .off }, "\(mode)")
            await finish(rig, run)
        }
    }

    @Test func aGuestThatRefusedTheCommandIsAskedAgainWithinTheBoot() async throws {
        // The wait between the attempts is over at once: the test never waits for the real two seconds.
        let rig = try rig([.answer(Self.refused), .answer(Self.applied)], wait: { _ in })
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        try #require(await until { rig.shell.count == 2 && rig.runtime.audioHardening?.phase == .off })
        await settle()
        #expect(rig.shell.count == 2, "no command after the first success")
        await finish(rig, run)
    }

    @Test func anExceptionOnStderrIsNotSuccessWhateverTheStatus() async throws {
        let rig = try rig([.answer(Self.refusedWithZero)])
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        try #require(await until { rig.shell.count == 1 })
        await settle()
        #expect(rig.runtime.audioHardening?.phase == .running, "the exception on stderr was read as success")
        await finish(rig, run)
    }

    @Test func aRecoveryStartAsksNothingUntilItsRebootBootsAndroidInTheSameRun() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run, mode: .recovery)
        #expect(rig.runtime.audioHardening != nil, "the run is armed for the Android that Recovery's reboot starts")
        // Recovery starts its service and completes no boot of Android.
        rig.runtime.reached([], bootCompleted: false, recoveryStarted: true)
        await settle()
        #expect(rig.shell.count == 0)
        // "Reboot system now": the guest restarts in place, and Android completes its boot in this run.
        rig.runtime.guestRestarted(.began(restart: 1))
        await settle()
        #expect(rig.shell.count == 0)
        completeBoot(rig)
        try #require(await until { rig.shell.count == 1 && rig.runtime.audioHardening?.phase == .off })
        await settle()
        #expect(rig.shell.count == 1, "exactly one command after Android completes")
        await finish(rig, run)
    }

    @Test func aFrameworkRestartWithoutANewKernelAsksAgainAtTheCompletionThatFollowsIt() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        let sink = rig.runtime.makeConsoleSink()
        // A boot as the console shows it: the zygote starts, and the completion comes after it.
        sink.feed(Data("""
            [   11.2][    T1] init: starting service 'zygote'...
            [   12.7][    T1] init: processing action (sys.boot_completed=1) from (/system/etc/init/hw/init.rc:1281)
            [   12.8][    T1] init: processing action (sys.boot_completed=1) from (/system/etc/init/atrace.rc:558)

            """.utf8))
        try #require(await until { rig.shell.count == 1 && rig.runtime.audioHardening?.phase == .off })
        // The watchdog kills system_server: init restarts the zygote, no kernel restarts, and the completion comes
        // again, as many times as the rc files have actions for it.
        sink.feed(Data("""
            [  233.4][    T1] init: Service 'zygote' (pid 431) received SIGKILL
            [  233.5][    T1] init: starting service 'zygote_secondary'...
            [  233.5][    T1] init: starting service 'zygote'...
            [  246.1][ T2558] apexd: markBootCompleted() received by ApexService
            [  246.1][    T1] init: processing action (sys.boot_completed=1) from (/system/etc/init/hw/init.rc:1281)
            [  246.1][    T1] init: processing action (sys.boot_completed=1) from (/system/etc/init/atrace.rc:558)

            """.utf8))
        try #require(await until { rig.shell.count == 2 && rig.runtime.audioHardening?.phase == .off })
        await settle()
        #expect(rig.shell.count == 2, "one command for each completion of the framework")
        #expect(rig.runtime.audioHardening?.boots == 2)
        await finish(rig, run)
    }

    @Test func aGuestTheHostHoldsStillIsAskedAtItsResumeAndNotBefore() async throws {
        let rig = try rig([.hangs, .answer(Self.applied)])
        let run = Run()
        try await begin(rig, run)
        try #require(!rig.runtime.clock.isPaused)
        // The boot completes and the command waits on a connect; then the host holds the guest still.
        completeBoot(rig)
        try #require(await until { rig.shell.count == 1 })
        rig.runtime.clock.pause()
        try #require(await until { rig.shell.cancelled == 1 }, "the command in flight is cancelled at the pause")
        await settle()
        #expect(rig.shell.count == 1 && rig.runtime.audioHardening?.phase == .running)
        rig.runtime.clock.resume()
        try #require(await until { rig.shell.count == 2 && rig.runtime.audioHardening?.phase == .off })
        await settle()
        #expect(rig.shell.count == 2, "the command lands once after the resume")
        await finish(rig, run)
    }

    @Test func aBootThatCompletesWhileTheGuestIsHeldAsksAtTheResume() async throws {
        let rig = try rig()
        let run = Run()
        try await begin(rig, run)
        rig.runtime.clock.pause()
        completeBoot(rig)
        await settle()
        #expect(rig.shell.count == 0 && rig.runtime.audioHardening?.phase == .running)
        rig.runtime.clock.resume()
        try #require(await until { rig.shell.count == 1 && rig.runtime.audioHardening?.phase == .off })
        await finish(rig, run)
    }

    @Test func theCommandDoesNotWaitForTheMainActorAtTheBootsCompletion() async throws {
        let rig = try rig()
        let signal = DispatchSemaphore(value: 0)
        rig.runtime.audioHardeningShellOverride = { _, _ in
            signal.signal()
            return Self.applied
        }
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        // The main actor is busy from here on, as it is while the rest of the completion's work runs: the
        // command is sent from the thread of its own, not behind it.
        #expect(Self.blockUntil(signal, seconds: 10), "the command waited for the main actor")
        await finish(rig, run)
    }

    @Test func aRunThatEndsStopsTheAttemptsAndTheNextRunStartsClean() async throws {
        let rig = try rig([.answer(Self.refused)])
        let run = Run()
        try await begin(rig, run)
        completeBoot(rig)
        try #require(await until { rig.shell.count >= 1 })
        let machine = try #require(rig.runtime.audioHardening)
        await finish(rig, run, clean: false)
        #expect(rig.runtime.audioHardening == nil && machine.phase == .stopped)
        await settle()
        let asked = rig.shell.count
        await settle()
        #expect(rig.shell.count == asked, "no attempt after the run's end")

        // Another run of the same runtime has a machine of its own, which asks at its own boot.
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let second = Run()
        rig.runtime.guestRunOverride = { second.body() }
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { second.hasBegun }, "the second run never began")
        let fresh = try #require(rig.runtime.audioHardening)
        #expect(fresh !== machine && fresh.phase == .waiting)
        completeBoot(rig)
        try #require(await until { rig.shell.count > asked })
        await finish(rig, second)
    }
}

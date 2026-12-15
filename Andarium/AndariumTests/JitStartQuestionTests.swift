// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import GuestHostCore
import Testing
import UIKit
@testable import Andarium

/// A person who turned JIT on is asked on the boot screen before a start goes
/// without it: on the real LiveRuntime with the files' preparation held where
/// a test wants it. The question comes before any file of the guest is
/// touched, Stop at it ends the start as a start before the runtime ends, and
/// what the person answered is written to the start's record.
@MainActor @Suite(.serialized)
struct JitStartQuestionTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000)
    private let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1")

    private struct Rig {
        let model: AppModel
        let runtime: LiveRuntime
        let storage: TwoDiskStorage
        let directory: URL
        let record: URL
    }

    /// How the status stands for a start of this rig: a serving debugger was
    /// read once (the launch has JIT intent) and what it left behind.
    private enum Standing {
        /// Nothing prepared: the debugger left before it served.
        case noDebugger
        /// The memory was prepared for another guest shape.
        case otherSettings
        /// The debugger could not prepare it.
        case failed
        /// No intent: the launch never saw a serving debugger.
        case noIntent
    }

    private func rig(_ standing: Standing = .noDebugger, policy: JitLaunchPolicy = .automatic) throws -> Rig {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.jitPolicy = policy
        model.jitAvailable = true
        if standing != .noIntent {
            // A serving debugger was read once, and is gone.
            model.jit.debuggerAttached = true
            model.jit.debuggerAttached = false
        }
        switch standing {
        case .noDebugger, .noIntent: break
        case .otherSettings: model.jit.region = .prepared
        case .failed: model.jit.region = .failed
        }
        let record = directory.appendingPathComponent("session.txt")
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")),
            sessionRecord: record)
        model.driver = runtime
        model.snapshotDriver = runtime
        return Rig(model: model, runtime: runtime, storage: storage, directory: directory, record: record)
    }

    private func until(_ seconds: Double = 8, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition() && ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(10)) }
        return condition()
    }

    /// Holds each preparation of the guest's files where it begins.
    @MainActor private final class Hold {
        private var waits: [CheckedContinuation<Void, Never>] = []
        private(set) var entered = 0
        func prepare() async throws {
            entered += 1
            await withCheckedContinuation { waits.append($0) }
        }
        func release() {
            let all = waits
            waits = []
            for wait in all { wait.resume() }
        }
    }

    /// A thread-safe mark of whether the runtime's run began.
    private final class RunMark: @unchecked Sendable {
        private let lock = NSLock()
        private var began = false
        nonisolated func mark() { lock.withLock { began = true } }
        nonisolated var hasBegun: Bool { lock.withLock { began } }
    }

    private func layOut(_ runtime: LiveRuntime) {
        let view = GuestMetalView(frame: .zero, device: nil)
        runtime.viewDidLayout(view, GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
    }

    /// A rig whose preparation of the files is held and whose run only marks.
    private func held(_ rig: Rig) -> (Hold, RunMark) {
        let hold = Hold()
        rig.runtime.prepareFilesOverride = { _ in try await hold.prepare() }
        let run = RunMark()
        rig.runtime.guestRunOverride = {
            run.mark()
            return 0
        }
        return (hold, run)
    }

    // MARK: The question

    /// The question comes before any file is touched, says why, and the answer
    /// lets the start go on: the engine is the gadgets, and the record says the
    /// person was asked.
    @Test func aStartByAPersonWhoTurnedJitOnAsksBeforeTheFilesAreTouchedAndRecordsTheAnswer() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        #expect(rig.model.jitQuestion?.reason == .noDebugger)
        try? await Task.sleep(for: .milliseconds(200))
        #expect(hold.entered == 0, "the guest's files were prepared before the person answered")
        #expect(!run.hasBegun)

        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        #expect(rig.model.jitQuestion == nil)
        hold.release()
        #expect(await until { run.hasBegun }, "the run never began")
        #expect(rig.runtime.statedEngine == .gadgets)
        let record = try #require(StartRecord.read(at: rig.directory.appendingPathComponent(BugReportAttachments.startRecord)))
        #expect(record.engine == .gadgets)
        #expect(record.jit == .noDebugger)
        #expect(record.jitChoice == .asked)
        await finished(rig)
    }

    /// The same answer is not asked again in this launch, and the record says
    /// the earlier answer held.
    @Test func theAnswerHoldsForTheNextStartOfTheLaunch() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        hold.release()
        try #require(await until { run.hasBegun })
        // The run returns at once and the runtime ends it: Home again.
        try #require(await until { rig.model.phase == .home && !rig.model.snapshotActivity.runtimeActive })

        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { hold.entered == 2 }, "the second start waited at a question")
        #expect(rig.model.jitQuestion == nil)
        hold.release()
        // The record of the first start is the file's until the second start rewrites it.
        let recordURL = rig.directory.appendingPathComponent(BugReportAttachments.startRecord)
        #expect(
            await until { StartRecord.read(at: recordURL)?.jitChoice == .remembered },
            "the second start's record does not say the answer was remembered")
        await finished(rig)
    }

    /// A test ends when its start has: a start that runs on after the test
    /// would find the model gone.
    private func finished(_ rig: Rig) async {
        _ = await until(20) { !rig.model.snapshotActivity.runtimeActive }
    }

    /// Row 9: the guest changed after the memory was prepared. The question
    /// says so, and Stop gives Home with the row that tells what mends it.
    @Test func stopAtTheQuestionAboutChangedSettingsGivesHomeWithTheReopenRow() async throws {
        let rig = try rig(.otherSettings)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, _) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        #expect(rig.model.jitQuestion?.reason == .otherSettings)
        rig.model.stopJitQuestion()
        #expect(rig.model.phase == .home)
        #expect(rig.model.jitQuestion == nil)
        #expect(rig.model.jitStatus.state == .needsReopen)
        #expect(rig.model.jitLook == JitStatus.State.needsReopen.look)
        #expect(rig.model.jitRowFocusPending, "Home was not told to bring the row into view")
        #expect(hold.entered == 0)
    }

    /// Row 22: a launch that states its engine is never asked, whatever the
    /// status says; the line it logs is today's.
    @Test func aLaunchThatStatesItsEngineIsNeverAsked() async throws {
        let rig = try rig(.failed, policy: .requireJit)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        var lines: [String] = []
        rig.model.jitLog = { lines.append($0) }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { hold.entered == 1 }, "a start that states its engine waited")
        #expect(rig.model.jitQuestion == nil)
        hold.release()
        try #require(await until { run.hasBegun })
        #expect(lines.count == 1 && lines[0].hasPrefix("Started without JIT"), "\(lines)")
        let record = try #require(StartRecord.read(at: rig.directory.appendingPathComponent(BugReportAttachments.startRecord)))
        #expect(record.jit == .stated)
        #expect(record.jitChoice == nil)
        await finished(rig)
    }

    /// No intent, no question: the launch never saw a serving debugger.
    @Test func aLaunchThatNeverSawADebuggerIsNeverAsked() async throws {
        let rig = try rig(.noIntent)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { hold.entered == 1 }, "a start with no intent waited")
        hold.release()
        try #require(await until { run.hasBegun })
        #expect(rig.model.jitQuestion == nil)
        await finished(rig)
    }

    // MARK: Stop

    /// M1: Stop at the question ends the start before anything ran; the same
    /// launch starts again (it reaches `launch`), and a snapshot is allowed in
    /// between.
    @Test func stopAtTheQuestionReleasesTheStartSoThatTheNextOneReachesTheRuntime() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        rig.model.stopJitQuestion()
        #expect(rig.model.phase == .home)
        #expect(rig.model.jitQuestion == nil)
        #expect(rig.model.runEnd.stoppedByUser)
        // The start's side effects unwind as the end of any run unwinds them.
        #expect(rig.model.runEnd.beforeRuntime)
        #expect(!rig.model.edgesBootToldAtStart)
        #expect(!rig.model.slowStart.showing)
        #expect(!rig.model.preparingJit)
        #expect(await until { !rig.model.snapshotActivity.runtimeActive }, "the stopped start still holds the guest's files")
        #expect(hold.entered == 0)
        #expect(rig.model.jitStatus.state == .off)

        // Nothing was remembered: the next start asks again, and goes on after the answer.
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        hold.release()
        #expect(await until { run.hasBegun }, "the second start never reached the runtime")
        await finished(rig)
    }

    /// Ruling 1: a start that was stopped before its decision began shows no
    /// question at all, and the next start goes on.
    @Test func aStartStoppedBeforeItsDecisionShowsNoQuestion() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        rig.model.stopStart()
        var shown = false
        let deadline = ContinuousClock.now + .milliseconds(400)
        while ContinuousClock.now < deadline {
            if rig.model.jitQuestion != nil { shown = true }
            try? await Task.sleep(for: .milliseconds(5))
        }
        #expect(!shown, "a question was shown for a start that had been stopped")
        #expect(hold.entered == 0)
        #expect(await until { !rig.model.snapshotActivity.runtimeActive })

        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        hold.release()
        #expect(await until { run.hasBegun })
        await finished(rig)
    }

    /// Minor 1: Stop at the question of an update start leaves the update
    /// untouched. The update's marker is written by the preparation of the
    /// guest's files, which the decision at the head of the start comes before:
    /// that the preparation never entered is the whole check (the plan is
    /// derived from the files afterwards, so it cannot say more).
    @Test func stopAtTheQuestionOfAnUpdateStartLeavesTheUpdateAsItWas() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, _) = held(rig)
        rig.model.plan = StartPlan.update(from: "20261108-los24-r18", to: "20261203-los24-r34")
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        rig.model.stopJitQuestion()
        #expect(rig.model.phase == .home)
        #expect(hold.entered == 0, "the update's files were prepared before the person answered")
    }

    // MARK: The root choices the start made

    /// What the person answered on Home to a card or a row that the start's
    /// own action carries: what the root choices offer before the action, and
    /// the action. Each action writes the file once itself, and the start it
    /// makes writes it again.
    enum RootAnswer: CaseIterable {
        case tryRootAgain, startInSafeMode, startWithoutRoot, reinstallMagiskApp

        /// The root choices of a guest that is offered what this action answers.
        func offer(_ root: inout RootState) {
            switch self {
            case .tryRootAgain, .startInSafeMode: root.attention = .failedStart
            case .startWithoutRoot: root.attention = .stoppedStart
            case .reinstallMagiskApp: root.appAbsentKept = true
            }
        }

        /// Whether these choices still offer what the action answers.
        func offered(by root: RootState) -> Bool {
            switch self {
            case .tryRootAgain, .startInSafeMode: root.attention == .failedStart
            case .startWithoutRoot: root.attention == .stoppedStart
            case .reinstallMagiskApp: root.appAbsentKept
            }
        }

        /// Whether the offer is a pause of root: the next start does not boot with root.
        var pausesRoot: Bool { self == .tryRootAgain || self == .startInSafeMode }

        @MainActor func act(on model: AppModel) {
            switch self {
            case .tryRootAgain: model.tryRootAgain()
            case .startInSafeMode: model.startSafely()
            case .startWithoutRoot: model.start(.normal, withoutRoot: true)
            case .reinstallMagiskApp: model.reinstallMagiskApp()
            }
        }
    }

    /// A rig whose guest has root on and what the action answers waiting for
    /// the person, saved as a start leaves it, in a release that carries root.
    private func rootRig(_ answer: RootAnswer) throws -> Rig {
        let rig = try rig()
        rig.model.rootAvailable = true
        rig.model.rootSafeModeAvailable = true
        rig.model.guest?.root.on = true
        if var root = rig.model.guest?.root {
            answer.offer(&root)
            rig.model.guest?.root = root
        }
        try #require(rig.model.persistNow())
        return rig
    }

    /// The model of a process that begins from what the file holds.
    private func relaunched(_ rig: Rig) throws -> AppModel {
        let saved = try #require(try rig.storage.load())
        return AppModel(guest: saved, host: host, system: system, capabilities: .device, createRequirementBytes: 1)
    }

    /// S1: the question can stay up for as long as the person leaves it, and
    /// the application can be closed or ended meanwhile. The file then holds
    /// the card the person was answering, as Stop at the question leaves it,
    /// not the choice the answer made: the next start does not boot with root
    /// after the failed one, and the stopped start's card is still there. The
    /// answer to the question saves what the start decided before the files
    /// are prepared, as a start always did.
    @Test(arguments: RootAnswer.allCases)
    func aProcessThatEndsWhileTheQuestionShowsLeavesTheCardTheStartAnswered(_ answer: RootAnswer) async throws {
        let rig = try rootRig(answer)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, run) = held(rig)
        answer.act(on: rig.model)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        // The running process holds the decision the person made.
        let running = try #require(rig.model.guest)
        #expect(!answer.offered(by: running.root))
        #expect(running.root.on)

        let saved = try #require(try rig.storage.load())
        #expect(answer.offered(by: saved.root), "the file lost what the start answered")
        #expect(saved.root.on)
        let relaunched = try relaunched(rig)
        let relaunchedGuest = try #require(relaunched.guest)
        #expect(answer.offered(by: relaunchedGuest.root))
        if answer.pausesRoot {
            #expect(
                relaunched.guest?.bootsRooted(mode: .normal, releaseCarriesRoot: true) == false,
                "the next start after the failed one boots with root")
        }

        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        let started = try #require(try rig.storage.load())
        #expect(!answer.offered(by: started.root), "the answer did not save what the start decided")
        #expect(started.root.on)
        hold.release()
        #expect(await until { run.hasBegun })
        await finished(rig)
        let ended = try #require(try rig.storage.load())
        #expect(!answer.offered(by: ended.root))
    }

    /// Stop at the question leaves what the action answered as it was, in
    /// memory and in the file, and ends the hold: a root change the person
    /// then makes on Home reaches the file.
    @Test(arguments: RootAnswer.allCases)
    func stopAtTheQuestionLeavesTheCardTheStartAnsweredInTheFile(_ answer: RootAnswer) async throws {
        let rig = try rootRig(answer)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, _) = held(rig)
        answer.act(on: rig.model)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        rig.model.stopJitQuestion()
        #expect(rig.model.phase == .home)
        let stopped = try #require(rig.model.guest)
        #expect(answer.offered(by: stopped.root))
        let savedStopped = try #require(try rig.storage.load())
        #expect(answer.offered(by: savedStopped.root))
        #expect(await until { !rig.model.snapshotActivity.runtimeActive })
        #expect(hold.entered == 0)
        rig.model.setRoot(false)
        #expect(
            try rig.storage.load()?.root.on == false,
            "the hold outlived the stopped start: a change made on Home was not written")
    }

    /// N1: the root action and the start write before the runtime's decision
    /// begins, which waits for the boot screen. A process that ends there
    /// leaves what the action answered, as a Stop does, and the stop of such a
    /// start leaves it as well.
    @Test(arguments: RootAnswer.allCases)
    func aProcessThatEndsBetweenTheRootActionAndTheDecisionLeavesWhatTheActionAnswered(
        _ answer: RootAnswer
    ) async throws {
        let rig = try rootRig(answer)
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, _) = held(rig)
        answer.act(on: rig.model)
        // The boot screen has not laid out: the decision has not begun.
        #expect(rig.model.jitQuestion == nil)
        let running = try #require(rig.model.guest)
        #expect(!answer.offered(by: running.root))
        let saved = try #require(try rig.storage.load())
        #expect(answer.offered(by: saved.root), "the file lost what the action answered before the decision began")
        #expect(saved.root.on)
        let relaunchedModel = try relaunched(rig)
        let relaunchedGuest = try #require(relaunchedModel.guest)
        #expect(answer.offered(by: relaunchedGuest.root))

        rig.runtime.stopGuest()
        #expect(await until { !rig.model.snapshotActivity.runtimeActive })
        #expect(rig.model.phase == .home)
        let stopped = try #require(rig.model.guest)
        #expect(answer.offered(by: stopped.root))
        let savedStopped = try #require(try rig.storage.load())
        #expect(answer.offered(by: savedStopped.root))
        #expect(hold.entered == 0)
    }

    // MARK: The clock

    /// Minor 2: the time the question is open is not the start's: the clock
    /// stands still, a return from the background does not restart it, and
    /// the answer lets it run again. The rig's runtime registers the lifecycle
    /// observers as the application's does (`LiveRuntime.init`), so the posted
    /// notifications reach its own background and foreground edges.
    @Test func theStartClockStandsStillWhileTheQuestionShows() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let (hold, _) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        let held = rig.model.clock()
        try? await Task.sleep(for: .milliseconds(300))
        #expect(rig.model.clock() == held, "the clock ran under the question")

        NotificationCenter.default.post(name: UIApplication.didEnterBackgroundNotification, object: nil)
        try? await Task.sleep(for: .milliseconds(100))
        NotificationCenter.default.post(name: UIApplication.willEnterForegroundNotification, object: nil)
        try? await Task.sleep(for: .milliseconds(300))
        #expect(rig.model.clock() == held, "a return from the background restarted the clock under the question")

        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        let after = rig.model.clock()
        try? await Task.sleep(for: .milliseconds(200))
        #expect(rig.model.clock() > after, "the clock stayed held after the answer")
        hold.release()
        await finished(rig)
    }

    // MARK: A request in flight

    /// A debugger stand-in: attached or not, and a request that is held until
    /// a test lets it go (and then answers ready).
    private final class Debugger: @unchecked Sendable {
        private let lock = NSLock()
        private var attachedNow = false
        private var held: CheckedContinuation<Void, Never>?
        private var released = false
        private var count = 0
        nonisolated var attached: Bool {
            get { lock.withLock { attachedNow } }
            set { lock.withLock { attachedNow = newValue } }
        }
        nonisolated var requests: Int { lock.withLock { count } }
        nonisolated func request() async -> JitAnswer {
            lock.withLock { count += 1 }
            await withCheckedContinuation { (continuation: CheckedContinuation<Void, Never>) in
                let goOn = lock.withLock { () -> Bool in
                    if released { return true }
                    held = continuation
                    return false
                }
                if goOn { continuation.resume() }
            }
            return .ready
        }
        nonisolated func release() {
            let waiting = lock.withLock { () -> CheckedContinuation<Void, Never>? in
                released = true
                defer { held = nil }
                return held
            }
            waiting?.resume()
        }
    }

    /// A start whose question is open when a debugger attaches: the request is
    /// made for the start's guest and the sentence says it prepares. The person
    /// chooses to start without JIT meanwhile; the guest does not boot until the
    /// request is answered (the runtime stops every thread while it serves it),
    /// and then it boots on the gadgets whatever the answer was.
    @Test func theGuestDoesNotBootWhileARequestOfTheDebuggerIsInFlight() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let debugger = Debugger()
        defer { debugger.release() }
        rig.runtime.jitAttachedOverride = { debugger.attached }
        rig.runtime.prepareJitOverride = { _, _ in await debugger.request() }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        #expect(rig.model.jitQuestion?.reason == .noDebugger)

        // Minor 3: a serving debugger that attaches while the question shows is
        // asked for the start's guest, as Home asks for its own.
        debugger.attached = true
        rig.model.applicationActive = false
        rig.model.applicationActive = true
        try #require(await until { rig.model.jitQuestion?.reason == .stillPreparing })
        try #require(await until { debugger.requests == 1 }, "the debugger was never asked")
        #expect(rig.model.jitCoordinator.requestInFlight)

        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        hold.release()
        try? await Task.sleep(for: .milliseconds(400))
        #expect(!run.hasBegun, "the guest booted while the debugger's request was in flight")
        #expect(rig.model.preparingJit, "the boot screen does not say that JIT is preparing")

        debugger.release()
        #expect(await until { run.hasBegun }, "the guest never booted after the request was answered")
        #expect(rig.runtime.statedEngine == .gadgets, "a start that chose to go without JIT booted on it")
        #expect(!rig.model.preparingJit)
        await finished(rig)
    }

    /// A Stop while the guest waits for the request ends the start; the answer
    /// that comes later boots nothing.
    @Test func aStopWhileTheGuestWaitsForTheRequestEndsTheStartWithoutABoot() async throws {
        let rig = try rig()
        defer { try? FileManager.default.removeItem(at: rig.directory) }
        let debugger = Debugger()
        defer { debugger.release() }
        rig.runtime.jitAttachedOverride = { debugger.attached }
        rig.runtime.prepareJitOverride = { _, _ in await debugger.request() }
        let (hold, run) = held(rig)
        rig.model.start(.normal)
        layOut(rig.runtime)
        try #require(await until { rig.model.jitQuestion != nil })
        debugger.attached = true
        rig.model.applicationActive = false
        rig.model.applicationActive = true
        try #require(await until { rig.model.jitQuestion?.reason == .stillPreparing })
        rig.model.answerJitQuestion(.withoutJit)
        try #require(await until { hold.entered == 1 })
        hold.release()
        try? await Task.sleep(for: .milliseconds(200))

        rig.model.stopStart()
        #expect(rig.model.phase == .home)
        #expect(await until { !rig.model.snapshotActivity.runtimeActive }, "the stopped start still holds the guest's files")
        #expect(!rig.model.preparingJit)
        debugger.release()
        try? await Task.sleep(for: .milliseconds(300))
        #expect(!run.hasBegun, "a stopped start booted after the request was answered")
        await finished(rig)
    }
}

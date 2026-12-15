// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import GuestHostCore
import Testing
@testable import Andarium

/// A stand-in for the runtime's sync that records what the fake adbd had been
/// told at the moment it was asked, so that a test says not only that the guest
/// was asked to write its storage back but after what.
private nonisolated final class SyncRecorder: @unchecked Sendable {
    /// What the guest had received when a sync was requested.
    struct Moment {
        var committedSessions: Int
        var installedBytes: UInt64
        var copiedFiles: Int
        var movedIntoPlace: Bool
    }

    private let lock = NSLock()
    private let adbd: DiscardingAdbd
    private var moments: [Moment] = []
    private var lines: [String] = []
    private var answer: GuestSettle

    init(adbd: DiscardingAdbd, answer: GuestSettle = GuestSettle(unflushed: 0, storage: .confirmed, suspension: .notAsked)) {
        self.adbd = adbd
        self.answer = answer
    }

    var requests: [Moment] { lock.withLock { moments } }
    var logged: [String] { lock.withLock { lines } }

    /// The write-back an operation of the test is given.
    var writeBack: GuestWriteBack {
        GuestWriteBack(
            settle: { [self] in
                let moment = Moment(
                    committedSessions: adbd.committedSessions.count, installedBytes: adbd.installBytes,
                    copiedFiles: adbd.syncedFiles.count,
                    movedIntoPlace: adbd.shellCommands.contains { $0.contains("mv ") })
                return lock.withLock {
                    moments.append(moment)
                    return answer
                }
            },
            log: { [self] line in lock.withLock { lines.append(line) } })
    }
}

/// A sync that stays in the call until the test lets it go: a host flush that
/// does not return. It lets itself go after `hold` all the same, so that a
/// broken action ends a test instead of hanging it.
private nonisolated final class HeldSync: @unchecked Sendable {
    private let lock = NSLock()
    private let release = DispatchSemaphore(value: 0)
    private let hold: Double
    private var started = 0
    private var returned = 0

    init(hold: Double = 6) { self.hold = hold }

    /// How many syncs were started, and how many have come back.
    var calls: Int { lock.withLock { started } }
    var finished: Int { lock.withLock { returned } }

    static let answer = GuestSettle(unflushed: 0, storage: .confirmed, suspension: .notAsked)

    func settle() -> GuestSettle {
        lock.withLock { started += 1 }
        _ = release.wait(timeout: .now() + hold)
        lock.withLock { returned += 1 }
        return Self.answer
    }

    /// Lets every held sync go.
    func letGo() {
        for _ in 0..<8 { release.signal() }
    }
}

/// A sync that returns at once, counting the requests it was given.
private nonisolated final class CountingSync: @unchecked Sendable {
    private let lock = NSLock()
    private var started = 0
    var calls: Int { lock.withLock { started } }
    func settle() -> GuestSettle {
        lock.withLock { started += 1 }
        return HeldSync.answer
    }
}

/// Collects what a write-back logs, from whichever thread it does.
private nonisolated final class LogLines: @unchecked Sendable {
    private let lock = NSLock()
    private var lines: [String] = []
    var all: [String] { lock.withLock { lines } }
    func add(_ line: String) { lock.withLock { lines.append(line) } }
}

/// A reading of time that moves only when a test moves it.
private nonisolated final class ManualTime: @unchecked Sendable {
    private let lock = NSLock()
    private var elapsed = Duration.zero
    var now: Duration { lock.withLock { elapsed } }
    func advance(_ span: Duration) { lock.withLock { elapsed += span } }
}

/// Says yes the first time it is asked and no after.
private nonisolated final class FirstTime: @unchecked Sendable {
    private let lock = NSLock()
    private var asked = false
    func take() -> Bool { lock.withLock { defer { asked = true }; return !asked } }
}

/// Cancels the task it holds, from the thread that the fake adbd serves on.
private nonisolated final class CancelBox: @unchecked Sendable {
    private let lock = NSLock()
    private var stored: Task<ApkInstallOutcome, Error>?
    var task: Task<ApkInstallOutcome, Error>? {
        get { lock.withLock { stored } }
        set { lock.withLock { stored = newValue } }
    }

    /// Cancels the task, waiting a moment for it to have been stored.
    func cancel() {
        let deadline = ContinuousClock.now + .seconds(2)
        while task == nil, ContinuousClock.now < deadline { Thread.sleep(forTimeInterval: 0.005) }
        task?.cancel()
    }
}

private func bytes(_ seed: Int, count: Int = 100_003) -> Data {
    var data = Data(count: count)
    for index in 0..<count { data[index] = UInt8(truncatingIfNeeded: index &* (seed &* 2 &+ 31) &+ index >> 8 &+ seed) }
    return data
}

private func temporaryFile(_ data: Data, name: String) throws -> URL {
    let url = FileManager.default.temporaryDirectory.appendingPathComponent("\(UUID().uuidString)-\(name)")
    try data.write(to: url)
    return url
}

/// What every install and import in Andarium asks of the guest once it has put
/// something there: to write its storage back (`GuestWriteBack`), after the
/// guest's own answer and never when the action failed, with the outcome of
/// the request changing nothing about the action's. Against the fake adbd
/// (`DiscardingAdbd`), with the runtime's sync replaced by a recording one.
@Suite(.serialized)
struct GuestWriteBackTests {
    private static let package = "com.example.game"
    private static let obbName = "main.12.com.example.game.obb"
    private static let folder = GuestFilePath.root + "/Download"

    private func guest(
        on adbd: DiscardingAdbd, writeBack: GuestWriteBack, clock: GuestRunClock = GuestRunClock()
    ) throws -> AdbGuestOperations {
        AdbGuestOperations(
            identity: try throwawayIdentity(), clock: clock, device: "iPad", connector: adbd,
            hostFree: { .max }, run: GuestRunMark.random(), writeBack: writeBack)
    }

    private func outcome<T>(_ work: () async throws -> T) async -> Result<T, Error> {
        do { return .success(try await work()) } catch { return .failure(error) }
    }

    private func apks() throws -> URL {
        try ContainerFixture.write(
            [ContainerEntry("base.apk", bytes(1)), ContainerEntry("split_config.xxhdpi.apk", bytes(2))], name: "Parts.apks")
    }

    private static let firstObbBytes = 20_011

    private func xapk() throws -> URL {
        let obb = "Android/obb/\(Self.package)/\(Self.obbName)"
        return try ContainerFixture.write([
            ContainerEntry("manifest.json", Data(#"""
            {"xapk_version":2,"package_name":"\#(Self.package)","split_apks":[{"file":"base.apk","id":"base"}],
            "expansions":[{"file":"\#(obb)","install_location":"EXTERNAL_STORAGE","install_path":"\#(obb)"}]}
            """#.utf8)),
            ContainerEntry("base.apk", bytes(1)), ContainerEntry(obb, bytes(11, count: Self.firstObbBytes)),
        ], name: "Game.xapk")
    }

    /// An .xapk with a second expansion file, the first being `firstObbBytes` long.
    private func xapkWithTwoFiles() throws -> URL {
        let main = "Android/obb/\(Self.package)/\(Self.obbName)"
        let patch = "Android/obb/\(Self.package)/patch.12.\(Self.package).obb"
        return try ContainerFixture.write([
            ContainerEntry("manifest.json", Data(#"""
            {"xapk_version":2,"package_name":"\#(Self.package)","split_apks":[{"file":"base.apk","id":"base"}],
            "expansions":[
            {"file":"\#(main)","install_location":"EXTERNAL_STORAGE","install_path":"\#(main)"},
            {"file":"\#(patch)","install_location":"EXTERNAL_STORAGE","install_path":"\#(patch)"}]}
            """#.utf8)),
            ContainerEntry("base.apk", bytes(1)), ContainerEntry(main, bytes(11, count: Self.firstObbBytes)),
            ContainerEntry(patch, bytes(12, count: 20_012)),
        ], name: "Game2.xapk")
    }

    private func ledger() -> (ledger: PartialSweepLedger, directory: URL) {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent("write-back-\(UUID().uuidString)")
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        return (PartialSweepLedger(directory: directory), directory)
    }

    // MARK: Installs

    @Test func anApkIsFollowedByOneRequestAfterThePackageManagerAnswers() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let apk = bytes(3, count: 300_001)
        let url = try temporaryFile(apk, name: "Gears.apk")
        defer { try? FileManager.default.removeItem(at: url) }
        let result = try await guest(on: adbd, writeBack: recorder.writeBack).installApk(at: url, update: { _ in })
        #expect(result == .installed)
        let requests = recorder.requests
        #expect(requests.count == 1)
        // The whole file had been taken, and the answer given, when the guest was asked.
        #expect(requests.first?.installedBytes == UInt64(apk.count))
        #expect(recorder.logged == ["guest storage settled on install"])
    }

    @Test func anApkUnderAContainerNameIsFollowedByOneRequestToo() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        // An archive that is the app itself, as a plain APK is, under a container's name.
        let url = try ContainerFixture.write(
            [ContainerEntry("AndroidManifest.xml", Data([1])), ContainerEntry("classes.dex", bytes(4))], name: "Plain.apks")
        defer { try? FileManager.default.removeItem(at: url) }
        let size = try #require(try FileManager.default.attributesOfItem(atPath: url.path)[.size] as? Int)
        let result = try await guest(on: adbd, writeBack: recorder.writeBack).installApk(at: url, update: { _ in })
        #expect(result == .installed)
        #expect(adbd.committedSessions.isEmpty)
        #expect(recorder.requests.count == 1)
        #expect(recorder.requests.first?.installedBytes == UInt64(size))
    }

    @Test func aRefusedApkAsksForNoRequest() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        adbd.installOutput = "Failure [INSTALL_FAILED_INSUFFICIENT_STORAGE: Not enough space]\n"
        let recorder = SyncRecorder(adbd: adbd)
        let url = try temporaryFile(bytes(3), name: "Gears.apk")
        defer { try? FileManager.default.removeItem(at: url) }
        let result = await outcome { try await guest(on: adbd, writeBack: recorder.writeBack).installApk(at: url, update: { _ in }) }
        guard case .failure = result else {
            Issue.record("installed")
            return
        }
        #expect(recorder.requests.isEmpty)
    }

    @Test func anAppInPartsIsFollowedByOneRequestAfterTheCommitAnswers() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let url = try apks()
        defer { try? FileManager.default.removeItem(at: url) }
        let result = try await guest(on: adbd, writeBack: recorder.writeBack).installApk(at: url, update: { _ in })
        #expect(result == .installed)
        #expect(recorder.requests.count == 1)
        #expect(recorder.requests.first?.committedSessions == 1)
        #expect(recorder.logged == ["guest storage settled on install"])
    }

    @Test func aRefusedCommitAsksForNoRequest() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        adbd.commitOutputs = ["Failure [INSTALL_FAILED_VERSION_DOWNGRADE: Downgrade detected]\n"]
        let recorder = SyncRecorder(adbd: adbd)
        let url = try apks()
        defer { try? FileManager.default.removeItem(at: url) }
        let result = await outcome { try await guest(on: adbd, writeBack: recorder.writeBack).installApk(at: url, update: { _ in }) }
        guard case .failure = result else {
            Issue.record("installed")
            return
        }
        #expect(recorder.requests.isEmpty)
    }

    @Test func anAppWithDataIsAskedOnceWhenInstalledAndOnceWhenItsDataIsInPlace() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let url = try xapk()
        defer { try? FileManager.default.removeItem(at: url) }
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        let result = try await guest(on: adbd, writeBack: recorder.writeBack)
            .installApk(at: url, partials: held.ledger, update: { _ in })
        #expect(result == .installed)
        let requests = recorder.requests
        #expect(requests.count == 2)
        // The first does not wait for the data: it follows the commit, with nothing copied yet.
        #expect(requests.first?.committedSessions == 1 && requests.first?.copiedFiles == 0 && requests.first?.movedIntoPlace == false)
        // The second follows the file's move to its name.
        #expect(requests.last?.copiedFiles == 1 && requests.last?.movedIntoPlace == true)
    }

    @Test func aDataCopyThatFailsBeforeAnyFileIsInPlaceAsksForNoSecondRequest() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        adbd.syncFailure = "no space left on device"
        let recorder = SyncRecorder(adbd: adbd)
        let url = try xapk()
        defer { try? FileManager.default.removeItem(at: url) }
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        let result = try await guest(on: adbd, writeBack: recorder.writeBack)
            .installApk(at: url, partials: held.ledger, update: { _ in })
        #expect(result == .installedWithoutData)
        // The install's own request; the data step had nothing in place to ask for.
        #expect(recorder.requests.count == 1)
        #expect(recorder.requests.first?.copiedFiles == 0)
    }

    @Test func aSecondDataFileThatFailsIsStillFollowedByARequestForTheFirst() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        // The disk fills up as the second file arrives.
        adbd.onSynced = { [adbd] seen in
            if seen > UInt64(Self.firstObbBytes) { adbd.syncFailure = "no space left on device" }
        }
        let recorder = SyncRecorder(adbd: adbd)
        let url = try xapkWithTwoFiles()
        defer { try? FileManager.default.removeItem(at: url) }
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        let result = try await guest(on: adbd, writeBack: recorder.writeBack)
            .installApk(at: url, partials: held.ledger, update: { _ in })
        #expect(result == .installedWithoutData)
        #expect(adbd.syncedFiles.count == 1)
        let requests = recorder.requests
        #expect(requests.count == 2)
        #expect(requests.first?.copiedFiles == 0)
        #expect(requests.last?.copiedFiles == 1 && requests.last?.movedIntoPlace == true)
    }

    @Test func aDataStepThatIsCancelledAsksForNoSecondRequest() async throws {
        for cancelAt in [0, Self.firstObbBytes] {
            let adbd = DiscardingAdbd()
            defer { adbd.shutdown() }
            let box = CancelBox()
            // The Cancel comes as the first file's bytes arrive or, with that file in place, the second's.
            adbd.onSynced = { seen in if seen > UInt64(cancelAt) { box.cancel() } }
            let recorder = SyncRecorder(adbd: adbd)
            let url = try xapkWithTwoFiles()
            defer { try? FileManager.default.removeItem(at: url) }
            let held = ledger()
            defer { try? FileManager.default.removeItem(at: held.directory) }
            let operations = try guest(on: adbd, writeBack: recorder.writeBack)
            let task = Task { try await operations.installApk(at: url, partials: held.ledger, update: { _ in }) }
            box.task = task
            // The app is installed by then: the Cancel ends the copy, not the call.
            #expect(try await task.value == .installedWithoutData, "cancel at \(cancelAt)")
            // The install's own request only.
            #expect(recorder.requests.count == 1, "cancel at \(cancelAt)")
            #expect(recorder.requests.first?.copiedFiles == 0, "cancel at \(cancelAt)")
        }
    }

    @Test func theMagiskApkIsFollowedByOneRequest() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let url = try temporaryFile(bytes(5), name: "Magisk.apk")
        defer { try? FileManager.default.removeItem(at: url) }
        try await guest(on: adbd, writeBack: recorder.writeBack).installReleaseApk(
            name: "Magisk.apk", open: { try FileChunkReader(contentsOf: url, capacity: ApkInstallOperation.chunkBytes) },
            update: { _ in })
        // Asked on a worker, which the step that called does not wait for.
        #expect(await eventually { recorder.requests.count == 1 })
        #expect(recorder.requests.first?.installedBytes == UInt64(bytes(5).count))
    }

    @Test func theCommitsDeadlineEndsWithItsAcceptedAnswerNotWithTheWaitForTheSync() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let time = ManualTime()
        let first = FirstTime()
        // The package manager answered inside its limit; the sync that follows
        // takes longer than what was left of it, and the watchdog looks while it runs.
        let writeBack = GuestWriteBack(
            settle: {
                if first.take() {
                    time.advance(ApkInstallOperation.commitLimit + .seconds(60))
                    Thread.sleep(forTimeInterval: 0.9)
                }
                return HeldSync.answer
            },
            log: { _ in })
        let url = try xapk()
        defer { try? FileManager.default.removeItem(at: url) }
        let record = ledger()
        defer { try? FileManager.default.removeItem(at: record.directory) }
        let result = await outcome {
            try await guest(on: adbd, writeBack: writeBack, clock: GuestRunClock(source: { time.now }))
                .installApk(at: url, partials: record.ledger, update: { _ in })
        }
        #expect(try result.get() == .installed)
        // The data step found its connection open.
        #expect(adbd.syncedFiles.count == 1)
    }

    // MARK: Imports

    private func pick(_ url: URL, name: String) -> FilePick {
        FilePick(url: url, name: name, size: UInt64((try? Data(contentsOf: url).count) ?? 0))
    }

    @Test func anImportIsFollowedByOneRequestOnceTheFileHasItsName() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let url = try temporaryFile(bytes(6, count: 200_001), name: "notes.bin")
        defer { try? FileManager.default.removeItem(at: url) }
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        try await guest(on: adbd, writeBack: recorder.writeBack).upload(
            pick(url, name: "notes.bin"), to: Self.folder + "/notes.bin", replacing: false, partials: held.ledger,
            progress: { _, _ in })
        let requests = recorder.requests
        #expect(requests.count == 1)
        #expect(requests.first?.copiedFiles == 1 && requests.first?.movedIntoPlace == true)
        #expect(recorder.logged == ["guest storage settled on import"])
    }

    @Test @MainActor func aBatchOfImportsThroughTheBackendAsksOnceAtItsEnd() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let operations = try guest(on: adbd, writeBack: recorder.writeBack)
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        let backend = LiveGuestFiles(operations: { operations }, partials: held.ledger, hostFree: { .max })
        for (index, name) in ["one.bin", "two.bin", "three.bin"].enumerated() {
            let url = try temporaryFile(bytes(20 + index, count: 50_000), name: name)
            defer { try? FileManager.default.removeItem(at: url) }
            try await backend.send(pick(url, name: name), to: Self.folder + "/" + name, replacing: false, progress: { _, _ in })
        }
        // Three files are in place and nothing has been asked yet.
        #expect(adbd.syncedFiles.count == 3)
        #expect(recorder.requests.isEmpty)
        await backend.finishImport()
        let requests = recorder.requests
        #expect(requests.count == 1)
        #expect(requests.first?.copiedFiles == 3 && requests.first?.movedIntoPlace == true)
        #expect(recorder.logged == ["guest storage settled on import"])
    }

    /// The operations of the run `run`, which the gate has been told of.
    private func operations(
        on adbd: DiscardingAdbd, recorder: SyncRecorder, gate: GuestWriteBackGate, run: GuestRunMark
    ) throws -> AdbGuestOperations {
        var writeBack = recorder.writeBack
        writeBack.gate = gate
        writeBack.run = run
        return AdbGuestOperations(
            identity: try throwawayIdentity(), clock: GuestRunClock(), device: "iPad", connector: adbd,
            hostFree: { .max }, run: run, writeBack: writeBack)
    }

    @Test @MainActor func aBatchThatBeganInOneRunAsksNothingOfTheRunThatFollowsIt() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let gate = GuestWriteBackGate()
        let (first, second) = (GuestRunMark.random(), GuestRunMark.random())
        gate.begin(run: first)
        var current = try operations(on: adbd, recorder: recorder, gate: gate, run: first)
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        let backend = LiveGuestFiles(operations: { current }, partials: held.ledger, hostFree: { .max })
        try await backend.prepareImport(bytes: 50_000, into: Self.folder)
        let url = try temporaryFile(bytes(30, count: 50_000), name: "one.bin")
        defer { try? FileManager.default.removeItem(at: url) }
        try await backend.send(pick(url, name: "one.bin"), to: Self.folder + "/one.bin", replacing: false, progress: { _, _ in })
        // The guest restarts before the batch ends: the operations the application
        // hands out now are the next run's, and the batch's end must not use them.
        gate.begin(run: second)
        current = try operations(on: adbd, recorder: recorder, gate: gate, run: second)
        // A file that was already on its way when it restarted does not make the batch the new run's.
        let late = try temporaryFile(bytes(33, count: 50_000), name: "late.bin")
        defer { try? FileManager.default.removeItem(at: late) }
        try await backend.send(pick(late, name: "late.bin"), to: Self.folder + "/late.bin", replacing: false, progress: { _, _ in })
        await backend.finishImport()
        #expect(recorder.requests.isEmpty)
        #expect(recorder.logged == ["guest write-back on import dropped: its run is over"])
    }

    @Test @MainActor func aBatchThatNeverEndedLeavesNothingForTheNextOne() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let recorder = SyncRecorder(adbd: adbd)
        let gate = GuestWriteBackGate()
        let (first, second) = (GuestRunMark.random(), GuestRunMark.random())
        gate.begin(run: first)
        var current = try operations(on: adbd, recorder: recorder, gate: gate, run: first)
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        let backend = LiveGuestFiles(operations: { current }, partials: held.ledger, hostFree: { .max })
        try await backend.prepareImport(bytes: 50_000, into: Self.folder)
        let url = try temporaryFile(bytes(31, count: 50_000), name: "one.bin")
        defer { try? FileManager.default.removeItem(at: url) }
        try await backend.send(pick(url, name: "one.bin"), to: Self.folder + "/one.bin", replacing: false, progress: { _, _ in })
        // The restart cut that batch short and the browser never asked for its end.
        gate.begin(run: second)
        current = try operations(on: adbd, recorder: recorder, gate: gate, run: second)
        try await backend.prepareImport(bytes: 50_000, into: Self.folder)
        let other = try temporaryFile(bytes(32, count: 50_000), name: "two.bin")
        defer { try? FileManager.default.removeItem(at: other) }
        try await backend.send(pick(other, name: "two.bin"), to: Self.folder + "/two.bin", replacing: false, progress: { _, _ in })
        await backend.finishImport()
        // The new run's batch asked once, in its own name.
        #expect(recorder.requests.count == 1)
        #expect(recorder.logged == ["guest storage settled on import"])
        // And the end of a batch that was already asked for asks nothing more.
        await backend.finishImport()
        #expect(recorder.requests.count == 1)
    }

    @Test func aFailedImportAsksForNoRequest() async throws {
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        adbd.syncFailure = "no space left on device"
        let recorder = SyncRecorder(adbd: adbd)
        let url = try temporaryFile(bytes(6), name: "notes.bin")
        defer { try? FileManager.default.removeItem(at: url) }
        let held = ledger()
        defer { try? FileManager.default.removeItem(at: held.directory) }
        let result = await outcome {
            try await guest(on: adbd, writeBack: recorder.writeBack).upload(
                pick(url, name: "notes.bin"), to: Self.folder + "/notes.bin", replacing: false, partials: held.ledger,
                progress: { _, _ in })
        }
        guard case .failure = result else {
            Issue.record("imported")
            return
        }
        #expect(recorder.requests.isEmpty)
    }

    // MARK: The wait for the sync is bounded

    /// The seconds `work` took.
    private func seconds(_ work: () -> Void) -> Double {
        let start = ContinuousClock.now
        work()
        let elapsed = ContinuousClock.now - start
        return Double(elapsed.components.seconds) + Double(elapsed.components.attoseconds) / 1e18
    }

    /// Waits up to five seconds for `condition`.
    private func eventually(_ condition: () -> Bool) async -> Bool {
        for _ in 0..<100 {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return condition()
    }

    @Test func aSyncThatConfirmsInTimeEndsTheWaitAtOnce() {
        let sync = CountingSync()
        let writeBack = GuestWriteBack(settle: sync.settle, log: { _ in }, bound: .seconds(5))
        var outcome: GuestWriteBack.Outcome?
        let took = seconds { outcome = writeBack.request(reason: "install") }
        #expect(outcome == .finished(HeldSync.answer))
        #expect(took < 2)
        #expect(sync.calls == 1)
    }

    @Test func aSyncThatDoesNotReturnEndsTheWaitAtTheBoundAndIsLogged() {
        let held = HeldSync()
        defer { held.letGo() }
        let lines = LogLines()
        let writeBack = GuestWriteBack(settle: held.settle, log: lines.add, bound: .milliseconds(200))
        var outcome: GuestWriteBack.Outcome?
        let took = seconds { outcome = writeBack.request(reason: "import") }
        #expect(outcome == .timedOut)
        #expect(took >= 0.15 && took < 3)
        // The host's flush was still in the call when the action went on.
        #expect(held.finished == 0)
        #expect(lines.all.contains { $0.contains("still running") && $0.contains("import") })
    }

    @Test func aSyncThatIsStuckIsNotJoinedByAnotherOfTheRun() async {
        let held = HeldSync()
        defer { held.letGo() }
        let gate = GuestWriteBackGate()
        let run = GuestRunMark.random()
        let stuck = GuestWriteBack(settle: held.settle, log: { _ in }, gate: gate, run: run, bound: .milliseconds(100))
        #expect(stuck.request(reason: "install") == .timedOut)
        for _ in 0..<5 { #expect(stuck.request(reason: "import") == .alreadyRunning) }
        // One worker, however many requests the run's actions made.
        #expect(held.calls == 1)

        // The place is the run's again once the stuck sync returns.
        held.letGo()
        let counting = CountingSync()
        let next = GuestWriteBack(settle: counting.settle, log: { _ in }, gate: gate, run: run, bound: .seconds(5))
        var outcome: GuestWriteBack.Outcome = .alreadyRunning
        let freed = await eventually {
            outcome = next.request(reason: "import")
            return outcome != .alreadyRunning
        }
        #expect(freed)
        #expect(outcome == .finished(HeldSync.answer))
        #expect(counting.calls == 1)
    }

    @Test func aRequestOfARunThatIsOverIsDroppedAndTheRunAfterItIsServed() {
        let gate = GuestWriteBackGate()
        let before = GuestRunMark.random()
        let after = GuestRunMark.random()
        gate.begin(run: before)
        gate.begin(run: after)
        let sync = CountingSync()
        let lines = LogLines()
        #expect(
            GuestWriteBack(settle: sync.settle, log: lines.add, gate: gate, run: before).request(reason: "install")
                == .staleRun)
        #expect(sync.calls == 0)
        #expect(lines.all.contains { $0.contains("dropped") })
        #expect(
            GuestWriteBack(settle: sync.settle, log: { _ in }, gate: gate, run: after).request(reason: "install")
                == .finished(HeldSync.answer))
        #expect(sync.calls == 1)
    }

    @Test func aRunThatBeginsDoesNotWaitForAStuckSyncOfTheOneBefore() {
        let held = HeldSync()
        defer { held.letGo() }
        let gate = GuestWriteBackGate()
        let before = GuestRunMark.random()
        let after = GuestRunMark.random()
        gate.begin(run: before)
        #expect(
            GuestWriteBack(settle: held.settle, log: { _ in }, gate: gate, run: before, bound: .milliseconds(100))
                .request(reason: "install") == .timedOut)
        gate.begin(run: after)
        let sync = CountingSync()
        #expect(
            GuestWriteBack(settle: sync.settle, log: { _ in }, gate: gate, run: after).request(reason: "install")
                == .finished(HeldSync.answer))
    }

    @Test func aRequestThatHasNotStartedWhenTheRunEndsFindsItsRunOver() {
        let gate = GuestWriteBackGate()
        let first = GuestRunMark.random()
        let second = GuestRunMark.random()
        gate.begin(run: first)
        guard case let .admitted(generation) = gate.admit(run: first) else {
            Issue.record("not admitted")
            return
        }
        #expect(gate.isCurrent(generation: generation))
        gate.begin(run: second)
        #expect(!gate.isCurrent(generation: generation))
        // The new run's place is free, and the old request's end leaves it alone.
        guard case let .admitted(next) = gate.admit(run: second) else {
            Issue.record("the new run's place was not free")
            return
        }
        gate.finish(generation: generation)
        #expect(gate.admit(run: second) == .outstanding)
        gate.finish(generation: next)
        #expect(gate.admit(run: second) != .outstanding)
    }

    /// A guest that has no Magisk app and cannot open anything: the step installs.
    private struct GuestWithoutTheApp: GuestShell {
        func run(_ command: String, limit: Duration) async throws -> GuestShellOutput {
            GuestShellOutput(text: "", exitCode: 0)
        }
    }

    @Test func aRootAppThePackageManagerAnsweredIsNotFailedByTheWaitForTheSync() async throws {
        let held = HeldSync()
        defer { held.letGo() }
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        // The sync outlasts the step's whole limit, as one that began late in it would.
        let writeBack = GuestWriteBack(settle: held.settle, log: { _ in }, bound: .seconds(4))
        let operations = try guest(on: adbd, writeBack: writeBack)
        let apk = try temporaryFile(bytes(4, count: 120_001), name: "Magisk.apk")
        defer { try? FileManager.default.removeItem(at: apk) }
        let release = RootRelease(versionName: "v31.1", versionCode: 31_100, apkPath: "root/Magisk-v31.1.apk")
        var state = RootState()
        state.on = true
        let outcome = await RootAppStep.run(
            shell: GuestWithoutTheApp(), release: release, state: state, installing: {},
            install: {
                try await operations.installReleaseApk(
                    name: "Magisk-v31.1.apk",
                    open: { try FileChunkReader(contentsOf: apk, capacity: ApkInstallOperation.chunkBytes) },
                    update: { _ in })
            },
            limit: .seconds(2), sleep: { _ in })
        guard case let .installed(learned) = outcome else {
            Issue.record("the installed app was reported as \(outcome)")
            return
        }
        #expect(learned.appInstall?.installed == true)
        // The guest was asked all the same, on a worker, and the step did not wait.
        #expect(await eventually { held.calls == 1 })
        #expect(held.finished == 0)
    }

    @Test func anInstallDoesNotWaitOnASyncThatDoesNotReturn() async throws {
        let held = HeldSync()
        defer { held.letGo() }
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let writeBack = GuestWriteBack(settle: held.settle, log: { _ in }, bound: .milliseconds(200))
        let url = try temporaryFile(bytes(3, count: 300_001), name: "Gears.apk")
        defer { try? FileManager.default.removeItem(at: url) }
        let start = ContinuousClock.now
        let result = try await guest(on: adbd, writeBack: writeBack).installApk(at: url, update: { _ in })
        let took = ContinuousClock.now - start
        #expect(result == .installed)
        #expect(took < .seconds(3))
        #expect(held.calls == 1 && held.finished == 0)
    }

    @Test func anAppWithDataIsInstalledWhileItsFirstSyncIsStuckAndAsksForNoSecondWorker() async throws {
        let held = HeldSync()
        defer { held.letGo() }
        let adbd = DiscardingAdbd()
        defer { adbd.shutdown() }
        let writeBack = GuestWriteBack(settle: held.settle, log: { _ in }, bound: .milliseconds(200))
        let url = try xapk()
        defer { try? FileManager.default.removeItem(at: url) }
        let record = ledger()
        defer { try? FileManager.default.removeItem(at: record.directory) }
        let start = ContinuousClock.now
        let result = try await guest(on: adbd, writeBack: writeBack)
            .installApk(at: url, partials: record.ledger, update: { _ in })
        #expect(result == .installed)
        #expect(ContinuousClock.now - start < .seconds(4))
        // The data step's request found the run's place taken.
        #expect(held.calls == 1 && held.finished == 0)
        #expect(adbd.syncedFiles.count == 1)
    }

    @Test func theDefaultSyncIsTheRuntimesOwn() {
        // With no guest running the runtime's answer is not a confirmation, so
        // a default that were anything else (a stand-in, nothing) would differ.
        let asked = GuestWriteBack().settle()
        #expect(asked == GuestSettle.sync())
        #expect(asked != HeldSync.answer)
    }

    // MARK: A request that does not succeed

    private static let unsettled: [GuestSettle] = [
        GuestSettle(unflushed: 0, storage: .notReported, suspension: .notAsked),
        GuestSettle(unflushed: 0, storage: .unconfirmed, suspension: .notAsked),
        GuestSettle(unflushed: 0, storage: .refused, suspension: .notAsked),
        GuestSettle(unflushed: 0, storage: .unreachable, suspension: .notAsked),
        GuestSettle(unflushed: 2, storage: .confirmed, suspension: .notAsked),
        GuestSettle(unflushed: -1, storage: .notReported, suspension: .notAsked),
    ]

    @Test func aRequestTheGuestDoesNotConfirmChangesNoInstallOrImport() async throws {
        for answer in Self.unsettled {
            let adbd = DiscardingAdbd()
            defer { adbd.shutdown() }
            let recorder = SyncRecorder(adbd: adbd, answer: answer)
            let held = ledger()
            defer { try? FileManager.default.removeItem(at: held.directory) }
            let operations = try guest(on: adbd, writeBack: recorder.writeBack)

            let plain = try temporaryFile(bytes(3), name: "Gears.apk")
            defer { try? FileManager.default.removeItem(at: plain) }
            #expect(try await operations.installApk(at: plain, update: { _ in }) == .installed, "\(answer)")

            let parts = try apks()
            defer { try? FileManager.default.removeItem(at: parts) }
            #expect(try await operations.installApk(at: parts, update: { _ in }) == .installed, "\(answer)")

            let withData = try xapk()
            defer { try? FileManager.default.removeItem(at: withData) }
            #expect(try await operations.installApk(at: withData, partials: held.ledger, update: { _ in }) == .installed, "\(answer)")

            let file = try temporaryFile(bytes(6), name: "notes.bin")
            defer { try? FileManager.default.removeItem(at: file) }
            try await operations.upload(
                pick(file, name: "notes.bin"), to: Self.folder + "/notes.bin", replacing: false, partials: held.ledger,
                progress: { _, _ in })

            // Four actions, five requests (the data's has its own); each is in the log and none threw.
            #expect(recorder.requests.count == 5, "\(answer)")
            #expect(recorder.logged.count == 5 && recorder.logged.allSatisfy { !$0.hasPrefix("guest storage settled") }, "\(answer)")
        }
    }
}

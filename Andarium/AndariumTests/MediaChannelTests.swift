// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import GuestHostCore
import Testing
@testable import Andarium

/// The media channel between a source and the policy: when it reads, whom it
/// asks, and which frames it lets through.
@MainActor
private final class Effects: PauseEffects, MediaBackgroundEffects {
    var display: Bool? = true
    func holdGuestGPU() {}
    func releaseGuestGPU() {}
    func flushGuest(until deadline: DispatchTime?) {}
    func quiesceGuest(reason: String, until deadline: DispatchTime?) {}
    func settleHostForTermination(until deadline: DispatchTime?) {}
    func resumeGuest(finished: @escaping @MainActor () -> Void) { finished() }
    func suspendGuestResident(reason: String, finished: @escaping @MainActor () -> Void) { finished() }
    func guestProcessorTime() async -> UInt64? { 5 }

    func armGuestGPUHold(after seconds: TimeInterval) {}
    func holdGuestGPUWhenIdle(quiet: TimeInterval) {}
    var guestDisplayActive: Bool? { display }
    func pressPowerKey() { display = !(display ?? true) }
    func waitForGuestDisplayOff(until deadline: DispatchTime) -> Bool { display == false }
    func setPageCacheTrimming(_ enabled: Bool) {}
    func setBackgroundThrottle(_ enabled: Bool) {}
    func setBackgroundBoost(_ raised: Bool) {}
    func setMicrophoneClosed(_ closed: Bool) {}
    func setAudioBackground(_ mode: AudioBackground) {}
    func setMediaSessionPaused(_ paused: Bool) {}
    func stopPictureInPicture() {}
    func dispatchMedia(_ op: AndroidMediaOp, package: String) {}
}

@MainActor
private final class ManualHandle: PauseTimerHandle {
    var cancelled = false
    func cancel() { cancelled = true }
}

/// Timers that run when the test moves time.
@MainActor
private final class ManualTimers: PauseTimers {
    private struct Entry {
        var due: Double
        var action: @MainActor () -> Void
        var handle: ManualHandle
    }
    var now = 1_000.0
    private var entries: [Entry] = []

    func schedule(after seconds: TimeInterval, _ action: @escaping @MainActor () -> Void) -> any PauseTimerHandle {
        let handle = ManualHandle()
        entries.append(Entry(due: now + seconds, action: action, handle: handle))
        return handle
    }

    func keepScheduled(named name: String) -> any PauseTimerHandle { ManualHandle() }

    var pending: Int { entries.filter { !$0.handle.cancelled }.count }

    func advance(by seconds: Double) {
        let target = now + seconds
        while let next = entries.filter({ !$0.handle.cancelled && $0.due <= target }).min(by: { $0.due < $1.due }) {
            now = max(now, next.due)
            entries.removeAll { $0.handle === next.handle }
            next.action()
        }
        now = target
    }
}

/// A source whose reads wait for the test to answer them.
private final class GatedSource: MediaSource, @unchecked Sendable {
    private let lock = NSLock()
    private var waiting: [CheckedContinuation<MediaReading, Never>] = []
    private var readCount = 0
    private var sentCommands: [(AndroidMediaOp, String)] = []
    /// An answer for every read from now on; nil gates each read.
    private var standing: MediaReading?

    var reads: Int { lock.withLock { readCount } }
    var sent: [(AndroidMediaOp, String)] { lock.withLock { sentCommands } }
    var pendingReads: Int { lock.withLock { waiting.count } }

    func answerAlways(_ reading: MediaReading) {
        let release = lock.withLock { () -> [CheckedContinuation<MediaReading, Never>] in
            standing = reading
            defer { waiting = [] }
            return waiting
        }
        for continuation in release { continuation.resume(returning: reading) }
    }

    func answerOne(_ reading: MediaReading) {
        let next = lock.withLock { () -> CheckedContinuation<MediaReading, Never>? in
            waiting.isEmpty ? nil : waiting.removeFirst()
        }
        next?.resume(returning: reading)
    }

    func read() async throws -> MediaReading {
        let immediate = lock.withLock { () -> MediaReading? in
            readCount += 1
            return standing
        }
        if let immediate { return immediate }
        return await withCheckedContinuation { continuation in
            lock.withLock { waiting.append(continuation) }
        }
    }

    func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult {
        lock.withLock { sentCommands.append((op, package)) }
        return .sent
    }

    private var changed: (@Sendable () -> Void)?
    private var resetCount = 0

    func observe(_ changed: @escaping @Sendable () -> Void) {
        lock.withLock { self.changed = changed }
    }

    private var changeOnReset = false

    /// The source reports a change in the middle of its own reset, as a stream
    /// of the run that ends does while it is torn down.
    func reportChangeWhenReset() { lock.withLock { changeOnReset = true } }

    func reset() {
        let handler = lock.withLock { () -> (@Sendable () -> Void)? in
            resetCount += 1
            return changeOnReset ? changed : nil
        }
        handler?()
    }

    var resets: Int { lock.withLock { resetCount } }

    /// The source tells the channel that it has something new.
    func fireChange() {
        let handler = lock.withLock { changed }
        handler?()
    }
}

/// A source whose own queue is busy: each call waits for the test before it is
/// entered, and one entered after its task was cancelled does nothing, as a
/// source must (`MediaSource`).
private final class BusySource: MediaSource, @unchecked Sendable {
    private let lock = NSLock()
    private var waiting: [CheckedContinuation<Void, Never>] = []
    private var entered = 0
    private var sentCommands: [String] = []

    /// The calls that got past the cancellation check.
    var entries: Int { lock.withLock { entered } }
    var sent: [String] { lock.withLock { sentCommands } }
    var waitingCalls: Int { lock.withLock { waiting.count } }

    func releaseAll() {
        let all = lock.withLock { () -> [CheckedContinuation<Void, Never>] in
            defer { waiting = [] }
            return waiting
        }
        for continuation in all { continuation.resume() }
    }

    private func entry() async {
        await withCheckedContinuation { continuation in lock.withLock { waiting.append(continuation) } }
    }

    func read() async throws -> MediaReading {
        await entry()
        try Task.checkCancellation()
        lock.withLock { entered += 1 }
        return Rig.reading("Busy")
    }

    func send(_ op: AndroidMediaOp, to package: String) async throws -> MediaSendResult {
        await entry()
        try Task.checkCancellation()
        lock.withLock {
            entered += 1
            sentCommands.append(package)
        }
        return .sent
    }
}

@MainActor
private struct Rig {
    let source = GatedSource()
    let busy = BusySource()
    let timers = ManualTimers()
    let effects = Effects()
    let controller: PauseController
    let channel: MediaChannel

    init(busy useBusy: Bool = false) throws {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-media-channel-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let marker = PauseMarker(url: directory.appendingPathComponent("pause.json"))
        let timers = timers
        controller = PauseController(
            effects: effects, marker: marker, spaceWait: { _ in },
            media: MediaBackground(
                effects: effects, timers: timers, mode: { .media }, run: { MediaRunConditions() },
                now: { timers.now }))
        let source: any MediaSource = useBusy ? busy : self.source
        channel = MediaChannel(source: source, pause: controller, timers: timers, now: { timers.now })
        controller.guestDidStart()
    }

    nonisolated static func reading(_ title: String = "Tone") -> MediaReading {
        MediaReading(
            outcome: .session(
                MediaSession(
                    package: "com.example.music", state: AndroidPlayback.playing, positionMs: 1_000,
                    actions: [.play, .pause], title: title, artist: "Probe")),
            uptimeMs: nil)
    }

    /// Lets what the main actor has queued run.
    func settle() async {
        for _ in 0..<20 { await Task.yield() }
    }

    func until(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(5)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(5))
        }
        return condition()
    }
}

@MainActor
struct MediaChannelTests {
    @Test func theOutputStartingTriggersARead() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.reads == 1 })
        #expect(await rig.until { rig.controller.mediaState.session?.title == "Tone" })
    }

    @Test func aReadFromTheSourceReachesThePolicyAsTheSessionOfTheRun() async throws {
        let rig = try Rig()
        rig.controller.audioEvent(.outputStarted)
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        #expect(rig.controller.mediaState.session == nil)
        rig.source.answerOne(Rig.reading("Song"))
        #expect(await rig.until { rig.controller.mediaState.session?.title == "Song" })
    }

    @Test func whileSoundPlaysTheSessionIsReadAgainEveryTenSeconds() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.reads == 1 && rig.timers.pending == 1 })
        rig.timers.advance(by: 9)
        await rig.settle()
        #expect(rig.source.reads == 1)
        rig.timers.advance(by: 1.5)
        #expect(await rig.until { rig.source.reads == 2 })
        #expect(await rig.until { rig.timers.pending == 1 })
        // The output stops: one last read says what the media became, once
        // the second between two reads is up, and then neither a read nor a
        // timer is left.
        rig.channel.audio(.outputStopped)
        rig.timers.advance(by: 1)
        #expect(await rig.until { rig.source.reads == 3 })
        #expect(await rig.until { rig.timers.pending == 0 })
        rig.timers.advance(by: 60)
        await rig.settle()
        #expect(rig.source.reads == 3)
    }

    @Test func aGuestThatCannotBeAskedIsNotRead() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        // A run that has ended: nothing is asked of its guest.
        rig.controller.guestDidEnd()
        #expect(!rig.controller.guestCanBeAsked)
        rig.channel.audio(.outputStarted)
        await rig.settle()
        #expect(rig.source.reads == 0)
    }

    @Test func aFrameOfAnEarlierRunIsDropped() async throws {
        let rig = try Rig()
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        // The guest restarts while the read is out: its answer is of the old
        // run's kernel.
        rig.controller.guestDidRestart()
        rig.source.answerOne(Rig.reading("Old"))
        await rig.settle()
        #expect(rig.controller.mediaState.session == nil)
    }

    @Test func resetForgetsTheReadInFlightAndTheTimer() async throws {
        let rig = try Rig()
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        rig.channel.reset()
        rig.source.answerOne(Rig.reading("Late"))
        await rig.settle()
        #expect(rig.controller.mediaState.session == nil)
        #expect(rig.timers.pending == 0)
        // A new run reads again from the start.
        rig.source.answerAlways(Rig.reading("New"))
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.controller.mediaState.session?.title == "New" })
    }

    @Test func aSourceThatSaysItChangedIsReadWithoutTheOutputSayingAnything() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading("Pushed"))
        rig.source.fireChange()
        #expect(await rig.until { rig.source.reads == 1 })
        #expect(await rig.until { rig.controller.mediaState.session?.title == "Pushed" })
        // No stream plays, so no timer follows.
        #expect(await rig.until { rig.timers.pending == 0 })
    }

    @Test func aChangeWhileAReadIsOutMakesOneMoreReadAndNoMore() async throws {
        let rig = try Rig()
        rig.source.fireChange()
        #expect(await rig.until { rig.source.pendingReads == 1 })
        for _ in 0..<10 { rig.source.fireChange() }
        await rig.settle()
        #expect(rig.source.reads == 1)
        rig.source.answerAlways(Rig.reading("Latest"))
        // The one more read waits for the least gap between two reads.
        await rig.settle()
        rig.timers.advance(by: MediaReadScheduler.minimumGap + 0.5)
        #expect(await rig.until { rig.source.reads == 2 })
        #expect(await rig.until { rig.controller.mediaState.session?.title == "Latest" })
    }

    @Test func aChangeReportedBeforeAResetDoesNotReadInTheNewRun() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        // The source reports a change and the run ends before the main actor gets to it.
        rig.source.fireChange()
        rig.channel.reset()
        await rig.settle()
        #expect(rig.source.reads == 0, "a notice of the run that ended read the source of the next one")
        // A change of the new run is read.
        rig.source.fireChange()
        #expect(await rig.until { rig.source.reads == 1 })
    }

    @Test func aChangeTheSourceReportsWhileItIsResetBelongsToTheRunThatEnded() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        rig.source.reportChangeWhenReset()
        rig.channel.reset()
        await rig.settle()
        #expect(rig.source.reads == 0, "a change of the run that ended read the source in the next")
        // A change of the new run is read.
        rig.source.fireChange()
        #expect(await rig.until { rig.source.reads == 1 })
    }

    @Test func aBurstOfChangesWhileTheActorIsBusyIsOneRead() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        for _ in 0..<5_000 { rig.source.fireChange() }
        await rig.settle()
        #expect(await rig.until { rig.source.reads >= 1 })
        await rig.settle()
        #expect(rig.source.reads == 1, "\(rig.source.reads) reads for one burst")
    }

    @Test func resetAndTheEndOfTheChannelLetTheSourceGo() async throws {
        let rig = try Rig()
        rig.channel.reset()
        #expect(rig.source.resets == 1)
        let source = rig.source
        do {
            let controller = rig.controller
            var channel: MediaChannel? = MediaChannel(source: source, pause: controller, timers: rig.timers)
            channel = nil
            _ = channel
        }
        await rig.settle()
        #expect(source.resets == 2)
    }

    @Test func aCommandIsSentToTheSessionAndTheSessionIsReadOnceAndroidSettles() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        rig.channel.send(.pause, to: "com.example.music")
        #expect(await rig.until { rig.source.sent.count == 1 })
        #expect(rig.source.sent.first?.0 == .pause)
        #expect(rig.source.sent.first?.1 == "com.example.music")
        #expect(await rig.until { rig.timers.pending == 1 })
        #expect(rig.source.reads == 0)
        rig.timers.advance(by: 1.5)
        #expect(await rig.until { rig.source.reads == 1 })
    }

    // MARK: A reading expires

    @Test func aReadThatNeverAnswersEndsTheKeepOfTheGuest() async throws {
        let rig = try Rig()
        rig.controller.audioEvent(.outputStarted)
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        rig.source.answerOne(Rig.reading())
        #expect(await rig.until { rig.controller.mediaState.session != nil })
        rig.controller.didEnterBackground()
        #expect(rig.controller.phase == .media)
        // The next read is asked ten seconds later and never answers.
        rig.timers.advance(by: 10.5)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        rig.timers.advance(by: 60)
        await rig.settle()
        #expect(rig.controller.phase == .paused)
    }

    @Test func theLateAnswerOfAReadTheChannelGaveUpOnReachesNoPolicy() async throws {
        let rig = try Rig()
        rig.controller.audioEvent(.outputStarted)
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        // A read has fifteen seconds; the source is still busy with it when
        // the next look comes.
        rig.timers.advance(by: 16)
        await rig.settle()
        rig.timers.advance(by: 11)
        await rig.settle()
        #expect(rig.source.reads == 1)
        // What it says at last is of a time long past: it renews nothing.
        rig.source.answerOne(Rig.reading("Late"))
        await rig.settle()
        #expect(rig.controller.mediaState.session == nil)
        // And the reads go on from there.
        rig.source.answerAlways(Rig.reading("Next"))
        rig.timers.advance(by: 11)
        #expect(await rig.until { rig.controller.mediaState.session?.title == "Next" })
    }

    // MARK: The clock at receipt

    @Test func anAnswerThatCameAfterTheTimeoutIsDroppedBeforeTheTimeoutCallbackRan() async throws {
        let rig = try Rig()
        rig.controller.audioEvent(.outputStarted)
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        // The main actor was busy for 16 s: the clock passed the read's time,
        // and the callback of its timer has not run.
        rig.timers.now += 16
        rig.source.answerOne(Rig.reading("Late"))
        await rig.settle()
        #expect(rig.controller.mediaState.session == nil)
    }

    @Test func anAnswerWithinTheTimeoutIsKept() async throws {
        let rig = try Rig()
        rig.controller.audioEvent(.outputStarted)
        rig.channel.audio(.outputStarted)
        #expect(await rig.until { rig.source.pendingReads == 1 })
        rig.timers.now += 14
        rig.source.answerOne(Rig.reading("Slow"))
        #expect(await rig.until { rig.controller.mediaState.session?.title == "Slow" })
    }

    // MARK: Work queued for a run that ended

    @Test func aSendThatWaitsInTheQueueWhenTheRunEndsReachesNoSource() async throws {
        let rig = try Rig()
        rig.channel.send(.pause, to: "com.example.music")
        rig.channel.reset()
        await rig.settle()
        #expect(rig.source.sent.isEmpty)
        // The new run's own sends still go out.
        rig.channel.send(.play, to: "com.example.music")
        #expect(await rig.until { rig.source.sent.count == 1 })
    }

    @Test func aReadThatWaitsInTheQueueWhenTheRunEndsReachesNoSource() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        rig.channel.audio(.outputStarted)
        rig.channel.reset()
        await rig.settle()
        #expect(rig.source.reads == 0)
        #expect(rig.controller.mediaState.session == nil)
    }

    @Test func aSendThatReachesABusySourceAfterTheRunEndedIsCancelled() async throws {
        let rig = try Rig(busy: true)
        rig.channel.send(.pause, to: "com.example.music")
        #expect(await rig.until { rig.busy.waitingCalls == 1 })
        // The run ends while the call waits for the source's queue.
        rig.channel.reset()
        rig.busy.releaseAll()
        await rig.settle()
        #expect(rig.busy.sent.isEmpty)
        #expect(rig.busy.entries == 0)
    }

    @Test func aSendOfTheRunThatStandsReachesABusySource() async throws {
        let rig = try Rig(busy: true)
        rig.channel.send(.pause, to: "com.example.music")
        #expect(await rig.until { rig.busy.waitingCalls == 1 })
        rig.busy.releaseAll()
        #expect(await rig.until { rig.busy.sent == ["com.example.music"] })
    }

    // MARK: A flapping stream

    @Test func aStreamThatFlapsIsReadAtMostOncePerSecond() async throws {
        let rig = try Rig()
        rig.source.answerAlways(Rig.reading())
        rig.controller.audioEvent(.outputStarted)
        for _ in 0..<20 {
            rig.channel.audio(.outputStarted)
            await rig.settle()
            rig.channel.audio(.outputStopped)
            await rig.settle()
            rig.timers.advance(by: 0.05)
        }
        // Twenty starts and stops in one second: the first read at once, the
        // last word once the second is up.
        #expect(rig.source.reads <= 2)
        rig.timers.advance(by: 1.5)
        await rig.settle()
        #expect(rig.source.reads <= 3)
        #expect(rig.source.reads >= 2)
    }
}

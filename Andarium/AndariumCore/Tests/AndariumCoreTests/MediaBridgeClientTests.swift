// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing

@testable import AndariumCore

/// Counts what happens on other threads.
private final class Tally: @unchecked Sendable {
    private let lock = NSLock()
    private var value = 0
    var count: Int { lock.withLock { value } }
    func bump() { lock.withLock { value += 1 } }
}

/// The answer of a command, given on another thread.
private final class Answered: @unchecked Sendable {
    private let lock = NSLock()
    private var held: MediaSendResult?
    var value: MediaSendResult? { lock.withLock { held } }
    func set(_ result: MediaSendResult?) { lock.withLock { held = result } }
}

/// Waits, up to a bound, for `condition`. The wait gives its thread back to the cooperative
/// pool between looks: a test waits for tasks it started, and a pool whose threads are all held
/// by waiting tests has none left to run them. The bound counts its own polls, not host time,
/// which the package's other tests can hold for longer than any bound here.
private func waitFor(_ what: String = "", _ condition: () -> Bool) async -> Bool {
    for _ in 0..<5_000 {
        if condition() { return true }
        try? await Task.sleep(for: .milliseconds(2))
    }
    return condition()
}

private let package = "org.example.player"

private func playing(
    serial: UInt32, title: String = "Song", state: Int = 3, artwork: UInt32 = 0, speed: Float = 1,
    package: String = package
) -> MediaBridgeNow {
    MediaBridgeNow(
        serial: serial,
        session: MediaBridgeNow.Playing(
            package: package, state: state, positionMs: 5000, speed: speed, actions: 0x1_7F, usage: 1,
            contentType: 2, playbackType: 1, title: title, artist: "Artist", album: "Album", durationMs: 180_000,
            artworkID: artwork))
}

/// Timers that run something, once, when the next timer is cancelled: a reset that lands in the
/// time between the end of a stream and the client's wake (the cancel of a waiting command's
/// timeout is the one call the client makes there, with no lock held).
private final class CancelHookTimers: MediaBridgeTimers, @unchecked Sendable {
    let inner = ManualMediaTimers()
    private let lock = NSLock()
    private var hook: (@Sendable () -> Void)?
    func onNextCancel(_ hook: @escaping @Sendable () -> Void) { lock.withLock { self.hook = hook } }
    func now() -> Double { inner.now() }
    func schedule(after seconds: Double, _ work: @escaping @Sendable () -> Void) -> @Sendable () -> Void {
        let cancel = inner.schedule(after: seconds, work)
        return { [weak self] in
            let hook = self?.lock.withLock { () -> (@Sendable () -> Void)? in
                defer { self?.hook = nil }
                return self?.hook
            }
            hook?()
            cancel()
        }
    }
}

/// Timers that hand the test the work of the timers it arms, to run after the timer was cancelled:
/// a timer that was taken for execution when its cancel came.
private final class KeepWorkTimers: MediaBridgeTimers, @unchecked Sendable {
    let inner = ManualMediaTimers()
    private let lock = NSLock()
    private var kept: [@Sendable () -> Void] = []
    private var nowHook: (@Sendable () -> Void)?
    var works: [@Sendable () -> Void] { lock.withLock { kept } }
    /// Runs once, in the next call of `now()`.
    func onNextNow(_ hook: @escaping @Sendable () -> Void) { lock.withLock { nowHook = hook } }
    func now() -> Double {
        let hook = lock.withLock { () -> (@Sendable () -> Void)? in
            defer { nowHook = nil }
            return nowHook
        }
        hook?()
        return inner.now()
    }
    func schedule(after seconds: Double, _ work: @escaping @Sendable () -> Void) -> @Sendable () -> Void {
        lock.withLock { kept.append(work) }
        return inner.schedule(after: seconds, work)
    }
}

/// A client over a scripted tool, with time and the tool's stream in the test's hands.
private final class Rig: @unchecked Sendable {
    let timers = ManualMediaTimers()
    let pipes: [ScriptedMediaPipe]
    let link: ScriptedMediaLink
    let client: MediaBridgeClient
    let changes = Tally()

    /// `plan` says what the nth start does (from 1); the default hands the nth
    /// pipe of `pipes` (the last again for the later ones).
    init(pipes count: Int = 1, plan: (@Sendable (Int, [ScriptedMediaPipe]) -> ScriptedMediaLink.Plan)? = nil,
         limits: MediaBridgeLimits = .standard) {
        let pipes = (0..<count).map { _ in ScriptedMediaPipe() }
        self.pipes = pipes
        link = ScriptedMediaLink { index in
            plan?(index, pipes) ?? .stream(pipes[min(index - 1, pipes.count - 1)])
        }
        client = MediaBridgeClient(link: link, timers: timers, limits: limits)
        let changes = changes
        client.observe { changes.bump() }
    }

    /// The stream ends with its test: a scripted pipe waits for its close as the tool's does.
    deinit { client.reset() }

    var pipe: ScriptedMediaPipe { pipes[0] }

    func session() async throws -> MediaSession? {
        if case .session(let session) = try await client.read().outcome { return session }
        return nil
    }

    func outcome() async throws -> MediaReading.Outcome { try await client.read().outcome }

    /// HELLO, a picture and the NOW that names it.
    func goLive(artwork id: UInt32 = 0, in pipe: ScriptedMediaPipe? = nil) async throws {
        let pipe = pipe ?? self.pipe
        _ = try await client.read()
        pipe.feed(MediaBridgeGuestFrames.hello())
        if id != 0 { pipe.feed(MediaBridgeGuestFrames.artwork(id: id, width: 2, height: 2)) }
        let before = changes.count
        pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 0, artwork: id)))
        #expect(await waitFor { changes.count > before })
    }
}

/// An attempt whose winding-down takes a while: the guest's time goes on by `teardown` after the
/// stream's body has ended (closing a shell waits for a peer that may not be reading).
private final class SlowTeardownAttempt: MediaBridgeAttempt, @unchecked Sendable {
    private let pipe: ScriptedMediaPipe
    private let timers: ManualMediaTimers
    private let teardown: Double

    init(pipe: ScriptedMediaPipe, timers: ManualMediaTimers, teardown: Double) {
        self.pipe = pipe
        self.timers = timers
        self.teardown = teardown
    }

    func run(version: Int, helloWithin: Double, _ body: (any MediaBridgePipe) throws -> Void) throws {
        defer { timers.advance(by: teardown) }
        try body(pipe)
    }

    func cancel() {}
}

private struct SlowTeardownLink: MediaBridgeLink {
    let pipe: ScriptedMediaPipe
    let timers: ManualMediaTimers
    let teardown: Double
    func makeAttempt() -> any MediaBridgeAttempt { SlowTeardownAttempt(pipe: pipe, timers: timers, teardown: teardown) }
}

@Suite(.timeLimit(.minutes(2)))
struct MediaBridgeClientTests {
    // MARK: The stream's life

    @Test func anIdleReadWaitsForCloseWithoutAHostDeadline() async throws {
        final class ExpiringCondition: NSCondition, @unchecked Sendable {
            override func wait(until deadline: Date) -> Bool {
                // Model the host deadline expiring while the test task is suspended.
                wait()
                return false
            }
        }

        let pipe = ScriptedMediaPipe(condition: ExpiringCondition())
        defer { pipe.close() }
        let read = Task {
            try await withCheckedThrowingContinuation { (finished: CheckedContinuation<Data?, any Error>) in
                Thread.detachNewThread {
                    finished.resume(with: Result { try pipe.read(limit: nil) })
                }
            }
        }
        try #require(await waitFor { pipe.isIdle })
        pipe.close()
        await #expect(throws: AdbError.guestGone) { _ = try await read.value }
    }

    @Test func theToolStartsWithTheFirstReadAndNotBefore() async throws {
        let rig = Rig()
        #expect(rig.link.attempts == 0 && rig.client.streamsStarted == 0)
        // Nothing yet from the tool: the host does not know, which leaves what it knew as it was.
        #expect(try await rig.outcome() == .unreadable)
        #expect(await waitFor { rig.link.attempts == 1 })
        let versionsSeen = await waitFor { rig.link.versions == [1] }
        #expect(versionsSeen)
        // Reads again meanwhile do not start another stream.
        _ = try await rig.client.read()
        _ = try await rig.client.read()
        #expect(rig.link.attempts == 1)
    }

    @Test func theSessionAndItsPictureComeFromTheFrames() async throws {
        let rig = Rig()
        try await rig.goLive(artwork: 7)
        let session = try #require(try await rig.session())
        #expect(session.source == .bridge && session.canSeek)
        #expect(session.package == package && session.title == "Song" && session.artist == "Artist")
        #expect(session.durationMs == 180_000 && session.positionMs == 5000 && session.updatedMs == 0)
        // The session carries the host's token of the picture's frame (the first is 1), not the tool's id 7.
        #expect(session.artworkID == 1)
        #expect(session.actions.contains(.seekTo) && session.actions.contains(.skipToNext))
        let picture = try #require(rig.client.artwork(id: 1))
        #expect(picture.id == 7 && picture.width == 2 && picture.height == 2 && picture.rgba.count == 16)
        // Any other key, and the tool's own id, names no picture.
        #expect(rig.client.artwork(id: 7) == nil && rig.client.artwork(id: 0) == nil)
        #expect(rig.client.isLive)
    }

    @Test func aPictureNobodyNamedIsNotShown() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        rig.pipe.feed(MediaBridgeGuestFrames.artwork(id: 5, width: 1, height: 1))
        let before = rig.changes.count
        // The NOW names another picture.
        rig.pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 0, artwork: 6)))
        #expect(await waitFor { rig.changes.count > before })
        #expect(try await rig.session()?.artworkID == nil)
    }

    @Test func theTokensOfALaterStreamNeverRepeatThoseOfAnEarlierOne() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive(artwork: 7)
        #expect(try await rig.session()?.artworkID == 1)
        // The stream ends (a healthy end: the guest suspended) and the next one starts.
        rig.timers.advance(by: 11)
        rig.pipes[0].endOutput()
        #expect(await waitFor { !rig.client.isLive })
        _ = try await rig.client.read()
        #expect(await waitFor { rig.client.streamsStarted == 2 })
        rig.pipes[1].feed(MediaBridgeGuestFrames.hello())
        rig.pipes[1].feed(MediaBridgeGuestFrames.artwork(id: 9, width: 3, height: 3))
        let before = rig.changes.count
        rig.pipes[1].feed(MediaBridgeGuestFrames.now(playing(serial: 0, artwork: 9, package: "org.example.other")))
        #expect(await waitFor { rig.changes.count > before })
        let session = try #require(try await rig.session())
        // A token the channel's image cache may hold from the first stream is not this picture's.
        #expect(session.artworkID == 2)
        #expect(rig.client.artwork(id: 1) == nil && rig.client.artwork(id: 2)?.width == 3)
    }

    @Test func noSessionIsSaidAsNoSession() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        let before = rig.changes.count
        rig.pipe.feed(MediaBridgeGuestFrames.now(MediaBridgeNow(serial: 0, session: nil)))
        #expect(await waitFor { rig.changes.count > before })
        #expect(try await rig.outcome() == .session(nil))
    }

    @Test func nowFramesAreAppliedFourASecondAndTheNewestWins() async throws {
        let rig = Rig()
        try await rig.goLive()
        let before = rig.changes.count
        // Four more at one instant: the first of them waits for its turn and the
        // later ones replace it.
        for serial in 1...4 { rig.pipe.feed(MediaBridgeGuestFrames.now(playing(serial: UInt32(serial), title: "Song \(serial)"))) }
        // Seven reads have begun when the stream is waiting for more after the last
        // update (one for HELLO, one for the first NOW, one for each of the four),
        // which is when the clock may move: a count of six has the last one in hand.
        #expect(await waitFor { rig.pipe.readCount >= 7 })
        #expect(try await rig.session()?.title == "Song")
        #expect(rig.changes.count == before)
        rig.timers.advance(by: 0.25)
        #expect(await waitFor { rig.changes.count == before + 1 })
        #expect(try await rig.session()?.title == "Song 4")
        // A frame older than the newest is dropped, wrap-around included.
        rig.timers.advance(by: 1)
        rig.pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 2, title: "Old")))
        rig.pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 5, title: "New")))
        #expect(await waitFor { rig.changes.count == before + 2 })
        #expect(try await rig.session()?.title == "New")
    }

    // MARK: Commands

    @Test func aCommandReachesTheShownSessionAndItsAnswerComesBack() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        pipe.onWrite { data in
            // RESULT with the command's id: sent.
            let id = data.subdata(in: 8..<12)
            pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: id + Data([0])))
        }
        let result = try await rig.client.send(.pause, to: package)
        #expect(result == .sent)
        #expect(pipe.written.count == 1)
        let expected = MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 1, op: 2, package: package))
        #expect(pipe.written.first == expected)
        // A seek carries its position; the next command has the next id.
        let seek = try await rig.client.send(.seek(positionMs: 95_000), to: package)
        #expect(seek == .sent)
        #expect(pipe.written.last == MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 2, op: 6, argument: 95_000, package: package)))
    }

    @Test func aCommandForAnotherSessionIsNotWritten() async throws {
        let rig = Rig()
        try await rig.goLive()
        #expect(try await rig.client.send(.play, to: "org.example.other") == .noSuchSession)
        #expect(try await rig.client.send(.play, to: "not a package") == .noSuchSession)
        #expect(try await rig.client.send(.play, to: String(repeating: "a", count: 300)) == .noSuchSession)
        #expect(rig.pipe.written.isEmpty)
    }

    @Test func aCommandBeforeTheToolIsUpIsNotWritten() async throws {
        let rig = Rig()
        #expect(try await rig.client.send(.play, to: package) == .noSuchSession)
        _ = try await rig.client.read()
        // HELLO has not come: still no session to name.
        #expect(try await rig.client.send(.play, to: package) == .noSuchSession)
        #expect(rig.pipe.written.isEmpty)
    }

    @Test func theToolsAnswersAreMappedAndOnesWithoutACommandAreIgnored() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        let statuses = Tally()
        pipe.onWrite { data in
            let id = data.subdata(in: 8..<12)
            // An answer to a command nobody sent first, then the right one.
            pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([9, 9, 9, 9, 0])))
            pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: id + Data([UInt8(2 + statuses.count % 2)])))
            statuses.bump()
        }
        #expect(try await rig.client.send(.next, to: package) == .notSupported)
        #expect(try await rig.client.send(.next, to: package) == .failed)
    }

    @Test func aCommandTheToolDoesNotAnswerFailsAfterItsTime() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pending = Task { try await rig.client.send(.play, to: package) }
        #expect(await waitFor { rig.pipe.written.count == 1 })
        // Not yet.
        rig.timers.advance(by: 4.9)
        // The timer is the test's: advancing past the limit answers.
        rig.timers.advance(by: 0.2)
        #expect(try await pending.value == .failed)
        // A late answer changes nothing, and the next command goes as usual.
        let id = try #require(rig.pipe.written.first).subdata(in: 8..<12)
        rig.pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: id + Data([0])))
        let pipe = rig.pipe
        pipe.onWrite { data in pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: data.subdata(in: 8..<12) + Data([0]))) }
        #expect(try await rig.client.send(.play, to: package) == .sent)
    }

    /// A rig whose first command write blocks until `gate` is signalled, and a way to see
    /// when a caller has its answer.
    private final class Done: @unchecked Sendable {
        private let lock = NSLock()
        private var results: [Int: MediaSendResult] = [:]
        func set(_ key: Int, _ result: MediaSendResult) { lock.withLock { results[key] = result } }
        func get(_ key: Int) -> MediaSendResult? { lock.withLock { results[key] } }
    }

    @Test func aQueuedCommandIsCheckedAgainWhenItIsWrittenAndNeverAfterItsCallerSawItFail() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        let gate = DispatchSemaphore(value: 0)
        pipe.onWrite { _ in
            guard pipe.written.count == 1 else { return }
            _ = gate.wait(timeout: .now() + 8)
        }
        let done = Done()
        let first = Task { done.set(1, try await rig.client.send(.play, to: package)) }
        #expect(await waitFor { pipe.written.count == 1 })
        // The writer is held; the second command waits behind it.
        let second = Task { done.set(2, try await rig.client.send(.pause, to: package)) }
        #expect(await waitFor { rig.timers.pending == 2 })
        // Another session becomes the shown one, and both commands time out.
        rig.timers.advance(by: 1)
        let before = rig.changes.count
        rig.pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 1, package: "org.example.other")))
        #expect(await waitFor { rig.changes.count > before })
        rig.timers.advance(by: 5)
        try await first.value
        try await second.value
        #expect(done.get(1) == .failed && done.get(2) != nil)
        gate.signal()
        // The writer is free: the command of the session that is no longer shown, which its caller saw
        // fail, is not written.
        try await Task.sleep(for: .milliseconds(200))
        #expect(pipe.written.count == 1, "\(pipe.written.count) frames were written")
    }

    @Test func aResultCannotCompleteACommandThatWasNotWrittenYet() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        let gate = DispatchSemaphore(value: 0)
        pipe.onWrite { _ in
            guard pipe.written.count == 1 else { return }
            _ = gate.wait(timeout: .now() + 8)
        }
        let done = Done()
        let first = Task { done.set(1, try await rig.client.send(.play, to: package)) }
        #expect(await waitFor { pipe.written.count == 1 })
        let second = Task { done.set(2, try await rig.client.send(.pause, to: package)) }
        #expect(await waitFor { rig.timers.pending == 2 })
        // The tool answers an id the host allocated and has not sent.
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([2, 0, 0, 0, 0])))
        #expect(await waitFor { pipe.isIdle })
        #expect(done.get(2) == nil, "a command that was never written was answered: \(String(describing: done.get(2)))")
        gate.signal()
        #expect(await waitFor { pipe.written.count == 2 })
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([2, 0, 0, 0, 0])))
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([1, 0, 0, 0, 0])))
        try await first.value
        try await second.value
        #expect(done.get(1) == .sent && done.get(2) == .sent)
    }

    @Test func theWritesQueuedBehindABlockedOneCountInTheBoundOfEightAndNoneIsWrittenAfterItsTime() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        let gate = DispatchSemaphore(value: 0)
        pipe.onWrite { _ in
            guard pipe.written.count == 1 else { return }
            _ = gate.wait(timeout: .now() + 8)
        }
        let done = Done()
        var tasks: [Task<Void, Error>] = []
        for index in 1...8 { tasks.append(Task { done.set(index, try await rig.client.send(.play, to: package)) }) }
        #expect(await waitFor { rig.timers.pending == 8 })
        // The first write is under way, and held, before time moves: a command whose write has
        // not begun when its time is up is dropped and the pipe is not touched.
        #expect(await waitFor { pipe.written.count == 1 })
        // The ninth, with eight waiting, is refused at once.
        #expect(try await rig.client.send(.play, to: package) == .failed)
        rig.timers.advance(by: 6)
        for task in tasks { try await task.value }
        // The one stuck in the pipe ended the stream, and nothing more is written when the writer is free.
        #expect(await waitFor { pipe.isClosed })
        #expect(try await rig.client.send(.play, to: package) != .sent)
        gate.signal()
        try await Task.sleep(for: .milliseconds(200))
        #expect(pipe.written.count == 1, "\(pipe.written.count) frames were written for commands that had failed")
    }

    @Test func aCommandThatTimesOutWhileItsWriteIsBlockedEndsTheStream() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        let gate = DispatchSemaphore(value: 0)
        pipe.onWrite { _ in _ = gate.wait(timeout: .now() + 8) }
        let command = Task { try await rig.client.send(.play, to: package) }
        #expect(await waitFor { pipe.written.count == 1 })
        rig.timers.advance(by: 6)
        #expect(try await command.value == .failed)
        // The write is stuck in the pipe: the timeout lets go of the pipe, which wakes it.
        #expect(await waitFor { pipe.isClosed }, "the stream was kept with a write stuck in it")
        gate.signal()
    }

    @Test func atMostEightCommandsWaitForAnAnswer() async throws {
        let rig = Rig()
        try await rig.goLive()
        let waiting = (0..<8).map { _ in Task { try await rig.client.send(.next, to: package) } }
        #expect(await waitFor { rig.pipe.written.count == 8 })
        #expect(try await rig.client.send(.next, to: package) == .failed)
        #expect(rig.pipe.written.count == 8)
        rig.timers.advance(by: 6)
        for task in waiting { #expect(try await task.value == .failed) }
    }

    @Test func aToolThatDoesNotTakeItsInputFailsTheCommandAndIsClosed() async throws {
        let rig = Rig()
        try await rig.goLive()
        rig.pipe.failWrites(with: AdbError.timedOut)
        #expect(try await rig.client.send(.play, to: package) == .failed)
        #expect(await waitFor { rig.pipe.isClosed })
    }

    // MARK: A hostile or broken stream

    @Test func aFrameThatBreaksTheProtocolClosesTheStreamAndReportsNoMedia() async throws {
        let rig = Rig()
        try await rig.goLive()
        #expect(try await rig.session() != nil)
        let bad = try MediaBridgeGolden.vector("refuse-host-now-state-12").bytes
        rig.pipe.feed(bad)
        #expect(await waitFor { rig.pipe.isClosed })
        #expect(await waitFor { rig.client.lastViolationSeen == .field(.state) })
        #expect(try await rig.outcome() == .session(nil))
        #expect(rig.client.artwork(id: 7) == nil)
        // And a command to the session it showed is not written any more.
        #expect(try await rig.client.send(.play, to: package) == .noSuchSession)
    }

    @Test func everyViolationOfTheGoldenHeaderClosesTheStream() async throws {
        let vectors = try MediaBridgeGolden.vectors().filter { $0.name.hasPrefix("refuse-host-") }
        for vector in vectors {
            let rig = Rig()
            _ = try await rig.client.read()
            if !vector.name.hasPrefix("refuse-host-hello") { rig.pipe.feed(MediaBridgeGuestFrames.hello()) }
            rig.pipe.feed(vector.bytes)
            // The attempt closes the pipe as it unwinds, before the client has recorded how the
            // stream ended: the record is the event to wait for, not the close.
            #expect(await waitFor { rig.client.lastViolationSeen != nil }, "\(vector.name)")
            #expect(rig.pipe.isClosed, "\(vector.name)")
            #expect(try await rig.outcome() == .session(nil), "\(vector.name)")
        }
    }

    @Test func aStreamThatStallsInsideAFrameIsEnded() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        rig.pipe.timesOutAtOnce = true
        // Half a NOW, then nothing.
        let frame = MediaBridgeGuestFrames.now(playing(serial: 0))
        rig.pipe.feed(frame.prefix(frame.count / 2))
        #expect(await waitFor { rig.client.lastViolationSeen == .stalled })
        #expect(await waitFor { rig.pipe.isClosed })
        // The wait it was given was bounded: the idle time of a frame.
        let limits = rig.pipe.limits.compactMap { $0 }
        #expect(limits.first == .seconds(20), "HELLO is waited for with its own time")
        #expect(limits.last.map { $0 <= .seconds(5) } == true, "a frame that has begun is waited for 5 s at most")
        #expect(try await rig.outcome() == .session(nil))
    }

    @Test func aTrickleCannotKeepAFrameOpenLongerThanItsTotalTime() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        let frame = MediaBridgeGuestFrames.now(playing(serial: 0))
        rig.pipe.feed(frame.prefix(10))
        #expect(await waitFor { rig.pipe.readCount >= 2 })
        // Each byte comes inside the idle time, but the frame is never done.
        for index in 10..<20 {
            rig.timers.advance(by: 4)
            rig.pipe.feed(frame[index..<(index + 1)])
            if rig.client.lastViolationSeen != nil { break }
        }
        // A read that began with time left does not know the manual clock moved: the real
        // pipe's wait ends at its limit, which the scripted one does here.
        rig.pipe.timesOutAtOnce = true
        #expect(await waitFor { rig.client.lastViolationSeen == .stalled })
        #expect(rig.client.streamsStarted == 1)
    }

    @Test func helloMustComeWithinItsTime() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        #expect(await waitFor { rig.pipe.readCount >= 1 })
        // The first read waits for HELLO with the time that is left for it.
        #expect(rig.pipe.limits.first == .some(.seconds(20)))
        rig.timers.advance(by: 15)
        rig.pipe.feed(Data([0x4B]))
        #expect(await waitFor { rig.pipe.readCount >= 2 })
        let second = try #require(rig.pipe.limits[1])
        #expect(second <= .seconds(5))
        rig.pipe.timesOutAtOnce = true
        #expect(await waitFor { rig.client.lastViolationSeen == .stalled })
    }

    @Test func aHelloThatArrivesAfterItsTimeIsRefused() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        #expect(await waitFor { rig.pipe.readCount >= 1 })
        // The read began with 20 s to wait; the time went by and the bytes come now.
        rig.timers.advance(by: 25)
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        #expect(await waitFor { rig.client.lastViolationSeen == .stalled }, "\(String(describing: rig.client.lastViolationSeen))")
        #expect(!rig.client.isLive)
    }

    @Test func theFinalFragmentOfAFrameThatArrivesAfterItsTimeIsRefused() async throws {
        let rig = Rig()
        try await rig.goLive()
        let frame = MediaBridgeGuestFrames.now(playing(serial: 1, title: "Late"))
        rig.pipe.feed(frame.prefix(frame.count - 4))
        #expect(await waitFor { rig.pipe.readCount >= 4 })
        rig.timers.advance(by: 6)
        rig.pipe.feed(frame.suffix(4))
        #expect(await waitFor { rig.client.lastViolationSeen == .stalled }, "\(String(describing: rig.client.lastViolationSeen))")
        #expect(try await rig.outcome() == .session(nil))
    }

    @Test func aToolThatEndsOnItsOwnIsNotAViolation() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive()
        rig.pipe.endOutput()
        #expect(await waitFor { !rig.client.isLive && rig.client.streamsStarted == 1 && rig.timers.pending > 0 })
        #expect(rig.client.lastViolationSeen == nil)
        // It ran for less than a healthy run: what it said goes and there is no media.
        #expect(try await rig.outcome() == .session(nil))
        // One that ran for ten seconds and ended (a guest suspend) leaves the host not knowing.
        rig.timers.advance(by: 1.5)
        try await rig.goLive(in: rig.pipes[1])
        rig.timers.advance(by: 11)
        rig.pipes[1].endOutput()
        #expect(await waitFor { !rig.client.isLive && rig.client.streamsStarted == 2 })
        #expect(await waitFor { rig.client.streamsStarted == 2 })
        var outcome = try await rig.outcome()
        for _ in 0..<2000 where outcome != .unreadable {
            try await Task.sleep(for: .milliseconds(2))
            outcome = try await rig.outcome()
        }
        #expect(outcome == .unreadable)
    }

    @Test func anEndOfStreamInsideAFrameIsAViolationEvenAfterAHealthyRun() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive()
        rig.timers.advance(by: 11)
        let frame = MediaBridgeGuestFrames.now(playing(serial: 1))
        rig.pipe.feed(frame.prefix(frame.count / 2))
        rig.pipe.endOutput()
        #expect(await waitFor { rig.client.lastViolationSeen == .stalled })
        // What it said goes, and the violation wait of ten seconds holds, which a healthy end does not.
        #expect(try await rig.outcome() == .session(nil))
        rig.timers.advance(by: 9)
        _ = try await rig.client.read()
        #expect(rig.client.streamsStarted == 1)
        rig.timers.advance(by: 1.5)
        _ = try await rig.client.read()
        #expect(await waitFor { rig.client.streamsStarted == 2 })
    }

    @Test func anEndlessStreamOfSkippedFramesClosesTheStream() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        let frame = MediaBridgeGuestFrames.frame(type: 0x70, payload: Data([1]))
        for _ in 0..<40 { rig.pipe.feed(frame) }
        #expect(await waitFor { rig.client.lastViolationSeen == .flood(.unknownFrames) })
        #expect(await waitFor { rig.pipe.isClosed })
    }

    @Test func aToolThatRunsTenSecondsAndDiesForeverCostsAtMostSixStartsAMinute() async throws {
        // The cheapest tool that the policy counts healthy: it says HELLO, runs 10.5 s and exits, again
        // and again, for ten minutes of the stream's clock.
        let rig = Rig(pipes: 70)
        var cycles = 0
        while rig.timers.now() < 600, cycles < 69 {
            _ = try await rig.client.read()
            #expect(await waitFor { rig.client.streamsStarted == cycles + 1 })
            rig.pipes[cycles].feed(MediaBridgeGuestFrames.hello())
            #expect(await waitFor { rig.client.isLive })
            rig.timers.advance(by: 10.5)
            rig.pipes[cycles].endOutput()
            #expect(await waitFor { !rig.client.isLive && rig.client.streamsStarted == cycles + 1 })
            // The end is handled before the next ask: the ask is the observer's, after its wait.
            #expect(await waitFor { rig.timers.pending <= 1 })
            cycles += 1
        }
        #expect(rig.client.streamsStarted == cycles && cycles <= 60, "\(cycles) starts in \(rig.timers.now()) s")
        #expect(Double(cycles) / (rig.timers.now() / 60) <= 6.01)
    }

    @Test func aToolThatExitsAtOnceForeverCostsEightStartsInAllAndIsNoMedia() async throws {
        let rig = Rig(pipes: 20)
        for pipe in rig.pipes { pipe.endOutput() }
        // Asked once a second of the stream's clock until the eighth start (the waits double from
        // 1 s to 60 s, so it takes at least two minutes of it)...
        var iterations = 0
        while rig.client.streamsStarted < 8, iterations < 20_000 {
            _ = try await rig.client.read()
            rig.timers.advance(by: 1)
            try await Task.sleep(for: .milliseconds(1))
            iterations += 1
        }
        #expect(rig.client.streamsStarted == 8 && rig.timers.now() >= 123, "\(rig.client.streamsStarted) starts in \(rig.timers.now()) s")
        // ... and then never again, for an hour of it.
        for _ in 0..<3600 {
            _ = try await rig.client.read()
            rig.timers.advance(by: 1)
        }
        var outcome = try await rig.outcome()
        for _ in 0..<2000 where outcome != .session(nil) {
            try await Task.sleep(for: .milliseconds(2))
            outcome = try await rig.outcome()
        }
        #expect(outcome == .session(nil))
        #expect(rig.client.streamsStarted == 8 && rig.link.attempts == 8)
    }

    // MARK: Restarts

    @Test func aToolThatDiesAtOnceIsStartedWithABackoffAndGivenUpOn() async throws {
        // Every start ends at once, with no HELLO.
        let rig = Rig(pipes: 12)
        for pipe in rig.pipes { pipe.endOutput() }
        let waits = [1.0, 2, 4, 8, 16, 32, 60]
        var started = 0
        for index in 0..<8 {
            _ = try await rig.client.read()
            started += 1
            #expect(await waitFor { rig.client.streamsStarted == started && rig.link.attempts == started })
            // The end is seen, and the next start is not allowed yet.
            #expect(await waitFor { rig.timers.pending == 1 || index == 7 })
            if index < 7 {
                rig.timers.advance(by: waits[index] - 0.5)
                _ = try await rig.client.read()
                #expect(rig.client.streamsStarted == started, "start \(started + 1) came early")
                rig.timers.advance(by: 0.6)
            }
        }
        // Eight failures in a row: no more, however long it waits and however often it is asked.
        for _ in 0..<5 {
            rig.timers.advance(by: 3600)
            _ = try await rig.client.read()
        }
        #expect(rig.client.streamsStarted == 8)
        var outcome = try await rig.outcome()
        for _ in 0..<2000 where outcome != .session(nil) {
            try await Task.sleep(for: .milliseconds(2))
            outcome = try await rig.outcome()
        }
        #expect(outcome == .session(nil), "after the eighth failure the host reports no media")
    }

    @Test func aRestartIsToldToTheObserverWhenTheWaitIsOver() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive()
        // Ended before it ran for ten seconds: a failure, with a wait of a second.
        rig.pipes[0].endOutput()
        #expect(await waitFor { rig.timers.pending == 1 })
        let before = rig.changes.count
        rig.timers.advance(by: 1.1)
        #expect(await waitFor { rig.changes.count > before })
        _ = try await rig.client.read()
        #expect(await waitFor { rig.client.streamsStarted == 2 })
    }

    @Test func aStreamThatRanForTenSecondsWasHealthyWhateverEndedIt() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive()
        rig.timers.advance(by: 11)
        rig.pipes[0].endOutput()
        #expect(await waitFor { !rig.client.isLive && rig.timers.pending == 1 })
        // No wait: the guest's suspend ended it, and the next play starts it again.
        _ = try await rig.client.read()
        #expect(await waitFor { rig.client.streamsStarted == 2 })
    }

    @Test func aViolationWaitsAtLeastTenSecondsBeforeAnotherStart() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive()
        rig.pipes[0].feed(try MediaBridgeGolden.vector("refuse-host-magic").bytes)
        #expect(await waitFor { rig.client.lastViolationSeen == .badMagic && rig.timers.pending == 1 })
        rig.timers.advance(by: 9)
        _ = try await rig.client.read()
        #expect(rig.client.streamsStarted == 1)
        rig.timers.advance(by: 1.5)
        _ = try await rig.client.read()
        #expect(await waitFor { rig.client.streamsStarted == 2 })
        // Still no media until the new stream says something.
        #expect(try await rig.outcome() == .session(nil))
        rig.pipes[1].feed(MediaBridgeGuestFrames.hello())
        let before = rig.changes.count
        rig.pipes[1].feed(MediaBridgeGuestFrames.now(playing(serial: 0, title: "Back")))
        #expect(await waitFor { rig.changes.count > before })
        #expect(try await rig.session()?.title == "Back")
    }

    @Test func aStartThatCannotConnectIsAFailureToo() async throws {
        let rig = Rig(plan: { _, _ in .fail(AdbError.refused) })
        for _ in 0..<3 {
            _ = try await rig.client.read()
            #expect(await waitFor { rig.timers.pending == 1 })
            rig.timers.advance(by: 100)
        }
        #expect(rig.client.streamsStarted == 3)
    }

    @Test func aNewRunStartsFromNothing() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive(artwork: 3)
        let waiting = Task { try await rig.client.send(.play, to: package) }
        #expect(await waitFor { rig.pipe.written.count == 1 })
        rig.client.reset()
        #expect(try await waiting.value == .failed)
        #expect(await waitFor { rig.pipe.isClosed })
        #expect(rig.client.artwork(id: 1) == nil)
        #expect(!rig.client.isLive)
        // A stream that ended after the reset cannot touch the new run's state.
        let startedBefore = rig.client.streamsStarted
        #expect(try await rig.outcome() == .unreadable)
        #expect(await waitFor { rig.client.streamsStarted == startedBefore + 1 })
        rig.pipes[1].feed(MediaBridgeGuestFrames.hello())
        let before = rig.changes.count
        rig.pipes[1].feed(MediaBridgeGuestFrames.now(playing(serial: 0, title: "Next run")))
        #expect(await waitFor { rig.changes.count > before })
        #expect(try await rig.session()?.title == "Next run")
        // After eight failures the next run still starts: nothing carries over.
    }

    @Test func aResetClientAsksNothingUntilItIsReadAgain() async throws {
        let rig = Rig(pipes: 2)
        try await rig.goLive()
        rig.client.reset()
        #expect(await waitFor { rig.pipe.isClosed })
        rig.timers.advance(by: 100)
        #expect(rig.client.streamsStarted == 1)
    }

    // MARK: Seeded fuzz of a whole stream

    @Test func aHostileStreamOfRandomBytesNeverHangsThrowsOrStartsMoreThanThePolicyAllows() async throws {
        var generator = SeededGenerator(seed: 0xC11E47)
        for round in 0..<40 {
            let rig = Rig(pipes: 3)
            _ = try await rig.client.read()
            let pipe = rig.pipe
            pipe.feed(MediaBridgeGuestFrames.hello())
            for _ in 0..<Int.random(in: 1...20, using: &generator) {
                switch Int.random(in: 0..<4, using: &generator) {
                case 0:
                    pipe.feed(Data((0..<Int.random(in: 1...200, using: &generator)).map { _ in UInt8.random(in: 0...255, using: &generator) }))
                case 1:
                    pipe.feed(MediaBridgeGuestFrames.now(playing(serial: UInt32.random(in: 0...20, using: &generator))))
                case 2:
                    pipe.feed(MediaBridgeGuestFrames.artwork(id: UInt32.random(in: 0...3, using: &generator), width: UInt16.random(in: 0...3, using: &generator), height: 2))
                default:
                    pipe.feed(MediaBridgeGuestFrames.frame(type: UInt8.random(in: 0...255, using: &generator), payload: Data(repeating: 1, count: Int.random(in: 0...40, using: &generator))))
                }
            }
            pipe.timesOutAtOnce = true
            // However it ends, the stream ends: closed by a violation, a stall or the tool.
            pipe.endOutput()
            #expect(await waitFor("round \(round)") { rig.pipe.isClosed })
            // And the reading is one of the three answers, with nothing thrown.
            _ = try await rig.outcome()
            #expect(rig.client.streamsStarted <= 2)
        }
    }

    // MARK: A reset against the end of a stream

    @Test func aResetThatLandsAfterTheEndOfAStreamLeavesNoWakeAndNoNotice() async throws {
        let timers = CancelHookTimers()
        let pipe = ScriptedMediaPipe()
        let client = MediaBridgeClient(link: ScriptedMediaLink { _ in .stream(pipe) }, timers: timers)
        let changes = Tally()
        let atReset = Tally()
        client.observe { changes.bump() }
        _ = try await client.read()
        pipe.feed(MediaBridgeGuestFrames.hello())
        pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 0)))
        #expect(await waitFor { changes.count >= 1 })
        // A command waits for an answer that does not come while the stream ends.
        let sent = Task { try await client.send(.pause, to: package) }
        #expect(await waitFor { pipe.written.count == 1 })
        timers.onNextCancel {
            client.reset()
            for _ in 0..<changes.count { atReset.bump() }
        }
        pipe.endOutput()
        #expect(try await sent.value == .failed)
        #expect(await waitFor { atReset.count > 0 })
        try await Task.sleep(for: .milliseconds(200))
        #expect(timers.inner.pending == 0, "a wake of the stream that was reset is armed")
        #expect(changes.count == atReset.count, "the client told its observer of a stream that was reset")
        client.reset()
    }

    // MARK: Calls that belong to their run

    @Test func aReadEnteredAfterItsTaskWasCancelledTouchesNoGuest() async throws {
        let rig = Rig()
        let task = Task { () -> MediaReading in
            while !Task.isCancelled { await Task.yield() }
            return try await rig.client.read()
        }
        task.cancel()
        await #expect(throws: CancellationError.self) { _ = try await task.value }
        // The tool was not started for a run that had ended.
        try await Task.sleep(for: .milliseconds(50))
        #expect(rig.link.attempts == 0 && rig.client.streamsStarted == 0)
        // A read of the run that stands starts it.
        _ = try await rig.client.read()
        #expect(await waitFor { rig.link.attempts == 1 })
    }

    @Test func aSendEnteredAfterItsTaskWasCancelledWritesNothing() async throws {
        let rig = Rig()
        try await rig.goLive()
        let task = Task { () -> MediaSendResult in
            while !Task.isCancelled { await Task.yield() }
            return try await rig.client.send(.pause, to: package)
        }
        task.cancel()
        await #expect(throws: CancellationError.self) { _ = try await task.value }
        #expect(rig.pipe.written.isEmpty)
    }

    @Test func aSendCancelledWhileItWaitsForItsAnswerEndsAtOnceAndDeliversNothing() async throws {
        let rig = Rig()
        try await rig.goLive()
        let task = Task { try await rig.client.send(.pause, to: package) }
        #expect(await waitFor { rig.pipe.written.count == 1 })
        #expect(rig.timers.pending >= 1)
        task.cancel()
        // It ends at once, not after the five seconds of the answer, and it throws: a result of the
        // run that ended is delivered to nobody.
        await #expect(throws: CancellationError.self) { _ = try await task.value }
        #expect(rig.timers.pending == 0, "the answer's timer of a command nobody waits for is still armed")
        // The answer that comes late is ignored, and the stream goes on.
        let pipe = rig.pipe
        let before = rig.changes.count
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([1, 0, 0, 0, 0])))
        pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 1, title: "After")))
        // The NOW comes at the instant of the last one applied and waits for its turn, which the
        // test brings once the stream has taken both frames.
        #expect(await waitFor { pipe.isIdle })
        rig.timers.advance(by: 0.25)
        #expect(await waitFor { rig.changes.count > before })
        #expect(try await rig.session()?.title == "After")
    }

    // MARK: The point of effect

    @Test func aCommandThatIsCancelledWhileTheWriteWaitsForTheTransportIsNeverWritten() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        pipe.holdFlow()
        let task = Task { try await rig.client.send(.pause, to: package) }
        #expect(await waitFor { pipe.waitingWrites == 1 })
        task.cancel()
        await #expect(throws: CancellationError.self) { _ = try await task.value }
        pipe.releaseFlow()
        try await Task.sleep(for: .milliseconds(150))
        #expect(pipe.written.isEmpty, "a command whose caller had its answer reached the tool")
        // The next command goes.
        let next = Task { try await rig.client.send(.play, to: package) }
        #expect(await waitFor { pipe.written.count == 1 })
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([2, 0, 0, 0, 0])))
        #expect(try await next.value == .sent)
    }

    @Test func aCommandForASessionThatIsNoLongerShownWhenItsWriteIsDueIsNotWritten() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        let before = rig.changes.count
        pipe.holdFlow()
        let task = Task { try await rig.client.send(.pause, to: package) }
        #expect(await waitFor { pipe.waitingWrites == 1 })
        // Another package becomes the shown one while the write waits: its NOW comes at the instant
        // of the last one applied and waits for its turn, which the test brings once the stream
        // has taken the frame (the command's own time is not moved on meanwhile).
        pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 1, package: "org.example.other")))
        #expect(await waitFor { pipe.isIdle })
        rig.timers.advance(by: 0.25)
        #expect(await waitFor { rig.changes.count > before })
        if case .session(let session?) = try await rig.outcome() {
            #expect(session.package == "org.example.other")
        } else {
            Issue.record("the other session is not the one shown")
        }
        pipe.releaseFlow()
        #expect(try await task.value == .noSuchSession)
        #expect(pipe.written.isEmpty, "a command for a package that was no longer shown was written")
    }

    @Test func aQueuedCommandForASessionThatStoppedBeingShownIsRefusedBeforeItWaitsForTheTransport() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        let before = rig.changes.count
        let other = DispatchSemaphore(value: 0)
        // The first command goes, and the tool has not taken it in when the next is due (the flow is
        // held). The writer is busy with the first until another session is the one shown, so the
        // second is still in the queue of writes then.
        pipe.onWrite { _ in
            pipe.holdFlow()
            other.wait()
        }
        let first = Task { try await rig.client.send(.pause, to: package) }
        #expect(await waitFor { pipe.written.count == 1 })
        let answer = Answered()
        Task { answer.set(try? await rig.client.send(.play, to: package)) }
        // The second command is admitted (its answer's timer is armed) and waits behind the first.
        #expect(await waitFor { rig.timers.pending == 2 })
        // Another session becomes the shown one: its NOW comes at the instant of the last one
        // applied and waits for its turn, which the test brings once the stream has taken the
        // frame (the commands' own time is not moved on meanwhile). Then the writer is let go.
        pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 1, package: "org.example.other")))
        #expect(await waitFor { pipe.isIdle })
        rig.timers.advance(by: 0.25)
        #expect(await waitFor { rig.changes.count > before })
        other.signal()
        #expect(await waitFor { answer.value != nil }, "the second command waited for the transport")
        #expect(answer.value == .noSuchSession)
        #expect(pipe.waitingWrites == 0, "the second command reached the wait for the tool's acknowledgement")
        #expect(pipe.written.count == 1 && !pipe.isClosed)
        pipe.releaseFlow()
        rig.client.reset()
        _ = try await first.value
    }

    @Test func anAnswerToACommandWhoseWriteHasNotBeenHandedOverIsNotAnAnswer() async throws {
        let rig = Rig()
        try await rig.goLive()
        let pipe = rig.pipe
        pipe.holdFlow()
        let task = Task { try await rig.client.send(.pause, to: package) }
        #expect(await waitFor { pipe.waitingWrites == 1 })
        // The tool answers an id that the host has allocated and has not written. The write is
        // let go once the stream has taken the answer (it is the stream's own thread that does).
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([1, 0, 0, 0, 0])))
        #expect(await waitFor { pipe.isIdle })
        pipe.releaseFlow()
        #expect(await waitFor { pipe.written.count == 1 })
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([1, 0, 0, 0, 2])))
        #expect(try await task.value == .notSupported, "the early answer ended the command")
    }

    @Test func theIdleLimitOfAFrameRunsFromItsLastBytesAndNotFromTheNextRead() async throws {
        let timers = CancelHookTimers()
        let pipe = ScriptedMediaPipe()
        let client = MediaBridgeClient(link: ScriptedMediaLink { _ in .stream(pipe) }, timers: timers)
        let changes = Tally()
        client.observe { changes.bump() }
        _ = try await client.read()
        pipe.feed(MediaBridgeGuestFrames.hello())
        pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 0, title: "First")))
        #expect(await waitFor { changes.count >= 1 })
        let sent = Task { try await client.send(.pause, to: package) }
        #expect(await waitFor { pipe.written.count == 1 })
        // One chunk: the tool's answer, and the first bytes of the next frame. The host is busy with
        // the answer for six seconds (of the guest's running time) before it reads again.
        let second = MediaBridgeGuestFrames.now(playing(serial: 1, title: "Late"))
        let inner = timers.inner
        timers.onNextCancel { inner.advance(by: 6) }
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([1, 0, 0, 0, 0])) + second.prefix(4))
        #expect(try await sent.value == .sent)
        pipe.feed(second.dropFirst(4))
        // The pipe is closed as the attempt unwinds, before the client has recorded how the stream
        // ended: the record is the event to wait for, not the close.
        #expect(await waitFor { client.lastViolationSeen != nil }, "the rest of a frame came 6 s after its first bytes, with 5 s allowed")
        #expect(client.lastViolationSeen == .stalled)
        #expect(pipe.isClosed)
        client.reset()
    }

    @Test func aSocketThatEndsInsideAFrameIsAViolationEvenAfterAHealthyRun() async throws {
        let rig = Rig()
        try await rig.goLive()
        rig.timers.advance(by: 11)
        // Part of the next frame, then the connection to the guest goes.
        rig.pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 1, title: "Cut")).prefix(10))
        try await Task.sleep(for: .milliseconds(50))
        rig.pipe.fail(AdbError.guestGone)
        #expect(await waitFor { rig.client.lastViolationSeen != nil })
        #expect(rig.client.lastViolationSeen == .stalled)
        // It shows no media, and the tool waits out the violation's backoff.
        #expect(try await rig.outcome() == .session(nil))
        #expect(rig.link.attempts == 1)
    }

    @Test func aStreamIsAsOldAsItWasWhenItEndedAndNotWhenItsTeardownWasDone() async throws {
        // It said HELLO, ran 9.5 s of the guest's time and ended; closing it took 1.5 s more. It did
        // not run the 10 s of a healthy stream.
        let timers = ManualMediaTimers()
        let pipe = ScriptedMediaPipe()
        let client = MediaBridgeClient(link: SlowTeardownLink(pipe: pipe, timers: timers, teardown: 1.5), timers: timers)
        _ = try await client.read()
        pipe.feed(MediaBridgeGuestFrames.hello())
        #expect(await waitFor { client.isLive })
        timers.advance(by: 9.5)
        pipe.endOutput()
        #expect(await waitFor { !client.isLive && timers.now() >= 11 })
        // A stream that did not run healthily is no media, and waits before it is started again.
        #expect(try await client.read().outcome == .session(nil), "a stream that ended at 9.5 s was counted as 11 s old")
        client.reset()
    }

    // MARK: The time of a message is the time it was received

    // A message is received by the pipe, which then answers it (an acknowledgement is sent for
    // every message) before it hands the bytes on. What the host did between taking the message and
    // handing it on is the host's own time, and the peer's frames, its HELLO and the end of its
    // stream are timed by when the peer's message came. `receivedAt` is the pipe's own stamp.

    @Test func aFramesIdleTimeRunsFromTheMessageThatCarriedItsBytesWhateverTheHostDidBeforeHandingThemOn() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        rig.pipe.feed(MediaBridgeGuestFrames.hello())
        #expect(await waitFor { rig.client.isLive })
        let second = MediaBridgeGuestFrames.now(playing(serial: 1, title: "Late"))
        let start = rig.timers.now()
        // The first bytes of a frame were received at `start`; the host held the message for 4 s
        // (an acknowledgement that went out slowly) before the pipe handed them on.
        rig.timers.advance(by: 4)
        rig.pipe.feed(Data(second.prefix(4)), receivedAt: start)
        #expect(await waitFor { rig.pipe.readCount >= 3 })
        // The rest was received 5.5 s after those bytes, with 5 s allowed.
        rig.timers.advance(by: 1.5)
        rig.pipe.feed(Data(second.dropFirst(4)), receivedAt: start + 5.5)
        #expect(await waitFor { rig.client.lastViolationSeen != nil })
        #expect(rig.client.lastViolationSeen == .stalled)
        rig.client.reset()
    }

    @Test func aHelloReceivedInTimeIsNotLateBecauseTheHostGotToItLater() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        let start = rig.timers.now()
        #expect(await waitFor { rig.pipe.readCount >= 1 })
        // HELLO was received at 19 s, with 20 allowed; its acknowledgement was done at 20.5.
        rig.timers.advance(by: 20.5)
        rig.pipe.feed(MediaBridgeGuestFrames.hello(), receivedAt: start + 19)
        #expect(await waitFor { rig.client.isLive || rig.client.lastViolationSeen != nil })
        #expect(rig.client.lastViolationSeen == nil, "a HELLO received at 19 s was judged late")
        #expect(rig.client.isLive)
        rig.client.reset()
    }

    @Test func aStreamIsAsOldAsItsHelloWasWhenItCameAndNotWhenTheHostGotToIt() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        let start = rig.timers.now()
        // HELLO was received at 0 and its acknowledgement was done at 1.5; the stream is closed at 10.5.
        rig.timers.advance(by: 1.5)
        rig.pipe.feed(MediaBridgeGuestFrames.hello(), receivedAt: start)
        #expect(await waitFor { rig.client.isLive })
        rig.timers.advance(by: 9)
        rig.pipe.endOutput(receivedAt: start + 10.5)
        #expect(await waitFor { !rig.client.isLive && rig.client.streamsStarted == 1 })
        // A healthy run that ended: no violation, and the tool is started again at once.
        #expect(try await rig.outcome() == .unreadable, "a stream that ran 10.5 s was counted as 9")
        rig.client.reset()
    }

    @Test func aStreamEndsWhenItsCloseCameAndNotWhenTheHostAnsweredIt() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        let start = rig.timers.now()
        rig.pipe.feed(MediaBridgeGuestFrames.hello(), receivedAt: start)
        #expect(await waitFor { rig.client.isLive })
        // The close was received at 9.5 s; the host's reply to it took 1.5 s.
        rig.timers.advance(by: 11)
        rig.pipe.endOutput(receivedAt: start + 9.5)
        #expect(await waitFor { !rig.client.isLive && rig.client.streamsStarted == 1 })
        #expect(try await rig.outcome() == .session(nil), "a stream that ended at 9.5 s was counted as 11 s old")
        rig.client.reset()
    }

    // MARK: A stream that ends before HELLO

    @Test func aStreamThatEndsAfterHelloWasDueAndBeforeAnyIsAViolation() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        let start = rig.timers.now()
        #expect(await waitFor { rig.pipe.readCount >= 1 })
        // A silent peer closes at 20.1 s, with 20 s allowed for HELLO, before any tick of a watchdog.
        rig.timers.advance(by: 20.1)
        rig.pipe.endOutput(receivedAt: start + 20.1)
        #expect(await waitFor { rig.client.lastViolationSeen != nil })
        #expect(rig.client.lastViolationSeen == .stalled)
        // The violation's wait, and not the second of a stream that merely ended.
        #expect(try await rig.outcome() == .session(nil))
        rig.client.reset()
    }

    @Test func aStreamThatEndsBeforeHelloWasDueIsNotOneWhenTheHostGotToItLater() async throws {
        let rig = Rig()
        _ = try await rig.client.read()
        let start = rig.timers.now()
        #expect(await waitFor { rig.pipe.readCount >= 1 })
        // The close was received at 19.9 s; the host's reply to it was done at 20.5.
        rig.timers.advance(by: 20.5)
        rig.pipe.endOutput(receivedAt: start + 19.9)
        // The stream's end has been taken when the wake of its restart is armed.
        #expect(await waitFor { rig.timers.pending == 1 })
        #expect(rig.client.streamsStarted == 1 && !rig.client.isLive)
        #expect(rig.client.lastViolationSeen == nil, "a close received at 19.9 s was judged late")
        rig.client.reset()
    }

    // MARK: An answer before a protocol error

    @Test func aValidResultBeforeAProtocolErrorOfTheSameChunkIsDeliveredAndTheStreamStillEnds() async throws {
        let rig = Rig()
        try await rig.goLive()
        let sent = Task { try await rig.client.send(.pause, to: package) }
        #expect(await waitFor { rig.pipe.written.count == 1 })
        // One adb message carried both shell packets: the tool's answer, and a second HELLO.
        rig.pipe.feed(MediaBridgeGuestFrames.result(id: 1, status: 0) + MediaBridgeGuestFrames.hello())
        #expect(try await sent.value == .sent, "the answer that came before the error was thrown away")
        #expect(await waitFor { rig.client.lastViolationSeen != nil })
        #expect(rig.client.lastViolationSeen == .helloRepeated)
        rig.client.reset()
    }

    @Test func aTransportThatEndsBetweenFramesAfterAHealthyRunIsStillAHealthyEnd() async throws {
        let rig = Rig()
        try await rig.goLive()
        rig.timers.advance(by: 11)
        rig.pipe.fail(AdbError.guestGone)
        // The stream's thread has ended it when the client is no longer live.
        #expect(await waitFor { !rig.client.isLive })
        #expect(rig.client.streamsStarted == 1)
        #expect(rig.client.lastViolationSeen == nil)
        // The host is told nothing (it keeps what it knew), and the tool is started again at once.
        #expect(try await rig.outcome() == .unreadable)
    }

    @Test func aNoticeOfANowThatPassedItsCheckBeforeAResetIsNotToldAfterIt() async throws {
        let timers = CancelHookTimers()
        let pipe = ScriptedMediaPipe()
        let client = MediaBridgeClient(link: ScriptedMediaLink { _ in .stream(pipe) }, timers: timers)
        let changes = Tally()
        let atReset = Tally()
        client.observe { changes.bump() }
        _ = try await client.read()
        pipe.feed(MediaBridgeGuestFrames.hello())
        pipe.feed(MediaBridgeGuestFrames.now(playing(serial: 0)))
        #expect(await waitFor { changes.count >= 1 })
        let sent = Task { try await client.send(.pause, to: package) }
        #expect(await waitFor { pipe.written.count == 1 })
        // The tool's answer and the next NOW come in one chunk. The answer's timer is cancelled
        // (with no lock held) after the NOW passed the stream's check and before it is told of.
        timers.inner.advance(by: 1)
        let before = changes.count
        timers.onNextCancel {
            client.reset()
            for _ in 0..<changes.count { atReset.bump() }
        }
        pipe.feed(MediaBridgeGuestFrames.frame(type: 0x04, payload: Data([1, 0, 0, 0, 0]))
            + MediaBridgeGuestFrames.now(playing(serial: 1, title: "Old")))
        #expect(try await sent.value == .sent)
        #expect(await waitFor { atReset.count > 0 || changes.count > before })
        try await Task.sleep(for: .milliseconds(200))
        #expect(changes.count == atReset.count, "the client told its observer of a stream that was reset")
        client.reset()
    }

    @Test func aWakeThatWasTakenForExecutionWhenItsResetCameDoesNotTellTheObserver() async throws {
        let timers = KeepWorkTimers()
        let pipe = ScriptedMediaPipe()
        let client = MediaBridgeClient(link: ScriptedMediaLink { _ in .stream(pipe) }, timers: timers)
        let changes = Tally()
        client.observe { changes.bump() }
        _ = try await client.read()
        pipe.feed(MediaBridgeGuestFrames.hello())
        pipe.endOutput()
        // The stream ended at once: a wake is armed for the restart.
        #expect(await waitFor { !timers.works.isEmpty && changes.count >= 1 })
        let wake = try #require(timers.works.last)
        let before = changes.count
        client.reset()
        // The wake had been taken for execution: its cancel came too late and it runs now.
        wake()
        try await Task.sleep(for: .milliseconds(100))
        #expect(changes.count == before, "a wake of the run that was reset told the observer")
    }

    @Test func aReadThatIsCancelledAfterItsEntryCheckStartsNoTool() async throws {
        let timers = KeepWorkTimers()
        let link = ScriptedMediaLink { _ in .stream(ScriptedMediaPipe()) }
        let client = MediaBridgeClient(link: link, timers: timers)
        // The read has passed the check where it is entered; the run ends while it takes the lock
        // (the cancellation comes in the first look at the clock the lock's holder makes).
        timers.onNextNow { withUnsafeCurrentTask { $0?.cancel() } }
        let read = Task { try await client.read() }
        _ = try? await read.value
        try await Task.sleep(for: .milliseconds(100))
        #expect(link.attempts == 0 && client.streamsStarted == 0, "a cancelled read started the tool")
    }
}

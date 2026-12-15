// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation
import Testing

@testable import AndariumCore

/// The clipboard stream against a guest on the other end of a real socket pair.
struct ClipboardStreamTests {
    /// Opens connections to a fake guest; `failing` makes the next attempts fail, `gate` holds an attempt.
    private final class Guest: GuestStreamOpener, @unchecked Sendable {
        private let lock = NSLock()
        private var peers: [Int32] = []
        private(set) var attempts = 0
        var failing = false
        var gate: DispatchSemaphore?
        var connections: Int { lock.withLock { peers.count } }
        var latest: Int32? { lock.withLock { peers.last.flatMap { $0 >= 0 ? $0 : nil } } }
        deinit { for peer in peers where peer >= 0 { close(peer) } }

        func dropLatest() {
            lock.withLock {
                guard let peer = peers.last, peer >= 0 else { return }
                peers[peers.count - 1] = -1
                close(peer)
            }
        }

        func openStream() throws -> Int32 {
            lock.withLock { attempts += 1 }
            gate?.wait()
            return try lock.withLock {
                if failing { throw POSIXError(.ECONNREFUSED) }
                var sockets: [Int32] = [-1, -1]
                guard socketpair(AF_UNIX, SOCK_STREAM, 0, &sockets) == 0 else { throw POSIXError(.EIO) }
                // The test writes to a peer that the stream may have closed: an error, not a signal.
                var one: Int32 = 1
                setsockopt(sockets[1], SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout.size(ofValue: one)))
                peers.append(sockets[1])
                return sockets[0]
            }
        }
    }

    private final class Events: @unchecked Sendable {
        private let lock = NSLock()
        private var seen: [ClipboardStream.Event] = []
        func add(_ event: ClipboardStream.Event) { lock.withLock { seen.append(event) } }
        var all: [ClipboardStream.Event] { lock.withLock { seen } }
        var opened: Int { count { if case .opened = $0 { true } else { false } } }
        var failed: Int { count { if case .attemptFailed = $0 { true } else { false } } }
        var lost: Int { count { if case .lost = $0 { true } else { false } } }
        var malformed: Int { count { if case .malformed = $0 { true } else { false } } }
        var frames: [ClipboardFrame] {
            lock.withLock { seen.compactMap { if case .frame(let frame) = $0 { frame } else { nil } } }
        }
        private func count(_ test: (ClipboardStream.Event) -> Bool) -> Int { lock.withLock { seen.filter(test).count } }
    }

    private func wait(_ seconds: Double = 3, until condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(seconds)
        while !condition(), Date() < deadline { usleep(2000) }
        return condition()
    }

    private func make(
        _ guest: Guest, frame: DispatchTimeInterval = .seconds(2), write: DispatchTimeInterval = .seconds(2)
    ) -> (ClipboardStream, Events) {
        let events = Events()
        return (ClipboardStream(opener: guest, frameDeadline: frame, writeDeadline: write) { events.add($0) }, events)
    }

    private func readAll(_ peer: Int32, count: Int, seconds: Double = 3) -> [UInt8] {
        var received: [UInt8] = []
        let until = Date().addingTimeInterval(seconds)
        while received.count < count, Date() < until {
            var descriptor = pollfd(fd: peer, events: Int16(POLLIN), revents: 0)
            guard poll(&descriptor, 1, 10) > 0 else { continue }
            var bytes = [UInt8](repeating: 0, count: count - received.count)
            let size = recv(peer, &bytes, bytes.count, MSG_DONTWAIT)
            guard size > 0 else { break }
            received.append(contentsOf: bytes.prefix(size))
        }
        return received
    }

    private func helloG() -> ClipboardFrame {
        .helloG(epoch: 7, session: 9, seq: 0, eligGen: 1, elig: .eligible, clip: .empty)
    }

    private func write(_ bytes: [UInt8], to peer: Int32) {
        var offset = 0
        while offset < bytes.count {
            let size = bytes[offset...].withUnsafeBytes { Darwin.send(peer, $0.baseAddress, $0.count, 0) }
            if size <= 0 { return }
            offset += size
        }
    }

    @Test func opensOnRequestAndDeliversFramesWholeAndInOrder() throws {
        let guest = Guest()
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        let clip = ClipboardFrame.clip(epoch: 7, session: 9, seq: 1, body: .init(plain: "text", html: "<b>text</b>"))
        write(try helloG().encoded() + clip.encoded(), to: peer)
        #expect(wait { events.frames.count == 2 })
        #expect(events.frames == [helloG(), clip])
    }

    @Test func aFrameThatArrivesInPiecesIsOneFrame() throws {
        let guest = Guest()
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        for byte in try helloG().encoded() {
            write([byte], to: peer)
            usleep(300)
        }
        #expect(wait { events.frames == [helloG()] })
        #expect(events.lost == 0)
    }

    @Test func writesEachFrameWhole() throws {
        let guest = Guest()
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        let hello = ClipboardFrame.helloH(epoch: 7, session: 9)
        let set = ClipboardFrame.set(epoch: 7, session: 9, id: 1, body: .init(plain: "paste"), basedOn: 3)
        stream.send(hello)
        stream.send(set)
        let expected = try hello.encoded() + set.encoded()
        #expect(readAll(peer, count: expected.count) == expected)
    }

    @Test func aFailedAttemptIsReportedOnceAndNotRepeated() {
        let guest = Guest()
        guest.failing = true
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.failed == 1 })
        usleep(200_000)
        #expect(guest.attempts == 1, "the stream never retries: the host's backoff asks again")
        #expect(events.failed == 1)
        // A later request is a new attempt.
        guest.failing = false
        stream.open()
        #expect(wait { events.opened == 1 })
        #expect(guest.attempts == 2)
    }

    @Test func anOpenRequestWhileConnectedIsIgnored() {
        let guest = Guest()
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        stream.open()
        usleep(100_000)
        #expect(guest.attempts == 1)
        #expect(events.opened == 1)
    }

    @Test func theGuestClosingIsALossOnceAndTheStreamCanOpenAgain() {
        let guest = Guest()
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        guest.dropLatest()
        #expect(wait { events.lost == 1 })
        usleep(100_000)
        #expect(events.lost == 1)
        stream.send(.helloH(epoch: 1, session: 1))
        stream.open()
        #expect(wait { events.opened == 2 })
        #expect(guest.connections == 2)
    }

    @Test func aFrameThatBreaksTheFormatEndsTheConnection() throws {
        let guest = Guest()
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        // A length that no frame has.
        write([0xFF, 0xFF, 0xFF, 0x7F, 1, 2, 3, 4], to: peer)
        #expect(wait { events.malformed == 1 })
        #expect(events.lost == 0)
        // The frames that arrived before it count; nothing after it is delivered.
        write(try helloG().encoded(), to: peer)
        usleep(100_000)
        #expect(events.frames.isEmpty)
    }

    @Test func aFrameThatStaysIncompleteEndsTheConnection() throws {
        let guest = Guest()
        let (stream, events) = make(guest, frame: .milliseconds(80))
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        let bytes = try helloG().encoded()
        write(Array(bytes.prefix(bytes.count / 2)), to: peer)
        #expect(wait { events.lost == 1 }, "D-frame")
        #expect(events.frames.isEmpty)
    }

    @Test func theDeadlineIsOneFramesNotARunOfFrames() throws {
        let guest = Guest()
        let (stream, events) = make(guest, frame: .milliseconds(450))
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        let clips = (1...3).map {
            ClipboardFrame.clip(epoch: 7, session: 9, seq: UInt64($0), body: .init(plain: "clip \($0)"))
        }
        let sent = [helloG()] + clips
        let encoded = try sent.map { try $0.encoded() }
        // Each read finishes one frame and starts the next, which is whole 200 ms later: no frame is slow, and
        // the run of them takes longer than the deadline.
        func head(_ index: Int) -> [UInt8] { Array(encoded[index].prefix(encoded[index].count / 2)) }
        func tail(_ index: Int) -> [UInt8] { Array(encoded[index].dropFirst(encoded[index].count / 2)) }
        var chunks = [encoded[0] + head(1)]
        for index in 1..<encoded.count - 1 { chunks.append(tail(index) + head(index + 1)) }
        chunks.append(tail(encoded.count - 1))
        for (index, chunk) in chunks.enumerated() {
            if index > 0 { usleep(200_000) }
            write(chunk, to: peer)
        }
        #expect(wait { events.frames == sent })
        #expect(events.lost == 0, "D-frame ran on from an earlier frame")
        // A frame that really stalls is still ended by its own deadline.
        let stalled = try ClipboardFrame.clip(epoch: 7, session: 9, seq: 4, body: .init(plain: "stalled")).encoded()
        write(Array(stalled.prefix(stalled.count / 2)), to: peer)
        #expect(wait { events.lost == 1 }, "D-frame")
    }

    @Test func aPausedGuestDoesNotRunTheFrameDeadline() throws {
        let guest = Guest()
        let (stream, events) = make(guest, frame: .milliseconds(150))
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        let bytes = try helloG().encoded()
        write(Array(bytes.prefix(bytes.count / 2)), to: peer)
        stream.setPaused(true)
        usleep(500_000)
        #expect(events.lost == 0, "D-frame ran while the guest was paused")
        write(Array(bytes.dropFirst(bytes.count / 2)), to: peer)
        #expect(wait { events.frames == [helloG()] })
        stream.setPaused(false)
        usleep(400_000)
        #expect(events.lost == 0)
        // A frame that is still partial when the guest runs again has its whole time from then on.
        let stalled = try ClipboardFrame.clip(epoch: 7, session: 9, seq: 4, body: .init(plain: "stalled")).encoded()
        stream.setPaused(true)
        write(Array(stalled.prefix(stalled.count / 2)), to: peer)
        usleep(300_000)
        #expect(events.lost == 0)
        stream.setPaused(false)
        #expect(wait { events.lost == 1 }, "D-frame")
    }

    @Test func aPausedGuestDoesNotRunTheWriteDeadline() throws {
        let guest = Guest()
        let (stream, events) = make(guest, write: .milliseconds(150))
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        _ = try #require(guest.latest)
        stream.setPaused(true)
        let big = ClipboardFrame.set(epoch: 7, session: 9, id: 1, body: .init(plain: String(repeating: "x", count: 100_000)))
        for _ in 0..<3 { stream.send(big) }
        usleep(500_000)
        #expect(events.lost == 0, "D-write ran while the guest was paused")
        stream.setPaused(false)
        #expect(wait { events.lost == 1 }, "D-write")
    }

    @Test func aWholeFrameIsNotAnIncompleteOne() throws {
        let guest = Guest()
        let (stream, events) = make(guest, frame: .milliseconds(60))
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        write(try helloG().encoded(), to: peer)
        #expect(wait { events.frames.count == 1 })
        usleep(200_000)
        #expect(events.lost == 0)
    }

    @Test func aGuestThatReadsNothingNeverHoldsTheCallerAndEndsTheConnection() throws {
        let guest = Guest()
        let (stream, events) = make(guest, write: .milliseconds(120))
        defer { stream.close() }
        stream.open()
        #expect(wait { events.opened == 1 })
        let body = ClipboardFrame.Body(plain: String(repeating: "x", count: 100_000))
        let big = ClipboardFrame.set(epoch: 7, session: 9, id: 1, body: body)
        let started = Date()
        for _ in 0..<12 { stream.send(big) }
        #expect(Date().timeIntervalSince(started) < 1, "a send waited for a guest that reads nothing")
        #expect(wait { events.lost == 1 }, "D-write")
    }

    @Test func closeIsImmediateAndSilent() throws {
        let guest = Guest()
        let (stream, events) = make(guest)
        stream.open()
        #expect(wait { events.opened == 1 })
        let peer = try #require(guest.latest)
        stream.close()
        write(try helloG().encoded(), to: peer)
        usleep(100_000)
        #expect(events.frames.isEmpty)
        #expect(events.lost == 0)
        // The descriptor was closed: the guest sees the end of its stream.
        var byte: UInt8 = 0
        #expect(wait { recv(peer, &byte, 1, MSG_DONTWAIT) == 0 })
        stream.send(.helloH(epoch: 1, session: 1))
        usleep(50_000)
    }

    @Test func aConnectionThatCompletesAfterCloseIsClosedOnArrival() throws {
        let guest = Guest()
        let gate = DispatchSemaphore(value: 0)
        guest.gate = gate
        let (stream, events) = make(guest)
        stream.open()
        #expect(wait { guest.attempts == 1 })
        stream.close()
        gate.signal()
        #expect(wait { guest.connections == 1 })
        let peer = try #require(guest.latest)
        var byte: UInt8 = 0
        #expect(wait { recv(peer, &byte, 1, MSG_DONTWAIT) == 0 }, "the late descriptor was not closed")
        #expect(events.all.isEmpty)
    }
}

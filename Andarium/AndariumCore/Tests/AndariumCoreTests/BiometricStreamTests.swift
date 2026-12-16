// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation
import Testing

@testable import AndariumCore

/// The fingerprint stream against a sensor on the other end of a real socket pair.
struct BiometricStreamTests {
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
                var one: Int32 = 1
                setsockopt(sockets[1], SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout.size(ofValue: one)))
                peers.append(sockets[1])
                return sockets[0]
            }
        }
    }

    private final class Events: @unchecked Sendable {
        private let lock = NSLock()
        private var seen: [BiometricStream.Event] = []
        func add(_ event: BiometricStream.Event) { lock.withLock { seen.append(event) } }
        var all: [BiometricStream.Event] { lock.withLock { seen } }
        var opened: Int { count { if case .opened = $0 { true } else { false } } }
        var failed: Int { count { if case .attemptFailed = $0 { true } else { false } } }
        var lost: Int { count { if case .lost = $0 { true } else { false } } }
        var malformed: [BiometricProtocol.Failure] {
            lock.withLock { seen.compactMap { if case .malformed(let failure) = $0 { failure } else { nil } } }
        }
        var frames: [BiometricFrame] {
            lock.withLock { seen.compactMap { if case .frame(let frame) = $0 { frame } else { nil } } }
        }
        private func count(_ test: (BiometricStream.Event) -> Bool) -> Int { lock.withLock { seen.filter(test).count } }
    }

    private func wait(_ seconds: Double = 3, until condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(seconds)
        while !condition(), Date() < deadline { usleep(2000) }
        return condition()
    }

    private func make(
        _ guest: Guest, frame: DispatchTimeInterval = .seconds(2), write: DispatchTimeInterval = .seconds(2)
    ) -> (BiometricStream, Events) {
        let events = Events()
        return (BiometricStream(opener: guest, frameDeadline: frame, writeDeadline: write) { events.add($0) }, events)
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

    private func write(_ bytes: [UInt8], to peer: Int32) {
        var offset = 0
        while offset < bytes.count {
            let size = bytes[offset...].withUnsafeBytes { Darwin.send(peer, $0.baseAddress, $0.count, 0) }
            if size <= 0 { return }
            offset += size
        }
    }

    private let hello = BiometricFrame(kind: .hello, nonce: BiometricFixture.nonce, number: 0)

    private func opened(
        _ guest: Guest, frame: DispatchTimeInterval = .seconds(2), write: DispatchTimeInterval = .seconds(2)
    )
        throws -> (BiometricStream, Events, Int32)
    {
        let (stream, events) = make(guest, frame: frame, write: write)
        stream.open()
        guard wait(until: { events.opened == 1 }), let peer = guest.latest else { throw NotOpened() }
        return (stream, events, peer)
    }

    private struct NotOpened: Error {}

    @Test func deliversTheSensorsFramesWholeAndInOrder() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest)
        defer { stream.close() }
        let enrol = try BiometricFixture.bytes("guest-enrol")
        let cancel = try BiometricFixture.bytes("guest-cancel")
        write(try BiometricFixture.bytes("guest-hello") + enrol + cancel, to: peer)
        #expect(wait { events.frames.count == 3 })
        #expect(events.frames.map(\.kind) == [.hello, .enrol, .cancel])
        #expect(events.lost == 0)
    }

    @Test func aFrameThatArrivesInPiecesIsOneFrame() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest)
        defer { stream.close() }
        for byte in try BiometricFixture.bytes("guest-auth") {
            write([byte], to: peer)
            usleep(200)
        }
        #expect(wait { events.frames.count == 1 })
        #expect(events.frames.first?.kind == .auth)
        #expect(events.lost == 0)
    }

    @Test func writesEachFrameWhole() throws {
        let guest = Guest()
        let (stream, _, peer) = try opened(guest)
        defer { stream.close() }
        let ready = BiometricFrame.ready(nonce: BiometricFixture.nonce)
        let result = BiometricFrame.result(
            nonce: BiometricFixture.nonce, number: 1, outcome: .match, tag: BiometricFixture.tag)
        stream.send(ready)
        stream.send(result)
        let expected = try #require(ready.encoded()) + (try #require(result.encoded()))
        #expect(readAll(peer, count: expected.count) == expected)
    }

    @Test func aFrameThatCannotBeEncodedIsDroppedAndTheStreamGoesOn() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest)
        defer { stream.close() }
        stream.send(
            BiometricFrame(
                kind: .result, nonce: BiometricFixture.nonce, number: 1, payload: [UInt8](repeating: 1, count: 200)))
        let ready = BiometricFrame.ready(nonce: BiometricFixture.nonce)
        stream.send(ready)
        let expected = try #require(ready.encoded())
        #expect(readAll(peer, count: expected.count) == expected)
        #expect(events.lost == 0)
    }

    @Test func aSendBeforeAnythingIsOpenGoesNowhere() {
        let guest = Guest()
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.send(.ready(nonce: BiometricFixture.nonce))
        usleep(50_000)
        #expect(guest.attempts == 0)
        #expect(events.all.isEmpty)
    }

    @Test func aFailedAttemptIsReportedOnceAndNotRepeated() {
        let guest = Guest()
        guest.failing = true
        let (stream, events) = make(guest)
        defer { stream.close() }
        stream.open()
        #expect(wait { events.failed == 1 })
        usleep(200_000)
        #expect(guest.attempts == 1, "the stream never retries: the host machine's backoff asks again")
        guest.failing = false
        stream.open()
        #expect(wait { events.opened == 1 })
        #expect(guest.attempts == 2)
    }

    @Test func anOpenRequestWhileConnectedIsIgnored() throws {
        let guest = Guest()
        let (stream, events, _) = try opened(guest)
        defer { stream.close() }
        stream.open()
        usleep(100_000)
        #expect(guest.attempts == 1)
        #expect(events.opened == 1)
    }

    @Test func theSensorClosingIsALossOnceAndTheStreamCanOpenAgain() throws {
        let guest = Guest()
        let (stream, events, _) = try opened(guest)
        defer { stream.close() }
        guest.dropLatest()
        #expect(wait { events.lost == 1 })
        usleep(100_000)
        #expect(events.lost == 1)
        stream.open()
        #expect(wait { events.opened == 2 })
    }

    @Test func everyFrameTheWireDoesNotAllowEndsTheConnectionOnceAndNothingAfterItIsDelivered() throws {
        let rejected = try BiometricFixture.read().filter { $0.name.hasPrefix("reject-guest-") }
        for line in rejected {
            let guest = Guest()
            let (stream, events, peer) = try opened(guest)
            write(line.bytes, to: peer)
            #expect(wait { events.malformed.count == 1 }, "\(line.name)")
            write(try BiometricFixture.bytes("guest-hello"), to: peer)
            usleep(20_000)
            #expect(events.frames.isEmpty, "\(line.name)")
            #expect(events.malformed.count == 1, "\(line.name)")
            stream.close()
        }
    }

    @Test func theFramesBeforeABrokenOneCount() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest)
        defer { stream.close() }
        write(
            try BiometricFixture.bytes("guest-hello") + (try BiometricFixture.bytes("reject-guest-version-0")), to: peer
        )
        #expect(wait { events.malformed == [.version] })
        #expect(events.frames.map(\.kind) == [.hello])
    }

    @Test func aFrameThatStaysIncompleteEndsTheConnection() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest, frame: .milliseconds(80))
        defer { stream.close() }
        let bytes = try BiometricFixture.bytes("guest-auth")
        write(Array(bytes.prefix(bytes.count / 2)), to: peer)
        #expect(wait { events.lost == 1 })
        #expect(events.frames.isEmpty)
    }

    @Test func aWholeFrameIsNotAnIncompleteOne() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest, frame: .milliseconds(60))
        defer { stream.close() }
        write(try BiometricFixture.bytes("guest-hello"), to: peer)
        #expect(wait { events.frames.count == 1 })
        usleep(200_000)
        #expect(events.lost == 0, "idle silence is allowed")
    }

    @Test func aPausedGuestDoesNotRunTheDeadlinesAndStartsThemWholeWhenItRuns() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest, frame: .milliseconds(150))
        defer { stream.close() }
        let bytes = try BiometricFixture.bytes("guest-hello")
        write(Array(bytes.prefix(bytes.count / 2)), to: peer)
        stream.setPaused(true)
        usleep(500_000)
        #expect(events.lost == 0)
        write(Array(bytes.dropFirst(bytes.count / 2)), to: peer)
        #expect(wait { events.frames.count == 1 })
        stream.setPaused(false)
        let cancel = try BiometricFixture.bytes("guest-cancel")
        stream.setPaused(true)
        write(Array(cancel.prefix(10)), to: peer)
        usleep(300_000)
        #expect(events.lost == 0)
        stream.setPaused(false)
        #expect(wait { events.lost == 1 })
    }

    @Test func aSensorThatReadsNothingNeverHoldsTheCallerAndEndsTheConnection() throws {
        let guest = Guest()
        let (stream, events, _) = try opened(guest, write: .milliseconds(120))
        defer { stream.close() }
        let big = BiometricFrame.result(
            nonce: BiometricFixture.nonce, number: 1, outcome: .match, tag: BiometricFixture.tag)
        let started = Date()
        for _ in 0..<20_000 { stream.send(big) }
        #expect(Date().timeIntervalSince(started) < 2, "a send waited for a sensor that reads nothing")
        #expect(wait { events.lost == 1 })
    }

    @Test func closeIsImmediateAndSilent() throws {
        let guest = Guest()
        let (stream, events, peer) = try opened(guest)
        stream.close()
        write(try BiometricFixture.bytes("guest-hello"), to: peer)
        usleep(100_000)
        #expect(events.frames.isEmpty)
        #expect(events.lost == 0)
        var byte: UInt8 = 0
        #expect(wait { recv(peer, &byte, 1, MSG_DONTWAIT) == 0 }, "the descriptor was closed")
        stream.send(.ready(nonce: BiometricFixture.nonce))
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

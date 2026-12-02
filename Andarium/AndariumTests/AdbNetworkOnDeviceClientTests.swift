// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Darwin
import Foundation
import Testing

/// ADB over network serves a client on the device itself, as the application
/// runs it: the production `AdbNetworkBridge` in the hosted application's
/// process, a fake guest at the far end of every stream, and a client that
/// connects through the loopback address and through the device's own LAN
/// address, as another application's adb does. The bridge never learns what
/// the bytes are, so an echo stands for adbd.
@Suite(.serialized)
struct AdbNetworkOnDeviceClientTests {
    /// A guest whose every stream echoes what it reads until the client ends.
    private final class EchoGuest: GuestStreamOpener, @unchecked Sendable {
        private let lock = NSLock()
        private var count = 0
        var streamsOpened: Int { lock.withLock { count } }

        func openStream() throws -> Int32 {
            var pair: [Int32] = [0, 0]
            guard socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { throw AdbError.io(errno) }
            lock.withLock { count += 1 }
            let guestEnd = pair[1]
            let thread = Thread {
                var buffer = [UInt8](repeating: 0, count: 4096)
                var entry = pollfd(fd: guestEnd, events: Int16(POLLIN), revents: 0)
                // Waits for the stream to be readable before every read, and
                // not for ever: on Darwin the bridge's half close can leave a
                // blocked read unwoken.
                while poll(&entry, 1, 30_000) > 0 {
                    let got = Darwin.read(guestEnd, &buffer, buffer.count)
                    if got <= 0 { break }
                    if Darwin.write(guestEnd, buffer, got) != got { break }
                }
                Darwin.close(guestEnd)
            }
            thread.name = "echo-guest"
            thread.start()
            return pair[0]
        }
    }

    /// Connects to `address` (host order) on `port`, with a bounded wait on
    /// every read and write.
    private func connect(to address: UInt32, port: UInt16) throws -> Int32 {
        let descriptor = socket(AF_INET, SOCK_STREAM, 0)
        try #require(descriptor >= 0)
        var timeout = timeval(tv_sec: 20, tv_usec: 0)
        _ = setsockopt(descriptor, SOL_SOCKET, SO_RCVTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        _ = setsockopt(descriptor, SOL_SOCKET, SO_SNDTIMEO, &timeout, socklen_t(MemoryLayout<timeval>.size))
        var peer = sockaddr_in()
        peer.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        peer.sin_family = sa_family_t(AF_INET)
        peer.sin_port = port.bigEndian
        peer.sin_addr = in_addr(s_addr: address.bigEndian)
        let connected = withUnsafePointer(to: &peer) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.connect(descriptor, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard connected == 0 else {
            let code = errno
            Darwin.close(descriptor)
            throw AdbError.io(code)
        }
        return descriptor
    }

    private func roundTrip(_ descriptor: Int32, _ text: String) -> String {
        let bytes = Array(text.utf8)
        guard Darwin.write(descriptor, bytes, bytes.count) == bytes.count else { return "" }
        var reply = [UInt8](repeating: 0, count: bytes.count)
        var got = 0
        while got < reply.count {
            let more = reply.withUnsafeMutableBytes { Darwin.read(descriptor, $0.baseAddress! + got, $0.count - got) }
            if more <= 0 { break }
            got += more
        }
        return String(decoding: reply[0..<got], as: UTF8.self)
    }

    /// Whether the other end has ended the stream: a read of nothing, or a
    /// reset. A read that timed out is not an end.
    private func sawEnd(_ descriptor: Int32) -> Bool {
        var byte: UInt8 = 0
        let got = Darwin.read(descriptor, &byte, 1)
        return got == 0 || (got < 0 && (errno == ECONNRESET || errno == EPIPE))
    }

    private func waitUntil(_ seconds: Double = 10, _ condition: () -> Bool) -> Bool {
        let deadline = Date().addingTimeInterval(seconds)
        while Date() < deadline {
            if condition() { return true }
            usleep(5_000)
        }
        return condition()
    }

    @Test func aClientOnTheLoopbackCompletesTheRelayToTheGuest() throws {
        let guest = EchoGuest()
        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        let port = try bridge.start()
        defer { bridge.stop() }
        let client = try connect(to: 0x7F00_0001, port: port)
        #expect(roundTrip(client, "host::features") == "host::features")
        #expect(guest.streamsOpened == 1)
        #expect(bridge.peerCount == 1)
        Darwin.close(client)
        #expect(waitUntil { bridge.peerCount == 0 })
    }

    @Test(.enabled(if: LanAddress.current() != nil, "the device has no local network address"))
    func aClientOnTheDevicesOwnLanAddressCompletesTheRelayToo() throws {
        let text = try #require(LanAddress.current())
        let parts = text.split(separator: ".").compactMap { UInt32($0) }
        guard parts.count == 4 else { return }
        let address = parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3]
        let guest = EchoGuest()
        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        let port = try bridge.start()
        defer { bridge.stop() }
        let client = try connect(to: address, port: port)
        defer { Darwin.close(client) }
        #expect(roundTrip(client, "host::features") == "host::features")
        #expect(guest.streamsOpened == 1)
    }

    @Test func theLimitAndTheStopHoldForClientsOnTheDevice() throws {
        let guest = EchoGuest()
        let bridge = AdbNetworkBridge(port: 0, opener: guest)
        let port = try bridge.start()
        // Whatever a later step throws, the descriptors acquired so far are
        // closed and the bridge is stopped.
        var held: [Int32] = []
        defer {
            for descriptor in held { Darwin.close(descriptor) }
            bridge.stop()
        }
        for index in 0..<AdbNetworkBridge.defaultMaxPeers {
            let client = try connect(to: 0x7F00_0001, port: port)
            held.append(client)
            #expect(roundTrip(client, "c\(index)") == "c\(index)")
        }
        #expect(bridge.peerCount == AdbNetworkBridge.defaultMaxPeers)
        // One more is closed at once and gets no stream to the guest: it sees
        // the end of the stream or a reset, not a wait that ran out.
        let extra = try connect(to: 0x7F00_0001, port: port)
        held.append(extra)
        #expect(sawEnd(extra), "the extra client was not closed")
        #expect(guest.streamsOpened == AdbNetworkBridge.defaultMaxPeers)
        // Stopping ends every connection and frees the port for the next toggle.
        bridge.stop()
        #expect(bridge.waitUntilIdle(timeout: .seconds(10)))
        #expect(bridge.peerCount == 0 && !bridge.isRunning)
        #expect(throws: AdbError.io(ECONNREFUSED)) { _ = try connect(to: 0x7F00_0001, port: port) }
    }
}

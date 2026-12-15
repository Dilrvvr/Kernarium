// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing

@testable import AndariumCore

/// The interactive shell stream and the client over a scripted adbd: the tool
/// is a service that talks shell protocol v2 on a stream that stays open.
@Suite
struct MediaBridgeAdbTests {
    private static let service = "shell,v2,raw:kernarium_media serve 1"

    private func stdout(_ data: Data) -> Data { ShellPacket(id: ShellPacket.stdout, data: data).encoded() }

    private func connect(_ adbd: FakeAdbd) throws -> AdbConnection {
        let connection = AdbConnection(transport: adbd.client)
        try connection.handshake(signer: nil)
        return connection
    }

    /// What the tool does with a command: reads its input, as shell packets,
    /// and gives each complete frame to `handle`.
    private static func read(_ stream: FakeStream, into frames: @escaping (Data) throws -> Void) throws {
        var decoder = ShellV2Decoder()
        var held = Data()
        while let chunk = try stream.receive() {
            for packet in try decoder.feed(chunk) where packet.id == ShellPacket.stdin {
                held.append(packet.data)
                while held.count >= 8 {
                    let length = Int(held.littleEndian32(at: 4))
                    guard held.count >= 8 + length else { break }
                    try frames(Data(held.prefix(8 + length)))
                    held = Data(held.dropFirst(8 + length))
                }
            }
        }
    }

    @Test func itReadsTheStandardOutputAndWritesTheStandardInputAndSeesTheExit() throws {
        let received = FrameBox()
        let adbd = FakeAdbd(services: [Self.service: { stream in
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            try Self.read(stream) { frame in
                received.add(frame)
                try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.result(id: 1, status: 0)).encoded())
                try stream.send(ShellPacket(id: ShellPacket.stderr, data: Data("kernarium_media: bye\n".utf8)).encoded())
                try stream.send(ShellPacket(id: ShellPacket.exit, data: Data([0])).encoded())
                try stream.close()
            }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        #expect(try shell.readStdout() == MediaBridgeGuestFrames.hello())
        let command = try #require(MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 1, op: 2, package: "org.example.player")))
        try shell.writeStdin(command, wait: .seconds(5))
        #expect(try shell.readStdout() == MediaBridgeGuestFrames.result(id: 1, status: 0))
        #expect(try shell.readStdout() == nil)
        #expect(shell.exitStatus == 0)
        #expect(received.frames == [command])
        // The service was asked for exactly what the host runs.
        #expect(adbd.servicesOpened == [Self.service])
    }

    @Test func aWriteWaitsForTheOneBeforeItAndGivesUpAfterItsTime() throws {
        let adbd = FakeAdbd(services: [Self.service: { stream in _ = try stream.receive(); _ = try stream.receive() }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        try shell.writeStdin(Data([1]), wait: .seconds(2))
        // Nobody reads, so the first write's OKAY is not taken in: the second waits.
        let started = Date()
        #expect(throws: AdbError.timedOut) { try shell.writeStdin(Data([2]), wait: .milliseconds(300)) }
        #expect(Date().timeIntervalSince(started) < 5)
        shell.abort()
    }

    @Test func aWriteIsSplitAtTheSizeTheConnectionNegotiated() async throws {
        // adbd takes 128 bytes a message; a valid package name of 140 bytes makes a command of 163 bytes,
        // and the shell packet around it 168.
        let chunks = FrameBox()
        let adbd = FakeAdbd(maxData: 128, services: [Self.service: { stream in
            while let chunk = try stream.receive() { chunks.add(chunk) }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        let package = String(repeating: "a", count: 70) + "." + String(repeating: "b", count: 69)
        let command = try #require(MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 1, op: 2, package: package)))
        #expect(command.count == 163)
        // The reader thread takes the acknowledgements, as the client's stream does.
        let reader = Thread { while (try? shell.readStdout()) != nil {} }
        reader.start()
        try shell.writeStdin(command, wait: .seconds(5))
        #expect(await waitUntil { chunks.frames.reduce(0) { $0 + $1.count } >= 168 })
        shell.abort()
        let sizes = chunks.frames.map(\.count)
        #expect(sizes.allSatisfy { $0 <= 128 }, "\(sizes)")
        // The pieces are the one shell packet, and its data is the command.
        var decoder = ShellV2Decoder()
        let packets = try chunks.frames.flatMap { try decoder.feed($0) }
        #expect(packets.count == 1 && packets.first?.id == ShellPacket.stdin && packets.first?.data == command)
    }

    /// Runs `body` on a thread of its own and says whether it was over within `seconds`; what it
    /// threw, if it threw, comes back too. A body that is stuck in a blocking call fails the test
    /// without holding the run. The bound is the test's, far above the deadline under test: the
    /// deadline's timer is a dispatch timer, which a host busy with the whole suite serves late.
    private func finishes(within seconds: Double, _ body: @escaping @Sendable () throws -> Void) -> (Bool, Error?) {
        final class Outcome: @unchecked Sendable {
            let lock = NSLock()
            var error: Error?
        }
        let outcome = Outcome()
        let done = DispatchSemaphore(value: 0)
        let thread = Thread {
            do { try body() } catch { outcome.lock.withLock { outcome.error = error } }
            done.signal()
        }
        thread.start()
        let finished = done.wait(timeout: .now() + seconds) == .success
        return (finished, outcome.lock.withLock { outcome.error })
    }

    @Test func aSendThatTheSocketDoesNotTakeEndsTheStreamWithinItsTime() throws {
        let adbd = FakeAdbd(services: [Self.service: { stream in _ = try stream.receive() }])
        let transport = BackpressuredTransport(adbd.client)
        defer { transport.shutdown(); adbd.shutdown() }
        let connection = AdbConnection(transport: transport)
        try connection.handshake(signer: nil)
        let shell = try AdbInteractiveShell(
            connection: connection, command: MediaBridgeProtocol.startCommand(), sendWait: .milliseconds(300))
        transport.stopTakingWrites()
        let (finished, error) = finishes(within: 20) { try shell.writeStdin(Data([1, 2, 3]), wait: .seconds(5)) }
        #expect(finished, "the write waited for the socket")
        #expect(error as? AdbError == .timedOut, "\(String(describing: error))")
        // The connection is down: no later write blocks behind the lock.
        let (later, laterError) = finishes(within: 20) { try shell.writeStdin(Data([4]), wait: .milliseconds(200)) }
        #expect(later && laterError != nil)
    }

    /// Holds the global dispatch queue of the quality of service the old deadline used, for
    /// `seconds`: more blocked work items than the pool has threads, and no more than that, so
    /// that another suite of the process is held up for the shortest time that shows the difference.
    private func holdDispatchPool(for seconds: Double) {
        let started = DispatchSemaphore(value: 0)
        // The pool has about a hundred threads: a few more blocked items than that.
        for _ in 0..<110 {
            DispatchQueue.global(qos: .utility).async {
                started.signal()
                Thread.sleep(forTimeInterval: seconds)
            }
        }
        // The pool is full (about a hundred are running) before the test goes on.
        for _ in 0..<100 { _ = started.wait(timeout: .now() + 2) }
    }

    @Test func theDeadlineOfASendDoesNotWaitForADispatchPoolThatIsBlocked() throws {
        let adbd = FakeAdbd(services: [Self.service: { stream in _ = try stream.receive() }])
        let transport = BackpressuredTransport(adbd.client)
        defer { transport.shutdown(); adbd.shutdown() }
        let connection = AdbConnection(transport: transport)
        try connection.handshake(signer: nil)
        let shell = try AdbInteractiveShell(
            connection: connection, command: MediaBridgeProtocol.startCommand(), sendWait: .milliseconds(100))
        transport.stopTakingWrites()
        holdDispatchPool(for: 1.0)
        let (finished, error) = finishes(within: 0.45) { try shell.writeStdin(Data([1, 2, 3]), wait: .seconds(5)) }
        #expect(finished, "the deadline of a send waited for the dispatch pool")
        #expect(error as? AdbError == .timedOut, "\(String(describing: error))")
    }

    @Test func theAcknowledgementOfTheReaderIsBoundedToo() throws {
        let go = DispatchSemaphore(value: 0)
        let adbd = FakeAdbd(services: [Self.service: { stream in
            _ = go.wait(timeout: .now() + 10)
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data([1])).encoded())
            _ = try stream.receive()
        }])
        let transport = BackpressuredTransport(adbd.client)
        defer { transport.shutdown(); adbd.shutdown() }
        let connection = AdbConnection(transport: transport)
        try connection.handshake(signer: nil)
        let shell = try AdbInteractiveShell(
            connection: connection, command: MediaBridgeProtocol.startCommand(), sendWait: .milliseconds(300))
        transport.stopTakingWrites()
        go.signal()
        // The tool writes; the reader's OKAY for it cannot be sent, and the read ends at the deadline.
        let (finished, error) = finishes(within: 20) { _ = try shell.readStdout() }
        #expect(finished, "the reader waited for the socket")
        #expect(error != nil)
    }

    @Test func aWriteFromAnotherThreadGoesWhileTheReaderBlocks() async throws {
        let received = FrameBox()
        let adbd = FakeAdbd(services: [Self.service: { stream in
            try Self.read(stream) { frame in
                received.add(frame)
                try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.result(id: UInt32(received.frames.count), status: 0)).encoded())
            }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        let reader = Thread {
            // The reader thread's own loop: it blocks until the tool writes.
            while let chunk = try? shell.readStdout() { received.output(chunk) }
        }
        reader.start()
        for index in 0..<5 {
            let frame = try #require(MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: UInt32(index), op: 1, package: "a.b")))
            try shell.writeStdin(frame, wait: .seconds(5))
        }
        #expect(await waitUntil { received.frames.count == 5 && received.outputs.count == 5 })
        shell.abort()
    }

    @Test func standardErrorIsCountedAndTheStreamEndsWhenItIsTooMuch() throws {
        let adbd = FakeAdbd(services: [Self.service: { stream in
            for _ in 0..<80 {
                try stream.send(ShellPacket(id: ShellPacket.stderr, data: Data(repeating: 0x41, count: 1024)).encoded())
            }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        #expect(throws: AdbShellLimit.standardError) { _ = try shell.readStdout() }
    }

    /// Traffic that carries no media, which adbd has no reason to send: each kind in a burst far over
    /// what the shell takes at once, with the shell's own clock held still so that nothing refills.
    @Test func trafficThatCarriesNoMediaIsChargedToABudget() throws {
        let kinds: [(String, @Sendable (FakeStream) throws -> Void)] = [
            ("empty standard output", { try $0.send(ShellPacket(id: ShellPacket.stdout, data: Data()).encoded()) }),
            ("unknown packet ids", { try $0.send(ShellPacket(id: 77, data: Data([1])).encoded()) }),
            ("empty standard error", { try $0.send(ShellPacket(id: ShellPacket.stderr, data: Data()).encoded()) }),
            ("empty writes", { try $0.send(Data()) }),
            ("acknowledgements nobody awaits", { try $0.raw(AdbWire.okay) }),
            ("messages of another stream", { try $0.raw(AdbWire.write, arg1: 99, payload: Data([1])) }),
            ("unknown commands", { try $0.raw(0x1234_5678) }),
        ]
        for (name, junk) in kinds {
            let adbd = FakeAdbd(services: [Self.service: { stream in
                for _ in 0..<400 { try junk(stream) }
                try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data([9])).encoded())
            }])
            defer { adbd.shutdown() }
            let shell = try AdbInteractiveShell(
                connection: connect(adbd), command: MediaBridgeProtocol.startCommand(), clock: { 0 })
            let (finished, error) = finishes(within: 20) { _ = try shell.readStdout() }
            #expect(finished, "\(name): the reader took 400 messages and went on")
            #expect(error as? AdbShellLimit == .transport, "\(name): \(String(describing: error))")
        }
    }

    @Test func aSlowTrickleOfTrafficWithoutMediaEndsToo() throws {
        // The budget refills, so a peer that stays under its rate is not ended by it; but 2048 messages
        // that carry no media, with none in between, are as many as the host takes for nothing.
        let adbd = FakeAdbd(services: [Self.service: { stream in
            for _ in 0..<2600 { try stream.send(ShellPacket(id: 77, data: Data([1])).encoded()) }
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data([9])).encoded())
        }])
        defer { adbd.shutdown() }
        let ticks = Ticks()
        let shell = try AdbInteractiveShell(
            connection: connect(adbd), command: MediaBridgeProtocol.startCommand(), clock: { ticks.next() })
        let (finished, error) = finishes(within: 10) { _ = try shell.readStdout() }
        #expect(finished && error as? AdbShellLimit == .transport, "\(String(describing: error))")
    }

    @Test func theBudgetRefillsWithTimeAndMediaIsNotCharged() throws {
        let adbd = FakeAdbd(services: [Self.service: { stream in
            // 600 packets that carry media: never charged.
            for _ in 0..<600 { try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data([1])).encoded()) }
            // 60 of other kinds, which is half the burst.
            for _ in 0..<60 { try stream.send(ShellPacket(id: 77, data: Data([1])).encoded()) }
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data([2])).encoded())
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(
            connection: connect(adbd), command: MediaBridgeProtocol.startCommand(), clock: { 0 })
        var count = 0
        while let chunk = try shell.readStdout(), chunk != Data([2]) { count += 1 }
        #expect(count == 600)
    }

    @Test func aPacketOfAnyOtherKindIsIgnored() throws {
        let adbd = FakeAdbd(services: [Self.service: { stream in
            try stream.send(ShellPacket(id: 77, data: Data([1, 2, 3])).encoded())
            try stream.send(ShellPacket(id: ShellPacket.closeStdin, data: Data()).encoded())
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data()).encoded())
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: Data([9])).encoded())
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        #expect(try shell.readStdout() == Data([9]))
        #expect(try shell.readStdout() == nil)
    }

    // MARK: The client over adb

    @Test func theClientReadsTheSessionAndSendsCommandsOverAdb() async throws {
        let received = FrameBox()
        let adbd = FakeAdbd(services: [Self.service: { stream in
            var wire = MediaBridgeGuestFrames.hello()
            wire.append(MediaBridgeGuestFrames.artwork(id: 4, width: 2, height: 2))
            var now = MediaBridgeNowWire()
            now.artworkID = 4
            wire.append(now.frame())
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: wire).encoded())
            try Self.read(stream) { frame in
                received.add(frame)
                let id = frame.subdata(in: 8..<12)
                try stream.send(ShellPacket(
                    id: ShellPacket.stdout,
                    data: MediaBridgeGuestFrames.frame(type: 0x04, payload: id + Data([0]))).encoded())
            }
        }], limit: nil)
        defer { adbd.shutdown() }
        let clock = GuestRunClock()
        let connector = ScriptedConnector(transport: { adbd.client })
        let client = MediaBridgeClient(
            link: AdbMediaBridgeLink(connector: connector, signer: nil, clock: clock),
            timers: SystemMediaBridgeTimers(clock: clock))
        defer { client.reset() }
        var session: MediaSession?
        for _ in 0..<2000 where session == nil {
            if case .session(let found) = try await client.read().outcome { session = found }
            try await Task.sleep(for: .milliseconds(5))
        }
        let shown = try #require(session)
        #expect(shown.package == "org.example.player" && shown.artworkID == 1 && shown.source == .bridge)
        // The key is the host's token of the picture's frame, not the tool's id (4).
        #expect(client.artwork(id: 1)?.rgba.count == 16 && client.artwork(id: 4) == nil)
        #expect(try await client.send(.next, to: shown.package) == .sent)
        #expect(received.frames == [try #require(MediaBridgeEncoder.frame(for: MediaBridgeCommand(id: 1, op: 4, package: shown.package)))])
        #expect(connector.attemptCount == 1)
        // The reset ends the stream on the guest's side too.
        client.reset()
        #expect(await waitUntil { adbd.servicesOpened.count == 1 && !client.isLive })
    }

    /// The client over a scripted adbd whose service is `script`, with short frame limits.
    private func client(_ script: @escaping @Sendable (FakeStream) throws -> Void) -> (MediaBridgeClient, FakeAdbd) {
        let adbd = FakeAdbd(services: [Self.service: script])
        let clock = GuestRunClock()
        var limits = MediaBridgeLimits()
        limits.frameIdle = 0.3
        limits.frameTotal = 0.5
        let client = MediaBridgeClient(
            link: AdbMediaBridgeLink(connector: ScriptedConnector(transport: { adbd.client }), signer: nil, clock: clock),
            timers: SystemMediaBridgeTimers(clock: clock), limits: limits)
        return (client, adbd)
    }

    @Test func aStallInsideAFrameOverAdbIsAViolationNotAPlainTimeout() async throws {
        let (client, adbd) = client { stream in
            let frame = MediaBridgeGuestFrames.now(MediaBridgeNow(serial: 0, session: nil))
            try stream.send(ShellPacket(
                id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello() + frame.prefix(5)).encoded())
            _ = try stream.receive()
        }
        defer { adbd.shutdown(); client.reset() }
        _ = try await client.read()
        #expect(await waitUntil { client.lastViolationSeen == .stalled }, "\(String(describing: client.lastViolationSeen))")
        #expect(try await client.read().outcome == .session(nil))
    }

    // MARK: A frame that begins in one message of the shell and ends in another

    /// The shell packet that carries a NOW, cut after the first nine bytes of the frame: what the
    /// peer sends in the first message, and what it sends in the rest.
    private static func nowCutInTheFirstMessage() -> (first: Data, rest: Data) {
        let packet = ShellPacket(id: ShellPacket.stdout, data: MediaBridgeNowWire().frame()).encoded()
        return (Data(packet.prefix(5 + 9)), Data(packet.dropFirst(5 + 9)))
    }

    private final class Box<Value: Sendable>: @unchecked Sendable {
        private let lock = NSLock()
        private var held: Value?
        var value: Value? {
            get { lock.withLock { held } }
            set { lock.withLock { held = newValue } }
        }
    }

    @Test func theRestOfAFrameThatBeganInAMessageOfTheShellIsOwedInTime() async throws {
        let (first, rest) = Self.nowCutInTheFirstMessage()
        let (client, adbd) = client { stream in
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            try stream.send(first)
            // The idle limit of the frame is 0.3 s here, and the whole of it 0.5.
            Thread.sleep(forTimeInterval: 0.9)
            try? stream.send(rest)
            _ = try? stream.receive()
        }
        defer { adbd.shutdown(); client.reset() }
        _ = try await client.read()
        #expect(await waitUntil { client.lastViolationSeen == .stalled }, "\(String(describing: client.lastViolationSeen))")
        // What came too late is not shown.
        #expect(try await client.read().outcome == .session(nil))
    }

    @Test func aStreamThatEndsInAFrameThatBeganInAMessageOfTheShellIsAViolation() async throws {
        let (first, _) = Self.nowCutInTheFirstMessage()
        let (client, adbd) = client { stream in
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            try stream.send(first)
            Thread.sleep(forTimeInterval: 0.1)
            try stream.close()
        }
        defer { adbd.shutdown(); client.reset() }
        _ = try await client.read()
        #expect(await waitUntil { client.lastViolationSeen == .stalled }, "\(String(describing: client.lastViolationSeen))")
        #expect(try await client.read().outcome == .session(nil))
    }

    @Test func aSocketThatEndsInAFrameThatBeganInAMessageOfTheShellIsAViolation() async throws {
        let (first, _) = Self.nowCutInTheFirstMessage()
        let server = Box<FakeAdbd>()
        let (client, adbd) = client { stream in
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            try stream.send(first)
            Thread.sleep(forTimeInterval: 0.1)
            // No CLOSE: the connection goes.
            server.value?.shutdown()
        }
        server.value = adbd
        defer { adbd.shutdown(); client.reset() }
        _ = try await client.read()
        #expect(await waitUntil { client.lastViolationSeen == .stalled }, "\(String(describing: client.lastViolationSeen))")
        #expect(try await client.read().outcome == .session(nil))
    }

    @Test func aFrameThatBeganInAMessageWithAnotherIsTimedFromThatMessage() async throws {
        // One message carries a whole NOW and the first nine bytes of the next, in two shell packets.
        // The reader is busy with the first for longer than the frame's idle limit (0.3 s here), and
        // the rest of the second is already waiting when it looks again: the bytes of the second
        // frame arrived with the first, and its time runs from there.
        var second = MediaBridgeNowWire()
        second.serial = 1
        second.title = Array("Second".utf8)
        let first = ShellPacket(id: ShellPacket.stdout, data: MediaBridgeNowWire().frame()).encoded()
        let next = ShellPacket(id: ShellPacket.stdout, data: second.frame()).encoded()
        let (client, adbd) = client { stream in
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            try stream.send(first + next.prefix(5 + 9))
            try stream.send(Data(next.dropFirst(5 + 9)))
            _ = try? stream.receive()
        }
        defer { adbd.shutdown(); client.reset() }
        let slowOnce = Box<Bool>()
        slowOnce.value = true
        client.observe {
            if slowOnce.value == true {
                slowOnce.value = false
                Thread.sleep(forTimeInterval: 0.5)
            }
        }
        _ = try await client.read()
        #expect(await waitUntil { client.lastViolationSeen == .stalled }, "\(String(describing: client.lastViolationSeen))")
        #expect(try await client.read().outcome == .session(nil))
    }

    // MARK: The time of a message is the time it was received

    @Test func theTimeOfAMessageIsTakenBeforeItsAcknowledgementGoesOut() throws {
        // The host's answer to each message (an acknowledgement, the reply to a close) takes 1.5 s
        // of the dial's time. The time of the message is when it came, before that.
        let dial = Dial()
        let go = DispatchSemaphore(value: 0)
        let close = DispatchSemaphore(value: 0)
        let adbd = FakeAdbd(services: [Self.service: { stream in
            _ = go.wait(timeout: .now() + 10)
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            _ = close.wait(timeout: .now() + 10)
            try stream.close()
        }])
        let transport = SendHook(adbd.client)
        defer { transport.shutdown(); adbd.shutdown() }
        let connection = AdbConnection(transport: transport)
        try connection.handshake(signer: nil)
        let shell = try AdbInteractiveShell(connection: connection, command: MediaBridgeProtocol.startCommand())
        transport.onSend { command in
            if command == AdbWire.okay || command == AdbWire.close { dial.advance(by: 1.5) }
        }
        dial.set(19)
        go.signal()
        let first = try shell.readStdout(stamp: { dial.value })
        #expect(first.data == MediaBridgeGuestFrames.hello())
        #expect(first.receivedAt == 19, "the message came at 19 s and was stamped \(first.receivedAt)")
        dial.set(30)
        close.signal()
        let end = try shell.readStdout(stamp: { dial.value })
        #expect(end.data == nil)
        #expect(end.receivedAt == 30, "the close came at 30 s and was stamped \(end.receivedAt)")
    }

    @Test func aFramesTimeRunsFromTheMessageThatCarriedItsBytesWhateverTheHostDidFirst() async throws {
        // One message carries a whole NOW and the first bytes of the next. The host's acknowledgement
        // of it goes out slowly (20 s of the guest's time); the rest of the second NOW is received
        // 55.5 s after its first bytes, with 50 s allowed.
        let timers = ManualMediaTimers()
        var second = MediaBridgeNowWire()
        second.serial = 1
        second.title = Array("Second".utf8)
        let first = ShellPacket(id: ShellPacket.stdout, data: MediaBridgeNowWire().frame()).encoded()
        let next = ShellPacket(id: ShellPacket.stdout, data: second.frame()).encoded()
        let go = DispatchSemaphore(value: 0)
        defer { go.signal() }
        let adbd = FakeAdbd(services: [Self.service: { stream in
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            try stream.send(first + next.prefix(5 + 9))
            // The rest goes when the guest's clock has moved on, however late that is.
            go.wait()
            try stream.send(Data(next.dropFirst(5 + 9)))
            _ = try? stream.receive()
        }], limit: nil)
        let transport = SendHook(adbd.client)
        let acknowledgements = Counter()
        transport.onSend { command in
            if command == AdbWire.okay, acknowledgements.bump() == 2 { timers.advance(by: 20) }
        }
        var limits = MediaBridgeLimits()
        limits.frameIdle = 50
        limits.frameTotal = 100
        let client = MediaBridgeClient(
            link: AdbMediaBridgeLink(connector: ScriptedConnector(transport: { transport }), signer: nil, clock: GuestRunClock()),
            timers: timers, limits: limits)
        defer { client.reset(); transport.shutdown(); adbd.shutdown() }
        let changes = Counter()
        client.observe { changes.add() }
        _ = try await client.read()
        #expect(await waitUntil { changes.count >= 1 })
        timers.advance(by: 35.5)
        go.signal()
        #expect(await waitUntil { client.lastViolationSeen != nil }, "the rest of the frame was taken")
        #expect(client.lastViolationSeen == .stalled)
    }

    @Test func tooMuchStandardErrorOverAdbIsAViolation() async throws {
        let (client, adbd) = client { stream in
            try stream.send(ShellPacket(id: ShellPacket.stdout, data: MediaBridgeGuestFrames.hello()).encoded())
            for _ in 0..<80 {
                try stream.send(ShellPacket(id: ShellPacket.stderr, data: Data(repeating: 0x41, count: 1024)).encoded())
            }
            _ = try stream.receive()
        }
        defer { adbd.shutdown(); client.reset() }
        _ = try await client.read()
        #expect(await waitUntil { client.lastViolationSeen == .flood(.standardError) }, "\(String(describing: client.lastViolationSeen))")
        #expect(try await client.read().outcome == .session(nil))
    }

    @Test func aShellThatIsNeverOpenedIsAViolationWithinTheTimeOfHello() async throws {
        let adbd = FakeAdbd(services: [Self.service: { _ in }], silentOpen: true)
        let clock = GuestRunClock()
        var limits = MediaBridgeLimits()
        limits.helloWithin = 0.6
        let client = MediaBridgeClient(
            link: AdbMediaBridgeLink(connector: ScriptedConnector(transport: { adbd.client }), signer: nil, clock: clock),
            timers: SystemMediaBridgeTimers(clock: clock), limits: limits)
        defer { adbd.shutdown(); client.reset() }
        _ = try await client.read()
        #expect(await waitUntil { client.lastViolationSeen == .stalled }, "\(String(describing: client.lastViolationSeen))")
    }

    @Test func aGuestThatCannotBeReachedIsAFailureNotAHang() async throws {
        let clock = GuestRunClock()
        let connector = ScriptedConnector(failures: Array(repeating: .guestGone, count: 3), transport: { CountingTransport() })
        let client = MediaBridgeClient(
            link: AdbMediaBridgeLink(connector: connector, signer: nil, clock: clock),
            timers: SystemMediaBridgeTimers(clock: clock))
        defer { client.reset() }
        #expect(try await client.read().outcome == .unreadable)
        #expect(await waitUntil { client.streamsStarted == 1 })
        #expect(try await client.send(.play, to: "a.b") == .noSuchSession)
    }

    // MARK: The write's own turn, and the reader's work

    private final class Switch: @unchecked Sendable {
        private let lock = NSLock()
        private var on: Bool
        init(_ on: Bool) { self.on = on }
        var value: Bool { lock.withLock { on } }
        func set(_ value: Bool) { lock.withLock { on = value } }
    }

    @Test func aWriteThatIsNoLongerWantedWhenItsTurnComesIsNotSentAndFreesTheFlow() async throws {
        // A clock that stands still: the writes' waits end by the peer alone.
        let clock = Clock()
        let waiting = WriterWait()
        let chunks = FrameBox()
        let adbd = FakeAdbd(services: [Self.service: { stream in
            while let chunk = try stream.receive() { chunks.add(chunk) }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(
            connection: connect(adbd), command: MediaBridgeProtocol.startCommand(),
            clock: {
                waiting.look()
                return clock.value
            })
        adbd.disarm()
        // The first write's acknowledgement is not taken in until the reader runs: the second waits.
        try shell.writeStdin(Data([1]), wait: .seconds(2))
        let wanted = Switch(true)
        let admitted = Switch(false)
        let outcome = FrameBox()
        let writer = Thread {
            let result = try? shell.writeStdin(Data([2]), wait: .seconds(15), admit: { admitted.set(true); return wanted.value })
            outcome.add(Data([result == true ? 1 : 0]))
        }
        writer.name = "test-writer"
        writer.start()
        #expect(await waitUntil { waiting.begun }, "the write did not wait for the one before it")
        #expect(outcome.frames.isEmpty && !admitted.value, "the write went on without the one before it")
        // The command is no longer wanted; then the acknowledgement comes (the reader runs).
        wanted.set(false)
        let reader = Thread { while (try? shell.readStdout()) != nil {} }
        reader.start()
        #expect(await waitUntil { outcome.frames.count == 1 })
        #expect(outcome.frames.first == Data([0]), "the write that was no longer wanted went on")
        // The flow is free: a later write goes, and it is the next the peer has
        // after the first.
        let later = Box<Bool>()
        Thread { later.value = (try? shell.writeStdin(Data([3]), wait: .seconds(5), admit: { true })) ?? false }.start()
        #expect(await waitUntil { later.value == true }, "the flow was not freed: \(String(describing: later.value))")
        #expect(await waitUntil { chunks.frames.count >= 2 })
        #expect(chunks.frames.map(\.last) == [1, 3], "the refused write's bytes reached the peer")
        shell.abort()
    }

    @Test func theStandardOutputOfOneMessageIsGivenTogether() throws {
        // Two packets and the head of a third in one message: they came at one time.
        var message = ShellPacket(id: ShellPacket.stdout, data: Data("ab".utf8)).encoded()
        message.append(ShellPacket(id: ShellPacket.stdout, data: Data("cd".utf8)).encoded())
        message.append(Data(ShellPacket(id: ShellPacket.stdout, data: Data("efgh".utf8)).encoded().prefix(7)))
        let payload = message
        let adbd = FakeAdbd(services: [Self.service: { stream in
            try stream.send(payload)
            _ = try stream.receive()
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        #expect(try shell.readStdout() == Data("abcdef".utf8))
        shell.abort()
    }

    @Test func aPictureOfOneShellPacketInSmallMessagesIsAllProgress() throws {
        // 128 x 64 pixels: a frame of about 32 KiB in one shell packet, which adbd carries in 128-byte
        // messages (257 of them).
        let picture = Data((0..<(8 + 8 + 128 * 64 * 4)).map { UInt8(truncatingIfNeeded: $0) })
        let packet = ShellPacket(id: ShellPacket.stdout, data: picture).encoded()
        let adbd = FakeAdbd(maxData: 128, services: [Self.service: { stream in
            var offset = 0
            while offset < packet.count {
                let end = min(offset + 128, packet.count)
                try stream.send(Data(packet[offset..<end]))
                offset = end
            }
            _ = try stream.receive()
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        // Standard output is given as it comes: the picture arrives in order, in pieces.
        var got = Data()
        while got.count < picture.count, let piece = try shell.readStdout() { got.append(piece) }
        #expect(got == picture)
        shell.abort()
    }

    @Test func messagesThatCarryNothingTowardAPacketAreStillRefusedWhileOneIsInProgress() throws {
        let adbd = FakeAdbd(services: [Self.service: { stream in
            // Half of a stdout packet, then a flood of empty messages.
            let packet = ShellPacket(id: ShellPacket.stdout, data: Data(repeating: 7, count: 100)).encoded()
            try stream.send(Data(packet.prefix(50)))
            for _ in 0..<3000 { try stream.raw(AdbWire.write, payload: Data()) }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        #expect(throws: AdbShellLimit.transport) { while try shell.readStdout() != nil {} }
    }

    @Test func aMessageOfManyOneBytePacketsCostsABoundedNumberOfPackets() throws {
        var packets = Data()
        for index in 0..<50_000 { packets.append(contentsOf: [ShellPacket.stdout, 1, 0, 0, 0, UInt8(truncatingIfNeeded: index)]) }
        let payload = packets
        let adbd = FakeAdbd(services: [Self.service: { stream in
            try stream.send(payload)
            try stream.close()
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(connection: connect(adbd), command: MediaBridgeProtocol.startCommand())
        var taken = 0
        var ended: Error?
        do {
            while try shell.readStdout() != nil { taken += 1 }
        } catch {
            ended = error
        }
        // The work is counted in packets taken by the reader, not in time.
        #expect(ended as? AdbShellLimit == .transport, "\(String(describing: ended)) after \(taken) packets")
        #expect(shell.packetsHandled <= 10_000, "\(shell.packetsHandled) packets were taken from one message")
    }


    // MARK: Queue and deadlines

    @Test func thePacketQueueGivesOutFromTheFrontWithoutMovingWhatIsLeft() {
        var queue = PacketQueue()
        let count = 200_000
        for index in 0..<count { queue.append(Data([UInt8(truncatingIfNeeded: index)])) }
        var wrong = 0
        for index in 0..<count where queue.removeFirst()[0] != UInt8(truncatingIfNeeded: index) { wrong += 1 }
        #expect(wrong == 0 && queue.isEmpty)
        // The work is counted in elements moved, not in time: every element moves at most once.
        #expect(queue.moves <= count, "\(queue.moves) elements were moved for \(count)")
        // A queue that is filled and drained a little at a time stays small and correct.
        for round in 0..<5_000 {
            queue.append(Data([1]))
            queue.append(Data([2]))
            #expect(queue.removeFirst() == Data([1]) || round > 0)
        }
        #expect(queue.count == 5_000 && queue.moves <= 3 * count)
    }

    /// Says when the thread named `test-writer` waits for the write before it:
    /// its shell's clock calls `look`. The writer's first look sets its write's
    /// deadline; its second is inside the flow wait, with the flow's lock held,
    /// so no acknowledgement is taken before the writer waits.
    private final class WriterWait: @unchecked Sendable {
        private let lock = NSLock()
        private var looks = 0
        var begun: Bool { lock.withLock { looks >= 2 } }
        func look() {
            guard Thread.current.name == "test-writer" else { return }
            lock.withLock { looks += 1 }
        }
    }

    private final class Clock: @unchecked Sendable {
        private let lock = NSLock()
        private var seconds = 0.0
        var value: Double {
            get { lock.withLock { seconds } }
            set { lock.withLock { seconds = newValue } }
        }
    }

    private final class Counter: @unchecked Sendable {
        private let lock = NSLock()
        private var n = 0
        var count: Int { lock.withLock { n } }
        func add() { lock.withLock { n += 1 } }
        /// Counts one and says which one it was.
        func bump() -> Int { lock.withLock { n += 1; return n } }
    }

    @Test func aDeadlineHasOneOwnerAtTheBoundary() async throws {
        let clock = Clock()
        let monitor = SendDeadlineMonitor(now: { clock.value })
        defer { monitor.stop() }
        let ran = Counter()
        // Finished before it is due: it is the caller's, and nothing runs.
        let early = monitor.add(after: 5) { ran.add() }
        #expect(monitor.remove(early))
        // Due, and taken by the monitor: its work runs, and the caller is told it lost.
        let late = monitor.add(after: 5) { ran.add() }
        clock.value = 6
        #expect(await waitUntil { ran.count == 1 })
        #expect(!monitor.remove(late), "a deadline the monitor ran was given back to the caller")
        try await Task.sleep(for: .milliseconds(400))
        #expect(ran.count == 1)
    }

    @Test func aCompletionThatClaimsADeadlineAfterItsTimeHonoursTheExpiry() async {
        let clock = Clock()
        let monitor = SendDeadlineMonitor(now: { clock.value })
        defer { monitor.stop() }
        let started = Counter()
        let ran = Counter()
        let hold = DispatchSemaphore(value: 0)
        defer { hold.signal() }
        // The monitor is busy: the work of an entry that is due holds its thread.
        _ = monitor.add(after: 0.01) {
            started.add()
            hold.wait()
        }
        clock.value = 0.02
        #expect(await waitUntil { started.count == 1 })
        // A deadline of 30 ms, and a completion that comes 90 ms after it was set: the monitor has
        // not looked at it, but its time was over, and the completion does not take it back.
        let late = monitor.add(after: 0.03) { ran.add() }
        clock.value = 0.11
        #expect(!monitor.remove(late), "a deadline that was over was given back to the caller")
        #expect(await waitUntil { ran.count == 1 }, "the work of a deadline that was over did not run")
    }

    @Test func aWriteWhoseWaitRanOutStaysTimedOutWhenTheAcknowledgementComesInTheGap() async throws {
        // The write's time is over when the acknowledgement is taken, and the
        // writer does not look at the clock before that: the reader's look that
        // clears the flow, made with the flow's lock held, moves the clock on.
        let clock = Clock()
        let waiting = WriterWait()
        let acknowledging = Switch(false)
        let release = DispatchSemaphore(value: 0)
        defer { release.signal() }
        let taken = FrameBox()
        let adbd = FakeAdbd(services: [Self.service: { stream in
            release.wait()
            while let chunk = try stream.receive() { taken.add(chunk) }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(
            connection: connect(adbd), command: MediaBridgeProtocol.startCommand(),
            clock: {
                if Thread.current.name == "test-reader", acknowledging.value { clock.value = 10 }
                waiting.look()
                return clock.value
            })
        adbd.disarm()
        let reader = Thread { while (try? shell.readStdout()) != nil {} }
        reader.name = "test-reader"
        reader.start()
        // The first write is not taken in until the service says: its acknowledgement is owed.
        try shell.writeStdin(Data([1]), wait: .seconds(5))
        let outcome = Box<String>()
        let writer = Thread {
            do {
                _ = try shell.writeStdin(Data([2]), wait: .seconds(5))
                outcome.value = "sent"
            } catch {
                outcome.value = "\(error)"
            }
        }
        writer.name = "test-writer"
        writer.start()
        #expect(await waitUntil { waiting.begun }, "the write did not wait for the acknowledgement")
        #expect(outcome.value == nil, "the write went on without the acknowledgement")
        acknowledging.set(true)
        release.signal()
        #expect(await waitUntil { outcome.value != nil })
        #expect(outcome.value == "\(AdbError.timedOut)", "a wait that had run out went on: \(String(describing: outcome.value))")
        // A later write is the next the peer has after the first.
        let later = Box<Bool>()
        Thread { later.value = (try? shell.writeStdin(Data([3]), wait: .seconds(5), admit: { true })) ?? false }.start()
        #expect(await waitUntil { later.value == true }, "\(String(describing: later.value))")
        #expect(await waitUntil { taken.frames.count >= 2 })
        #expect(taken.frames.map(\.last) == [1, 3], "the write whose wait had run out was sent")
        shell.abort()
    }

    @Test func aWriteIsJudgedByWhenTheAcknowledgementCameAndNotByWhenTheWriterLooksAgain() async throws {
        // The acknowledgement is taken at 1 s, inside the write's five; the writer, which a busy host
        // wakes late, looks at the clock at 6 s. The clock the reader's thread reads is the moment of
        // the events it takes; the other threads' is the clock's own, which the reader's look that
        // clears the flow moves on, with the flow's lock held.
        let clock = Clock()
        let waiting = WriterWait()
        let acknowledging = Switch(false)
        let release = DispatchSemaphore(value: 0)
        defer { release.signal() }
        let taken = FrameBox()
        let adbd = FakeAdbd(services: [Self.service: { stream in
            release.wait()
            while let chunk = try stream.receive() { taken.add(chunk) }
        }])
        defer { adbd.shutdown() }
        let shell = try AdbInteractiveShell(
            connection: connect(adbd), command: MediaBridgeProtocol.startCommand(),
            clock: {
                if Thread.current.name == "test-reader" {
                    if acknowledging.value { clock.value = 6 }
                    return 1
                }
                waiting.look()
                return clock.value
            })
        adbd.disarm()
        let reader = Thread { while (try? shell.readStdout()) != nil {} }
        reader.name = "test-reader"
        reader.start()
        try shell.writeStdin(Data([1]), wait: .seconds(5))
        let outcome = Box<String>()
        let writer = Thread {
            do {
                // The session it was for is no longer shown by then: the answer is no.
                let wrote = try shell.writeStdin(Data([2]), wait: .seconds(5), admit: { false })
                outcome.value = "wrote \(wrote)"
            } catch {
                outcome.value = "\(error)"
            }
        }
        writer.name = "test-writer"
        writer.start()
        #expect(await waitUntil { waiting.begun }, "the write did not wait for the acknowledgement")
        #expect(outcome.value == nil, "the write went on without the acknowledgement")
        acknowledging.set(true)
        release.signal()
        #expect(await waitUntil { outcome.value != nil })
        #expect(outcome.value == "wrote false", "a timely acknowledgement was judged by the late wake: \(String(describing: outcome.value))")
        // A later write is the next the peer has after the first.
        let later = Box<Bool>()
        Thread { later.value = (try? shell.writeStdin(Data([3]), wait: .seconds(5), admit: { true })) ?? false }.start()
        #expect(await waitUntil { later.value == true }, "\(String(describing: later.value))")
        #expect(await waitUntil { taken.frames.count >= 2 })
        #expect(taken.frames.map(\.last) == [1, 3], "the write that was refused was sent")
        shell.abort()
    }

    @Test func aDeadlineFollowsTheMonitorsClockAndNotADateOfTheCalendar() async throws {
        let clock = Clock()
        let monitor = SendDeadlineMonitor(now: { clock.value })
        defer { monitor.stop() }
        let ran = Counter()
        _ = monitor.add(after: 30) { ran.add() }
        try await Task.sleep(for: .milliseconds(500))
        #expect(ran.count == 0)
        // The clock moves on (as a long wait of real time would): the thread sees it within a slice.
        clock.value = 31
        #expect(await waitUntil { ran.count == 1 })
    }

    @Test func aSendThatTheDeadlineTookFirstReportsTimedOutEvenWhenItsBytesWent() throws {
        // The peer takes the write, but the deadline (shorter than the wait for the lock the
        // reader holds) has claimed the send before it finishes: the answer is the deadline's.
        let adbd = FakeAdbd(services: [Self.service: { stream in
            while (try stream.receive()) != nil {}
        }])
        let transport = BackpressuredTransport(adbd.client)
        defer { transport.shutdown(); adbd.shutdown() }
        let connection = AdbConnection(transport: transport)
        try connection.handshake(signer: nil)
        let shell = try AdbInteractiveShell(
            connection: connection, command: MediaBridgeProtocol.startCommand(), sendWait: .milliseconds(150))
        transport.slowWrites(by: 0.4)
        let (finished, error) = finishes(within: 20) { try shell.writeStdin(Data([1]), wait: .seconds(5)) }
        #expect(finished)
        #expect(error as? AdbError == .timedOut, "a send past its deadline said it succeeded: \(String(describing: error))")
    }

}

private final class FrameBox: @unchecked Sendable {
    private let lock = NSLock()
    private var inputs: [Data] = []
    private var outs: [Data] = []
    var frames: [Data] { lock.withLock { inputs } }
    var outputs: [Data] { lock.withLock { outs } }
    func add(_ frame: Data) { lock.withLock { inputs.append(frame) } }
    func output(_ data: Data) { lock.withLock { outs.append(data) } }
}

/// Polls `condition`. The bound counts its own polls, not host time, which the
/// package's other tests can hold for longer than any bound here.
private func waitUntil(_ condition: () -> Bool) async -> Bool {
    for _ in 0..<5000 {
        if condition() { return true }
        try? await Task.sleep(for: .milliseconds(2))
    }
    return condition()
}

/// A transport whose writes block, from the moment a test says so, until the connection is shut down:
/// a peer that has stopped reading and whose socket buffer is full.
private final class BackpressuredTransport: AdbTransport, @unchecked Sendable {
    private let inner: any AdbTransport
    private let condition = NSCondition()
    private var blocked = false
    private var down = false

    init(_ inner: any AdbTransport) { self.inner = inner }

    func stopTakingWrites() { condition.withLock { blocked = true } }

    private var delay = 0.0

    /// Every write takes this long and then succeeds, whatever happened meanwhile (a socket that
    /// took the bytes after the deadline had already ended the connection).
    func slowWrites(by seconds: Double) { condition.withLock { delay = seconds } }

    func readExactly(_ count: Int) throws -> Data { try inner.readExactly(count) }

    func writeAll(_ data: Data) throws {
        let slow = condition.withLock { delay }
        if slow > 0 {
            Thread.sleep(forTimeInterval: slow)
            return
        }
        try condition.withLock {
            while blocked, !down { condition.wait() }
            if down { throw AdbError.guestGone }
        }
        try inner.writeAll(data)
    }

    func shutdown() {
        condition.withLock {
            down = true
            condition.broadcast()
        }
        inner.shutdown()
    }
}

/// A transport that runs something when the host is about to send a message, with the message's
/// command: the time the host's own answer takes.
private final class SendHook: AdbTransport, @unchecked Sendable {
    private let inner: any AdbTransport
    private let lock = NSLock()
    private var hook: (@Sendable (UInt32) -> Void)?

    init(_ inner: any AdbTransport) { self.inner = inner }

    func onSend(_ hook: @escaping @Sendable (UInt32) -> Void) { lock.withLock { self.hook = hook } }

    func readExactly(_ count: Int) throws -> Data { try inner.readExactly(count) }

    func writeAll(_ data: Data) throws {
        if data.count >= AdbWire.headerSize, let header = try? AdbMessage.Header(Data(data.prefix(AdbWire.headerSize))) {
            let run = lock.withLock { hook }
            run?(header.command)
        }
        try inner.writeAll(data)
    }

    func shutdown() { inner.shutdown() }
}

/// A clock a test moves.
private final class Dial: @unchecked Sendable {
    private let lock = NSLock()
    private var now = 0.0
    var value: Double { lock.withLock { now } }
    func set(_ time: Double) { lock.withLock { now = time } }
    func advance(by seconds: Double) { lock.withLock { now += seconds } }
}

/// A clock that is a second later every time it is read.
private final class Ticks: @unchecked Sendable {
    private let lock = NSLock()
    private var value = 0.0
    func next() -> Double { lock.withLock { value += 1; return value } }
}

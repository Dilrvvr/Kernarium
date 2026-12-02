// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The Bluetooth stream's format against the golden frames (which the guest's
/// HAL tests too), the bound of every field, and what each violation does.
struct BluetoothWireTests {
    // MARK: Golden frames

    @Test func theHelloIsKBLEVersionOneNoFlags() throws {
        #expect(BluetoothWire.hello == (try BluetoothFixture.bytes("hello")))
        #expect(BluetoothWire.hello == Array("KBLE".utf8) + [1, 0, 0, 0])
        #expect(BluetoothWire.port == 5561)
    }

    @Test func everyGuestFrameDecodesAndEncodesBackToItself() throws {
        let frames = try BluetoothFixture.frames().filter { $0.name.hasPrefix("guest-") }
        #expect(frames.count >= 8)
        for frame in frames {
            var reader = BluetoothGuestFrameReader()
            let output = reader.feed(BluetoothWire.hello + frame.bytes)
            #expect(output.failure == nil, "\(frame.name)")
            #expect(output.frames.count == 1, "\(frame.name)")
            guard let decoded = output.frames.first else { continue }
            if frame.name != "guest-control-open-body" {
                #expect(BluetoothWire.encode(guest: decoded) == frame.bytes, "\(frame.name)")
            }
            #expect(reader.pendingByteCount == 0)
        }
    }

    @Test func theGuestFramesMeanWhatTheirCommentsSay() throws {
        var reader = BluetoothGuestFrameReader()
        func decode(_ name: String) throws -> BluetoothGuestFrame? {
            var reader = BluetoothGuestFrameReader()
            return reader.feed(BluetoothWire.hello + (try BluetoothFixture.bytes(name))).frames.first
        }
        _ = reader.feed(BluetoothWire.hello)
        #expect(try decode("guest-command-reset") == .command(opcode: 0x0c03, parameters: []))
        #expect(
            try decode("guest-command-le-set-scan-parameters")
                == .command(opcode: 0x200b, parameters: [1, 0x10, 0, 0x10, 0, 0, 0]))
        #expect(try decode("guest-command-le-set-scan-enable") == .command(opcode: 0x200c, parameters: [1, 0]))
        #expect(try decode("guest-acl") == .acl(handleAndFlags: 0x0001, data: [3, 0, 4, 0, 0x0a, 3, 0]))
        #expect(try decode("guest-acl-continuing") == .acl(handleAndFlags: 0x1001, data: [0xaa, 0xbb]))
        #expect(try decode("guest-control-open") == .control(.open, body: []))
        #expect(try decode("guest-control-open-body") == .control(.open, body: [0xaa, 0xbb]))
        #expect(try decode("guest-control-closed") == .control(.closed, body: []))
    }

    @Test func everyHostFrameIsWhatTheEncodersBuildAndTheGuestReads() throws {
        let events: [(String, HciEvent)] = [
            ("host-event-command-complete-reset", HciEvents.commandComplete(opcode: 0x0c03, returnParameters: [0])),
            ("host-event-command-status-le-create-connection", HciEvents.commandStatus(opcode: 0x200d, status: 0)),
            ("host-event-number-of-completed-packets", HciEvents.numberOfCompletedPackets([(1, 2)])),
            (
                "host-event-number-of-completed-packets-two-handles",
                HciEvents.numberOfCompletedPackets([(1, 4), (2, 1)])
            ),
            ("host-event-disconnection-complete", HciEvents.disconnectionComplete(handle: 1, reason: 0x16)),
            (
                "host-event-le-advertising-report",
                HciEvents.leAdvertisingReport(
                    type: 0, address: HciAddress(type: 1, bytes: [1, 2, 3, 4, 5, 0xc6]), data: [2, 1, 6], rssi: -50)
            ),
            (
                "host-event-le-connection-complete",
                HciEvents.leConnectionComplete(
                    status: 0, handle: 1, peer: HciAddress(type: 1, bytes: [1, 2, 3, 4, 5, 0xc6]), interval: 0x18,
                    latency: 0, timeout: 0x1f4)
            ),
        ]
        for (name, event) in events {
            let expected = try BluetoothFixture.bytes(name)
            #expect(BluetoothWire.encode(.event(code: event.code, parameters: event.parameters)) == expected, "\(name)")
            var reader = BluetoothHostFrameReader()
            let output = reader.feed(BluetoothWire.hello + expected)
            #expect(output.frames == [.event(code: event.code, parameters: event.parameters)], "\(name)")
        }
        let acl = BluetoothWire.encode(.acl(handleAndFlags: 0x2001, data: [1, 0, 4, 0, 0x1b]))
        #expect(acl == (try BluetoothFixture.bytes("host-acl")))
        let ready = BluetoothWire.encode(.control(.ready, body: []))
        #expect(ready == (try BluetoothFixture.bytes("host-control-ready")))
    }

    @Test func theHostFramesInTheFileAreAllCovered() throws {
        let names = try BluetoothFixture.frames().filter { $0.name.hasPrefix("host-") }.map(\.name)
        #expect(names.count == 13)
    }

    // MARK: Reading

    @Test func everyRejectFrameClosesTheStreamWithItsClass() throws {
        let expected: [String: BluetoothViolation] = [
            "reject-hello-magic": .badHello, "reject-hello-version": .badHello, "reject-hello-flags": .badHello,
            "reject-type-event": .unknownFrameType, "reject-type-sco": .unknownFrameType, "reject-type-iso": .unknownFrameType,
            "reject-acl-length": .oversizedACL, "reject-control-length": .oversizedControl,
            "reject-control-ready": .unknownControl, "reject-control-kind": .unknownControl,
        ]
        let rejects = try BluetoothFixture.frames().filter { $0.name.hasPrefix("reject-") }
        #expect(Set(rejects.map(\.name)) == Set(expected.keys))
        for frame in rejects {
            let rig = BluetoothRig(open: false)
            rig.controller.streamOpened()
            if !frame.name.hasPrefix("reject-hello-") { rig.hello() }
            rig.controller.receive(frame.bytes)
            #expect(rig.controller.violation == expected[frame.name], "\(frame.name)")
            #expect(rig.controller.counters.violationCloses[expected[frame.name]!] == 1, "\(frame.name)")
            #expect(rig.controller.outputByteCount == 0)
        }
    }

    @Test func framesArriveInAnyPieces() throws {
        let frames = try ["guest-control-open", "guest-command-reset", "guest-acl", "guest-command-le-set-scan-enable"]
            .map { try BluetoothFixture.bytes($0) }
        let stream = BluetoothWire.hello + frames.flatMap { $0 }
        var whole = BluetoothGuestFrameReader()
        let reference = whole.feed(stream).frames
        #expect(reference.count == 4)
        for size in [1, 2, 3, 5, 7] {
            var reader = BluetoothGuestFrameReader()
            var got: [BluetoothGuestFrame] = []
            var index = 0
            while index < stream.count {
                let end = min(stream.count, index + size)
                let output = reader.feed(stream[index..<end])
                #expect(output.failure == nil)
                got += output.frames
                index = end
            }
            #expect(got == reference, "pieces of \(size)")
        }
    }

    @Test func framesBeforeABadOneStillCount() throws {
        var reader = BluetoothGuestFrameReader()
        let output = reader.feed(
            BluetoothWire.hello + (try BluetoothFixture.bytes("guest-command-reset")) + [0x03, 0, 0, 0, 0])
        #expect(output.frames == [.command(opcode: 0x0c03, parameters: [])])
        #expect(output.failure == .unknownFrameType(0x03))
        #expect(reader.pendingByteCount == 0)
    }

    @Test func aBadHelloIsSeenAsSoonAsItsMagicIs() {
        var reader = BluetoothGuestFrameReader()
        #expect(reader.feed([0x4b, 0x42]).failure == nil)
        #expect(reader.feed([0x58]).failure == .badHello)
    }

    // MARK: The bounds of the format

    @Test func anAclPacketOf251BytesIsReadAnd252Closes() {
        var reader = BluetoothGuestFrameReader()
        let data = [UInt8](repeating: 7, count: BluetoothLimits.aclData)
        #expect(reader.feed(BluetoothWire.hello + BluetoothWire.encode(guest: .acl(handleAndFlags: 1, data: data))).frames.count == 1)
        // The length alone decides: not one byte of the data is waited for.
        let over = reader.feed([0x02, 1, 0, UInt8(BluetoothLimits.aclData + 1), 0])
        #expect(over.failure == .oversizedACL(252))
    }

    @Test func aControlBodyOf32BytesIsReadAnd33Closes() {
        var reader = BluetoothGuestFrameReader()
        let body = [UInt8](repeating: 1, count: BluetoothLimits.controlBody)
        let output = reader.feed(BluetoothWire.hello + BluetoothWire.encode(guest: .control(.open, body: body)))
        #expect(output.frames == [.control(.open, body: body)])
        #expect(reader.feed([0x80, 1, 33]).failure == .oversizedControl(33))
    }

    @Test func aCommandOf255ParametersIsRead() {
        var reader = BluetoothGuestFrameReader()
        let parameters = [UInt8](repeating: 9, count: BluetoothLimits.commandParameters)
        let output = reader.feed(BluetoothWire.hello + [0x01, 0x13, 0x0c, 255] + parameters)
        #expect(output.frames == [.command(opcode: 0x0c13, parameters: parameters)])
    }

    @Test func theReaderKeepsNothingBeyondAFrameWhateverIsFedToIt() {
        var reader = BluetoothGuestFrameReader()
        _ = reader.feed(BluetoothWire.hello)
        let command = BluetoothWire.encode(guest: .command(opcode: 0x2001, parameters: [UInt8](repeating: 0, count: 255)))
        var bytes: [UInt8] = []
        for _ in 0..<4000 { bytes += command }  // about a megabyte
        var frames = 0
        var index = 0
        var piece = 1
        while index < bytes.count {
            let end = min(bytes.count, index + piece)
            frames += reader.feed(bytes[index..<end]).frames.count
            #expect(reader.pendingByteCount <= BluetoothLimits.largestGuestFrame)
            index = end
            piece = piece % 9000 + 1237
        }
        #expect(frames == 4000)
        // One call with the whole megabyte too.
        var whole = BluetoothGuestFrameReader()
        let output = whole.feed(BluetoothWire.hello + bytes)
        #expect(output.frames.count == 4000)
        #expect(whole.pendingByteCount == 0)
    }

    @Test func theLargestFrameBoundMatchesTheLargestFrame() {
        let command = BluetoothWire.encode(guest: .command(opcode: 0, parameters: [UInt8](repeating: 0, count: 255)))
        #expect(command.count == BluetoothLimits.largestGuestFrame)
        #expect(BluetoothLimits.streamReadBuffer == 4096)
    }

    // MARK: Violations

    @Test func aCommandBeforeReadyClosesTheStream() {
        let rig = BluetoothRig(open: false)
        rig.controller.streamOpened()
        rig.hello()
        rig.send(.command(opcode: 0x0c03, parameters: []))
        #expect(rig.controller.violation == .commandBeforeReady)
        #expect(rig.controller.counters.violationCloses == [.commandBeforeReady: 1])
    }

    @Test func aCommandAfterClosedClosesTheStream() {
        let rig = BluetoothRig()
        #expect(rig.answer(0x0c03)?.status == 0)
        rig.send(.control(.closed, body: []))
        #expect(rig.controller.violation == nil)
        rig.send(.command(opcode: 0x0c03, parameters: []))
        #expect(rig.controller.violation == .commandBeforeReady)
    }

    @Test func anAclPacketBeforeReadyClosesTheStream() {
        let rig = BluetoothRig(open: false)
        rig.controller.streamOpened()
        rig.hello()
        rig.send(.acl(handleAndFlags: 1, data: [1]))
        #expect(rig.controller.violation == .aclBeforeReady)
    }

    @Test func noHelloWithinFiveSecondsClosesTheStream() {
        let rig = BluetoothRig(open: false)
        rig.controller.streamOpened()
        #expect(rig.controller.nextDeadline == rig.now + BluetoothLimits.helloTimeout)
        rig.advance(milliseconds: 4999)
        #expect(rig.controller.violation == nil)
        rig.advance(milliseconds: 1)
        #expect(rig.controller.violation == .helloTimeout)
    }

    @Test func aHelloInTimeCancelsTheDeadline() {
        let rig = BluetoothRig(open: false)
        rig.controller.streamOpened()
        rig.advance(milliseconds: 4000)
        rig.hello()
        #expect(rig.controller.nextDeadline == nil)
        rig.advance(milliseconds: 10_000)
        #expect(rig.controller.violation == nil)
    }

    @Test func aHelloReadAfterTheDeadlineIsLateEvenBeforeTheTimerHasRun() {
        // The owner reads a readable stream before it services the timer.
        let late = BluetoothRig(open: false)
        late.controller.streamOpened()
        late.now += BluetoothLimits.helloTimeout
        late.hello()
        #expect(late.controller.violation == .helloTimeout)
        #expect(late.controller.counters.violationCloses[.helloTimeout] == 1)
        #expect(late.controller.nextDeadline == nil)

        let inTime = BluetoothRig(open: false)
        inTime.controller.streamOpened()
        inTime.now += BluetoothLimits.helloTimeout - 1
        inTime.hello()
        #expect(inTime.controller.violation == nil)
        #expect(inTime.controller.nextDeadline == nil)

        // A hello that is only completed after the deadline is late as well.
        let split = BluetoothRig(open: false)
        split.controller.streamOpened()
        split.controller.receive(Array(BluetoothWire.hello.prefix(4)))
        split.now += BluetoothLimits.helloTimeout
        split.controller.receive(Array(BluetoothWire.hello.suffix(4)))
        #expect(split.controller.violation == .helloTimeout)
    }

    @Test func aLargeReceiveIsDecodedAndServedASliceAtATime() {
        // Read Class of Device, 100,000 times in one call: its answers fill the 256 KiB output after about
        // 26,000 commands, and what follows is not decoded: only the slice that held the close was.
        let rig = BluetoothRig()
        var bytes: [UInt8] = []
        for _ in 0..<100_000 { bytes += [0x01, 0x23, 0x0c, 0x00] }
        rig.controller.receive(bytes)
        #expect(rig.controller.violation == .outboundOverflow)
        let slice = BluetoothLimits.streamReadBuffer / 4
        #expect(rig.controller.counters.commandsAnswered <= BluetoothLimits.outbound / 10 + 1)
        #expect(rig.controller.framesDecoded <= BluetoothLimits.outbound / 10 + slice)
        #expect(rig.controller.framesDecoded < 100_000 / 2)
    }

    @Test func theHostsHelloIsTheFirstThingTheGuestReads() {
        let rig = BluetoothRig(open: false)
        rig.controller.streamOpened()
        #expect(rig.controller.peekOutput(maxBytes: 100) == BluetoothWire.hello)
        rig.controller.consumeOutput(8)
        rig.hello()
        rig.send(.control(.open, body: []))
        #expect(rig.controller.peekOutput(maxBytes: 100) == (try! BluetoothFixture.bytes("host-control-ready")))
    }

    @Test func theReconnectDelayGrowsWithStreamsThatDoNotLastAndStartsOverAfterOneThatDid() {
        let rig = BluetoothRig(open: false)
        func openAndClose(upFor seconds: UInt64, hello: Bool = true) {
            rig.controller.streamOpened()
            if hello { rig.hello() }
            rig.now += seconds * BluetoothLimits.nanosecondsPerSecond
            rig.controller.streamClosed()
        }
        // Streams that were closed at once: 0.5, 1, 2, 4, 8 and 8 again.
        var delays: [Double] = []
        for _ in 0..<6 {
            openAndClose(upFor: 0)
            delays.append(rig.controller.reconnectDelay)
        }
        #expect(delays == [0.5, 1, 2, 4, 8, 8])
        // One that passed its hello and stayed up a minute: back to the first delay.
        openAndClose(upFor: 59)
        #expect(rig.controller.reconnectDelay == 8)
        openAndClose(upFor: 60)
        #expect(rig.controller.reconnectDelay == 0.5)
        openAndClose(upFor: 0)
        #expect(rig.controller.reconnectDelay == 0.5)
        openAndClose(upFor: 0)
        #expect(rig.controller.reconnectDelay == 1)
        // A stream that closed for a violation after a minute counts as having lasted.
        rig.controller.streamOpened()
        rig.hello()
        rig.now += 100 * BluetoothLimits.nanosecondsPerSecond
        rig.controller.receive([0x07])
        rig.now += 30 * BluetoothLimits.nanosecondsPerSecond  // the owner is slow to close it
        rig.controller.streamClosed()
        #expect(rig.controller.reconnectDelay == 0.5)
        // No hello, however long: it did not last.
        openAndClose(upFor: 100, hello: false)
        #expect(rig.controller.reconnectDelay == 0.5)
        openAndClose(upFor: 100, hello: false)
        #expect(rig.controller.reconnectDelay == 1)
    }

    @Test func aViolationClosesOnceAndIgnoresWhatFollows() {
        let rig = BluetoothRig()
        rig.controller.receive([0x03, 0, 0, 0, 0])
        #expect(rig.controller.violation == .unknownFrameType)
        rig.controller.receive([0x02, 1, 0, 252, 0])
        #expect(rig.controller.counters.totalViolationCloses == 1)
        #expect(rig.controller.outputByteCount == 0)
        #expect(rig.link.calls.contains(.reset))
    }

    @Test func everyViolationClassIsReachableAndCounted() {
        var seen = Set<BluetoothViolation>()
        let probes: [(String, (BluetoothRig) -> Void)] = [
            ("badHello", { $0.controller.streamOpened(); $0.controller.receive([1, 2, 3, 4, 5, 6, 7, 8]) }),
            ("helloTimeout", { $0.controller.streamOpened(); $0.advance(milliseconds: 5000) }),
            ("unknownFrameType", { $0.controller.receive([0x07]) }),
            ("unknownControl", { $0.controller.receive([0x80, 9, 0]) }),
            ("oversizedACL", { $0.controller.receive([0x02, 1, 0, 255, 255]) }),
            ("oversizedControl", { $0.controller.receive([0x80, 1, 255]) }),
            ("commandBeforeReady", { $0.send(.control(.closed, body: [])); $0.send(.command(opcode: 0x0c03, parameters: [])) }),
            ("aclBeforeReady", { $0.send(.control(.closed, body: [])); $0.send(.acl(handleAndFlags: 1, data: [])) }),
            ("packetFlood", { rig in for _ in 0...BluetoothLimits.packetViolationsBeforeClose { rig.send(.acl(handleAndFlags: 9, data: [1])) } }),
            ("outboundOverflow", { rig in
                for _ in 0..<10_000 where rig.controller.violation == nil { rig.send(.command(opcode: 0x1002, parameters: [])) }
            }),
            ("seamFault", { rig in
                // The layer calls back 65 times from inside one of its own calls.
                rig.controller.assertsOnReentry = false
                rig.link.reenter = { [unowned rig] call in
                    guard case .acl = call else { return }
                    for _ in 0...BluetoothLimits.deferredLayerCalls { rig.controller.linkRSSI(handle: 1, rssi: -40) }
                }
                let handle = rig.connect(BluetoothRig.peer(1))!
                rig.send(.acl(handleAndFlags: handle, data: [1]))
            }),
        ]
        for (name, probe) in probes {
            let rig = BluetoothRig()
            probe(rig)
            if let violation = rig.controller.violation {
                #expect(violation.rawValue == name)
                #expect(rig.controller.counters.violationCloses[violation] == 1)
                seen.insert(violation)
            } else {
                Issue.record("no violation for \(name)")
            }
        }
        #expect(seen == Set(BluetoothViolation.allCases))
    }

    @Test func aNewStreamStartsCleanAfterAViolationAndTheCountsStay() {
        let rig = BluetoothRig()
        rig.controller.receive([0x07])
        #expect(rig.controller.violation == .unknownFrameType)
        rig.reopen()
        #expect(rig.controller.violation == nil)
        #expect(rig.answer(0x0c03)?.status == 0)
        #expect(rig.controller.counters.streamOpens == 2)
        #expect(rig.controller.counters.violationCloses[.unknownFrameType] == 1)
        #expect(rig.controller.counters.otherCloses == 0)
    }

    @Test func aCloseWithoutAViolationIsCountedAsOther() {
        let rig = BluetoothRig()
        rig.controller.streamClosed()
        rig.controller.streamClosed()
        #expect(rig.controller.counters.otherCloses == 1)
        #expect(rig.controller.counters.totalViolationCloses == 0)
    }

    @Test func theThirdViolationCloseOfARunEndsTheReconnects() {
        let rig = BluetoothRig()
        for _ in 1...3 {
            #expect(rig.controller.reconnectAllowed)
            rig.reopen(ready: false)
            rig.controller.receive([0x07])  // not a hello
            #expect(rig.controller.violation == .badHello)
        }
        #expect(rig.controller.counters.totalViolationCloses == 3)
        #expect(!rig.controller.reconnectAllowed)
    }

    @Test func theReconnectDelaysDoubleToEightSeconds() {
        let delays = (1...8).map { BluetoothLimits.reconnectDelay(afterFailures: $0) }
        #expect(delays == [0.5, 1, 2, 4, 8, 8, 8, 8])
        #expect(BluetoothLimits.reconnectDelay(afterFailures: 0) == 0.5)
    }
}

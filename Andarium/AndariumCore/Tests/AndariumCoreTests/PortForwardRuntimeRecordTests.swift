// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// How the application reads the runtime's forwards: the record it hands over,
/// what the runtime says of a forward, how it answers a request, and the
/// numbers the runtime knows the forwards by (runtime API 63).
struct PortForwardRuntimeRecordTests {
    private func record(
        protocols: UInt8 = PortForwardRuntimeRecord.tcp, enabled: Bool = true, external: Bool = false
    ) -> PortForwardRuntimeRecord {
        PortForwardRuntimeRecord(
            id: 7, hostPort: 8080, guestPort: 80, protocols: protocols, enabled: enabled, external: external)
    }

    private func status(
        _ protocols: UInt8 = PortForwardRuntimeRecord.tcp, enabled: Bool = true, error: Int32 = 0, failed: UInt8 = 0,
        listening: Bool = false, waiting: Bool = false
    ) -> PortForwardRuntimeStatus {
        PortForwardRuntimeStatus(
            record: record(protocols: protocols, enabled: enabled), error: error, failedProtocol: failed,
            listening: listening, waitingForResume: waiting)
    }

    // MARK: The record

    @Test func aForwardBecomesARecordWithItsSwitchAndItsAudience() throws {
        let forward = PortForward(
            transport: .tcpAndUdp, androidPort: 19132, devicePort: 29132, otherDevices: true, on: false)
        let made = try #require(PortForwardRuntimeRecord(forward, id: 3))
        #expect(
            made
                == PortForwardRuntimeRecord(
                    id: 3, hostPort: 29132, guestPort: 19132, protocols: 3, enabled: false, external: true))
        let tcp = try #require(PortForwardRuntimeRecord(PortForward(transport: .tcp, androidPort: 22), id: 1))
        let udp = try #require(PortForwardRuntimeRecord(PortForward(transport: .udp, androidPort: 53), id: 2))
        #expect(tcp.protocols == 1 && udp.protocols == 2)
        #expect(tcp.enabled && !tcp.external)
    }

    @Test func aPortOutsideTheRangeIsNoRecord() {
        for port in [0, -1, 65536] {
            #expect(PortForwardRuntimeRecord(PortForward(androidPort: 22, devicePort: port), id: 1) == nil)
            #expect(PortForwardRuntimeRecord(PortForward(androidPort: port, devicePort: 22), id: 1) == nil)
        }
        #expect(PortForwardRuntimeRecord(PortForward(androidPort: 65535, devicePort: 1), id: 1) != nil)
    }

    // MARK: What the runtime says of a forward

    @Test func aListeningForwardIsListeningAndAnOfflineOneIsNotServed() {
        #expect(status(listening: true).state == .listening)
        // Not installed: the network is not open, the gate is closed or the switch for all is off.
        #expect(status().state == .notServed)
        // Its own switch is off.
        #expect(status(enabled: false, error: EADDRINUSE).state == .notServed)
    }

    @Test func aBindRefusedIsReadWithTheProtocolThatFailed() {
        #expect(status(error: EADDRINUSE, failed: 1).state == .failed(.inUse(.tcp)))
        #expect(status(3, error: EADDRINUSE, failed: 2).state == .failed(.inUse(.udp)))
        #expect(status(3, error: EADDRINUSE, failed: 1).state == .failed(.inUse(.tcp)))
        #expect(status(2, error: EACCES, failed: 2).state == .failed(.notAllowed(.udp)))
        #expect(status(error: EPERM, failed: 1).state == .failed(.notAllowed(.tcp)))
        #expect(status(error: EIO, failed: 1).state == .failed(.other(.tcp)))
        // No half named: a reason about a bind names one protocol, and any other error the forward's own.
        #expect(status(3, error: EADDRINUSE).state == .failed(.inUse(.tcp)))
        #expect(status(3, error: EIO).state == .failed(.other(.tcpAndUdp)))
        #expect(status(2, error: EADDRINUSE).state == .failed(.inUse(.udp)))
    }

    @Test func aListeningForwardIsWorkingWhateverErrnoItStillCarries() {
        for protocols in [UInt8(1), 2, 3] {
            #expect(status(protocols, error: EHOSTUNREACH, listening: true).state == .listening)
        }
        // One that does not listen reads its errno as a reason.
        #expect(status(2, error: EHOSTUNREACH, failed: 2).state == .failed(.other(.udp)))
    }

    @Test func aWakeNotConfirmedIsWaitingAndOutranksTheOthers() {
        #expect(status(error: EAGAIN, waiting: true).state == .failed(.waitingForResume))
        #expect(status(listening: true, waiting: true).state == .failed(.waitingForResume))
        // A forward that is off has nothing to wait for.
        #expect(status(enabled: false, error: EAGAIN, waiting: true).state == .notServed)
    }

    @Test func aChangeCommittedBeforeItsBindIsSettlingAndReadsNothingToReport() {
        let committed = status(error: EAGAIN)
        #expect(committed.isSettling)
        #expect(committed.state == .notServed)
        #expect(!status(error: EAGAIN, waiting: true).isSettling)
        #expect(!status(enabled: false, error: EAGAIN).isSettling)
        #expect(!status(listening: true).isSettling)
        #expect(!status(error: EADDRINUSE, failed: 1).isSettling)
    }

    // MARK: How a request ends

    @Test func aZeroResultIsAppliedWhateverTheStateSays() {
        #expect(PortForwardRuntimeAnswer.outcome(result: 0, detail: nil, transport: .tcp) == .applied)
        // A forward turned on whose bind was refused is committed: its reason is in the states.
        let refused = status(error: EADDRINUSE, failed: 1)
        #expect(PortForwardRuntimeAnswer.outcome(result: 0, detail: refused, transport: .tcp) == .applied)
    }

    @Test func aRefusedBindIsRefusedWithItsReasonAndTheProtocol() {
        let udpHalf = status(3, error: EADDRINUSE, failed: 2)
        #expect(
            PortForwardRuntimeAnswer.outcome(result: -EADDRINUSE, detail: udpHalf, transport: .tcpAndUdp)
                == .refused(.inUse(.udp)))
        // The runtime's own check names no half: one protocol is named.
        #expect(
            PortForwardRuntimeAnswer.outcome(result: -EADDRINUSE, detail: nil, transport: .tcpAndUdp)
                == .refused(.inUse(.tcp)))
        #expect(
            PortForwardRuntimeAnswer.outcome(result: -EACCES, detail: nil, transport: .tcp) == .refused(.notAllowed(.tcp)))
        #expect(
            PortForwardRuntimeAnswer.outcome(result: -EPERM, detail: nil, transport: .udp) == .refused(.notAllowed(.udp)))
    }

    @Test func everyOtherRefusalIsTheForwardsOwnOtherError() {
        for errno in [ESTALE, ENOSPC, EEXIST, EINVAL, ENODEV, ENOTSUP, EIO] {
            #expect(
                PortForwardRuntimeAnswer.outcome(result: -errno, detail: nil, transport: .tcpAndUdp)
                    == .refused(.other(.tcpAndUdp)), "errno \(errno)")
        }
    }

    @Test func aRequestWithNoAnswerOrACancelledRunIsExpired() {
        #expect(PortForwardRuntimeAnswer.outcome(result: -ETIMEDOUT, detail: nil, transport: .tcp) == .expired)
        #expect(PortForwardRuntimeAnswer.outcome(result: -ECANCELED, detail: nil, transport: .tcp) == .expired)
    }

    // MARK: The numbers

    @Test func theRuntimesNumbersAreNeverZeroAndNeverReused() {
        var book = PortForwardRuntimeBook()
        let first = UUID(), second = UUID()
        let a = book.allocate(), b = book.allocate()
        #expect(a == 1 && b == 2)
        book.bind(first, to: a)
        book.bind(second, to: b)
        #expect(book.id(of: first) == a && book.forward(withID: b) == second)
        book.release(first)
        #expect(book.id(of: first) == nil && book.forward(withID: a) == nil)
        #expect(book.allocate() == 3, "a released number is not given again")
        book.releaseAll()
        #expect(book.id(of: second) == nil && book.forward(withID: b) == nil)
        #expect(book.allocate() == 4)
    }
}

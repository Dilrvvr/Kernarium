// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// A forward as the runtime holds it (runtime API 63). The runtime names a
/// forward by a number of its own that is never zero, and knows no name; the
/// application keeps the two apart (`PortForwardRuntimeBook`).
public struct PortForwardRuntimeRecord: Equatable, Sendable {
    public static let tcp: UInt8 = 1
    public static let udp: UInt8 = 2

    public var id: UInt64
    /// The port on this device.
    public var hostPort: UInt16
    /// The port in Android.
    public var guestPort: UInt16
    /// `tcp`, `udp`, or both.
    public var protocols: UInt8
    public var enabled: Bool
    /// Bound on every IPv4 address of this device, not on its loopback address.
    public var external: Bool

    public init(
        id: UInt64, hostPort: UInt16, guestPort: UInt16, protocols: UInt8, enabled: Bool, external: Bool
    ) {
        self.id = id
        self.hostPort = hostPort
        self.guestPort = guestPort
        self.protocols = protocols
        self.enabled = enabled
        self.external = external
    }

    /// The record for `forward` under `id`; nil for a port the runtime cannot
    /// hold. The forward's own switch is the record's `enabled`: the switch for
    /// all is the runtime's own, and is not part of a record.
    public init?(_ forward: PortForward, id: UInt64) {
        guard let host = Self.port(forward.devicePort), let guest = Self.port(forward.androidPort) else {
            return nil
        }
        self.init(
            id: id, hostPort: host, guestPort: guest,
            protocols: (forward.transport.includesTCP ? Self.tcp : 0) | (forward.transport.includesUDP ? Self.udp : 0),
            enabled: forward.on, external: forward.otherDevices)
    }

    private static func port(_ value: Int) -> UInt16? {
        PortForwardLimits.ports.contains(value) ? UInt16(value) : nil
    }

    /// The protocols the record carries, as the forward names them.
    var transport: PortForwardTransport {
        switch protocols {
        case Self.udp: .udp
        case Self.tcp | Self.udp: .tcpAndUdp
        default: .tcp
        }
    }
}

/// What the runtime says one of its forwards is doing.
public struct PortForwardRuntimeStatus: Equatable, Sendable {
    public var record: PortForwardRuntimeRecord
    /// A positive errno, or zero. `EAGAIN` is a bind not yet made, or, with
    /// `waitingForResume`, an Android whose wake the last resume did not confirm.
    public var error: Int32
    /// The protocol the error belongs to (`PortForwardRuntimeRecord.tcp` or
    /// `.udp`); zero when the error is not one protocol's.
    public var failedProtocol: UInt8
    public var listening: Bool
    public var waitingForResume: Bool

    public init(
        record: PortForwardRuntimeRecord, error: Int32 = 0, failedProtocol: UInt8 = 0, listening: Bool = false,
        waitingForResume: Bool = false
    ) {
        self.record = record
        self.error = error
        self.failedProtocol = failedProtocol
        self.listening = listening
        self.waitingForResume = waitingForResume
    }

    /// The half that failed, or the forward's own protocols when the runtime
    /// names none. With `oneProtocol`, a forward of both with no half named
    /// reads TCP: a reason about a bind names one protocol.
    func failedTransport(oneProtocol: Bool) -> PortForwardTransport {
        switch failedProtocol {
        case PortForwardRuntimeRecord.tcp: return .tcp
        case PortForwardRuntimeRecord.udp: return .udp
        default:
            let whole = record.transport
            return oneProtocol && whole == .tcpAndUdp ? .tcp : whole
        }
    }

    /// What the screens show of the forward.
    public var state: PortForwardState {
        if !record.enabled { return .notServed }
        if waitingForResume { return .failed(.waitingForResume) }
        if listening { return .listening }
        switch error {
        case 0: return .notServed
        // A change committed before the runtime's loopback bind: it is read
        // again after the bind (`isSettling`), and is nothing to report until then.
        case EAGAIN: return .notServed
        case EADDRINUSE: return .failed(.inUse(failedTransport(oneProtocol: true)))
        case EACCES, EPERM: return .failed(.notAllowed(failedTransport(oneProtocol: true)))
        default: return .failed(.other(failedTransport(oneProtocol: false)))
        }
    }

    /// A change the runtime committed whose bind it has not made yet: a
    /// narrowing, which never waits for its loopback bind.
    public var isSettling: Bool {
        record.enabled && !listening && !waitingForResume && error == EAGAIN
    }
}

/// How the runtime answers a request, as the application reads it.
public enum PortForwardRuntimeAnswer {
    /// The outcome of a change or of the switch for all: `result` is the
    /// runtime's, zero for applied and a negative errno otherwise, and `detail`
    /// what the runtime says of the forward when it said anything.
    public static func outcome(
        result: Int32, detail: PortForwardRuntimeStatus?, transport: PortForwardTransport
    ) -> PortForwardOutcome {
        if result == 0 { return .applied }
        func half(oneProtocol: Bool) -> PortForwardTransport {
            detail?.failedTransport(oneProtocol: oneProtocol)
                ?? (oneProtocol && transport == .tcpAndUdp ? .tcp : transport)
        }
        switch -result {
        // The request found no answer in its bound, or the run it belonged to
        // ended or the gate closed under it: nothing was applied.
        case ETIMEDOUT, ECANCELED: return .expired
        case EADDRINUSE: return .refused(.inUse(half(oneProtocol: true)))
        // Also the automation runtime's refusal of an unauthorized adb forward.
        case EACCES, EPERM: return .refused(.notAllowed(half(oneProtocol: true)))
        default: return .refused(.other(half(oneProtocol: false)))
        }
    }
}

/// The numbers the runtime knows the forwards by, for one run of the
/// application. The runtime's number is never zero and is never reused.
public struct PortForwardRuntimeBook: Equatable, Sendable {
    private var next: UInt64 = 1
    private var ids: [UUID: UInt64] = [:]
    private var forwards: [UInt64: UUID] = [:]

    public init() {}

    /// A number no forward has had.
    public mutating func allocate() -> UInt64 {
        defer { next += 1 }
        return next
    }

    public func id(of forward: UUID) -> UInt64? { ids[forward] }
    public func forward(withID id: UInt64) -> UUID? { forwards[id] }

    public mutating func bind(_ forward: UUID, to id: UInt64) {
        ids[forward] = id
        forwards[id] = forward
    }

    public mutating func release(_ forward: UUID) {
        if let id = ids.removeValue(forKey: forward) { forwards[id] = nil }
    }

    /// Forgets every forward; numbers already used stay used.
    public mutating func releaseAll() {
        ids = [:]
        forwards = [:]
    }
}

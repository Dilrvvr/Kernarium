// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Why a forward that is on does not listen, as the runtime reports it. The
/// protocol is the half that failed, so a TCP and UDP forward says which.
public enum PortForwardFailure: Equatable, Sendable {
    /// Another app, or the system, holds the protocol and port on this device.
    case inUse(PortForwardTransport)
    /// iOS does not let apps use the port.
    case notAllowed(PortForwardTransport)
    /// The last resume did not confirm Android's wake.
    case waitingForResume
    /// Any other error, a listener iOS took back included; an expired request
    /// reads this too.
    case other(PortForwardTransport)
}

/// What one forward is doing now, read from the runtime.
public enum PortForwardState: Equatable, Sendable {
    /// Nothing to say: the forward is off, the switch for all is off, or the
    /// run is not in a state that serves forwards.
    case notServed
    case listening
    case failed(PortForwardFailure)

    /// Open connections can exist: a restart would end them.
    public var isServed: Bool {
        switch self {
        case .notServed, .failed(.waitingForResume): false
        case .listening, .failed: true
        }
    }
}

/// One request to the runtime. A forward's request carries its stored values
/// and the wanted ones (none before for an Add, none after for a Delete); the
/// switch for all is the one request that covers every forward.
public struct PortForwardRequest: Equatable, Sendable {
    public enum Change: Equatable, Sendable {
        case forward(before: PortForward?, after: PortForward?)
        case all(on: Bool)
    }

    public let id: UUID
    public let change: Change

    public init(id: UUID = UUID(), change: Change) {
        self.id = id
        self.change = change
    }
}

/// How the runtime settled a request. The app saves exactly what an applied
/// request carried, and nothing of a refused or expired one.
public enum PortForwardOutcome: Equatable, Sendable {
    /// Applied; a forward that is on and was not bound shows its reason in the
    /// states.
    case applied
    case refused(PortForwardFailure)
    /// No answer within the runtime's bound.
    case expired
}

/// What the Settings entry says of the feature, and its second line.
public struct PortForwardSummary: Equatable, Sendable {
    public enum Value: Equatable, Sendable {
        case none
        case off
        case on(Int)
        case notWorking(Int)
    }

    public enum Audience: Equatable, Sendable {
        /// "{n} open to other devices".
        case openToOthers(Int)
        case thisDeviceOnly
    }

    public let value: Value
    /// The second line: only while some forward is on and the switch for all is on.
    public let audience: Audience?

    public init(forwards: [PortForward], allOn: Bool, states: [UUID: PortForwardState]) {
        let on = forwards.filter(\.on)
        guard !forwards.isEmpty else {
            value = .none
            audience = nil
            return
        }
        guard allOn, !on.isEmpty else {
            value = .off
            audience = nil
            return
        }
        func failing(_ forward: PortForward) -> Bool {
            if case .failed = states[forward.id] ?? .notServed { return true }
            return false
        }
        let broken = on.filter(failing).count
        value = broken > 0 ? .notWorking(broken) : .on(on.count)
        // Bound for other devices: listening.
        func boundForOthers(_ forward: PortForward) -> Bool {
            forward.otherDevices && states[forward.id] == .listening
        }
        let open = on.filter(boundForOthers).count
        audience = open > 0 ? .openToOthers(open) : .thisDeviceOnly
    }
}

/// What the list and the page show of one forward now.
public struct PortForwardStatus: Equatable, Sendable {
    public let forward: PortForward
    public let state: PortForwardState
    public let allOn: Bool

    public init(forward: PortForward, state: PortForwardState, allOn: Bool) {
        self.forward = forward
        self.state = state
        self.allOn = allOn
    }

    /// The reason in red: only for a forward that is on, while the switch for
    /// all is on.
    public var failure: PortForwardFailure? {
        guard allOn, forward.on, case .failed(let failure) = state else { return nil }
        return failure
    }
}

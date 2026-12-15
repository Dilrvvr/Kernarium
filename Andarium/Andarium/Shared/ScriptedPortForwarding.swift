// SPDX-License-Identifier: GPL-2.0-or-later

#if DEBUG || ANDARIUM_PREVIEW

import AndariumCore
import Foundation

/// Port forwarding's runtime half, played: the Simulator preview's, and the
/// probe session's and the tests'. It answers as the runtime is specified to:
/// a request settles as applied, refused or expired; a forward that is on and
/// cannot bind reads its reason; the list is changed only by an applied
/// request. A bind is refused for a port on this device that `busyPorts` or
/// `notAllowedPorts` names.
@MainActor
final class ScriptedPortForwarding: PortForwardingSource {
    private(set) var forwards: [PortForward]
    private(set) var allOn: Bool
    /// Android runs, so the forwards that are on are installed.
    var serving = true
    /// The last resume did not confirm Android's wake.
    var waitingForResume = false
    /// This device's Wi-Fi address; nil without one.
    var wifiAddress: String? = SessionState.previewAddress
    /// A port on this device that another app holds, with the protocol it holds.
    var busyPorts: [Int: PortForwardTransport] = [:]
    /// A port on this device that iOS does not let apps use.
    var notAllowedPorts: Set<Int> = []
    /// The answer for every request in place of its own, when set.
    var outcomeOverride: PortForwardOutcome?
    /// How long each request takes.
    var delay = Duration.milliseconds(60)
    private(set) var requests: [PortForwardRequest] = []
    private(set) var checks = 0
    /// The forwards and the switch the model handed over, one entry for each start.
    private(set) var handed: [(forwards: [PortForward], on: Bool)] = []

    init(forwards: [PortForward] = [], allOn: Bool = true) {
        self.forwards = forwards
        self.allOn = allOn
    }

    /// Four forwards that show every kind of line: a web server open to other
    /// devices, a game server on both protocols that is off, a forward whose
    /// port another app holds, and one with no name.
    static let sampleForwards = [
        PortForward(name: "Web server", transport: .tcp, androidPort: 8080, otherDevices: true),
        PortForward(name: "Game server", transport: .tcpAndUdp, androidPort: 19132, otherDevices: true, on: false),
        PortForward(name: "SSH", transport: .tcp, androidPort: 22, devicePort: 2222),
        PortForward(transport: .udp, androidPort: 5353, devicePort: 5354),
    ]

    func setPortForwards(_ forwards: [PortForward], on: Bool) {
        handed.append((forwards, on))
        self.forwards = forwards
        allOn = on
    }

    func portForwardStates() -> [UUID: PortForwardState] {
        var states: [UUID: PortForwardState] = [:]
        for forward in forwards { states[forward.id] = state(of: forward) }
        return states
    }

    func checkPortForwards() async -> Bool {
        checks += 1
        return true
    }

    func requestPortForward(_ request: PortForwardRequest) async -> PortForwardOutcome {
        requests.append(request)
        try? await Task.sleep(for: delay)
        if let outcomeOverride { return outcomeOverride }
        switch request.change {
        case .all(let on):
            allOn = on
            return .applied
        case .forward(let before, .none):
            if let before { forwards.removeAll { $0.id == before.id } }
            return .applied
        case .forward(let before, .some(let after)):
            if let failure = bindFailure(of: after), after.on, allOn, serving, refuses(failure, before: before, after: after) {
                return .refused(failure)
            }
            if let index = forwards.firstIndex(where: { $0.id == after.id }) {
                forwards[index] = after
            } else {
                forwards.append(after)
            }
            return .applied
        }
    }

    /// A request for a forward that is on and must bind is refused when the bind
    /// is new; a switch turned on is applied and reads its reason, and so is a
    /// change that only takes "Other devices can connect" away.
    private func refuses(_ failure: PortForwardFailure, before: PortForward?, after: PortForward) -> Bool {
        guard let before else { return true }
        if !before.on { return false }
        let narrowsOnly = before.otherDevices && !after.otherDevices
            && before.devicePort == after.devicePort && before.androidPort == after.androidPort
            && before.transport == after.transport
        if narrowsOnly { return false }
        return before.devicePort != after.devicePort || before.transport != after.transport
            || before.otherDevices != after.otherDevices
    }

    private func bindFailure(of forward: PortForward) -> PortForwardFailure? {
        if notAllowedPorts.contains(forward.devicePort) {
            return .notAllowed(forward.transport.includesTCP ? .tcp : .udp)
        }
        if let held = busyPorts[forward.devicePort] {
            switch (held, forward.transport) {
            case (.tcp, .udp), (.udp, .tcp): break
            default: return .inUse(held == .tcpAndUdp ? (forward.transport.includesTCP ? .tcp : .udp) : held)
            }
        }
        return nil
    }

    private func state(of forward: PortForward) -> PortForwardState {
        guard allOn, forward.on, serving else { return .notServed }
        if waitingForResume { return .failed(.waitingForResume) }
        if let failure = bindFailure(of: forward) { return .failed(failure) }
        return .listening
    }
}

#endif

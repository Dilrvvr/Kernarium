// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The words port forwarding says that depend on a forward's values: its
/// name, its rule, why it does not work, why a change is refused, and what
/// the Settings entry says. The fixed words of the screens are in the views.
/// A port is written as the digits it is, never with a grouping separator.
public enum PortForwardWords {
    /// The forward without a name, and the placeholder of its Name field.
    public static func unnamed(port: Int) -> String {
        String(localized: "Port \(String(port))", bundle: .module)
    }

    /// The Protocol picker's words.
    public static func protocolName(_ transport: PortForwardTransport) -> String {
        switch transport {
        case .tcp: String(localized: "TCP", bundle: .module)
        case .udp: String(localized: "UDP", bundle: .module)
        case .tcpAndUdp: String(localized: "TCP and UDP", bundle: .module)
        }
    }

    /// The list's second line: the port on this device, then the port in Android.
    public static func rule(_ forward: PortForward) -> String {
        let device = String(forward.devicePort), android = String(forward.androidPort)
        switch forward.transport {
        case .tcp: return String(localized: "TCP \(device) \u{2192} \(android)", bundle: .module)
        case .udp: return String(localized: "UDP \(device) \u{2192} \(android)", bundle: .module)
        case .tcpAndUdp: return String(localized: "TCP+UDP \(device) \u{2192} \(android)", bundle: .module)
        }
    }

    /// The rule as VoiceOver reads it.
    public static func spokenRule(_ forward: PortForward) -> String {
        let device = String(forward.devicePort), android = String(forward.androidPort)
        switch forward.transport {
        case .tcp: return String(localized: "TCP, port \(device) to port \(android)", bundle: .module)
        case .udp: return String(localized: "UDP, port \(device) to port \(android)", bundle: .module)
        case .tcpAndUdp: return String(localized: "TCP and UDP, port \(device) to port \(android)", bundle: .module)
        }
    }

    /// Why a forward that is on does not work. `devicePort` is the forward's
    /// port on this device.
    public static func reason(_ failure: PortForwardFailure, devicePort: Int) -> String {
        let port = String(devicePort)
        switch failure {
        case .inUse(let transport):
            let name = protocolName(transport)
            return String(localized: "\(name) port \(port) is already in use on this device.", bundle: .module)
        case .notAllowed(let transport):
            let name = protocolName(transport)
            return String(localized: "iOS does not let apps use \(name) port \(port).", bundle: .module)
        case .waitingForResume:
            return String(localized: "Waiting for Android to resume.", bundle: .module)
        case .other(let transport):
            let name = protocolName(transport)
            return String(localized: "\(name) port \(port) could not be opened.", bundle: .module)
        }
    }

    /// Why a typed forward is refused, shown under its field.
    public static func refusal(_ refusal: PortForwardRefusal) -> String {
        switch refusal {
        case .portRange:
            return String(localized: "Enter a port from 1 to 65535.", bundle: .module)
        case .reservedPort:
            return String(localized: "Port 5555 is reserved for ADB over network.", bundle: .module)
        case .deviceTaken(let name, let transport, let port):
            let kind = protocolName(transport), digits = String(port)
            return String(localized: "\u{201C}\(name)\u{201D} already uses \(kind) port \(digits) on this device.", bundle: .module)
        case .androidUDPTaken(let name, let port):
            let digits = String(port)
            return String(localized: "\u{201C}\(name)\u{201D} already forwards UDP to port \(digits) in Android.", bundle: .module)
        case .limit:
            return String(localized: "You can have up to 16 forwards.", bundle: .module)
        }
    }

    /// The Settings entry's value.
    public static func value(_ value: PortForwardSummary.Value) -> String {
        switch value {
        case .none: String(localized: "None", bundle: .module)
        case .off: String(localized: "Off", bundle: .module)
        case .on(let count): String(localized: "\(count) on", bundle: .module)
        case .notWorking(let count): String(localized: "\(count) not working", bundle: .module)
        }
    }
}

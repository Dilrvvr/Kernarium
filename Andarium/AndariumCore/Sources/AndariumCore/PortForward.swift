// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a forward carries into Android: one protocol, or both as a single
/// forward whose two listeners are installed together or not at all.
public enum PortForwardTransport: String, Codable, CaseIterable, Hashable, Sendable {
    case tcp
    case udp
    case tcpAndUdp

    /// Whether the forward has a TCP listener.
    public var includesTCP: Bool { self != .udp }
    /// Whether the forward has a UDP listener.
    public var includesUDP: Bool { self != .tcp }
}

/// The limits of the feature: the checks and the stored record share them.
public enum PortForwardLimits {
    /// Forwards a guest keeps.
    public static let maximumForwards = 16
    /// Both ports, in Android and on this device.
    public static let ports = 1...65535
    /// The port on this device that ADB over network listens on, for TCP.
    public static let reservedDevicePort = Int(AdbNetworkBridge.defaultPort)
}

/// One forward: a port on this device that carries into a port in Android.
/// The record the guest keeps (`Guest.portForwards`). A forward's identity is
/// its `id`; the runtime and the screens find it by that.
public struct PortForward: Equatable, Hashable, Codable, Identifiable, Sendable {
    public var id: UUID
    /// Free text; empty is none, and the forward is then called by its port.
    public var name: String
    public var transport: PortForwardTransport
    public var androidPort: Int
    public var devicePort: Int
    /// Other devices can connect: the listener is on every IPv4 address of this
    /// device, not on its loopback address alone.
    public var otherDevices: Bool
    /// The forward's own switch.
    public var on: Bool

    public init(
        id: UUID = UUID(), name: String = "", transport: PortForwardTransport = .tcp, androidPort: Int,
        devicePort: Int? = nil, otherDevices: Bool = false, on: Bool = true
    ) {
        self.id = id
        self.name = name
        self.transport = transport
        self.androidPort = androidPort
        self.devicePort = devicePort ?? androidPort
        self.otherDevices = otherDevices
        self.on = on
    }

    private enum CodingKeys: String, CodingKey {
        case id, name, transport = "protocol", androidPort, devicePort, otherDevices, on
    }

    /// A stored forward is read as tolerantly as a switch can be: a missing or
    /// damaged name is none, and a missing or damaged "other devices" or "on"
    /// is off, so damage never widens a forward or turns it on. A protocol or
    /// port that cannot be read fails the entry (`PortForwardRecord` drops it).
    public init(from decoder: Decoder) throws {
        let values = try decoder.container(keyedBy: CodingKeys.self)
        id = (try? values.decodeIfPresent(UUID.self, forKey: .id)) ?? UUID()
        name = (try? values.decodeIfPresent(String.self, forKey: .name)) ?? ""
        transport = try values.decode(PortForwardTransport.self, forKey: .transport)
        androidPort = try values.decode(Int.self, forKey: .androidPort)
        devicePort = try values.decodeIfPresent(Int.self, forKey: .devicePort) ?? androidPort
        otherDevices = (try? values.decodeIfPresent(Bool.self, forKey: .otherDevices)) ?? false
        on = (try? values.decodeIfPresent(Bool.self, forKey: .on)) ?? false
    }

    /// What the list and the page call it: the name, or the port on this device.
    public var displayName: String {
        name.isEmpty ? PortForwardWords.unnamed(port: devicePort) : name
    }

    /// The forward with its own switch or its audience changed: what the
    /// switches ask of the runtime.
    public func with(on: Bool? = nil, otherDevices: Bool? = nil) -> PortForward {
        var copy = self
        if let on { copy.on = on }
        if let otherDevices { copy.otherDevices = otherDevices }
        return copy
    }

    /// Whether changing this forward into `other` takes its listeners down
    /// and binds them again: a port, the protocol or who can connect. A new
    /// name alone does not (`PortForwardDraft`).
    public func restarts(becoming other: PortForward) -> Bool {
        androidPort != other.androidPort || devicePort != other.devicePort
            || transport != other.transport || otherDevices != other.otherDevices
    }

    /// The address a client on this device connects to.
    public var loopbackAddress: String { "127.0.0.1:\(devicePort)" }
}

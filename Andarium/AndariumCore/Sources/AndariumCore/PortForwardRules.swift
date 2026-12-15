// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import os

/// The field a refusal concerns, which shows its reason under it.
public enum PortForwardField: Equatable, Sendable {
    case androidPort, devicePort
}

/// Why a forward cannot be had, found before anything is asked of the runtime.
public enum PortForwardRefusal: Error, Equatable, Sendable {
    /// A port outside 1 to 65535, or an empty port in Android.
    case portRange(PortForwardField)
    /// TCP on this device's port 5555, which ADB over network keeps.
    case reservedPort
    /// Another forward holds the protocol and port on this device; `transport`
    /// is the protocol they share.
    case deviceTaken(name: String, transport: PortForwardTransport, port: Int)
    /// Another forward already carries UDP to the port in Android.
    case androidUDPTaken(name: String, port: Int)
    /// The guest has its 16.
    case limit

    /// The field the reason shows under; nil for the limit, which the list says.
    public var field: PortForwardField? {
        switch self {
        case .portRange(let field): field
        case .reservedPort, .deviceTaken: .devicePort
        case .androidUDPTaken: .androidPort
        case .limit: nil
        }
    }

    /// A short name for the log, which never holds a forward's name.
    var code: String {
        switch self {
        case .portRange(let field): field == .androidPort ? "android port out of range" : "device port out of range"
        case .reservedPort: "reserved port"
        case .deviceTaken: "port on this device taken"
        case .androidUDPTaken: "UDP port in Android taken"
        case .limit: "over the limit"
        }
    }
}

/// The rules every stored and every typed forward answers to.
public enum PortForwardRules {
    /// Why `candidate` cannot join `others` (the guest's other forwards, the one
    /// being edited left out), or nil. A candidate is a new forward when it is
    /// not in `others` by id and `others` is full (`isNew`).
    public static func refusal(of candidate: PortForward, among others: [PortForward], isNew: Bool = false) -> PortForwardRefusal? {
        if !PortForwardLimits.ports.contains(candidate.androidPort) { return .portRange(.androidPort) }
        if !PortForwardLimits.ports.contains(candidate.devicePort) { return .portRange(.devicePort) }
        if candidate.transport.includesTCP, candidate.devicePort == PortForwardLimits.reservedDevicePort { return .reservedPort }
        for other in others where other.id != candidate.id {
            if candidate.devicePort == other.devicePort {
                if candidate.transport.includesTCP, other.transport.includesTCP {
                    return .deviceTaken(name: other.displayName, transport: .tcp, port: other.devicePort)
                }
                if candidate.transport.includesUDP, other.transport.includesUDP {
                    return .deviceTaken(name: other.displayName, transport: .udp, port: other.devicePort)
                }
            }
        }
        if candidate.transport.includesUDP {
            for other in others where other.id != candidate.id && other.transport.includesUDP && other.androidPort == candidate.androidPort {
                return .androidUDPTaken(name: other.displayName, port: other.androidPort)
            }
        }
        if isNew, others.count >= PortForwardLimits.maximumForwards { return .limit }
        return nil
    }
}

/// The two keys of the guest's record, read with the tolerance a stored value
/// needs: a throw here would fail the whole guest's load, and Repair then resets
/// every choice (`Guest.init(from:)`).
public enum PortForwardRecord {
    private static let log = Logger(subsystem: "Andarium", category: "port-forwarding")

    /// One entry of the stored list, which never throws: an entry that cannot be
    /// read is nil and dropped.
    struct Entry: Decodable {
        let forward: PortForward?

        init(from decoder: Decoder) {
            forward = try? PortForward(from: decoder)
        }
    }

    /// The list and the switch for all that a record holds.
    /// - `entries`: the stored entries, nil for each one that could not be read;
    ///   empty when the key is missing or unreadable.
    /// - `listKeyPresent`: the `portForwards` key is there, whatever it holds.
    /// - `switchValue`: the `portForwardingOn` key's value; nil when it is
    ///   missing. An unreadable one is passed as `false`.
    ///
    /// The switch rule: both keys missing is a record from before the feature
    /// (an empty list, on); the list present with no switch is damage, and
    /// damage never opens a forward (off).
    static func resolve(entries: [PortForward?], listKeyPresent: Bool, switchValue: Bool?) -> (forwards: [PortForward], on: Bool) {
        var kept: [PortForward] = []
        for (index, entry) in entries.enumerated() {
            guard let entry else {
                log.notice("dropped a stored port forward at \(index, privacy: .public): unreadable")
                continue
            }
            // A forward is its `id`: a damaged record that holds one twice keeps the first valid entry.
            if kept.contains(where: { $0.id == entry.id }) {
                log.notice("dropped a stored port forward at \(index, privacy: .public): duplicate identity")
                continue
            }
            if let reason = PortForwardRules.refusal(of: entry, among: kept, isNew: true) {
                log.notice("dropped a stored port forward at \(index, privacy: .public): \(reason.code, privacy: .public)")
                continue
            }
            kept.append(entry)
        }
        return (kept, switchValue ?? !listKeyPresent)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a forward's page or the add sheet holds while the person types: the
/// fields as text, and "Other devices can connect" turned on and not yet
/// applied. Nothing of it reaches the runtime or the record until the
/// checkmark (or Add) turns it into a forward.
public struct PortForwardDraft: Equatable, Sendable {
    public var name: String
    public var transport: PortForwardTransport
    public var androidPortText: String
    /// Empty means the same as the port in Android.
    public var devicePortText: String
    public var otherDevices: Bool

    /// A new forward: TCP, empty ports, this device only.
    public init() {
        name = ""
        transport = .tcp
        androidPortText = ""
        devicePortText = ""
        otherDevices = false
    }

    /// The fields of a stored forward; a port on this device that equals the
    /// port in Android shows empty, as "Same".
    public init(_ forward: PortForward) {
        name = forward.name
        transport = forward.transport
        androidPortText = String(forward.androidPort)
        devicePortText = forward.devicePort == forward.androidPort ? "" : String(forward.devicePort)
        otherDevices = forward.otherDevices
    }

    private static func port(_ text: String) -> Int? {
        Int(text.trimmingCharacters(in: .whitespaces))
    }

    private var trimmedName: String { name.trimmingCharacters(in: .whitespacesAndNewlines) }

    /// The port in Android as typed; nil when empty or not a number.
    public var androidPort: Int? { Self.port(androidPortText) }

    /// The port on this device: the same as Android's when empty; nil when the
    /// text is not a number or the port in Android is missing.
    public var devicePort: Int? {
        devicePortText.trimmingCharacters(in: .whitespaces).isEmpty ? androidPort : Self.port(devicePortText)
    }

    /// Add is offered once the port in Android is a port.
    public var canAdd: Bool {
        guard let androidPort else { return false }
        return PortForwardLimits.ports.contains(androidPort)
    }

    /// The forward the draft asks for, or why it cannot be had. `others` are the
    /// guest's other forwards; `stored` is the forward being edited, which keeps
    /// its identity and its switch. A new forward is on.
    public func resolve(editing stored: PortForward?, among others: [PortForward]) -> Result<PortForward, PortForwardRefusal> {
        guard let androidPort else { return .failure(.portRange(.androidPort)) }
        let devicePortText = devicePortText.trimmingCharacters(in: .whitespaces)
        if !devicePortText.isEmpty, devicePort == nil { return .failure(.portRange(.devicePort)) }
        let forward = PortForward(
            id: stored?.id ?? UUID(), name: trimmedName, transport: transport, androidPort: androidPort,
            devicePort: devicePort ?? androidPort, otherDevices: otherDevices, on: stored?.on ?? true)
        let others = others.filter { $0.id != forward.id }
        if let refusal = PortForwardRules.refusal(of: forward, among: others, isNew: stored == nil) { return .failure(refusal) }
        return .success(forward)
    }

    /// The draft is not what is stored.
    public func differs(from stored: PortForward) -> Bool {
        trimmedName != stored.name || fieldsDiffer(from: stored) || otherDevices != stored.otherDevices
    }

    /// The protocol or a port is not what is stored: applying restarts a served
    /// forward. A port that cannot be read counts, as applying it is refused.
    public func fieldsDiffer(from stored: PortForward) -> Bool {
        transport != stored.transport || androidPort != stored.androidPort || devicePort != stored.devicePort
    }

    /// "Other devices can connect" is turned on in the draft and not stored:
    /// the switch shows on and waits for the checkmark.
    public func turnsOnOtherDevices(from stored: PortForward) -> Bool {
        otherDevices && !stored.otherDevices
    }

    /// Applying would restart the forward: a port, the protocol or who can
    /// connect changed. A new name alone does not.
    public func restarts(_ stored: PortForward) -> Bool {
        fieldsDiffer(from: stored) || otherDevices != stored.otherDevices
    }

    /// The draft changes the name and nothing else: saved with no request.
    public func isNameOnly(_ stored: PortForward) -> Bool {
        differs(from: stored) && !restarts(stored)
    }
}

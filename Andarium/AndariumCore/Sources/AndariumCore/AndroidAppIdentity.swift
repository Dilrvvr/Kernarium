// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a Home Screen icon, a Shortcuts action or a Spotlight entry of an
/// Android app names: the app's launcher activity and the virtual machine it
/// was made in. The ordinary virtual machine's entries are the bare
/// `package/class` every earlier version made, so they stay valid and belong to
/// it; another virtual machine's carry its identifier in front,
/// `<id>:package/class` (no package or class name holds a colon).
public struct AndroidAppIdentity: Hashable, Sendable {
    /// nil for the ordinary virtual machine.
    public let owner: VirtualMachineID?
    public let component: AndroidComponent

    public init(owner: VirtualMachineID?, component: AndroidComponent) {
        self.owner = owner
        self.component = component
    }

    /// The identity an entity identifier names, or nil where it is none: a
    /// bare component, or an identifier and a colon in front of one.
    public init?(identifier: String) {
        if let colon = identifier.firstIndex(of: ":") {
            guard let owner = VirtualMachineID(String(identifier[..<colon])),
                  let component = AndroidComponent(identifier: String(identifier[identifier.index(after: colon)...]))
            else { return nil }
            self.init(owner: owner, component: component)
        } else {
            guard let component = AndroidComponent(identifier: identifier) else { return nil }
            self.init(owner: nil, component: component)
        }
    }

    public var identifier: String {
        owner.map { "\($0.rawValue):\(component.identifier)" } ?? component.identifier
    }
}

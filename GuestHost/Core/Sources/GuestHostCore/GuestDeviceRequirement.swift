// SPDX-License-Identifier: GPL-2.0-or-later

/// A hardware requirement that prevents the virtual machine from starting.
public enum GuestDeviceRequirement: Equatable, Sendable {
    case metal4

    public init?(supportsMetal4: Bool) {
        if supportsMetal4 { return nil }
        self = .metal4
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Whether this launch offers Bluetooth LE for the guest. Off, Bluetooth LE
/// does not exist for the application: no row names it, no session is made, no
/// Core Bluetooth manager is created (so iOS never asks for access), Android is
/// told nothing of it, and a guest's stored switch is neither read into
/// behaviour nor changed, as for a guest whose switch is off. The feature
/// exists behind this value for testing; a person who starts the application
/// from the Home screen cannot turn it on, and every shipped build is off.
public struct BluetoothLEAvailability: Equatable, Sendable {
    public var isOn: Bool

    public static let off = BluetoothLEAvailability(isOn: false)
    public static let on = BluetoothLEAvailability(isOn: true)

    public init(isOn: Bool) {
        self.isOn = isOn
    }

    /// The value a harness launch states (the application's launch setting,
    /// `ANDARIUM_BLUETOOTH_LE`): "on" is on, and no value or any other value
    /// is off.
    public init(launchValue: String?) {
        self.init(isOn: launchValue == "on")
    }
}

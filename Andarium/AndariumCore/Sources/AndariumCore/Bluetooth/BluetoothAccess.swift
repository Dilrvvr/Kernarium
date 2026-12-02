// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// How far the system lets Andarium use this device's Bluetooth radio, in the
/// terms the Bluetooth row needs. The application reads it from iOS; reading
/// it never shows a prompt.
public enum BluetoothAccess: Equatable, Sendable {
    /// The device has no Bluetooth to share (the Simulator).
    case unavailable
    /// iOS has not asked the person yet.
    case notDetermined
    /// Something other than the person forbids it (Screen Time, a profile).
    case restricted
    /// The person refused it, or took it away in Settings.
    case denied
    /// Andarium may use the radio.
    case allowed

    /// `authorization` is what Core Bluetooth says; `available` is whether the
    /// device has a radio the application may touch at all.
    public init(_ authorization: BluetoothAuthorization, available: Bool) {
        guard available else {
            self = .unavailable
            return
        }
        switch authorization {
        case .notDetermined: self = .notDetermined
        case .restricted: self = .restricted
        case .denied: self = .denied
        case .allowedAlways: self = .allowed
        }
    }

    /// Nothing can be used and the person has no question left to answer.
    public var refuses: Bool { self == .restricted || self == .denied }

    /// The person may turn Bluetooth on: there is a radio to share.
    public var offered: Bool { self != .unavailable }

    /// The start's word for it (`BluetoothStart`): only `allowed` lets a run
    /// ask for Bluetooth. A device with no Bluetooth is "not asked", which no
    /// start answers either.
    public var authorization: BluetoothAuthorization {
        switch self {
        case .unavailable, .notDetermined: .notDetermined
        case .restricted: .restricted
        case .denied: .denied
        case .allowed: .allowedAlways
        }
    }
}

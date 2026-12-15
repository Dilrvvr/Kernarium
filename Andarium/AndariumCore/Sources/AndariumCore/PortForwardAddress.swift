// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The addresses a forward is reached at, for the page's Address row, the
/// list's Copy Address and the list's footer. `wifi` is this device's Wi-Fi
/// address now (`LanAddress`), nil without one.
public struct PortForwardAddress: Equatable, Sendable {
    /// The address and port the row shows first and the list copies.
    public let primary: String
    /// Under a Wi-Fi address, where apps on this device connect.
    public let onThisDevice: String?

    /// - `forward`: the stored forward. A turn-on of "Other devices can connect"
    ///   that waits for the checkmark is not stored, so it never changes this.
    public init(_ forward: PortForward, wifi: String?) {
        let loopback = forward.loopbackAddress
        if forward.otherDevices, let wifi {
            primary = "\(wifi):\(forward.devicePort)"
            onThisDevice = loopback
        } else {
            primary = loopback
            onThisDevice = nil
        }
    }

    /// One copy item for each address shown.
    public var copyItems: [String] { [primary] + (onThisDevice.map { [$0] } ?? []) }
}

/// What the list's footers say, in the order they are shown.
public enum PortForwardListFooter: Equatable, Sendable {
    /// The Wi-Fi mark's explanation with the Wi-Fi address.
    case markOnWifi(String)
    /// The same without a Wi-Fi address.
    case markWithoutWifi
    /// The limit is reached, so Add is off.
    case atLimit

    /// The footers under the list. The mark is explained when a forward carries it.
    public static func lines(forwards: [PortForward], wifi: String?) -> [PortForwardListFooter] {
        var lines: [PortForwardListFooter] = []
        if forwards.contains(where: \.otherDevices) { lines.append(wifi.map { .markOnWifi($0) } ?? .markWithoutWifi) }
        if forwards.count >= PortForwardLimits.maximumForwards { lines.append(.atLimit) }
        return lines
    }
}

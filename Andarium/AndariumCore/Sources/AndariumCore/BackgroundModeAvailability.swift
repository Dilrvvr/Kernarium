// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Whether this launch offers the two background modes that keep Android
/// running behind the screen: Keep media playing (`BackgroundMode.media`) and
/// Picture in Picture (`BackgroundMode.pictureInPicture`). On, which is every
/// launch that does not say otherwise, they are offered where they work
/// (`BackgroundModeOffer`). Off, the only mode is Pause everywhere: nothing
/// names the others, and a guest's stored choice is neither read into
/// behaviour nor changed. Off is for tests; it is no setting a person has.
public struct BackgroundModeAvailability: Equatable, Sendable {
    public var isOn: Bool

    public static let off = BackgroundModeAvailability(isOn: false)
    public static let on = BackgroundModeAvailability(isOn: true)

    public init(isOn: Bool) {
        self.isOn = isOn
    }

    /// The value a harness launch states (the application's launch setting,
    /// `ANDARIUM_BACKGROUND_MODES`): "off" is off, and no value or any other
    /// value is on.
    public init(launchValue: String?) {
        self.init(isOn: launchValue != "off")
    }
}

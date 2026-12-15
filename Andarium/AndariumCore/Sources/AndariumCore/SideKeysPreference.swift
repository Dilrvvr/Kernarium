// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

/// Andarium's stored idle opacity, independent of its display options.
public struct SideKeysPreference {
    public static let key = "andarium.sideKeysIdleOpacity"
    public static let minimumIdleOpacity = EdgeControlsPreference.minimumIdleOpacity
    public static let defaultIdleOpacity = EdgeControlsPreference.defaultIdleOpacity
    public static let idleOpacityStep = EdgeControlsPreference.idleOpacityStep

    public typealias Launch = EdgeControlsPreference.Launch

    private let preference: EdgeControlsPreference

    public init(defaults: UserDefaults = .standard) {
        preference = EdgeControlsPreference(key: Self.key, defaults: defaults)
    }

    public var idleOpacity: Double { preference.idleOpacity }

    public func keep(_ opacity: Double) {
        preference.keep(opacity)
    }

    public func launch(automated: Bool) -> Launch {
        preference.launch(automated: automated)
    }

    public static func clampedIdleOpacity(_ opacity: Double) -> Double {
        EdgeControlsPreference.clampedIdleOpacity(opacity)
    }
}

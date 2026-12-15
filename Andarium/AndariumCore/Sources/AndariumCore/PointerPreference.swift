// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Whether the system pointer's clicks are the guest's touches
/// (Settings' "Use the pointer as touch"), kept for the install across
/// launches. A fresh install is off: Android sees a mouse.
public struct PointerPreference {
    /// The stored value's key in the defaults database.
    public static let key = "andarium.pointerAsTouch"

    private let defaults: UserDefaults

    public init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    /// The last value kept; off until one is.
    public var isOn: Bool { defaults.bool(forKey: Self.key) }

    public func keep(_ on: Bool) {
        defaults.set(on, forKey: Self.key)
    }

    /// How a launch begins.
    public struct Launch: Equatable, Sendable {
        /// Whether the pointer is a touch from the start.
        public var isOn: Bool
        /// Whether what the person sets from here on is kept. A harness's
        /// launch decides for its run alone, so what the person chose stays.
        public var keepsChanges: Bool
    }

    /// The start of a launch. A launch that carries any launch setting is a
    /// harness's and starts off; only a launch with none restores the kept
    /// value.
    public func launch(automated: Bool) -> Launch {
        automated ? Launch(isOn: false, keepsChanges: false) : Launch(isOn: isOn, keepsChanges: true)
    }
}

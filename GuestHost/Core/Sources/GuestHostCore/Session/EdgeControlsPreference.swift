// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The idle opacity of edge controls, kept under the application's key.
public struct EdgeControlsPreference {
    /// The faintest the closed keys go, and the faintest the slider reaches.
    /// A stored or stated value below it reads as it.
    public static let minimumIdleOpacity = 0.2
    /// What the closed keys fade to until the person sets one, on a fresh
    /// install and an update alike. It is one of the slider's steps.
    public static let defaultIdleOpacity = 0.6
    /// The slider's steps.
    public static let idleOpacityStep = 0.1

    private let key: String
    private let defaults: UserDefaults

    public init(key: String, defaults: UserDefaults = .standard) {
        self.key = key
        self.defaults = defaults
    }

    /// The last value kept; the default until one is.
    public var idleOpacity: Double {
        Self.clampedIdleOpacity(defaults.object(forKey: key) as? Double ?? Self.defaultIdleOpacity)
    }

    public func keep(_ opacity: Double) {
        defaults.set(Self.clampedIdleOpacity(opacity), forKey: key)
    }

    /// How a launch begins.
    public struct Launch: Equatable, Sendable {
        /// What the closed keys fade to from the start.
        public var idleOpacity: Double
        /// Whether what the person sets from here on is kept. A harness's
        /// launch decides for its run alone, so what the person chose stays.
        public var keepsChanges: Bool
    }

    /// The start of a launch. A harness launch (`automated`) starts with the
    /// keys fully opaque, so that a picture or a measurement of its run never
    /// catches a fade, and keeps nothing; only a launch of the person's own
    /// restores the kept value.
    public func launch(automated: Bool) -> Launch {
        automated ? Launch(idleOpacity: 1, keepsChanges: false) : Launch(idleOpacity: idleOpacity, keepsChanges: true)
    }

    /// Between the floor and fully opaque; a value that is no number is fully
    /// opaque.
    public static func clampedIdleOpacity(_ opacity: Double) -> Double {
        guard opacity.isFinite else { return 1 }
        return min(max(opacity, minimumIdleOpacity), 1)
    }
}

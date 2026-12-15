// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What decides how much of the edge controls show: whether they have been
/// left alone (`idle`), their configured idle opacity, and what keeps them whole: the person's
/// accessibility settings, their tip and a finger on them. The view reads each
/// and asks here.
public struct EdgeControlsFade: Equatable, Sendable {
    /// How long the controls stay opaque after appearing or being used.
    public static let idleDelay = Duration.seconds(3)

    /// VoiceOver is on: it finds the keys by their place, whatever they draw.
    public var voiceOver: Bool
    /// Switch Control is on, which scans the keys as drawn.
    public var switchControl: Bool
    /// Reduce Transparency is on: the keys stay as solid as the system draws
    /// them.
    public var reduceTransparency: Bool
    /// Increase Contrast (darker system colours) is on.
    public var increasedContrast: Bool
    /// Their tip points at them.
    public var tipShown: Bool
    /// A finger is dragging them: they never fade under it, however long the
    /// drag lasts. A finger that only rests on them does not hold them.
    public var touching: Bool

    public init(
        voiceOver: Bool = false, switchControl: Bool = false, reduceTransparency: Bool = false,
        increasedContrast: Bool = false, tipShown: Bool = false, touching: Bool = false
    ) {
        self.voiceOver = voiceOver
        self.switchControl = switchControl
        self.reduceTransparency = reduceTransparency
        self.increasedContrast = increasedContrast
        self.tipShown = tipShown
        self.touching = touching
    }

    /// One of the person's settings, the tip or a finger keeps the keys fully
    /// opaque, idle or not.
    public var keepsKeysOpaque: Bool {
        voiceOver || switchControl || reduceTransparency || increasedContrast || tipShown || touching
    }

    /// How much of the closed keys shows: all of it unless they are idle and
    /// nothing keeps them whole, else `idleOpacity` within what the setting
    /// allows.
    public func opacity(idle: Bool, idleOpacity: Double) -> Double {
        guard idle, !keepsKeysOpaque else { return 1 }
        return EdgeControlsPreference.clampedIdleOpacity(idleOpacity)
    }
}

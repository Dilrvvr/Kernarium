// SPDX-License-Identifier: GPL-2.0-or-later

import CoreGraphics
import Foundation

/// What the frame a keyboard notification ends at says about the keyboard,
/// both in the screen's space. The notification's name does not say it: a
/// first responder with no keyboard of its own (a game's display held for the
/// hardware keys) posts them too, and a keyboard that floats posts a will-hide
/// with a frame that is on the screen.
public enum KeyboardFrame: Equatable, Sendable {
    /// No keyboard: an empty frame, as a keyboard that is hidden or a floating
    /// one that goes reports.
    case none
    /// Only a bar docked at the bottom, as short as the iPad's bar of
    /// shortcuts over a hardware keyboard (69 points): no keys.
    case bar
    /// A software keyboard docked at the bottom: it spans the screen's width
    /// and ends at the screen's bottom edge, or below it while it is hidden.
    /// The safe area keeps content off it.
    case docked
    /// A keyboard that floats, is split, or is detached from the bottom.
    case undocked

    /// The tallest a docked frame is for a bar with no keys; the smallest
    /// keyboard of a phone held sideways is more than half as tall again.
    public static let barMaximumHeight: CGFloat = 100

    /// The kind of keyboard that ends at `frame` on `screen`.
    public init(endFrame frame: CGRect, screen: CGRect) {
        guard frame.width > 0, frame.height > 0 else {
            self = .none
            return
        }
        let tolerance: CGFloat = 0.5
        let docked = frame.minX <= screen.minX + tolerance && frame.maxX >= screen.maxX - tolerance
            && frame.maxY >= screen.maxY - tolerance
        if !docked {
            self = .undocked
        } else {
            self = frame.height <= Self.barMaximumHeight ? .bar : .docked
        }
    }

    /// The frame a keyboard notification reports, if it is a keyboard that is
    /// on screen and not docked; the docked bar and a docked keyboard are the
    /// safe area's.
    public static func undockedFrame(_ frame: CGRect, screen: CGRect) -> CGRect? {
        KeyboardFrame(endFrame: frame, screen: screen) == .undocked ? frame : nil
    }
}

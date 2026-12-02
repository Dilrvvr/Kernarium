// SPDX-License-Identifier: GPL-2.0-or-later

import CoreGraphics
import Foundation

/// Where the text message bar goes while the iPad's keyboard is not docked.
/// A docked keyboard is the system's to avoid: it takes the bottom of the
/// screen, and the safe area moves the bar above it. A floating or detached
/// keyboard does not take the bottom, and the system does not report where it
/// is: a keyboard that has just floated leaves a band of its height at the
/// bottom, while the keyboard sits wherever it floated, so the bar can land
/// under it. The keyboard's own frame, which its notifications carry, says
/// where it is, with its suggestion row above and its handle below. The bar
/// stays where it rests unless that frame covers it, and then goes directly
/// above the keyboard when the whole bar fits there; it never goes anywhere
/// the keyboard covers it, and never partly above the top of its space.
public enum TextBarKeyboard {
    /// The frame a keyboard notification reports, if it is a keyboard that
    /// is on screen and not docked. Both rectangles are in the screen's space.
    /// A docked keyboard spans the screen's width and ends at its bottom; a
    /// hidden one has no height, and a floating one that goes reports an empty frame.
    public static func undockedFrame(_ frame: CGRect, screen: CGRect) -> CGRect? {
        guard frame.width > 0, frame.height > 0 else { return nil }
        let tolerance: CGFloat = 0.5
        let docked = frame.minX <= screen.minX + tolerance && frame.maxX >= screen.maxX - tolerance
            && frame.maxY >= screen.maxY - tolerance
        return docked ? nil : frame
    }

    /// How far the bar rises from where it rests at the bottom of its space.
    /// `container` is that space, `bar` the bar's height, and `keyboard` the
    /// undocked keyboard's frame in the container's own space.
    /// Nothing moves unless the keyboard covers some of the bar where it
    /// rests. Then the bar's bottom edge goes to the keyboard's top, if the
    /// whole bar fits above the keyboard inside the container; if it does not,
    /// the bar stays where it rests.
    public static func lift(container: CGSize, bar: CGFloat, keyboard: CGRect?) -> CGFloat {
        guard let keyboard, keyboard.width > 0, keyboard.height > 0, container.width > 0, bar > 0 else { return 0 }
        let restTop = container.height - bar
        let covers = keyboard.maxX > 0 && keyboard.minX < container.width
            && keyboard.maxY > restTop && keyboard.minY < container.height
        guard covers, keyboard.minY >= bar else { return 0 }
        return container.height - keyboard.minY
    }
}

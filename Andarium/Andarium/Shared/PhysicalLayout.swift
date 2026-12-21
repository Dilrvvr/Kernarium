// SPDX-License-Identifier: GPL-2.0-or-later

import SwiftUI

/// Android's side is the device's: its display is one picture whose left stays
/// the left, its touch coordinates are the screen's own, and its keys are on
/// the phone's physical edges. A right-to-left language mirrors Andarium's
/// own screens, and none of this. SwiftUI mirrors `leading`, `trailing`, a
/// stack's order and an alignment by itself, so a piece laid out in the
/// screen's physical sides takes its layout direction from here, and the text
/// inside it keeps the person's reading direction
/// (`readingDirection(_:)`).
extension View {
    /// Lays this view out in the screen's own sides: `leading` is the left and
    /// `trailing` the right, in every language.
    func physicalSides() -> some View {
        environment(\.layoutDirection, .leftToRight)
    }

    /// Gives this view, inside a piece laid out by `physicalSides()`, the
    /// direction text reads in (`@Environment(\.layoutDirection)` of a view
    /// outside the piece).
    func readingDirection(_ direction: LayoutDirection) -> some View {
        environment(\.layoutDirection, direction)
    }

    /// Moves this view `dx` points toward its trailing side (right in English,
    /// left in Arabic) and `y` points down, where it hangs off a corner that
    /// `alignment: .trailing` or `.leading` already put on the mirrored side.
    func offset(trailing dx: CGFloat, y: CGFloat = 0) -> some View {
        modifier(TrailingOffset(dx: dx, dy: y))
    }
}

private struct TrailingOffset: ViewModifier {
    let dx: CGFloat
    let dy: CGFloat
    @Environment(\.layoutDirection) private var direction

    func body(content: Content) -> some View {
        content.offset(x: direction == .rightToLeft ? -dx : dx, y: dy)
    }
}

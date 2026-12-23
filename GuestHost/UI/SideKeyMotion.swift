// SPDX-License-Identifier: GPL-2.0-or-later

import SwiftUI

/// How the keys on a screen's edge open and close, in Andarium and Deckarium.
enum SideKeyMotion {
    /// Opening and closing.
    static let keys = Animation.spring(duration: 0.36, bounce: 0.22)

    /// The keys beside the column that comes out of the closed keys: they swell
    /// out from the edge (`anchor`) after the rest, and fade away first.
    static func companions(anchor: UnitPoint) -> AnyTransition {
        .asymmetric(
            insertion: .scale(scale: 0.6, anchor: anchor)
                .combined(with: .opacity)
                .animation(.spring(duration: 0.34, bounce: 0.25).delay(0.04)),
            removal: .opacity.animation(.easeOut(duration: 0.12))
        )
    }
}

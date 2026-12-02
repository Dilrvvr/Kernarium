// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Where a session's statistics capsule and the notices below it hang.
///
/// They hang from the top of a frame in the window's coordinates, the capsule
/// `capsuleTop` below it and the notices below the capsule (or `noticeTopAlone`
/// below the frame while the capsule is hidden). That frame is the session's
/// safe area (`SessionPlan.controls`), which keeps clear of the sensor
/// housing; so the capsule hangs below the housing by a margin, which the
/// guest's display runs behind. Where the guest has the whole display
/// (Whole screen in force, Android told what the display does not show), the
/// housing is what it has to keep clear of and the margin is the one to
/// shrink: `frame(hangingFrom:window:housing:)` raises the frame until the
/// capsule's top is `housingGap` below the housing's bottom edge.
///
/// A pure function of the readings; the views only lay the capsule out in the
/// frame (`SessionPlan.hud`, `WholeScreenLayout.hud`).
public enum HudPlacement {
    /// The capsule's distance below the top edge of the frame it hangs from.
    public static let capsuleTop: CGFloat = 24
    /// The capsule's height.
    public static let capsuleHeight: CGFloat = 40
    /// A notice's distance below the capsule, and below another notice.
    public static let noticeGap: CGFloat = 8
    /// The first notice's distance below the frame's top edge while the
    /// capsule is hidden.
    public static let noticeTopAlone: CGFloat = 36
    /// The capsule's distance below the housing's bottom edge: the notices'
    /// own gap below the capsule, so the capsule hangs from the housing as a
    /// notice hangs from the capsule.
    public static let housingGap: CGFloat = noticeGap

    /// The frame the capsule and the notices hang from the top of, for a guest
    /// that has the whole display, so that the capsule's top is `housingGap`
    /// below `housing` and it is centred on the frame.
    ///
    /// - Parameters:
    ///   - controls: the session's safe area (`SessionPlan.controls`), the
    ///     frame in every other state.
    ///   - window: the scene's bounds. Only a portrait window has a housing at
    ///     its top; held sideways the housing is at the side and the frame is
    ///     `controls`, the capsule hanging from the display's top edge with
    ///     its ordinary margin.
    ///   - housing: the housing the guest is told, in the window's
    ///     coordinates (`EdgesShape.Top.frame(in:)`), nil where none is known.
    ///     A housing that does not reach over `controls` (the folding phone's
    ///     camera, in the strip beside the safe area) is not in the capsule's
    ///     way and leaves the frame as it is. The rule does not know the
    ///     capsule's width, so a housing over any part of `controls`' width
    ///     counts, even one beside the centred capsule: the measured cover
    ///     keeps its camera outside the safe area, and a camera inside it is
    ///     cleared by hanging below it. A housing that is not a finite,
    ///     non-empty rectangle is no housing.
    /// - Returns: `controls`, or `controls` with its top edge moved to where
    ///   the capsule's margin puts the capsule's top `housingGap` below the
    ///   housing. The safe area clears the housing, so the frame rises; it is
    ///   never under the housing. Where the capsule would not fit above
    ///   `controls`' bottom edge below the housing, it is `controls`.
    public static func frame(hangingFrom controls: CGRect, window: CGRect, housing: CGRect?) -> CGRect {
        guard let housing, window.height > window.width, housing.isFiniteAndNotEmpty,
              housing.minX < controls.maxX, housing.maxX > controls.minX else { return controls }
        let top = housing.maxY + housingGap - capsuleTop
        guard top + capsuleTop + capsuleHeight <= controls.maxY else { return controls }
        var frame = controls
        frame.origin.y = top
        frame.size.height = controls.maxY - top
        return frame
    }

    /// How far above its ordinary place (the frame `controls` itself) a frame
    /// from `frame(hangingFrom:window:housing:)` hangs: what a view that lays
    /// the capsule out in the safe area takes off the capsule's margin.
    public static func lift(of frame: CGRect, from controls: CGRect) -> CGFloat {
        controls.minY - frame.minY
    }

    /// The capsule's distance below the top edge of the safe area for a frame
    /// that hangs `lift` above it: negative where the capsule rises above the
    /// safe area's edge.
    public static func capsuleTop(lift: CGFloat) -> CGFloat {
        capsuleTop - lift
    }

    /// The first notice's distance below the top edge of the safe area for a
    /// frame that hangs `lift` above it.
    public static func noticeTop(statsShowing: Bool, lift: CGFloat = 0) -> CGFloat {
        max(0, (statsShowing ? capsuleTop + capsuleHeight + noticeGap : noticeTopAlone) - lift)
    }
}

extension CGRect {
    /// A rectangle every number of which is finite, with room in it.
    fileprivate var isFiniteAndNotEmpty: Bool {
        origin.x.isFinite && origin.y.isFinite && size.width.isFinite && size.height.isFinite && size.width > 0
            && size.height > 0
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import CoreGraphics
import GuestHostCore

public typealias ResolutionChoices = GuestHostCore.ResolutionChoices

/// The size of the guest's display in points for the session that has not
/// begun, which Home states the resolution of. A session is in the same window
/// as Home, but hides the status bar, so the top of its safe area is not
/// Home's: an iPad's status bar takes 24 points that the session gives to the
/// display, and an iPhone's sensor housing keeps what it takes.
public enum SessionDisplayArea {
    /// `home` is the size Home lays a view out in, safe area excluded and
    /// the window controls' corner offset taken, as `GuestLayer` takes it;
    /// `topInset` and `bottomInset` are the safe area's, as Home sees it. A
    /// phone with a home indicator (`bottomInset` above zero) has a sensor
    /// housing, which is its top inset and stays when the bar hides; a phone
    /// with a home button has only the bar's.
    public static func size(home: CGSize, topInset: CGFloat, bottomInset: CGFloat, isPhone: Bool) -> CGSize {
        let keepsTopInset = isPhone && bottomInset > 0
        let top = max(topInset, 0)
        return CGSize(width: home.width, height: home.height + (keepsTopInset ? 0 : top))
    }
}

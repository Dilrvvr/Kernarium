// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Whether the Picture in Picture window can show, as the system says at an
/// edge.
public enum BackgroundWindowState: Equatable, Sendable {
    /// There is no window to show: the guest did not choose it, the system
    /// cannot show one, or the layer is not on screen.
    case none
    /// iOS will show the window as the application leaves.
    case possible
    /// The window is on screen already.
    case active
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

public typealias GraphicsNotice = GuestHostCore.GraphicsNotice

extension GraphicsNotice {
    /// The words of the notice.
    public static let title = String(localized: "Android ran out of graphics memory", bundle: .module)
    public static let detail = String(
        localized: "If an app looks broken, swipe it away in Recents and open it again.", bundle: .module)
    public static let dismissLabel = String(localized: "Dismiss", bundle: .module)
}

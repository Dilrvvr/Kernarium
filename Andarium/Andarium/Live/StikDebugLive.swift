// SPDX-License-Identifier: GPL-2.0-or-later

import UIKit

extension StikDebugLink {
    /// The system's: `canOpenURL` needs `stikdebug` among the application's
    /// `LSApplicationQueriesSchemes` (Config/Info.plist).
    static var live: StikDebugLink {
        StikDebugLink(
            canOpen: { UIApplication.shared.canOpenURL(StikDebugRequest.probe) },
            open: { await UIApplication.shared.open($0, options: [:]) },
            bundleIdentifier: { Bundle.main.bundleIdentifier },
            processIdentifier: { getpid() })
    }
}

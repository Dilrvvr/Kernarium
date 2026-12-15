// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_JIT

import GuestHostCore
import UIKit

extension StikDebugLink {
    /// The system's: `canOpenURL` needs `stikdebug` among the installed
    /// application's `LSApplicationQueriesSchemes` (its `Config/Info.plist`).
    static var live: StikDebugLink {
        .making(
            executablePath: ProcessExecutable.path(), mainBundlePath: Bundle.main.bundlePath,
            mainBundleIdentifier: { Bundle.main.bundleIdentifier },
            canOpenURL: { UIApplication.shared.canOpenURL($0) },
            open: { await UIApplication.shared.open($0, options: [:]) },
            processIdentifier: { getpid() })
    }

    /// The host's Info.plist controls scheme queries in a hosted run, so
    /// allow the request without a query. The host's bundle identifier names
    /// where StikDebug returns after attaching to the supplied process ID.
    static func making(
        executablePath: String?, mainBundlePath: String?,
        mainBundleIdentifier: @escaping @MainActor () -> String?,
        canOpenURL: @escaping @MainActor (URL) -> Bool,
        open: @escaping @MainActor (URL) async -> Bool,
        processIdentifier: @escaping @MainActor () -> Int32
    ) -> StikDebugLink {
        let hosted = HostedRun.isHosted(executablePath: executablePath, mainBundlePath: mainBundlePath)
        return StikDebugLink(
            canOpen: { hosted || canOpenURL(StikDebugRequest.probe) },
            open: open,
            bundleIdentifier: {
                if hosted, let executablePath, let host = HostedRun.hostIdentifier(executablePath: executablePath) {
                    return host
                }
                return mainBundleIdentifier()
            },
            processIdentifier: processIdentifier)
    }
}

#endif

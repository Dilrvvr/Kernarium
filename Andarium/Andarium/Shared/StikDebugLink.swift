// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// How Andarium reaches StikDebug for Home's "Turn on JIT": whether it can be
/// opened, opening it with the call (`StikDebugRequest`), and the two facts the
/// call names about this process. The application gives the system's
/// (`Live/StikDebugLive.swift`); a test gives its own, so that nothing opens
/// another application.
struct StikDebugLink {
    /// StikDebug is installed and can be opened (`canOpenURL`).
    var canOpen: @MainActor () -> Bool
    /// Opens the call; false when the system did not open it.
    var open: @MainActor (URL) async -> Bool
    /// This process's bundle identifier, read when the call is made: a
    /// sideloading tool signs a copy under another one.
    var bundleIdentifier: @MainActor () -> String?
    var processIdentifier: @MainActor () -> Int32
}

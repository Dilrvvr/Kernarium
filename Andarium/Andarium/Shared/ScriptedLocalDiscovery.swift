// SPDX-License-Identifier: GPL-2.0-or-later

#if DEBUG || ANDARIUM_PREVIEW

import Foundation

/// The device search's runtime half, played: the Simulator preview's and the
/// tests'. It records what the model hands over and looks for, and answers as
/// iOS's permission does.
@MainActor
final class ScriptedLocalDiscovery: LocalDiscoverySource {
    /// Every list the model handed over.
    private(set) var handed: [[String]] = []
    /// The type of each watch the model started.
    private(set) var watched: [String] = []
    private(set) var watching = false
    /// iOS refuses the local network: every watch says so as it starts.
    var refuses = false
    private var report: (@MainActor (Bool) -> Void)?

    func setLocalDiscovery(types: [String]) {
        handed.append(types)
    }

    func watchLocalNetwork(type: String, refused: @escaping @MainActor (Bool) -> Void) {
        watched.append(type)
        watching = true
        report = refused
        refused(refuses)
    }

    func stopWatchingLocalNetwork() {
        watching = false
        report = nil
    }

    /// iOS answers while a watch is under way.
    func answer(refused: Bool) {
        refuses = refused
        report?(refused)
    }
}

#endif

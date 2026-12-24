// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Finding devices on the local network for Android: the guest's multicast DNS
/// questions about the listed service types get answered from iOS's own service
/// discovery. Off, the default, nothing is looked for and iOS is not asked for
/// the local network.
enum LocalDiscovery {
    /// The service types Android's apps may look for: this application's
    /// `NSBonjourServices`, which iOS requires of every type searched for, so
    /// that the list is written once, in the Info.plist.
    static let serviceTypes = Bundle.main.object(forInfoDictionaryKey: "NSBonjourServices") as? [String] ?? []
}

/// The switch's words.
enum LocalDiscoveryWords {
    /// The switch's name. Every place that says the name reads this one.
    static let title = String(
        localized: "Device discovery",
        comment: "The switch on Home, under Capabilities, that lets Android's apps find devices on the Wi-Fi network.")
    static let about = String(
        localized: "Android apps can find printers, speakers and more on your Wi-Fi.",
        comment: "The line under the Home switch that lets Android's apps find devices on the Wi-Fi.")
}

/// Where the search's runtime half comes from: the runtime's driver, and the
/// Simulator preview's and the tests' played source (`ScriptedLocalDiscovery`).
@MainActor
protocol LocalDiscoverySource: AnyObject {
    /// Hands the runtime the service types to answer Android about; an empty
    /// list switches the search off. It applies at once, in a run too.
    func setLocalDiscovery(types: [String])
    /// Watches whether iOS lets the app search the local network, by looking
    /// for services of `type`, which is what makes iOS ask the first time.
    /// `refused` reports each of iOS's answers until the watch is stopped. A
    /// new watch replaces the one under way.
    func watchLocalNetwork(type: String, refused: @escaping @MainActor (Bool) -> Void)
    func stopWatchingLocalNetwork()
}

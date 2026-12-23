// SPDX-License-Identifier: GPL-2.0-or-later

import SwiftUI

/// The switch's words.
enum LocalDiscoveryWords {
    static let title = String(
        localized: "Find devices on Wi-Fi",
        comment: "The switch in Settings > Developer that lets Android's apps find devices on the Wi-Fi network.")
    static let about = String(
        localized: "Android apps can find TVs, printers and speakers right away.",
        comment: "The line under that switch; iOS asks for the local network when it is first turned on.")
}

/// The switch for finding devices on the Wi-Fi, in the developer options. With
/// the switch on and the local network refused, its line says so and a row
/// leads to Andarium's page in iOS's Settings.
struct LocalDiscoveryRows: View {
    let model: AppModel

    var body: some View {
        Toggle(isOn: Binding(get: { model.findsLocalDevices }, set: { model.setLocalDiscovery($0) })) {
            HStack(spacing: 12) {
                IconTile(symbol: "dot.radiowaves.left.and.right", color: model.findsLocalDevices ? .accentColor : .gray)
                VStack(alignment: .leading, spacing: 2) {
                    Text(LocalDiscoveryWords.title)
                    Text(model.session.localNetworkRefused ? LocationWords.denied : LocalDiscoveryWords.about)
                        .font(.subheadline)
                        .foregroundStyle(Color(.secondaryLabel))
                }
            }
        }
        .accessibilityIdentifier("settings-local-discovery")
        .onAppear { model.localDiscoveryRowAppeared() }
        .onDisappear { model.localDiscoveryRowDisappeared() }
        if model.session.localNetworkRefused {
            Button(NetworkWords.settingsLabel) { model.openSettings() }
        }
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

struct SideKeysPreferenceTests {
    private func defaults() -> UserDefaults {
        let name = "SideKeysPreferenceTests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: name)!
        defaults.removePersistentDomain(forName: name)
        return defaults
    }

    @Test func theExistingAndariumValueStillDecidesTheIdleOpacity() {
        let store = defaults()
        store.set(0.4, forKey: "andarium.sideKeysIdleOpacity")
        let preference = SideKeysPreference(defaults: store)
        #expect(preference.launch(automated: false).idleOpacity == 0.4)
        preference.keep(0.7)
        #expect(store.double(forKey: "andarium.sideKeysIdleOpacity") == 0.7)
    }
}

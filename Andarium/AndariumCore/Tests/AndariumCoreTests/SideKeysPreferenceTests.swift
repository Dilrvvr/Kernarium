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

    /// The default is one constant: a fresh install and an update read it until
    /// the person sets a value. It lies between the floor and opaque, on one of
    /// the slider's steps.
    @Test func theDefaultIsSixtyPercentUntilThePersonSetsOne() {
        #expect(SideKeysPreference.defaultIdleOpacity == 0.6)
        #expect(SideKeysPreference.minimumIdleOpacity ... 1 ~= SideKeysPreference.defaultIdleOpacity)
        let steps = (SideKeysPreference.defaultIdleOpacity - SideKeysPreference.minimumIdleOpacity)
            / SideKeysPreference.idleOpacityStep
        #expect(abs(steps - steps.rounded()) < 1e-9, "the default is not one of the slider's steps")
        #expect(SideKeysPreference(defaults: defaults()).idleOpacity == SideKeysPreference.defaultIdleOpacity)
    }

    @Test func whatThePersonSetsIsKept() {
        let store = defaults()
        SideKeysPreference(defaults: store).keep(0.4)
        #expect(SideKeysPreference(defaults: store).idleOpacity == 0.4)
    }

    /// A person's launch restores what was kept and keeps what they set next;
    /// a harness's starts opaque, whatever was kept, and keeps nothing.
    @Test func aHarnessLaunchStartsOpaqueAndKeepsNothing() {
        let store = defaults()
        let preference = SideKeysPreference(defaults: store)
        preference.keep(0.3)
        #expect(preference.launch(automated: false) == .init(idleOpacity: 0.3, keepsChanges: true))
        #expect(preference.launch(automated: true) == .init(idleOpacity: 1, keepsChanges: false))
        #expect(SideKeysPreference(defaults: defaults()).launch(automated: false).idleOpacity
            == SideKeysPreference.defaultIdleOpacity)
    }

    /// The floor is one constant: the faintest a value goes, kept or stored. A
    /// stored value below it, which no slider writes, is read as the floor.
    @Test func theFloorIsTwentyPercentAndNothingGoesAboveOpaque() {
        #expect(SideKeysPreference.minimumIdleOpacity == 0.2)
        let floor = SideKeysPreference.minimumIdleOpacity
        let store = defaults()
        let preference = SideKeysPreference(defaults: store)
        preference.keep(floor)
        #expect(preference.idleOpacity == floor)
        preference.keep(floor - 0.1)
        #expect(preference.idleOpacity == floor)
        preference.keep(3)
        #expect(preference.idleOpacity == 1)
        #expect(SideKeysPreference.clampedIdleOpacity(.nan) == 1)
        for below in [0.0, 0.1, -0.5] {
            store.set(below, forKey: SideKeysPreference.key)
            #expect(preference.idleOpacity == floor, "a stored \(below) is not read as the floor")
            #expect(preference.launch(automated: false).idleOpacity == floor)
        }
    }
}

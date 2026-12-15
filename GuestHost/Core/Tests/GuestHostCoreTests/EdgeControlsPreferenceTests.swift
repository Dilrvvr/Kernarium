// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import GuestHostCore

struct EdgeControlsPreferenceTests {
    private let key = "edge-controls.opacity"

    private func defaults() -> UserDefaults {
        let name = "EdgeControlsPreferenceTests.\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: name)!
        defaults.removePersistentDomain(forName: name)
        return defaults
    }

    /// The default is one constant: a fresh install and an update read it until
    /// the person sets a value. It lies between the floor and opaque, on one of
    /// the slider's steps.
    @Test func theDefaultIsSixtyPercentUntilThePersonSetsOne() {
        #expect(EdgeControlsPreference.defaultIdleOpacity == 0.6)
        #expect(EdgeControlsPreference.minimumIdleOpacity ... 1 ~= EdgeControlsPreference.defaultIdleOpacity)
        let steps = (EdgeControlsPreference.defaultIdleOpacity - EdgeControlsPreference.minimumIdleOpacity)
            / EdgeControlsPreference.idleOpacityStep
        #expect(abs(steps - steps.rounded()) < 1e-9, "the default is not one of the slider's steps")
        #expect(EdgeControlsPreference(key: key, defaults: defaults()).idleOpacity == EdgeControlsPreference.defaultIdleOpacity)
    }

    @Test func whatThePersonSetsIsKept() {
        let store = defaults()
        EdgeControlsPreference(key: key, defaults: store).keep(0.4)
        #expect(EdgeControlsPreference(key: key, defaults: store).idleOpacity == 0.4)
    }

    /// A person's launch restores what was kept and keeps what they set next;
    /// a harness's starts opaque, whatever was kept, and keeps nothing.
    @Test func aHarnessLaunchStartsOpaqueAndKeepsNothing() {
        let store = defaults()
        let preference = EdgeControlsPreference(key: key, defaults: store)
        preference.keep(0.3)
        #expect(preference.launch(automated: false) == .init(idleOpacity: 0.3, keepsChanges: true))
        #expect(preference.launch(automated: true) == .init(idleOpacity: 1, keepsChanges: false))
        #expect(EdgeControlsPreference(key: key, defaults: defaults()).launch(automated: false).idleOpacity
            == EdgeControlsPreference.defaultIdleOpacity)
    }

    /// The floor is one constant: the faintest a value goes, kept or stored. A
    /// stored value below it, which no slider writes, is read as the floor.
    @Test func theFloorIsTwentyPercentAndNothingGoesAboveOpaque() {
        #expect(EdgeControlsPreference.minimumIdleOpacity == 0.2)
        let floor = EdgeControlsPreference.minimumIdleOpacity
        let store = defaults()
        let preference = EdgeControlsPreference(key: key, defaults: store)
        preference.keep(floor)
        #expect(preference.idleOpacity == floor)
        preference.keep(floor - 0.1)
        #expect(preference.idleOpacity == floor)
        preference.keep(3)
        #expect(preference.idleOpacity == 1)
        #expect(EdgeControlsPreference.clampedIdleOpacity(.nan) == 1)
        for below in [0.0, 0.1, -0.5] {
            store.set(below, forKey: key)
            #expect(preference.idleOpacity == floor, "a stored \(below) is not read as the floor")
            #expect(preference.launch(automated: false).idleOpacity == floor)
        }
    }
}

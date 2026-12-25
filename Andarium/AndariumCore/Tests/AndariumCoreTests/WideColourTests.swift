// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The Display sheet's "Wide colour": when the switch can be changed, what
/// the boot asks for, and how the choice is kept.
struct WideColourPolicyTests {
    private func reason(
        version: Bool = true, release: Bool = true, screen: Bool = true, simulator: Bool = false,
        macOrVision: Bool = false
    ) -> WideColour.Unavailable? {
        WideColour.unavailable(
            versionOffersIt: version, releaseNamesIt: release, screenShowsDisplayP3: screen, isSimulator: simulator,
            isMacOrVision: macOrVision)
    }

    /// This version does not offer wide colour, whatever the release, the screen and the host can do.
    @Test func thisVersionDoesNotOfferWideColour() {
        #expect(!WideColour.isOffered)
        #expect(reason(version: WideColour.isOffered) == .version)
    }

    @Test func theSwitchCanBeChangedOnlyWithTheReleaseAndAScreenThatShowsDisplayP3() {
        #expect(reason() == nil)
        #expect(reason(release: false) == .release)
        #expect(reason(screen: false) == .screen)
        #expect(reason(simulator: true) == .simulator)
        #expect(reason(macOrVision: true) == .host)
    }

    /// One reason is said: the version's first, then the host's, the Simulator's, the release's and the screen's.
    @Test func whenSeveralReasonsHoldTheFirstIsSaid() {
        #expect(reason(release: false, screen: false) == .release)
        #expect(reason(release: false, simulator: true) == .simulator)
        #expect(reason(screen: false, simulator: true) == .simulator)
        #expect(reason(release: false, screen: false, simulator: true) == .simulator)
        #expect(reason(release: false, screen: false, simulator: true, macOrVision: true) == .host)
        #expect(
            reason(version: false, release: false, screen: false, simulator: true, macOrVision: true) == .version)
        #expect(WideColour.Unavailable.allCases == [.version, .host, .simulator, .release, .screen])
    }

    @Test func theBootAsksOnlyWhenTheSettingIsOnAndTheOfferHolds() {
        func asks(
            on: Bool = true, version: Bool = true, release: Bool = true, screen: Bool = true, simulator: Bool = false,
            macOrVision: Bool = false
        ) -> Bool {
            WideColour.asksAtBoot(
                isOn: on, versionOffersIt: version, releaseNamesIt: release, screenShowsDisplayP3: screen,
                isSimulator: simulator, isMacOrVision: macOrVision)
        }
        #expect(asks())
        #expect(!asks(on: false))
        // A version that does not offer it never asks, whatever was stored or stated.
        #expect(!asks(version: false))
        // A device or a release that cannot never asks, whatever was stored or stated.
        #expect(!asks(release: false))
        #expect(!asks(screen: false))
        #expect(!asks(simulator: true))
        // An iPad app on a Mac or a Vision Pro never asks.
        #expect(!asks(macOrVision: true))
        for combination in 0..<64 {
            let on = combination & 1 != 0, release = combination & 2 != 0, screen = combination & 4 != 0
            let simulator = combination & 8 != 0, macOrVision = combination & 16 != 0
            let version = combination & 32 != 0
            #expect(
                asks(
                    on: on, version: version, release: release, screen: screen, simulator: simulator,
                    macOrVision: macOrVision)
                    == (on && version && release && screen && !simulator && !macOrVision),
                "combination \(combination)")
        }
    }
}

struct WideColourPreferenceTests {
    private func withDefaults<Result>(_ body: (UserDefaults) -> Result) -> Result {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-wide-colour-\(UUID().uuidString)")
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let name = directory.appendingPathComponent("defaults").path
        let defaults = UserDefaults(suiteName: name)!
        defer {
            defaults.removePersistentDomain(forName: name)
            try? FileManager.default.removeItem(at: directory)
        }
        return body(defaults)
    }

    /// People who never open the sheet get wide colour: no stored value means on.
    @Test func aFreshInstallIsOn() {
        withDefaults { defaults in
            let preference = WideColourPreference(defaults: defaults)
            #expect(preference.isOn)
            #expect(defaults.object(forKey: WideColourPreference.key) == nil)
            let start = preference.launch(automated: false)
            #expect(start.isOn)
            #expect(start.keepsChanges)
        }
    }

    @Test func theChoiceSurvivesANewSessionUntilTurnedBackOn() {
        withDefaults { defaults in
            WideColourPreference(defaults: defaults).keep(false)
            let again = WideColourPreference(defaults: defaults)
            #expect(!again.isOn)
            let person = again.launch(automated: false)
            #expect(!person.isOn && person.keepsChanges)
            again.keep(true)
            #expect(WideColourPreference(defaults: defaults).isOn)
            #expect(defaults.object(forKey: WideColourPreference.key) as? Bool == true)
        }
    }

    @Test func aHarnessLaunchRunsWithTheDefaultAndLeavesTheChoiceAlone() {
        withDefaults { defaults in
            let preference = WideColourPreference(defaults: defaults)
            preference.keep(false)
            let harness = preference.launch(automated: true)
            #expect(harness.isOn && !harness.keepsChanges)
            let stated = preference.launch(automated: true, stated: false)
            #expect(!stated.isOn && !stated.keepsChanges)
            let statedOn = preference.launch(automated: false, stated: true)
            #expect(statedOn.isOn && !statedOn.keepsChanges)
            #expect(!preference.isOn, "a launch changed what the person chose")
        }
    }

    @Test func theKeyIsItsOwn() {
        #expect(WideColourPreference.key == "andarium.wideColour")
        #expect(WideColourPreference.key != HighRefreshPreference.key)
    }
}

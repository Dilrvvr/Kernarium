// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The Display sheet's "Wide color" in the model, in what it keeps, in what a
/// launch states of it and in the boot request. The row is drawn by
/// `DisplaySheetTests`, and what the policy decides from the release, the
/// screen and the choice is `AndariumCoreTests`'s (`WideColourPolicyTests`).
@MainActor
struct WideColourTests {
    private func model() -> AppModel {
        AppModel(
            guest: nil, host: AppEntry.hostDevice(),
            system: SystemInfo(version: "17", release: "test", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
    }

    /// A phone with a version that offers wide colour: the release names it, the screen shows Display P3, and the
    /// host is not the Simulator.
    private func phone() -> AppModel {
        let model = model()
        model.versionOffersWideColour = true
        model.releaseOffersWideColour = true
        model.wideColourHostIsSimulator = false
        model.screenDidChange(nativeScale: 3, displayGamutIsP3: true)
        return model
    }

    private func withDefaults(_ body: (UserDefaults) async throws -> Void) async rethrows {
        let name = "andarium-tests-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: name)!
        defer { defaults.removePersistentDomain(forName: name) }
        try await body(defaults)
    }

    // MARK: The model

    /// This version does not offer wide colour: a phone that can show it, with a release that names it, has no
    /// switch and starts without it, whatever choice an earlier version stored, which stays as it is.
    @Test func thisVersionOffersNoWideColourAndNeverAsksForIt() {
        for choice in [true, false] {
            let model = phone()
            model.versionOffersWideColour = self.model().versionOffersWideColour
            model.wideColourOn = choice
            #expect(model.wideColourUnavailable == .version)
            #expect(!model.wideColourOffered && !model.asksForWideColour())
            #expect(model.wideColourToKeep == choice, "the stored choice changed")
            #expect(LiveRuntime.hostFeatures(hapticsAvailable: false, wideColour: model.asksForWideColour()) == 0)
        }
    }

    @Test func theSettingIsOnAndNothingIsOfferedUntilTheReleaseTheScreenAndTheHostSayIt() {
        let model = model()
        model.versionOffersWideColour = true
        #expect(model.wideColourOn, "on until chosen otherwise")
        #expect(!model.screenShowsDisplayP3)
        #expect(!model.releaseOffersWideColour)
        #expect(!model.wideColourOffered)
        #expect(!model.asksForWideColour())
        model.wideColourHostIsSimulator = false
        #expect(model.wideColourUnavailable == .release)
        model.releaseOffersWideColour = true
        #expect(model.wideColourUnavailable == .screen)
        model.screenDidChange(nativeScale: 3, displayGamutIsP3: true)
        #expect(model.wideColourUnavailable == nil)
        #expect(model.wideColourOffered && model.asksForWideColour())
        // A reader of the window that does not read the gamut leaves it.
        model.screenDidChange(nativeScale: 3)
        #expect(model.screenShowsDisplayP3)
    }

    @Test func theSimulatorIsNeverOfferedWideColourWhateverTheReleaseAndTheScreenSay() {
        let model = phone()
        model.wideColourHostIsSimulator = true
        #expect(model.wideColourUnavailable == .simulator)
        #expect(!model.wideColourOffered)
        #expect(!model.asksForWideColour(), "the Simulator asked for wide colour")
        // The build says so by itself: a test of this target in the Simulator runs as the Simulator.
        #if targetEnvironment(simulator)
        #expect(self.model().wideColourHostIsSimulator)
        #endif
    }

    /// The run asks once and is granted once, whatever it starts in; each boot's mark says whether that boot has
    /// it (`kernarium::hostfeatures::forBoot` strips it from a recovery boot), so a run that starts in Recovery has
    /// wide colour once it reboots to Android.
    @Test func theRunAsksTheSameWhateverItStartsIn() {
        let model = phone()
        #expect(model.asksForWideColour())
        let bit = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false, wideColour: model.asksForWideColour()) == bit)
        model.setWideColour(false)
        #expect(!model.asksForWideColour())
    }

    /// An iPad app on a Mac or a Vision Pro is offered none and never asks, as for 120 Hz.
    @Test func anIPadAppOnAMacOrAVisionProIsNeverOfferedWideColourOrAsksForIt() {
        let model = phone()
        #expect(model.wideColourOffered && model.asksForWideColour())
        for (name, host) in [
            ("a Vision Pro", IPadAppHost(isiOSAppOnMac: false, isiOSAppOnVision: true)),
            ("a Mac", IPadAppHost(isiOSAppOnMac: true, isiOSAppOnVision: false)),
        ] {
            model.playedPadAppHost = host
            #expect(model.wideColourUnavailable == .host, "\(name)")
            #expect(!model.wideColourOffered && !model.asksForWideColour(), "\(name) asked for wide colour")
        }
        model.playedPadAppHost = IPadAppHost(isiOSAppOnMac: false, isiOSAppOnVision: false)
        model.host.idiom = .mac
        #expect(model.wideColourUnavailable == .host, "the Mac idiom")
        model.host.idiom = .phone
        #expect(model.wideColourOffered && model.asksForWideColour())
    }

    /// What the installed release names among its boot options is what the sheet offers.
    @Test func theReleaseOffersWideColourOnlyWhenItsBootOptionsNameIt() {
        let model = model()
        model.versionOffersWideColour = true
        model.wideColourHostIsSimulator = false
        model.screenDidChange(nativeScale: 3, displayGamutIsP3: true)
        model.adoptReleaseBootOptions(ReleaseBootOptions(wideColour: true))
        #expect(model.releaseOffersWideColour && model.asksForWideColour())
        model.adoptReleaseBootOptions(ReleaseBootOptions(safeMode: true, edges: true, clipboard: true, biometric: true))
        #expect(!model.releaseOffersWideColour && model.wideColourUnavailable == .release)
        model.adoptReleaseBootOptions(ReleaseBootOptions(wideColour: true))
        model.adoptReleaseBootOptions(nil)
        #expect(!model.releaseOffersWideColour, "no release installed")
        let manifest = Data(#"{"android": {"boot_options": ["wide_colour"]}}"#.utf8)
        model.adoptReleaseBootOptions(ReleaseBootOptions(manifest: manifest))
        #expect(model.releaseOffersWideColour)
    }

    /// A screen shows Display P3 by its gamut and by no other trait.
    @Test func aScreenShowsDisplayP3OnlyWithTheP3Gamut() {
        #expect(WindowReading.showsDisplayP3(.P3))
        #expect(!WindowReading.showsDisplayP3(.SRGB))
        #expect(!WindowReading.showsDisplayP3(.unspecified))
    }

    /// The launch's own words reach the model: a harness launch that states the value starts as stated, another
    /// harness launch starts on, and a person's launch has the choice that was kept.
    @Test func theModelOfALaunchHasTheWideColourItsEnvironmentStates() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: WideColourPreference.key)
        defer {
            if let kept {
                defaults.set(kept, forKey: WideColourPreference.key)
            } else {
                defaults.removeObject(forKey: WideColourPreference.key)
            }
        }
        let entry = AppEntry.fromArguments()
        defaults.set(false, forKey: WideColourPreference.key)
        let person = entry.makeModel(environment: [:])
        #expect(!person.wideColourOn && !person.wideColourDecidedByLaunch && person.wideColourToKeep == false)
        let stated = entry.makeModel(environment: ["ANDARIUM_WIDE_COLOUR": "1"])
        #expect(stated.wideColourOn && stated.wideColourDecidedByLaunch && stated.wideColourToKeep == nil)
        defaults.set(true, forKey: WideColourPreference.key)
        let off = entry.makeModel(environment: ["ANDARIUM_WIDE_COLOUR": "0"])
        #expect(!off.wideColourOn && off.wideColourDecidedByLaunch)
        // Any other harness launch (the 120 Hz setting says nothing of wide colour) starts with the default.
        defaults.set(false, forKey: WideColourPreference.key)
        let harness = entry.makeModel(environment: ["ANDARIUM_HIGH_REFRESH": "0"])
        #expect(harness.wideColourOn && harness.wideColourDecidedByLaunch)
        // The Display sheet's own words never mark a person's launch as a harness's by themselves.
        #expect(
            AppEntry.isPersonsLaunch(overrides: LaunchOverrides(environment: [:], processorCount: 4), environment: [:]))
    }

    @Test func aStatedScreenWinsOverTheReadOne() {
        let model = phone()
        model.statedDisplayGamutIsP3 = false
        model.screenDidChange(nativeScale: 3, displayGamutIsP3: true)
        #expect(!model.screenShowsDisplayP3)
        #expect(model.wideColourUnavailable == .screen)
        model.statedDisplayGamutIsP3 = true
        model.screenDidChange(nativeScale: 3, displayGamutIsP3: false)
        #expect(model.screenShowsDisplayP3)
        #expect(model.wideColourUnavailable == nil)
    }

    /// The window moves to a screen that shows standard colours, and back. The switch dims for the screen and
    /// keeps the choice that is stored, so a person who moves between screens has it where it can be shown.
    @Test func aMoveToAStandardScreenDimsTheSwitchAndNeverChangesTheChoice() {
        for choice in [true, false] {
            let model = phone()
            model.setWideColour(choice)
            model.screenDidChange(nativeScale: 2, displayGamutIsP3: false)
            #expect(model.wideColourUnavailable == .screen)
            #expect(model.wideColourOn == choice, "the move changed the choice")
            #expect(model.wideColourToKeep == choice)
            #expect(!model.asksForWideColour())
            model.screenDidChange(nativeScale: 3, displayGamutIsP3: true)
            #expect(model.wideColourUnavailable == nil)
            #expect(model.wideColourOn == choice)
            #expect(model.asksForWideColour() == choice)
        }
    }

    /// A window that moves to a standard screen while Android runs: the application asks nothing more of the
    /// run, which asked once at its start. The switch dims for the screen, the choice stays as it is, and the next
    /// start judges the screen it is on. The running display is the host's: it maps the Display P3 frames for the
    /// screen they are on, at ten bits as at eight (`gpu-gamut-map`, `gpu-ten-bit-presentation`), and nothing
    /// outside the start reads the screen's gamut (`product-colour-lab-unreachable`).
    @Test func aMoveToAStandardScreenWhileAndroidRunsChangesNothingOfTheChoiceOrTheRun() {
        let model = phone()
        model.phase = .running(.normal)
        #expect(model.asksForWideColour())
        model.screenDidChange(nativeScale: 2, displayGamutIsP3: false)
        #expect(model.wideColourUnavailable == .screen)
        #expect(model.wideColourOn && model.wideColourToKeep == true)
        #expect(model.phase == .running(.normal), "the move touched the run")
        #expect(!model.asksForWideColour(), "the next start on that screen asked")
        model.screenDidChange(nativeScale: 3, displayGamutIsP3: true)
        #expect(model.asksForWideColour(), "the next start on a Display P3 screen does not ask")
    }

    @Test func theSwitchChangesTheChoiceOnlyWhenItDiffers() {
        let model = phone()
        model.setWideColour(true)
        #expect(model.wideColourOn)
        model.setWideColour(false)
        #expect(!model.wideColourOn)
        #expect(!model.asksForWideColour())
        model.setWideColour(true)
        #expect(model.asksForWideColour())
    }

    // MARK: What is kept

    @Test func anInstallThatNeverChoseHasItOnAndKeepsNothing() async throws {
        try await withDefaults { defaults in
            #expect(WideColourPreference(defaults: defaults).isOn)
            #expect(defaults.object(forKey: WideColourPreference.key) == nil)
            let model = model()
            let keeper = PreferenceKeeper(model: model, defaults: defaults)
            keeper.start()
            // Another setting is written: the value that is as the default stays unwritten.
            model.session.showStats = true
            let write = try #require(keeper.pending, "the change queued no write")
            await write.value
            #expect(defaults.object(forKey: WideColourPreference.key) == nil, "the default was written")
        }
    }

    @Test func theChoiceIsWrittenWhenMadeAndASecondSessionReadsIt() async throws {
        try await withDefaults { defaults in
            let model = model()
            #expect(model.wideColourToKeep == true)
            let keeper = PreferenceKeeper(model: model, defaults: defaults)
            keeper.start()

            model.setWideColour(false)
            let write = try #require(keeper.pending, "the change queued no write")
            await write.value
            #expect(!WideColourPreference(defaults: defaults).isOn)
            let next = WideColourPreference(defaults: defaults).launch(automated: false)
            #expect(!next.isOn && next.keepsChanges, "the next launch does not start with the choice")

            model.setWideColour(true)
            await keeper.pending?.value
            #expect(WideColourPreference(defaults: defaults).isOn)
        }
    }

    @Test func aLaunchThatDecidedTheSettingLeavesTheStoredChoice() async {
        await withDefaults { defaults in
            WideColourPreference(defaults: defaults).keep(false)
            let model = model()
            model.wideColourOn = true
            model.wideColourDecidedByLaunch = true
            #expect(model.wideColourToKeep == nil)
            let keeper = PreferenceKeeper(model: model, defaults: defaults)
            keeper.start()
            model.setWideColour(false)
            model.setWideColour(true)
            model.session.showStats = true
            await keeper.pending?.value
            keeper.keep()
            #expect(!WideColourPreference(defaults: defaults).isOn, "a harness launch replaced the person's choice")
        }
    }

    @Test func aHarnessLaunchStartsOnWithoutTheChoiceUnlessItStatesOne() {
        withDefaultsSync { defaults in
            let preference = WideColourPreference(defaults: defaults)
            preference.keep(false)
            #expect(!preference.launch(automated: false).isOn)
            func started(automated: Bool, stated: Bool? = nil) -> [Bool] {
                let launch = preference.launch(automated: automated, stated: stated)
                return [launch.isOn, launch.keepsChanges]
            }
            #expect(started(automated: true) == [true, false], "a harness launch inherited the choice")
            #expect(started(automated: true, stated: false) == [false, false])
            #expect(started(automated: false, stated: true) == [true, false], "a stated value is the run's alone")
        }
    }

    private func withDefaultsSync(_ body: (UserDefaults) -> Void) {
        let name = "andarium-tests-\(UUID().uuidString)"
        let defaults = UserDefaults(suiteName: name)!
        defer { defaults.removePersistentDomain(forName: name) }
        body(defaults)
    }

    // MARK: A launch

    @Test func aLaunchStatesTheSettingWithOneOrZero() {
        #expect(WideColourLaunch.stated(in: ["ANDARIUM_WIDE_COLOUR": "1"]) == true)
        #expect(WideColourLaunch.stated(in: ["ANDARIUM_WIDE_COLOUR": "0"]) == false)
        #expect(WideColourLaunch.stated(in: ["ANDARIUM_WIDE_COLOUR": "yes"]) == nil)
        #expect(WideColourLaunch.stated(in: [:]) == nil)
        #expect(WideColourLaunch.environmentName == "ANDARIUM_WIDE_COLOUR")
    }

    @Test func aLaunchThatStatesTheSettingIsAHarnessLaunch() {
        let overrides = LaunchOverrides(environment: [:], processorCount: 4)
        #expect(AppEntry.isPersonsLaunch(overrides: overrides, environment: [:]))
        #expect(!AppEntry.isPersonsLaunch(overrides: overrides, environment: ["ANDARIUM_WIDE_COLOUR": "1"]))
        #expect(!AppEntry.isPersonsLaunch(overrides: overrides, environment: ["ANDARIUM_WIDE_COLOUR": "0"]))
    }

    // MARK: The boot request

    @Test func theBootRequestCarriesTheBitOnlyWhenAsked() {
        let bit = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR)
        let haptics = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS)
        #expect(bit == 128)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false) == 0)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false, wideColour: false) == 0)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: false, wideColour: true) == bit)
        #expect(LiveRuntime.hostFeatures(hapticsAvailable: true, wideColour: true) == haptics | bit)
    }

    @Test func everyCombinationKeepsTheOthersBitsAndAddsOnlyItsOwn() {
        let bit = UInt32(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR)
        for haptics in [false, true] {
            for orientation in [false, true] {
                for compass in [false, true] {
                    for refresh in [false, true] {
                        for clipboard in [false, true] {
                            for biometric in [false, true] {
                                let without = LiveRuntime.hostFeatures(
                                    hapticsAvailable: haptics, followsDeviceOrientation: orientation,
                                    compassAvailable: compass, highRefresh: refresh, clipboard: clipboard,
                                    biometric: biometric)
                                let with = LiveRuntime.hostFeatures(
                                    hapticsAvailable: haptics, followsDeviceOrientation: orientation,
                                    compassAvailable: compass, highRefresh: refresh, clipboard: clipboard,
                                    biometric: biometric, wideColour: true)
                                #expect(with == without | bit)
                                #expect(without & bit == 0)
                            }
                        }
                    }
                }
            }
        }
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing

@testable import Andarium

/// The environment names a harness launch uses are the application's
/// (`Andarium/README.md#automation`).
struct LaunchEnvironmentTests {
    @Test func everySettingHasItsOwnName() {
        let names = LaunchOverrides.Setting.allCases.map { LaunchOverrides.environmentName($0) }
        #expect(Set(names).count == LaunchOverrides.Setting.allCases.count)
    }

    @Test func readsTheNamesOfKernariumAndAndarium() {
        let overrides = LaunchOverrides(
            environment: [
                "KERNARIUM_VCPU_COUNT": "2",
                "KERNARIUM_GUEST_MEMORY_MIB": "1536",
                "KERNARIUM_ANDROID_DISK_SIZE_GIB": "32",
                "KERNARIUM_DISPLAY_SCALE": "1.5",
                "ANDARIUM_START": "recovery",
                "ANDARIUM_ERASE": "1",
                "ANDARIUM_STATS": "1",
                "ANDARIUM_GUEST_INSTANCE": "legacy-test",
            ],
            processorCount: 6
        )
        #expect(overrides.vCPUCount == 2)
        #expect(overrides.memoryMiB == 1536)
        #expect(overrides.capacityGiB == 32)
        #expect(overrides.displayScale == .factor(1.5))
        #expect(overrides.start == .recovery)
        #expect(overrides.erase)
        #expect(overrides.statistics == true)
        #expect(overrides.instance == "legacy-test")
    }

    @Test func theDisplayScaleIsStatedByNameOrByTheEarlierRetinaName() {
        func stated(_ environment: [String: String]) -> GuestDisplayScale? {
            LaunchOverrides(environment: environment, processorCount: 6).displayScale
        }
        #expect(stated(["KERNARIUM_DISPLAY_SCALE": "native"]) == .native)
        #expect(stated(["KERNARIUM_DISPLAY_SCALE": "1"]) == .points)
        // What harnesses stated before the scale: on is native, off is 1.0.
        #expect(stated(["KERNARIUM_RETINA_MODE": "1"]) == .native)
        #expect(stated(["KERNARIUM_RETINA_MODE": "0"]) == .points)
        #expect(stated(["KERNARIUM_DISPLAY_SCALE": "2", "KERNARIUM_RETINA_MODE": "1"]) == .factor(2))
        #expect(stated(["KERNARIUM_DISPLAY_SCALE": "sharpest"]) == nil)
    }

    @Test func isolatedGuestsHaveSeparateStorage() {
        let ordinary = AppEntry.guestDirectory()
        let isolated = AppEntry.guestDirectory(instance: "legacy-test")
        #expect(ordinary.lastPathComponent == "Guest")
        #expect(isolated.lastPathComponent == "legacy-test")
        #expect(isolated.deletingLastPathComponent().lastPathComponent == "TestGuests")
        #expect(isolated != ordinary)
    }

    @Test func theThermalStateIsStatedByNameAndAnythingElseIsNoSetting() {
        #expect(ThermalOverride.environmentName == "ANDARIUM_THERMAL_STATE")
        for (word, state) in [
            ("nominal", HostThermalState.nominal), ("fair", .fair), ("serious", .serious), ("critical", .critical),
            ("Serious", .serious),
        ] {
            #expect(ThermalOverride.stated(in: ["ANDARIUM_THERMAL_STATE": word]) == state, "\(word)")
        }
        for word in ["", "hot", "3", "emergency", "serious "] {
            #expect(ThermalOverride.stated(in: ["ANDARIUM_THERMAL_STATE": word]) == nil, "\(word)")
        }
        #expect(ThermalOverride.stated(in: [:]) == nil)
    }

    @Test func aLaunchThatStatesTheThermalStateIsAHarnesss() {
        let none = LaunchOverrides(environment: [:], processorCount: 4)
        #expect(AppEntry.isPersonsLaunch(overrides: none, environment: [:]))
        #expect(!AppEntry.isPersonsLaunch(overrides: none, environment: ["ANDARIUM_THERMAL_STATE": "serious"]))
    }

    @Test func aLaunchThatRunsTheSpeechCheckIsAHarnesss() {
        #expect(SpeechCheckLaunch.requested(in: ["ANDARIUM_SPEECH_CHECK": "1"]))
        for word in ["", "0", "true", "1 "] {
            #expect(!SpeechCheckLaunch.requested(in: ["ANDARIUM_SPEECH_CHECK": word]), "\(word)")
        }
        #expect(!SpeechCheckLaunch.requested(in: [:]))
        let none = LaunchOverrides(environment: [:], processorCount: 4)
        #expect(!AppEntry.isPersonsLaunch(overrides: none, environment: ["ANDARIUM_SPEECH_CHECK": "1"]))
    }

    @Test func theHapticsSettingSilencesALaunchOnlyWhenItIsZero() {
        #expect(HapticsLaunch.environmentName == "ANDARIUM_HAPTICS")
        #expect(HapticsLaunch.silences(in: ["ANDARIUM_HAPTICS": "0"]))
        // Anything else is no setting, and the person's switch decides.
        for word in ["", "1", "off", "false", "00", "0 "] {
            #expect(!HapticsLaunch.silences(in: ["ANDARIUM_HAPTICS": word]), "\(word)")
        }
        #expect(!HapticsLaunch.silences(in: [:]))
    }

    @Test func aLaunchThatOnlySilencesHapticsIsStillThePersonsLaunch() {
        // A silent phone makes no other difference to the launch: it stays one
        // that announces the release notes, and no setting `LaunchOverrides`
        // holds, so the pointer, statistics and JIT keep the person's choices.
        let environment = ["ANDARIUM_HAPTICS": "0"]
        let overrides = LaunchOverrides(environment: environment, processorCount: 4)
        #expect(overrides.isEmpty)
        #expect(AppEntry.isPersonsLaunch(overrides: overrides, environment: environment))
    }

    @Test func theBackgroundModesAreOfferedUnlessTheLaunchSaysOff() {
        #expect(BackgroundModesLaunch.environmentName == "ANDARIUM_BACKGROUND_MODES")
        #expect(BackgroundModesLaunch.availability(in: [:]) == .on)
        #expect(BackgroundModesLaunch.availability(in: ["ANDARIUM_BACKGROUND_MODES": "off"]) == .off)
        for other in ["", "1", "true", "on", "OFF", "0", "off "] {
            #expect(BackgroundModesLaunch.availability(in: ["ANDARIUM_BACKGROUND_MODES": other]) == .on, "\(other)")
        }
    }

    @Test func bluetoothLEIsAvailableOnlyWhenTheLaunchSaysOn() {
        #expect(BluetoothLELaunch.environmentName == "ANDARIUM_BLUETOOTH_LE")
        #expect(BluetoothLELaunch.availability(in: [:]) == .off)
        #expect(BluetoothLELaunch.availability(in: ["ANDARIUM_BLUETOOTH_LE": "on"]) == .on)
        for other in ["", "1", "true", "ON", "off", "0", "on "] {
            #expect(BluetoothLELaunch.availability(in: ["ANDARIUM_BLUETOOTH_LE": other]) == .off, "\(other)")
        }
        // The report's own setting names a period and does not make the feature available.
        #expect(BluetoothLELaunch.availability(in: ["ANDARIUM_BLUETOOTH_REPORT_SECONDS": "30"]) == .off)
    }

    @Test func aLaunchThatOnlyStatesBluetoothLEIsStillThePersonsLaunch() {
        let environment = ["ANDARIUM_BLUETOOTH_LE": "on"]
        #expect(AppEntry.isPersonsLaunch(overrides: LaunchOverrides(), environment: environment))
    }

    @Test func aLaunchThatOnlyStatesTheBackgroundModesIsStillThePersonsLaunch() {
        let environment = ["ANDARIUM_BACKGROUND_MODES": "off"]
        #expect(AppEntry.isPersonsLaunch(overrides: LaunchOverrides(), environment: environment))
    }

    /// The models are made over an isolated guest of their own, so that no row
    /// opens the ordinary guest or consumes its pause marker; an isolated
    /// launch puts the hub's cache beside that guest, which the rows that
    /// replace the hub take turns over (`AndroidAppsHubLock`).
    @MainActor
    @Test func theModelOfALaunchOffersTheModesUnlessTheLaunchTurnsThemOff() async {
        await AndroidAppsHubLock.shared.acquire()
        let name = "launch-environment-modes"
        defer {
            try? FileManager.default.removeItem(at: AppEntry.guestDirectory(instance: name))
            Task { await AndroidAppsHubLock.shared.release() }
        }
        var isolated = LaunchOverrides()
        isolated.instance = name
        let entry = AppEntry(overrides: isolated)
        // The launch of a person, and of a harness that says nothing of them.
        for environment in [[:], ["ANDARIUM_HAPTICS": "0"], ["ANDARIUM_BACKGROUND_MODES": "1"]] as [[String: String]] {
            #expect(entry.makeModel(environment: environment).backgroundModes == .on, "\(environment)")
        }
        let off = entry.makeModel(environment: ["ANDARIUM_BACKGROUND_MODES": "off"])
        #expect(off.backgroundModes == .off)
        #expect(off.backgroundOffer.modes == [.pause])
        // The probe's model is made apart from the ordinary one's.
        #expect(entry.makeModel(environment: ["ANDARIUM_INPUT_PROBE": "1"]).backgroundModes == .on)
        #expect(
            entry.makeModel(environment: ["ANDARIUM_INPUT_PROBE": "1", "ANDARIUM_BACKGROUND_MODES": "off"])
                .backgroundModes == .off)
    }

    /// The models are made over an isolated guest of their own, as the row above's are, so that none opens the
    /// ordinary guest or consumes its pause marker.
    @MainActor
    @Test func theModelOfALaunchOffersBluetoothLEOnlyWhenTheLaunchStatesIt() async {
        await AndroidAppsHubLock.shared.acquire()
        let name = "launch-environment-bluetooth-le"
        defer {
            try? FileManager.default.removeItem(at: AppEntry.guestDirectory(instance: name))
            Task { await AndroidAppsHubLock.shared.release() }
        }
        var isolated = LaunchOverrides()
        isolated.instance = name
        let entry = AppEntry(overrides: isolated)
        // The launch of a person, and of a harness that says nothing of it.
        for environment in [[:], ["ANDARIUM_HAPTICS": "0"], ["ANDARIUM_BLUETOOTH_LE": "1"]] as [[String: String]] {
            let model = entry.makeModel(environment: environment)
            #expect(model.bluetoothLE == .off, "\(environment)")
            #expect(!model.bluetoothOffered, "\(environment)")
            // Core Bluetooth is not read at all: no controller, so iOS is never asked.
            #expect(model.bluetooth == nil, "\(environment)")
        }
        let stated = entry.makeModel(environment: ["ANDARIUM_BLUETOOTH_LE": "on"])
        #expect(stated.bluetoothLE == .on)
        #expect(stated.bluetooth != nil)
        // The probe's model is made apart from the ordinary one's.
        #expect(entry.makeModel(environment: ["ANDARIUM_INPUT_PROBE": "1"]).bluetoothLE == .off)
        #expect(
            entry.makeModel(environment: ["ANDARIUM_INPUT_PROBE": "1", "ANDARIUM_BLUETOOTH_LE": "on"]).bluetoothLE == .on)
    }

    #if ANDARIUM_BLUETOOTH && DEBUG
    @Test func theBluetoothReportPeriodIsWholeSecondsFromFiveToSixHundredAndAnythingElseIsNoSetting() {
        #expect(BluetoothReportLaunch.environmentName == "ANDARIUM_BLUETOOTH_REPORT_SECONDS")
        func stated(_ word: String) -> Duration? {
            BluetoothReportLaunch.stated(in: ["ANDARIUM_BLUETOOTH_REPORT_SECONDS": word])
        }
        for (word, seconds) in [("5", 5), ("6", 6), ("30", 30), ("599", 599), ("600", 600), ("05", 5)] {
            #expect(stated(word) == .seconds(seconds), "\(word)")
        }
        for word in [
            "", "4", "0", "-5", "601", "1000", "5.5", "10.0", "1e1", "0x10", " 10", "10 ", "ten", "NaN", "inf",
            "99999999999999999999",
        ] {
            #expect(stated(word) == nil, "\(word)")
        }
        #expect(BluetoothReportLaunch.stated(in: [:]) == nil)
        #expect(BluetoothReportLaunch.stated(in: ["ANDARIUM_THERMAL_STATE": "30"]) == nil)
    }

    @Test func aLaunchThatOnlyStatesTheBluetoothReportIsStillThePersonsLaunch() {
        // The report only prints: it changes nothing the person sees or keeps.
        let environment = ["ANDARIUM_BLUETOOTH_REPORT_SECONDS": "30"]
        let overrides = LaunchOverrides(environment: environment, processorCount: 4)
        #expect(overrides.isEmpty)
        #expect(AppEntry.isPersonsLaunch(overrides: overrides, environment: environment))
    }
    #endif

    @MainActor
    @Test func theModelOfASilencedLaunchPlaysNoHapticsAndKeepsTheChoice() {
        let entry = AppEntry.fromArguments()
        let silenced = entry.makeModel(environment: ["ANDARIUM_HAPTICS": "0"])
        #expect(silenced.hapticsSilencedByLaunch)
        #expect(!silenced.hapticsPlays)
        // The switch is the person's and reads as stored.
        #expect(silenced.hapticsOn)
        for environment in [[:], ["ANDARIUM_HAPTICS": "1"]] as [[String: String]] {
            let model = entry.makeModel(environment: environment)
            #expect(!model.hapticsSilencedByLaunch)
            #expect(model.hapticsPlays == model.hapticsOn)
        }
    }

    /// A UI test's input-probe launch builds its model on a path of its own.
    /// It is an automated run too, and the side keys it opens must stay as
    /// silent as the ordinary launch's: both flags together.
    @MainActor
    @Test func anInputProbeLaunchAppliesTheSilentPhoneToo() {
        let entry = AppEntry.fromArguments()
        let both = entry.makeModel(environment: ["ANDARIUM_INPUT_PROBE": "1", "ANDARIUM_HAPTICS": "0"])
        #expect(both.inputProbe != nil, "the probe's model, not the ordinary launch's")
        #expect(both.hapticsSilencedByLaunch)
        #expect(!both.interfaceFeedbackPlays)
        #expect(both.hapticsOn)
        // The probe alone silences nothing.
        for environment in [["ANDARIUM_INPUT_PROBE": "1"], ["ANDARIUM_INPUT_PROBE": "1", "ANDARIUM_HAPTICS": "1"]] {
            let probe = entry.makeModel(environment: environment)
            #expect(probe.inputProbe != nil)
            #expect(!probe.hapticsSilencedByLaunch)
            #expect(probe.interfaceFeedbackPlays)
        }
        // And the silent phone alone is not the probe.
        #expect(entry.makeModel(environment: ["ANDARIUM_HAPTICS": "0"]).inputProbe == nil)
    }

    /// The translated libraries are in every launch's starts but one that
    /// states `ANDARIUM_AOT=0`: no other mark of a harness, and no value an
    /// earlier version stored for its switch, keeps them out.
    @MainActor
    @Test func everyLaunchKeepsTheLibrariesInUnlessItStatesZero() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: Self.retiredAotKey)
        defer {
            if let kept { defaults.set(kept, forKey: Self.retiredAotKey) }
            else { defaults.removeObject(forKey: Self.retiredAotKey) }
        }
        // An earlier version's "off" is no longer read, and is left where it is.
        defaults.set(false, forKey: Self.retiredAotKey)
        let entry = AppEntry.fromArguments()
        let marks: [[String: String]] = [
            [:], ["ANDARIUM_JIT": "0"], ["ANDARIUM_JIT": "1"],
            ["ANDARIUM_THERMAL_STATE": "serious"], ["ANDARIUM_HEAT_LIMIT": "0"],
            ["ANDARIUM_INPUT_PROBE": "1"], ["ANDARIUM_OLD_APPS_PROBE": "1"],
            ["ANDARIUM_ANDROID_APPS_PROBE": "1"], ["XCTestConfigurationFilePath": "/tmp/x"],
            ["KERNARIUM_ANDROID_BOOT_MODE": "recovery"], ["ANDARIUM_AOT": "1"],
        ]
        for environment in marks {
            #expect(!TranslatedLibrariesLaunch.keptOut(in: environment), "\(environment)")
            #expect(!entry.makeModel(environment: environment).translatedLibrariesKeptOut, "\(environment)")
        }
        #expect(defaults.object(forKey: Self.retiredAotKey) as? Bool == false, "the stored value was changed")
    }

    /// The key the earlier switch stored its choice under.
    private static let retiredAotKey = "andarium.translatedLibraries"

    /// A person's launch removes the stored value of the JIT switch that earlier
    /// versions kept; a harness launch leaves everything stored as it is.
    @MainActor
    @Test func aPersonsLaunchRemovesTheStoredJitSwitchAndAHarnessLaunchLeavesIt() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: RetiredJitSwitch.key)
        defer {
            if let kept { defaults.set(kept, forKey: RetiredJitSwitch.key) }
            else { defaults.removeObject(forKey: RetiredJitSwitch.key) }
        }
        let entry = AppEntry.fromArguments()
        defaults.set(true, forKey: RetiredJitSwitch.key)
        for environment in [
            ["ANDARIUM_JIT": "0"], ["ANDARIUM_JIT": "1"], ["ANDARIUM_INPUT_PROBE": "1"],
            // The engine selection alone, the debugger's gate alone and the
            // haptics setting alone are the marks of automation and of the
            // standalone debugger helper: none of them is a person's launch
            // for this removal, though the first two leave the release notes.
            ["KERNARIUM_EXECUTION_ENGINE": "gadgets"], ["KERNARIUM_EXECUTION_ENGINE": "jit"],
            ["ANDARIUM_JIT_DEBUGGER": "1"], ["ANDARIUM_HAPTICS": "0"],
        ] {
            _ = entry.makeModel(environment: environment)
            #expect(defaults.object(forKey: RetiredJitSwitch.key) != nil, "\(environment) removed it")
        }
        _ = entry.makeModel(environment: [:])
        #expect(defaults.object(forKey: RetiredJitSwitch.key) == nil, "a person's launch kept it")
    }

    /// The removal has its own guard: the release notes' notion of a person's
    /// launch stays as it is.
    @Test func theRemovalGuardIsNarrowerThanTheReleaseNotes() {
        let engineOnly = ["KERNARIUM_EXECUTION_ENGINE": "gadgets"]
        let overrides = LaunchOverrides(environment: engineOnly, processorCount: 4)
        #expect(AppEntry.isPersonsLaunch(overrides: overrides, environment: engineOnly))
        #expect(!AppEntry.removesRetiredJitSwitch(overrides: overrides, environment: engineOnly))
        let none = LaunchOverrides(environment: [:], processorCount: 4)
        #expect(AppEntry.removesRetiredJitSwitch(overrides: none, environment: [:]))
        // A setting that is no mark of the engine or of automation does not
        // keep the value.
        #expect(AppEntry.removesRetiredJitSwitch(overrides: none, environment: ["HOME": "/"]))
    }

    /// The model carries what the launch says about the engine, from the
    /// environment it was given and not the process's.
    @MainActor
    @Test func theModelOfALaunchHasTheEnginePolicyItsEnvironmentStates() {
        let entry = AppEntry.fromArguments()
        #expect(entry.makeModel(environment: [:]).jitPolicy == .automatic)
        #expect(entry.makeModel(environment: ["ANDARIUM_JIT": "1"]).jitPolicy == .requireJit)
        #expect(entry.makeModel(environment: ["ANDARIUM_JIT": "0"]).jitPolicy == .forceGadgets)
        #expect(entry.makeModel(environment: ["KERNARIUM_EXECUTION_ENGINE": "gadgets"]).jitPolicy == .forceGadgets)
        // The Simulator offers no JIT, whatever the launch says.
        #expect(!entry.makeModel(environment: ["ANDARIUM_JIT": "1"]).jitAvailable)
    }

    /// The runtime's engine selection alone says no more than which engine runs:
    /// it does not make the launch a harness's for the release notes.
    @Test func theEngineSelectionAloneLeavesTheLaunchThePersons() {
        let environment = ["KERNARIUM_EXECUTION_ENGINE": "gadgets"]
        let overrides = LaunchOverrides(environment: environment, processorCount: 4)
        #expect(AppEntry.isPersonsLaunch(overrides: overrides, environment: environment))
    }

    /// A harness launch keeps the translated libraries out of its run with
    /// `ANDARIUM_AOT=0`, which is how a device run measures an engine with and
    /// without them. `1`, which the runners also use to ask a run to prove the
    /// libraries were entered, changes no start; either marks a harness launch.
    @Test func aHarnessLaunchThatStatesZeroKeepsTheLibrariesOutAndOneChangesNothing() {
        for (value, kept) in [("0", true), ("1", false)] {
            let environment = ["ANDARIUM_AOT": value]
            let overrides = LaunchOverrides(environment: environment, processorCount: 4)
            #expect(TranslatedLibrariesLaunch.stated(in: environment) == !kept)
            #expect(TranslatedLibrariesLaunch.keptOut(in: environment) == kept, "\(value)")
            #expect(!AppEntry.isPersonsLaunch(overrides: overrides, environment: environment), "\(value)")
        }
        // Anything else is no setting: the launch is the person's own.
        for value in ["", "yes", "2", "off"] {
            let environment = ["ANDARIUM_AOT": value]
            #expect(TranslatedLibrariesLaunch.stated(in: environment) == nil, "\(value)")
            #expect(!TranslatedLibrariesLaunch.keptOut(in: environment), "\(value)")
            #expect(AppEntry.isPersonsLaunch(
                overrides: LaunchOverrides(environment: environment, processorCount: 4), environment: environment), "\(value)")
        }
        #expect(TranslatedLibrariesLaunch.stated(in: [:]) == nil)
        #expect(!TranslatedLibrariesLaunch.keptOut(in: [:]))
    }

    /// The same through the model the application builds, whatever an earlier
    /// version stored.
    @MainActor
    @Test func theModelOfALaunchThatStatesZeroKeepsTheLibrariesOutOfItsStarts() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: Self.retiredAotKey)
        defer {
            if let kept { defaults.set(kept, forKey: Self.retiredAotKey) }
            else { defaults.removeObject(forKey: Self.retiredAotKey) }
        }
        defaults.set(true, forKey: Self.retiredAotKey)
        let entry = AppEntry.fromArguments()
        let off = entry.makeModel(environment: ["ANDARIUM_AOT": "0"])
        #expect(off.translatedLibrariesKeptOut)
        let on = entry.makeModel(environment: ["ANDARIUM_AOT": "1"])
        #expect(!on.translatedLibrariesKeptOut)
        #expect(defaults.object(forKey: Self.retiredAotKey) as? Bool == true, "the launch changed the stored value")
    }

    /// The model the application builds: a harness launch (one that states any setting) starts the screen area
    /// on the default and keeps nothing, and the person's own launch reads what is stored and carries the earlier
    /// switch over.
    @MainActor
    @Test func theModelOfAHarnessLaunchDoesNotInheritTheScreenAreaChoice() {
        let defaults = UserDefaults.standard
        let kept = [ScreenAreaPreference.key, ScreenAreaPreference.legacyKey].map { ($0, defaults.object(forKey: $0)) }
        defer {
            for (key, value) in kept {
                if let value { defaults.set(value, forKey: key) } else { defaults.removeObject(forKey: key) }
            }
        }
        defaults.removeObject(forKey: ScreenAreaPreference.legacyKey)
        let stored = ScreenArea.safeArea
        ScreenAreaPreference(defaults: defaults).keep(stored)
        var states = LaunchOverrides()
        states.statistics = false
        let harness = AppEntry(overrides: states).makeModel(environment: [:])
        #expect(harness.screenArea == ScreenAreaPreference.defaultArea)
        #expect(harness.screenAreaDecidedByLaunch)
        #expect(harness.screenAreaToKeep == nil)
        let person = AppEntry(overrides: LaunchOverrides()).makeModel(environment: [:])
        #expect(person.screenArea == stored)
        #expect(!person.screenAreaDecidedByLaunch)
        #expect(person.screenAreaToKeep == stored)
    }

    /// A harness that states only the environment's setting (the JIT's) is a harness: it starts the screen area
    /// on the default and keeps nothing, like every other choice, so a stored Extend to bottom neither shows in
    /// its run nor is replaced by it.
    @MainActor
    @Test func theModelOfAJitOnlyLaunchDoesNotInheritOrKeepTheScreenAreaChoice() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: ScreenAreaPreference.key)
        defer {
            if let kept { defaults.set(kept, forKey: ScreenAreaPreference.key) } else { defaults.removeObject(forKey: ScreenAreaPreference.key) }
        }
        ScreenAreaPreference(defaults: defaults).keep(.bottom)
        let entry = AppEntry(overrides: LaunchOverrides())
        let harness = entry.makeModel(environment: ["ANDARIUM_JIT": "0"])
        #expect(harness.screenArea == ScreenAreaPreference.defaultArea)
        #expect(harness.screenAreaDecidedByLaunch)
        #expect(harness.screenAreaToKeep == nil)
        harness.setScreenArea(.safeArea)
        #expect(harness.screenAreaToKeep == nil, "what a harness run sets is not kept")
        let person = entry.makeModel(environment: [:])
        #expect(person.screenArea == .bottom)
        #expect(person.screenAreaToKeep == .bottom)
    }

    /// A harness launch can state the Screen area it starts with, by name or as the preview's `-screenArea`: it is
    /// that run's, and the stored choice stays.
    @MainActor
    @Test func aLaunchThatStatesTheScreenAreaStartsWithItAndKeepsNothing() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: ScreenAreaPreference.key)
        defer {
            if let kept { defaults.set(kept, forKey: ScreenAreaPreference.key) } else { defaults.removeObject(forKey: ScreenAreaPreference.key) }
        }
        ScreenAreaPreference(defaults: defaults).keep(.bottom)
        var states = LaunchOverrides()
        states.screenArea = .safeArea
        let model = AppEntry(overrides: states).makeModel(environment: [:])
        #expect(model.screenArea == .safeArea)
        #expect(model.screenAreaDecidedByLaunch && model.screenAreaToKeep == nil)
        #expect(ScreenAreaPreference(defaults: defaults).area == .bottom, "the stored choice stays")
        let named = LaunchOverrides(environment: ["ANDARIUM_SCREEN_AREA": "safeArea", "ANDARIUM_START": "normal"], processorCount: 6)
        #expect(named.screenArea == .safeArea && named.start == .normal)
    }

    /// The input probe's model is a harness's too: it starts on the default with nothing kept, so a preference
    /// written for another setting (Show on screen) never replaces the stored Extend to bottom with the default.
    @MainActor
    @Test func theInputProbeModelNeitherInheritsNorWritesTheScreenAreaChoice() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: ScreenAreaPreference.key)
        defer {
            if let kept { defaults.set(kept, forKey: ScreenAreaPreference.key) } else { defaults.removeObject(forKey: ScreenAreaPreference.key) }
        }
        ScreenAreaPreference(defaults: defaults).keep(.bottom)
        let probe = AppEntry(overrides: LaunchOverrides()).makeModel(environment: ["ANDARIUM_INPUT_PROBE": "1"])
        #expect(probe.screenArea == ScreenAreaPreference.defaultArea)
        #expect(probe.screenAreaDecidedByLaunch)
        #expect(probe.screenAreaToKeep == nil)
        let suite = "InputProbeScreenArea.\(UUID().uuidString)"
        let store = UserDefaults(suiteName: suite)!
        defer { store.removePersistentDomain(forName: suite) }
        ScreenAreaPreference(defaults: store).keep(.bottom)
        PreferenceKeeper(model: probe, defaults: store).keep()
        #expect(ScreenAreaPreference(defaults: store).area == .bottom, "a write for another setting leaves it")
    }

    /// The input probe honours the Screen area a launch states, like the ordinary harness launch: it is that
    /// run's, and the stored choice stays.
    @MainActor
    @Test func theInputProbeModelStartsWithTheScreenAreaALaunchStates() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: ScreenAreaPreference.key)
        defer {
            if let kept { defaults.set(kept, forKey: ScreenAreaPreference.key) } else { defaults.removeObject(forKey: ScreenAreaPreference.key) }
        }
        ScreenAreaPreference(defaults: defaults).keep(.bottom)
        var states = LaunchOverrides()
        states.screenArea = .safeArea
        let probe = AppEntry(overrides: states).makeModel(environment: ["ANDARIUM_INPUT_PROBE": "1"])
        #expect(probe.screenArea == .safeArea)
        #expect(probe.screenAreaDecidedByLaunch && probe.screenAreaToKeep == nil)
        #expect(ScreenAreaPreference(defaults: defaults).area == .bottom, "the stored choice stays")
    }

    /// The person's own launch carries over what the earlier switch stored; a harness launch leaves it.
    @MainActor
    @Test func theModelOfAPersonsLaunchCarriesTheEarlierSwitchOver() {
        let defaults = UserDefaults.standard
        let kept = [ScreenAreaPreference.key, ScreenAreaPreference.legacyKey].map { ($0, defaults.object(forKey: $0)) }
        defer {
            for (key, value) in kept {
                if let value { defaults.set(value, forKey: key) } else { defaults.removeObject(forKey: key) }
            }
        }
        defaults.removeObject(forKey: ScreenAreaPreference.key)
        defaults.set(false, forKey: ScreenAreaPreference.legacyKey)
        var states = LaunchOverrides()
        states.statistics = false
        _ = AppEntry(overrides: states).makeModel(environment: [:])
        #expect(defaults.object(forKey: ScreenAreaPreference.legacyKey) as? Bool == false, "a harness launch touches nothing")
        let person = AppEntry(overrides: LaunchOverrides()).makeModel(environment: [:])
        #expect(person.screenArea == .safeArea)
        #expect(defaults.object(forKey: ScreenAreaPreference.legacyKey) == nil)
        #expect(defaults.string(forKey: ScreenAreaPreference.key) == ScreenArea.safeArea.rawValue)
    }

    /// The model the application builds reads the person's kept opacity of the
    /// closed side keys, and starts at the default where none is kept.
    @MainActor
    @Test func theModelOfAPersonsLaunchReadsTheKeptSideKeysOpacity() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: SideKeysPreference.key)
        defer {
            if let kept { defaults.set(kept, forKey: SideKeysPreference.key) }
            else { defaults.removeObject(forKey: SideKeysPreference.key) }
        }
        let entry = AppEntry.fromArguments()
        defaults.removeObject(forKey: SideKeysPreference.key)
        #expect(entry.makeModel(environment: [:]).sideKeysIdleOpacity == SideKeysPreference.defaultIdleOpacity)
        SideKeysPreference(defaults: defaults).keep(0.3)
        #expect(entry.makeModel(environment: [:]).sideKeysIdleOpacity == 0.3)
    }

    /// Every harness launch, whatever its only mark, starts the closed keys
    /// opaque and keeps nothing, so that a capture or a measured run never
    /// catches a fade and the person's choice is neither inherited nor
    /// overwritten.
    @Test func everyHarnessLaunchStartsTheSideKeysOpaqueAndKeepsNothing() throws {
        let name = "andarium-tests-\(UUID().uuidString)"
        let defaults = try #require(UserDefaults(suiteName: name))
        defer { defaults.removePersistentDomain(forName: name) }
        let preference = SideKeysPreference(defaults: defaults)
        preference.keep(0.3)
        let marks: [[String: String]] = [
            ["ANDARIUM_JIT": "0"], ["ANDARIUM_THERMAL_STATE": "serious"], ["ANDARIUM_HEAT_LIMIT": "0"],
            ["ANDARIUM_INPUT_PROBE": "1"], ["ANDARIUM_OLD_APPS_PROBE": "1"], ["XCTestConfigurationFilePath": "/tmp/x"],
            ["KERNARIUM_ANDROID_BOOT_MODE": "recovery"],
        ]
        for environment in marks {
            let overrides = LaunchOverrides(environment: environment, processorCount: 4)
            let launch = AppEntry.sideKeysLaunch(overrides: overrides, environment: environment, preference: preference)
            #expect(launch.idleOpacity == 1, "\(environment)")
            #expect(!launch.keepsChanges, "\(environment)")
        }
        let own = AppEntry.sideKeysLaunch(
            overrides: LaunchOverrides(environment: [:], processorCount: 4), environment: [:], preference: preference)
        #expect(own.idleOpacity == 0.3)
        #expect(own.keepsChanges)
    }

    /// The same through the model the application builds, and through the
    /// input probe's path.
    @MainActor
    @Test func theModelOfAHarnessLaunchHasOpaqueSideKeysAndKeepsNothing() {
        let defaults = UserDefaults.standard
        let kept = defaults.object(forKey: SideKeysPreference.key)
        defer {
            if let kept { defaults.set(kept, forKey: SideKeysPreference.key) }
            else { defaults.removeObject(forKey: SideKeysPreference.key) }
        }
        SideKeysPreference(defaults: defaults).keep(0.3)
        let entry = AppEntry.fromArguments()
        for environment in [["ANDARIUM_JIT": "0"], ["ANDARIUM_INPUT_PROBE": "1"]] {
            let harness = entry.makeModel(environment: environment)
            #expect(harness.sideKeysIdleOpacity == 1, "\(environment)")
            #expect(harness.sideKeysIdleOpacityToKeep == nil, "\(environment)")
        }
        let person = entry.makeModel(environment: [:])
        #expect(person.sideKeysIdleOpacity == 0.3)
        #expect(person.sideKeysIdleOpacityToKeep == 0.3)
    }

    @Test func kernariumsBootModeAsksForARecoveryStartOnly() {
        #expect(LaunchOverrides(environment: ["KERNARIUM_ANDROID_BOOT_MODE": "recovery"], processorCount: 4).start == .recovery)
        #expect(LaunchOverrides(environment: ["KERNARIUM_ANDROID_BOOT_MODE": "normal"], processorCount: 4).start == nil)
        #expect(LaunchOverrides(environment: [:], processorCount: 4).isEmpty)
    }
}

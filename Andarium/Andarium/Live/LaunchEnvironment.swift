// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The names a harness launch gives `LaunchOverrides` settings in the
/// environment (`Andarium/README.md#automation`). The `KERNARIUM_` names mean
/// what they mean in Kernarium; the `ANDARIUM_` ones are Andarium's own.
extension LaunchOverrides {
    static func environmentName(_ setting: Setting) -> String {
        switch setting {
        case .vCPUCount: "KERNARIUM_VCPU_COUNT"
        case .memoryMiB: "KERNARIUM_GUEST_MEMORY_MIB"
        case .diskGiB: "KERNARIUM_ANDROID_DISK_SIZE_GIB"
        case .displayScale: "KERNARIUM_DISPLAY_SCALE"
        case .retinaMode: "KERNARIUM_RETINA_MODE"
        case .start: "ANDARIUM_START"
        case .bootMode: "KERNARIUM_ANDROID_BOOT_MODE"
        case .erase: "ANDARIUM_ERASE"
        case .stats: "ANDARIUM_STATS"
        case .instance: "ANDARIUM_GUEST_INSTANCE"
        case .followsOrientation: "ANDARIUM_FOLLOW_ORIENTATION"
        case .screenArea: "ANDARIUM_SCREEN_AREA"
        }
    }

    init(environment: [String: String], processorCount: Int) {
        self.init(processorCount: processorCount) { environment[Self.environmentName($0)] }
    }
}

/// The thermal state a harness launch states instead of iOS's, for the
/// Simulator (which reports nominal) and for automation: `nominal`, `fair`,
/// `serious` or `critical` in `ANDARIUM_THERMAL_STATE`. Anything else is no
/// setting.
nonisolated enum ThermalOverride {
    static let environmentName = "ANDARIUM_THERMAL_STATE"

    static func stated(in environment: [String: String]) -> HostThermalState? {
        switch environment[environmentName]?.lowercased() {
        case "nominal"?: .nominal
        case "fair"?: .fair
        case "serious"?: .serious
        case "critical"?: .critical
        default: nil
        }
    }
}

/// The state of Settings' "When hot" a harness launch states for its run
/// (`ANDARIUM_HEAT_LIMIT`): "1" limits the frame rate while the device is hot
/// and "0" tells Android nothing hot, whatever the person chose; anything else
/// is no setting. The stored choice stays as it is
/// (`HeatLimitPreference.launch`).
nonisolated enum HeatLimitLaunch {
    static let environmentName = "ANDARIUM_HEAT_LIMIT"

    static func stated(in environment: [String: String]) -> Bool? {
        switch environment[environmentName] {
        case "1"?: true
        case "0"?: false
        default: nil
        }
    }
}

/// The state of the Display sheet's "120 Hz" a harness launch states for its
/// run (`ANDARIUM_HIGH_REFRESH`): "1" asks for the 120 Hz display at the start
/// of Android, where the screen can show it, and "0" does not, whatever the
/// person chose; anything else is no setting. The stored choice stays as it is
/// (`HighRefreshPreference.launch`).
nonisolated enum HighRefreshLaunch {
    static let environmentName = "ANDARIUM_HIGH_REFRESH"

    static func stated(in environment: [String: String]) -> Bool? {
        switch environment[environmentName] {
        case "1"?: true
        case "0"?: false
        default: nil
        }
    }
}

/// Whether a harness launch keeps the translated libraries (AOT) out of its
/// run (`ANDARIUM_AOT=0`). AOT is always on otherwise, with no switch in the
/// application: `1`, which the device runners also use to ask a run to prove
/// the libraries were entered, is what every start does already, and anything
/// else is no setting. It is how a device run measures an engine with and
/// without them, since the runner passes only `KERNARIUM_` and `ANDARIUM_`
/// names. Either value marks the launch as a harness's.
nonisolated enum TranslatedLibrariesLaunch {
    static let environmentName = "ANDARIUM_AOT"

    static func stated(in environment: [String: String]) -> Bool? {
        switch environment[environmentName] {
        case "1"?: true
        case "0"?: false
        default: nil
        }
    }

    /// Whether the launch keeps the libraries out of its starts.
    static func keptOut(in environment: [String: String]) -> Bool {
        stated(in: environment) == false
    }
}

/// A harness launch's choice of the vCPU threads' quality of service while a
/// sound plays behind the screen (`ANDARIUM_BACKGROUND_QOS`): `user-initiated`
/// raises them for as long as the throttle is lifted for the sound, and
/// `default` leaves them as they are, as the application did before the raise.
/// Anything else is no setting, and the raise stands. It is how a device run
/// compares the two, since the runner passes only `KERNARIUM_` and
/// `ANDARIUM_` names; it keeps nothing, and a launch that states only it is
/// still the person's own.
nonisolated enum BackgroundQoSLaunch {
    static let environmentName = "ANDARIUM_BACKGROUND_QOS"

    static func raises(in environment: [String: String]) -> Bool {
        environment[environmentName] != "default"
    }
}

/// How much sound the output holds for Android's media behind the screen, as a
/// harness launch states it for its run (`ANDARIUM_AUDIO_CUSHION_MS`): a number
/// of milliseconds, 0 for none, more than `maximumMilliseconds` reads as that
/// many; anything else, and no setting, is the default. It is how a device run
/// compares the cushion on and off on one build, since the runner passes only
/// `KERNARIUM_` and `ANDARIUM_` names, and it keeps nothing. With 0 the output
/// is what it was without the cushion, and the policy tells it nothing.
nonisolated enum AudioCushionLaunch {
    static let environmentName = "ANDARIUM_AUDIO_CUSHION_MS"
    /// The depth of a launch that states none.
    static let defaultMilliseconds = 3000
    /// The runtime's own bound (`KERNARIUM_RUNTIME_AUDIO_CUSHION_MAXIMUM_MS`).
    static let maximumMilliseconds = 6000

    static func milliseconds(in environment: [String: String]) -> Int {
        guard let text = environment[environmentName], let value = Int(text), value >= 0 else {
            return defaultMilliseconds
        }
        return min(value, maximumMilliseconds)
    }
}

/// Whether a launch turns the two background modes that keep Android running
/// behind the screen off (`ANDARIUM_BACKGROUND_MODES=off`;
/// `BackgroundModeAvailability`). Anything else, and no setting, leaves them
/// offered. Off, the mode in force is Pause, nothing names the others and the
/// stored choice stays as it is. It is read once, at the launch, and is no
/// setting that `LaunchOverrides` holds, so a launch that states only it is
/// still the person's own.
nonisolated enum BackgroundModesLaunch {
    static let environmentName = "ANDARIUM_BACKGROUND_MODES"

    static func availability(in environment: [String: String]) -> BackgroundModeAvailability {
        BackgroundModeAvailability(launchValue: environment[environmentName])
    }
}

/// Whether a harness launch offers Bluetooth LE for the guest
/// (`ANDARIUM_BLUETOOTH_LE=on`; `BluetoothLEAvailability`). Anything else, and
/// no setting, leaves it off, as in every shipped build: no row names it, no
/// session is made, iOS is never asked for Bluetooth, and the guest's stored
/// switch stays as it is. It is read once, at the launch, and is no setting
/// that `LaunchOverrides` holds, so a launch that states only it is still the
/// person's own.
nonisolated enum BluetoothLELaunch {
    static let environmentName = "ANDARIUM_BLUETOOTH_LE"

    static func availability(in environment: [String: String]) -> BluetoothLEAvailability {
        BluetoothLEAvailability(launchValue: environment[environmentName])
    }
}

/// A harness launch's silent phone (`ANDARIUM_HAPTICS=0`): for that launch the
/// device plays none of the guest's haptics, as it does while the person's
/// Haptics switch is off, and the stored switch stays as it is. Anything else
/// is no setting, and the switch decides. It silences the application's own
/// touch feedback too (`InterfaceFeedback`), which the switch does not
/// govern. It is not a setting that `LaunchOverrides` holds, so a launch that
/// states only it is still the person's own.
nonisolated enum HapticsLaunch {
    static let environmentName = "ANDARIUM_HAPTICS"

    static func silences(in environment: [String: String]) -> Bool {
        environment[environmentName] == "0"
    }
}

/// A UI test's launch (`ANDARIUM_INPUT_PROBE=1`): the session opens at once
/// with no guest behind it, and the guest's keyboard and mouse send to a log
/// the session shows (`InputProbe`). The UI tests of the hardware keyboard and
/// mouse drive the real application with it, because the runtime is out of
/// reach of a test that runs in another process. The probe's guest registers
/// each device when it is plugged, as a kernel with the hot-plug topic does;
/// `unregistered` makes it one that never does, as a kernel without it is.
nonisolated enum InputProbeLaunch {
    static let environmentName = "ANDARIUM_INPUT_PROBE"
    static let unregisteredValue = "unregistered"

    static func requested(in environment: [String: String]) -> Bool {
        environment[environmentName] == "1" || environment[environmentName] == unregisteredValue
    }

    /// Whether the probe's guest registers the devices it is given.
    static func guestRegisters(in environment: [String: String]) -> Bool {
        environment[environmentName] != unregisteredValue
    }

    /// `ANDARIUM_INPUT_PROBE_TIP=1` leaves the side keys' tip on, newly shown
    /// at the launch, where the probe hides the tips.
    static let tipEnvironmentName = "ANDARIUM_INPUT_PROBE_TIP"

    static func showsTip(in environment: [String: String]) -> Bool {
        requested(in: environment) && environment[tipEnvironmentName] == "1"
    }
}

/// A UI test's probe session with a scripted list of old apps in place of the
/// image's `kernarium_oldapp` command (`ANDARIUM_OLD_APPS_PROBE`): `apps` lists
/// two made-up apps, one of them on and open; `refuse` lists the same and
/// refuses every change; `none` lists none, as an image without the command.
/// Settings > Apps > Old app compatibility is then reachable without a guest.
nonisolated enum OldAppsProbeLaunch {
    static let environmentName = "ANDARIUM_OLD_APPS_PROBE"

    enum Script: String {
        case apps, refuse, none
    }

    static func script(in environment: [String: String]) -> Script? {
        InputProbeLaunch.requested(in: environment) ? environment[environmentName].flatMap(Script.init(rawValue:)) : nil
    }
}

/// A probe session with a played list of Android's apps in place of the
/// image's `kernarium_apps` tool (`ANDARIUM_ANDROID_APPS_PROBE=1`): Settings >
/// Apps > Add to Home Screen is reachable without a guest, and the cache and
/// the App Shortcuts hold the made-up apps, so Apple's Shortcuts shows their
/// tiles under Andarium.
nonisolated enum AndroidAppsProbeLaunch {
    static let environmentName = "ANDARIUM_ANDROID_APPS_PROBE"

    static func requested(in environment: [String: String]) -> Bool {
        InputProbeLaunch.requested(in: environment) && environment[environmentName] == "1"
    }
}

/// The development build's compass check (`ANDARIUM_COMPASS_READOUT=1`): the
/// application prints the device motion sample the guest's field comes from,
/// with iOS's own attitude and heading from it (`CompassReadout`).
nonisolated enum CompassReadoutLaunch {
    static let environmentName = "ANDARIUM_COMPASS_READOUT"

    static func requested(in environment: [String: String]) -> Bool {
        environment[environmentName] == "1"
    }
}

/// A harness launch that runs the silent speech check at Home as a person's
/// own launch does (`ANDARIUM_SPEECH_CHECK=1`): the check's result is what lets
/// a guest get the host's voices, and no other harness launch runs it. Only a
/// Debug build reads it, so a Release build neither names nor accepts it
/// (`scripts/check-release-archive.py`).
nonisolated enum SpeechCheckLaunch {
    static func requested(in environment: [String: String]) -> Bool {
        #if DEBUG
        environment["ANDARIUM_SPEECH_CHECK"] == "1"
        #else
        false
        #endif
    }
}

#if ANDARIUM_BLUETOOTH && DEBUG
/// A development build's console report of the run's Bluetooth
/// (`ANDARIUM_BLUETOOTH_REPORT_SECONDS`): the period, in whole seconds from 5
/// to 600, at which a normal run prints the report the bug report carries
/// (`BluetoothReportConsole`); anything else is no setting. Only a Debug build
/// reads it, so a Release build neither names nor prints it. It changes nothing
/// else, so a launch that states only it is still the person's own.
nonisolated enum BluetoothReportLaunch {
    static let environmentName = "ANDARIUM_BLUETOOTH_REPORT_SECONDS"
    static let seconds = 5...600

    static func stated(in environment: [String: String]) -> Duration? {
        guard let text = environment[environmentName], let value = Int(text), seconds.contains(value) else {
            return nil
        }
        return .seconds(value)
    }
}
#endif

extension AppEntry {
    /// Whether the launch is the person's own, which announces the release
    /// notes (`announceWhatsNew`). A launch that states any setting, the JIT
    /// or the thermal state or the heat limit or the 120 Hz display included, or runs under XCTest is a
    /// harness's.
    static func isPersonsLaunch(overrides: LaunchOverrides, environment: [String: String]) -> Bool {
        overrides.isEmpty && JitLaunchPolicy.stated(in: environment) == nil
            && ThermalOverride.stated(in: environment) == nil
            && HeatLimitLaunch.stated(in: environment) == nil
            && HighRefreshLaunch.stated(in: environment) == nil
            && TranslatedLibrariesLaunch.stated(in: environment) == nil
            && !InputProbeLaunch.requested(in: environment)
            && !CompassReadoutLaunch.requested(in: environment)
            && !SpeechCheckLaunch.requested(in: environment)
            && environment[OldAppsProbeLaunch.environmentName] == nil
            && environment[AndroidAppsProbeLaunch.environmentName] == nil
            && environment["XCTestConfigurationFilePath"] == nil
    }

    /// The settings, besides those `LaunchOverrides` reads, that a harness or a
    /// developer's launch states: the JIT, the engine, the debugger that serves
    /// it and the haptics. A person's launch states none of them.
    #if !NO_JIT
    private static let harnessSettings = [
        JitLaunchPolicy.jitSetting, JitLaunchPolicy.engineSetting, JitDebugger.servesSetting,
        HapticsLaunch.environmentName,
    ]
    #else
    private static let harnessSettings = [
        JitLaunchPolicy.jitSetting, JitLaunchPolicy.engineSetting, HapticsLaunch.environmentName,
    ]
    #endif

    /// Whether the launch removes the value earlier versions stored for the
    /// JIT switch (`RetiredJitSwitch`). Only a person's own launch does, and
    /// one that says nothing of the engine, the JIT, the debugger that serves
    /// it or the haptics: a harness launch, the standalone debugger helper's
    /// included, leaves the value, so that a version run after it finds the
    /// choice the person made.
    static func removesRetiredJitSwitch(overrides: LaunchOverrides, environment: [String: String]) -> Bool {
        isPersonsLaunch(overrides: overrides, environment: environment)
            && harnessSettings.allSatisfy { environment[$0] == nil }
    }

    /// Whether the launch reads the virtual machine the person chose for this
    /// start and offers the switcher: a person's own launch that states no
    /// launch setting at all (a malformed one included), the JIT's, the
    /// engine's, the debugger's and the haptics' among them. Every other
    /// launch, and an erase it asks for, acts on the ordinary virtual machine
    /// and leaves the choice as it is.
    static func readsSavedChoice(overrides: LaunchOverrides, environment: [String: String]) -> Bool {
        isPersonsLaunch(overrides: overrides, environment: environment)
            && harnessSettings.allSatisfy { environment[$0] == nil }
            && LaunchOverrides.Setting.allCases.allSatisfy { environment[LaunchOverrides.environmentName($0)] == nil }
    }

    /// How the closed side keys begin for a launch: what the person kept for
    /// their own launch, and fully opaque, keeping nothing, for every launch
    /// `isPersonsLaunch` refuses, so that a captured or measured run never
    /// catches a fade or stores a change.
    static func sideKeysLaunch(
        overrides: LaunchOverrides, environment: [String: String],
        preference: SideKeysPreference = SideKeysPreference()
    ) -> SideKeysPreference.Launch {
        preference.launch(automated: !isPersonsLaunch(overrides: overrides, environment: environment))
    }

    /// The file in an isolated guest instance's directory whose number, in
    /// mebibytes, stands for the device's free space while it exists, so that
    /// a harness launch drives the run's low-space pause without filling the
    /// disk. Only an isolated instance reads it.
    static let harnessFreeSpaceFile = "free-space-mib"

    static func harnessFreeSpace(
        in directory: URL, fallback: @escaping @Sendable () -> UInt64
    ) -> @Sendable () -> UInt64 {
        let file = directory.appendingPathComponent(harnessFreeSpaceFile)
        return {
            guard let text = try? String(contentsOf: file, encoding: .utf8),
                let mebibytes = UInt64(text.trimmingCharacters(in: .whitespacesAndNewlines))
            else { return fallback() }
            return mebibytes * Limits.bytesPerMiB
        }
    }

    /// The file in an isolated instance's directory that answers the screen
    /// over a guest paused for space as the person would: `resume`,
    /// `shutdown` or `check`. The harness has no finger, so the application
    /// takes the answer when the screen offers it, and removes the file.
    static let harnessSpaceAnswerFile = "space-answer"

    @MainActor
    static func answerSpaceScreenFromHarness(model: AppModel, directory: URL) {
        let file = directory.appendingPathComponent(harnessSpaceAnswerFile)
        Task { @MainActor [weak model] in
            while !Task.isCancelled, let model {
                try? await Task.sleep(for: .seconds(1))
                guard let text = try? String(contentsOf: file, encoding: .utf8),
                    let stage = model.spacePause?.stage, model.spacePause?.working == nil
                else { continue }
                let answer = text.trimmingCharacters(in: .whitespacesAndNewlines)
                switch (answer, stage) {
                case ("resume", .paused): model.resumeAfterSpacePause()
                case ("shutdown", .paused), ("shutdown", .notPaused): model.shutDownAfterSpacePause()
                case ("check", .notPaused): model.checkSpaceAfterPauseFailed()
                default: continue
                }
                print("Andarium: the harness answered the space screen: \(answer)")
                try? FileManager.default.removeItem(at: file)
            }
        }
    }
}

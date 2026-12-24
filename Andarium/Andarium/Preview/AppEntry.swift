// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import SwiftUI
import TipKit
import UIKit

/// The Simulator preview's entry. `-screen <name>` opens any screen or state
/// directly with mock data, so a simulator driven only by `simctl` reaches
/// every flow. The arguments are the keys `fromArguments()` reads.
struct AppEntry {
    func attachJitDisplay(to window: UIWindow) {}

    var screen: String
    /// Boot screens animate and continue into the session instead of holding.
    var play: Bool
    var lowSpace: Bool
    var resetTips: Bool
    /// The boot step a frozen boot screen shows, from 0; the screen's own
    /// when absent.
    var bootStage: Int?
    /// The Microphone switch asks the Simulator's own permission instead of
    /// taking the access as given, so `simctl privacy` and the system's
    /// alert drive it as they drive the device's.
    var systemMicrophone: Bool
    /// The Location switch asks the Simulator's own permission, as
    /// `systemMicrophone` does for the microphone: `simctl privacy` sets it
    /// and the system's alert asks.
    var systemLocation: Bool
    /// The Camera switch asks the Simulator's own permission, as
    /// `systemMicrophone` does for the microphone. The Simulator has no camera,
    /// so the preview takes it that the device has one: `simctl privacy` sets
    /// the access and the system's alert asks.
    var systemCamera: Bool
    /// How many CPU readings the stats overlay and Settings' Stats rows
    /// start with, and hold: 0 is a session before its first reading. Absent,
    /// the mock readings run on.
    var statsReadings: Int?
    /// Graphics memory in use, in MiB, held with `statsReadings`: a figure
    /// near the budget turns its bar orange.
    var statsVramMiB: Int?
    /// The engine the mock run is on ("-runEngine jit" or "gadgets"): the
    /// capsule and Settings' CPU row say so. Absent, no run has launched the
    /// runtime and nothing is said, as on a build with no JIT.
    var runEngine: String?
    /// The mock device: "iphone-18-pro-max", "ipad-mini-6" or "mac-64-gib"
    /// (a ruler of about a thousand positions); absent, the idiom's own mock.
    var device: String?
    /// What the mock installation was signed without: "iml" or "eva", so Home
    /// and Welcome show the notice for it, or "unknown" for a signature that
    /// could not be read; absent, nothing is missing, as in the Simulator.
    var entitlements: String?
    /// How the mock was installed ("-installation hosted" or "pal"), which the
    /// notes of a missing capability follow; absent, as an application of its
    /// own.
    var installation: String?
    /// The guest's memory, in MiB, instead of the default a new guest gets.
    var memoryMiB: Int?
    /// "light" or "dark" draws the preview in that appearance whatever the
    /// Simulator's own, so a capture leaves the device's setting alone.
    var colorScheme: String?
    /// The resolution chosen, "native" or a number, instead of the default.
    var displayScale: String?
    /// The screen's native scale and the display's size in points, "402x778",
    /// instead of the Simulator's own, to show another device's choices.
    var displayNative: String?
    var displayPoints: String?
    /// What the system holds the application's memory to, in MiB, which the
    /// default resolution follows ("2867" is an iPad mini 6's); absent, no
    /// limit, as on a Mac.
    var memoryLimitMiB: Int?
    /// The model takes VoiceOver as running, which the Simulator never has,
    /// so a run shows the card that asks about Android's screen reader.
    var voiceOver: Bool
    /// The mock guest's screen reader: "on", "other" for another screen reader
    /// than TalkBack turned on, "several" for such a reader among other
    /// services, "recorded" for none on and another reader the guest's last,
    /// "setup" for Android's setup wizard running with none on,
    /// "booting" for Android that has not finished booting, "missing" for a
    /// system without one, "unreadable" for a guest whose answer never comes,
    /// "fails" for one that refuses a change, "slow" for a change that takes
    /// long, "transfer" for a file transfer that holds the channel and
    /// "doesNotStart" for "recorded" whose reader does not start when turned
    /// on; absent, the system carries it and it is off.
    var talkBack: String?
    /// What the preview does of its own once the mock guest has been read:
    /// "change" turns the screen reader on from Settings' switch, "card" from
    /// the card's Turn On, so a capture shows a change under way or failed.
    var talkBackAct: String?
    /// What the closed side keys fade to once left alone, in percent
    /// ("-sideKeysIdleOpacity 20"). The preview's keys are fully opaque unless
    /// a launch says so, whatever the person's default, so that a picture of
    /// them is never taken part way through a fade.
    var sideKeysIdleOpacity: Int?
    /// How many seconds the closed side keys stay whole once left alone
    /// ("-sideKeysIdleDelay 6"), instead of three.
    var sideKeysIdleDelay: Int?
    /// The version of the display edges helper the mock system carries
    /// ("-displayEdges 1"), so that "Whole screen" is available on a display
    /// with a housing and Android is told the edges; absent, the mock system
    /// has none, as the accepted release does.
    var displayEdges: Int?
    /// The stored "Screen area" this run starts with ("-screenArea safeArea",
    /// "bottom" or "whole"); absent, the default.
    var screenArea: ScreenArea?
    /// Whether the run turns the two background modes that keep Android
    /// running behind the screen off ("-backgroundModes off"), as the
    /// application's launch setting `ANDARIUM_BACKGROUND_MODES=off` does;
    /// absent, they are offered, and the screens of the Background section
    /// are drawn.
    var backgroundModes = BackgroundModeAvailability.on
    /// What Create is refused over ("-setUpRefusal incompleteStorage",
    /// "unreadableFolder" or "firstReleaseDisk"), as a driver would report it
    /// for a folder with files in it; absent, Create sets the mock guest up.
    var setUpRefusal: SetUpRefusal?
    /// The JIT decision a Start on Home reaches ("-jitStart no-debugger",
    /// "failed", "other-settings", "preparing", "prepares" or "unsupported"):
    /// the boot screen asks as a start by a person who turned JIT on does;
    /// absent, the start plays its steps.
    var jitStart: String?
    /// Seconds after which Home's wait for StikDebug ends as a timeout
    /// ("-jitWaitEnds 2"), on the screen that waits (`home-jit-waiting`).
    var jitWaitEnds: Int?
    /// Plays Andarium as another application's guest ("-jitHost LiveContainer"
    /// names the host, "-jitHost unnamed" is a host whose name cannot be read), so Home's
    /// JIT status words its steps as a hosted run does (`JitHosting`); absent,
    /// an ordinary install.
    var jitHost: String?
    /// An address the application would open elsewhere ("-recordOpenedAddress YES") is shown in an alert
    /// that names it instead, so a test reads where a button goes without the network.
    var recordOpenedAddress = false
    /// The virtual machines Home shows ("-machines Work,Games"), the one in
    /// use ("-machineInUse Work") and the one chosen for the next start
    /// ("-machineNext Games"; "Default" names the ordinary one); absent, nothing
    /// of them is drawn, as in a harness's launch.
    var machines: String?
    var machineInUse: String?
    var machineNext: String?

    /// The preview has no launch to read: the ordinary virtual machine's cache.
    nonisolated static func hubLocation() -> AndroidAppsHub.Location {
        AndroidAppsHub.Location(directory: AndroidAppsHub.defaultDirectory(), owner: nil)
    }

    static func fromArguments() -> AppEntry {
        let defaults = UserDefaults.standard
        return AppEntry(
            screen: defaults.string(forKey: "screen") ?? "home",
            play: defaults.bool(forKey: "play"),
            lowSpace: defaults.bool(forKey: "lowSpace"),
            resetTips: defaults.bool(forKey: "resetTips"),
            bootStage: defaults.string(forKey: "bootStage").flatMap { Int($0) },
            systemMicrophone: defaults.bool(forKey: "systemMicrophone"),
            systemLocation: defaults.bool(forKey: "systemLocation"),
            systemCamera: defaults.bool(forKey: "systemCamera"),
            statsReadings: defaults.string(forKey: "statsReadings").flatMap { Int($0) },
            statsVramMiB: defaults.string(forKey: "statsVramMiB").flatMap { Int($0) },
            runEngine: defaults.string(forKey: "runEngine"),
            device: defaults.string(forKey: "device"),
            entitlements: defaults.string(forKey: "entitlements"),
            installation: defaults.string(forKey: "installation"),
            memoryMiB: defaults.string(forKey: "memoryMiB").flatMap { Int($0) },
            colorScheme: defaults.string(forKey: "colorScheme"),
            displayScale: defaults.string(forKey: "displayScale"),
            displayNative: defaults.string(forKey: "displayNative"),
            displayPoints: defaults.string(forKey: "displayPoints"),
            memoryLimitMiB: defaults.string(forKey: "memoryLimitMiB").flatMap { Int($0) },
            voiceOver: defaults.bool(forKey: "voiceOver"),
            talkBack: defaults.string(forKey: "talkBack"),
            talkBackAct: defaults.string(forKey: "talkBackAct"),
            sideKeysIdleOpacity: defaults.string(forKey: "sideKeysIdleOpacity").flatMap { Int($0) },
            sideKeysIdleDelay: defaults.string(forKey: "sideKeysIdleDelay").flatMap { Int($0) },
            displayEdges: defaults.string(forKey: "displayEdges").flatMap { Int($0) },
            screenArea: defaults.string(forKey: "screenArea").flatMap(ScreenArea.init(rawValue:)),
            backgroundModes: BackgroundModeAvailability(launchValue: defaults.string(forKey: "backgroundModes")),
            setUpRefusal: defaults.string(forKey: "setUpRefusal").flatMap(Self.setUpRefusal(named:)),
            jitStart: defaults.string(forKey: "jitStart"),
            jitWaitEnds: defaults.string(forKey: "jitWaitEnds").flatMap { Int($0) },
            jitHost: defaults.string(forKey: "jitHost"),
            recordOpenedAddress: defaults.bool(forKey: "recordOpenedAddress"),
            machines: defaults.string(forKey: "machines"),
            machineInUse: defaults.string(forKey: "machineInUse"),
            machineNext: defaults.string(forKey: "machineNext")
        )
    }

    /// What the screens of the capability notice say the mock installation was
    /// signed without (`-entitlements` states another).
    private static let screenEntitlements: [String: String] = [
        "home-entitlements": "iml", "welcome-entitlements": "iml", "failed-no-room": "iml",
    ]

    /// The mock device a screen is about (`-device` states another): a Mac whose
    /// system says it cannot show a Picture in Picture window, and one whose
    /// system says it can (a Mac is never offered a continued task).
    private static let screenDevices: [String: String] = [
        "home-background-mac": "mac-64-gib",
        "home-background-mac-picture": "mac-64-gib-picture",
    ]

    /// Where Home scrolls to for a screen that shows a lower section.
    private static let scrollTargets: [String: String] = [
        "home-options": "erase", "home-erase": "erase", "erase": "erase",
        "home-display": "display", "home-display-120": "display", "home-display-120-on": "display",
        "home-no-performance": "display",
        "home-capabilities": "capabilities", "home-mic-on": "capabilities", "home-mic-denied": "capabilities",
        "home-haptics-off": "capabilities",
        "home-mic-alert": "capabilities",
        "home-location-on": "capabilities", "home-location-denied": "capabilities",
        "home-location-approximate": "capabilities", "home-location-restricted": "capabilities",
        "home-location-services-off": "capabilities", "home-location-alert": "capabilities",
        "home-location-approximate-alert": "capabilities", "home-location-restricted-alert": "capabilities",
        "home-location-services-off-alert": "capabilities", "home-location-ask": "capabilities",
        "home-camera-on": "capabilities", "home-camera-denied": "capabilities",
        "home-camera-restricted": "capabilities", "home-camera-unavailable": "capabilities",
        "home-camera-alert": "capabilities", "home-camera-restricted-alert": "capabilities",
        "home-camera-ask": "capabilities",
        "home-clipboard": "capabilities", "home-clipboard-on": "capabilities",
        "home-clipboard-refused": "capabilities", "home-clipboard-asks": "capabilities",
        "home-clipboard-setup": "capabilities", "home-clipboard-setup-asked": "capabilities",
        "home-clipboard-setup-settings": "capabilities", "home-clipboard-setup-denied": "capabilities",
        "home-clipboard-setup-allowed": "capabilities", "home-clipboard-setup-returned": "capabilities",
        "home-clipboard-setup-later": "capabilities", "home-clipboard-setup-copy": "capabilities",
        "home-backup": "backup",
        "home-jit-off": "performance", "home-jit-preparing": "performance", "home-jit-active": "performance",
        "home-jit-reopen": "performance", "home-jit-failed": "performance",
        "home-jit-turn-on": "performance", "home-jit-waiting": "performance", "home-jit-timeout": "performance",
        "home-performance": "performance",
        "home-background": "background", "home-background-pause": "background",
        "home-background-picture": "background",
        "home-background-mac": "background", "home-background-mac-picture": "background",
        "home-background-no-bridge": "background",
    ]

    /// Where Settings scrolls to for a screen that shows a lower section.
    private static let settingsScrolls: [String: String] = [
        "settings-stats": "stats",
        "settings-side-keys": "sideKeys",
        "settings-feedback": "diagnostics",
        "settings-text-message": "developer", "settings-port-forwarding": "developer",
        "settings-local-discovery": "developer", "settings-local-discovery-refused": "developer",
        "settings-adb": "developer", "settings-adb-no-address": "developer", "settings-adb-off": "developer",
        "settings-adb-commands": "adb-commands-network",
        "settings-accessibility": "accessibility",
        "settings-performance": "stats", "settings-performance-menu": "stats", "settings-performance-off": "stats",
        "settings-performance-hot": "stats", "settings-performance-hot-off": "stats",
        "settings-performance-120": "stats",
        "settings-background-pause": "background", "settings-background-media": "background",
        "settings-background-picture": "background",
    ]

    /// The page of Info a screen opens on.
    private static let infoPages: [String: InfoPage] = [
        "info-acknowledgements": .acknowledgements,
        "info-license": .license("mesa"),
        "info-license-gpl": .license("linux"),
        "info-acknowledgements-root": .acknowledgements,
        "info-license-magisk": .license("magisk"),
        "whatsnew-history": .whatsNew,
    ]

    var hints: ScreenHints {
        ScreenHints(
            scrollTarget: Self.scrollTargets[screen] ?? SnapshotPreview.scrollTargets[screen]
                ?? RootPreview.scrollTargets[screen] ?? FaceIDPreview.scrollTargets[screen],
            infoPage: Self.infoPages[screen]
        )
    }

    /// The side-keys tip. A screenshot of the tip shows it whatever the
    /// datastore says; other session screenshots leave it out.
    func configureTips() {
        if resetTips { try? Tips.resetDatastore() }
        // The legacy install, played, shows the tip as a real session may.
        if screen == "session-tip" || screen == "session-tip-left" || (screen == "install-legacy" && play) {
            Tips.showAllTipsForTesting()
        } else if screen.hasPrefix("session") || screen.hasPrefix("settings") || screen.hasPrefix("files")
            || screen.hasPrefix("recovery") || screen.hasPrefix("boot")
            || screen.hasPrefix("space-pause") || screen.hasPrefix("sms-") || screen.hasPrefix("add-home")
            || Self.operationScreens.contains(screen)
        {
            Tips.hideAllTipsForTesting()
        }
        try? Tips.configure([.displayFrequency(.immediate)])
    }

    private static func setUpRefusal(named name: String) -> SetUpRefusal? {
        switch name {
        case "incompleteStorage": .incompleteStorage
        case "unreadableFolder": .unreadableFolder
        case "firstReleaseDisk": .firstReleaseDisk
        default: nil
        }
    }

    func makeModel() -> AppModel {
        CaptureState.begin(screen: screen)
        applyColorScheme()
        let lowSpace =
            lowSpace
            || ["create-low-space", "start-low-space", "home-low-space", "add-home-wait-space"].contains(screen)
            || FailedStartPreview.lowSpaceScreens.contains(screen)
        let host =
            WhatsNewPreview.host(for: screen) ?? SnapshotPreview.host(for: screen)
            ?? PreviewData.host(
                lowSpace: lowSpace, device: device ?? Self.screenDevices[screen],
                entitlements: entitlements ?? Self.screenEntitlements[screen], installation: installation)
        var guest: Guest? = PreviewData.sampleGuest(on: host)
        if let memoryMiB { guest?.memoryMiB = memoryMiB }
        if ["welcome", "welcome-menu", "welcome-entitlements", "create", "create-low-space"].contains(screen)
            || FailedStartPreview.welcomeScreens.contains(screen)
        {
            guest = nil
        }
        let model = AppModel(
            guest: guest, host: host, system: PreviewData.system, capabilities: .preview,
            createRequirementBytes: PreviewData.createRequirementBytes
        )
        applyDisplay(to: model)
        MachinesPreview.apply(
            machines: machines, inUse: machineInUse, next: machineNext, screen: screen, to: model)
        model.backgroundModes = backgroundModes
        model.previewSetUpRefusal = setUpRefusal
        if let displayEdges { model.system.displayEdges = displayEdges }
        if let screenArea { model.screenArea = screenArea }
        model.sideKeysIdleOpacity = SideKeysPreference.clampedIdleOpacity(Double(sideKeysIdleOpacity ?? 100) / 100)
        if let sideKeysIdleDelay { model.sideKeysIdleDelay = .seconds(max(sideKeysIdleDelay, 1)) }
        let files = MockGuestFiles()
        let browser = FileBrowserModel(backend: files)
        MockFolderProbe.browser = browser
        model.fileBrowser = browser
        let freeze = !play
        // Home without JIT has no Performance section (`home-no-performance`).
        model.jitAvailable = screen != "home-no-performance"
        // The preview's image passes Android's media through only on the
        // screens of the Background section that say so: an image without the
        // media reader tool offers no Keep media playing
        // (`home-background-no-bridge`).
        model.mediaPassthroughOffered = [
            "home-background", "home-background-pause", "home-background-picture",
            "home-background-mac", "home-background-mac-picture", "settings-background-pause",
            "settings-background-media",
            "settings-background-picture",
        ].contains(screen)
        // Only an iPhone has a Taptic Engine for the guest's haptics: an iPad's
        // preview, like the device, has no Haptics row.
        model.hapticsAvailable = host.hasHaptics
        // The mock device has a camera that iOS has not been asked about; a
        // screen states another access (and `-systemCamera` reads the
        // Simulator's own).
        model.cameraAccess = .notDetermined
        // The mock release names the clipboard only on the screens of its row, which show it as a release that
        // offers sync would.
        model.clipboardOffered =
            ["home-clipboard", "home-clipboard-on", "home-clipboard-refused", "home-clipboard-asks"].contains(screen)
            || screen.hasPrefix("home-clipboard-setup")
        if model.clipboardOffered { model.clipboardSyncOffered = true }
        if screen == "session-clipboard-offer" { model.clipboardPaste = PreviewClipboardPasting(model: model) }
        if voiceOver {
            model.voiceOverRunning = { true }
            // The Simulator's VoiceOver is off and reports no end of a sentence.
            model.runStartAnnouncer = { _, finished in finished(true) }
            model.handOverAnnouncer = { _, finished in finished(true) }
        }
        // `-keyBarVoiceOverFlips 4,8` switches the stand-in VoiceOver over at those seconds
        // after launch, as a person does mid-run: the key bar's space is kept for the run.
        if let flips = UserDefaults.standard.string(forKey: "keyBarVoiceOverFlips") {
            for (index, delay) in flips.split(separator: ",").compactMap({ Double($0) }).enumerated() {
                let now = index.isMultiple(of: 2) ? !voiceOver : voiceOver
                Task { @MainActor in
                    try? await Task.sleep(for: .seconds(delay))
                    model.voiceOverRunning = { now }
                    NotificationCenter.default.post(
                        name: UIAccessibility.voiceOverStatusDidChangeNotification, object: nil)
                }
            }
        }
        model.guestShellStandIn = PreviewGuestShell(
            fault: UserDefaults.standard.string(forKey: "keyBarVolume").flatMap(PreviewGuestShell.Fault.init))
        let mockReader = PreviewScreenReader()
        model.screenReaderStandIn = mockReader
        switch talkBack {
        case "on":
            mockReader.state.enabledServices = [ScreenReader.services[0]]
        case "other":
            mockReader.state.enabledServices = [PreviewScreenReader.otherReader]
            mockReader.state.touchExploration = true
        case "several":
            mockReader.state.enabledServices = [PreviewScreenReader.otherService, PreviewScreenReader.otherReader]
            mockReader.state.touchExploration = true
        case "recorded", "doesNotStart":
            // Off, the guest's last reader another one than TalkBack.
            model.guest?.screenReader = ScreenReaderChoices(lastReaders: [PreviewScreenReader.otherReader])
            if talkBack == "doesNotStart" { mockReader.fault = .doesNotStart }
        case "setup":
            mockReader.state.setupComplete = false
        case "booting":
            mockReader.state.bootCompleted = false
        case "missing":
            mockReader.state = ScreenReaderState(installedService: nil, enabledServices: [])
        case "unreadable": mockReader.fault = .unreadable
        case "fails": mockReader.fault = .refusesChange
        case "slow": mockReader.fault = .slow
        case "transfer": mockReader.fault = .transfer
        case "checking": mockReader.fault = .pending
        default:
            break
        }

        func boot(_ kind: BootKind, stage: Int, seconds: Int) {
            model.frozenBootStage = freeze ? (bootStage ?? stage) : nil
            model.frozenElapsed = seconds
            model.phase = .booting(kind)
        }

        /// A start that has run `seconds`: the model's own clock says so, so
        /// the notice appears as it does for a real one, and Stop (played)
        /// ends the run as a host stop does.
        func slowBoot(_ kind: BootKind = .normal, stage: Int, seconds: Int, stopping: Bool = false) {
            boot(kind, stage: stage, seconds: seconds)
            let now = model.clock()
            model.slowStart.begin(at: now - TimeInterval(seconds), kind: kind)
            _ = model.slowStart.update(at: now)
            if stopping { _ = model.slowStart.requestStop() }
        }

        /// A tap on Stop comes long after the screen's first frame; a dialog
        /// asked for in it is presented before the screen has put its
        /// appearance on the window, and takes the system's.
        func asksToStopOnceSettled() {
            Task { @MainActor in
                try? await Task.sleep(for: .milliseconds(1600))
                model.confirmingStop = true
            }
        }

        switch screen {
        case "home-new":
            model.guest = Guest.fresh(on: host)
            model.plan = .firstStart
        case "home-grow":
            model.guest?.pendingCapacityGiB = 24
        case "resize":
            model.resizePreset = 24
        case "home-max":
            model.guest?.capacityGiB = Limits.capacityRangeGiB.upperBound
        case "home-update":
            model.plan = .update(from: PreviewData.previousSystemRelease, to: PreviewData.systemRelease)
        case "home-update-failed":
            model.plan = .unfinishedUpdate(to: PreviewData.systemRelease, canRetry: true, canRestore: true)
            model.planAfterRestore = .update(from: PreviewData.previousSystemRelease, to: PreviewData.systemRelease)
        case "home-update-failed-restore":
            model.plan = .unfinishedUpdate(to: PreviewData.systemRelease, canRetry: false, canRestore: true)
            model.planAfterRestore = .update(from: PreviewData.previousSystemRelease, to: PreviewData.systemRelease)
        case "home-blocked":
            model.plan = .blocked(.olderAndroid)
        case "home-closed":
            model.notice = .closedInBackground
        case "home-network-cellular":
            model.previewNetworkNotice(.cellular)
        case "home-network-wifi":
            model.previewNetworkNotice(.wifi)
        case "home-ended":
            // The card's own words, from the runtime's record of a kernel panic.
            if let notice = SessionRecord(
                text: """
                    uml-session 1
                    state ended
                    end guest-panic
                    status 6
                    pid 1
                    message Attempted to kill init! exitcode=0x0000000b

                    """)?.notice(endedOutOfForeground: false)
            {
                model.notice = .sessionEnded(notice)
            }
        case "home-memory-warning", "system-memory-warning":
            model.guest = PreviewData.highMemoryGuest(on: host)
        case "home-options", "home-display", "home-capabilities", "home-backup", "system-edit",
            "home-location-ask", "home-camera-ask", "home-performance", "home-no-performance":
            break
        case "home-background", "home-background-no-bridge", "home-background-mac", "home-background-mac-picture":
            break
        case "home-background-pause":
            model.guest?.background = .pause
        case "home-background-picture":
            model.guest?.background = .pictureInPicture
        case "home-jit-off":
            model.playJit(.off)
        case "home-jit-preparing":
            model.playJit(.preparing)
        case "home-jit-active":
            model.playJit(.active)
        case "home-jit-reopen":
            model.playJit(.needsReopen)
        case "home-jit-failed":
            model.playJit(.failed)
        case "home-jit-turn-on":
            model.playJit(.off, stikDebugOpenable: true)
        case "home-jit-waiting":
            model.playJit(.waiting)
        case "home-jit-timeout":
            model.playJit(.timedOut, stikDebugOpenable: true)
        case "home-mic-on":
            model.guest?.microphone = true
            model.microphoneState = .granted
        case "home-mic-denied", "home-mic-alert":
            model.microphoneState = .denied
        case "home-haptics-off":
            model.guest?.haptics = false
        case "home-location-on":
            model.guest?.location = true
            model.locationAuthorization = .precise
        case "home-location-approximate", "home-location-approximate-alert":
            model.guest?.location = true
            model.locationAuthorization = .approximate
        case "home-location-denied", "home-location-alert":
            model.locationAuthorization = .denied
        case "home-location-restricted", "home-location-restricted-alert":
            model.locationAuthorization = .restricted
        case "home-location-services-off", "home-location-services-off-alert":
            model.locationAuthorization = .servicesOff
        case "home-camera-on", "system-edit-camera":
            model.guest?.camera = true
            model.cameraAccess = .authorized
        case "home-camera-denied", "home-camera-alert":
            model.cameraAccess = .denied
        case "home-camera-restricted", "home-camera-restricted-alert":
            model.cameraAccess = .restricted
        case "home-camera-unavailable":
            model.cameraAccess = .unavailable
        case "home-clipboard-on":
            model.guest?.clipboard = true
        case "home-clipboard-refused":
            model.guest?.clipboard = true
            model.clipboardAccess = .denied
            model.clipboardStopped = true
        case "home-clipboard-asks":
            model.guest?.clipboard = true
            model.clipboardAccess = .asked
        case "home-clipboard-setup", "home-clipboard-setup-asked", "home-clipboard-setup-settings",
            "home-clipboard-setup-denied", "home-clipboard-setup-allowed", "home-clipboard-setup-returned",
            "home-clipboard-setup-later", "home-clipboard-setup-copy":
            model.guest?.clipboard = true
            model.previewClipboardSetup(screen)
        case "busy-create":
            model.busy = BusyState(
                title: String(localized: "Creating virtual machine"),
                detail: String(localized: "Setting up Andarium with \(Formats.size(gib: 16))."), progress: 0.42)
        case "busy-erase":
            model.busy = BusyState(
                title: String(localized: "Erasing virtual machine"),
                detail: String(localized: "Deleting everything the virtual machine stored."), progress: 0.65)
        case "boot":
            // The start applied the growth as it began.
            model.guest?.setCapacity(24)
            model.lifecycle.grewFromGiB = model.guest?.applyPendingGrowth()
            boot(.normal, stage: 3, seconds: 9)
        case "boot-single-vcpu":
            model.guest?.cores = 1
            boot(.normal, stage: 3, seconds: 9)
        case "boot-first":
            model.guest = model.guest?.erased
            model.plan = .firstStart
            boot(.firstStart, stage: 3, seconds: 74)
        case "boot-upgrade":
            model.bootFrom = PreviewData.previousSystemRelease
            boot(.upgrade, stage: 3, seconds: 51)
        case "boot-recovery":
            boot(.recovery, stage: 3, seconds: 7)
        case "boot-restart":
            boot(.restart, stage: 3, seconds: 8)
        case "boot-slow":
            slowBoot(stage: 3, seconds: 197)
        case "boot-slow-stopping":
            slowBoot(stage: 3, seconds: 203, stopping: true)
        case "boot-slow-first":
            // A first start eight minutes in: the later notice, with a plain title.
            model.guest = model.guest?.erased
            model.plan = .firstStart
            slowBoot(.firstStart, stage: 3, seconds: 497)
        case "boot-slow-upgrade":
            model.bootFrom = PreviewData.previousSystemRelease
            slowBoot(.upgrade, stage: 3, seconds: 491)
        case "boot-slow-recovery":
            slowBoot(.recovery, stage: 3, seconds: 197)
        case "boot-slow-live":
            // The steps held, the clock running: the status line and the notice count one time.
            slowBoot(stage: 3, seconds: 197)
            model.previewClockRuns = true
        case "boot-slow-stop":
            // Stop chosen: the dialog that asks first.
            slowBoot(stage: 3, seconds: 197)
            asksToStopOnceSettled()
        case "boot-slow-recovery-stop":
            // The same dialog over Recovery's own, light screen.
            slowBoot(.recovery, stage: 3, seconds: 197)
            asksToStopOnceSettled()
        case "boot-slow-storage":
            // The same notice over an earlier step, as a start stuck on the disk shows it.
            slowBoot(stage: 2, seconds: 184)
        case "boot-jit":
            model.preparingJit = true
            boot(.normal, stage: 0, seconds: 3)
        case "session", "session-closed-left", "session-tip", "session-tip-left", "session-open", "session-keyboard",
            "session-stats",
            "session-power", "session-setup", "session-off", "session-left", "session-volume",
            "session-graphics-notice", "session-edges-notice", "session-thermal-notice", "session-network-cellular",
            "session-network-wifi", "session-camera-notice", "session-camera-off-notice", "session-thermal-alert",
            "session-thermal-off", "session-location-off", "session-location-not-allowed",
            "session-location-services-off", "session-location-on", "session-notices", "session-clipboard-offer",
            "session-clipboard-stopped", "session-clipboard-asked":
            // `-statsOn YES` puts the statistics capsule over any of these screens.
            model.session.showStats = screen == "session-stats" || UserDefaults.standard.bool(forKey: "statsOn")
            model.session.sideKeysOpen = ["session-open", "session-off", "session-left", "session-volume"].contains(
                screen)
            model.sessionPreset = SessionPreset(
                volumePanel: screen == "session-volume",
                powerMenu: screen == "session-power",
                leftEdge: ["session-left", "session-closed-left", "session-volume", "session-tip-left"].contains(
                    screen),
                guestScreen: {
                    switch screen {
                    case "session-setup": .setup
                    case "session-off": .off
                    case "session-keyboard": .search
                    // `-androidScreen light|dark` puts the closed keys over the
                    // launcher's search or the setup screen.
                    case "session" where UserDefaults.standard.string(forKey: "androidScreen") == "light": .search
                    case "session" where UserDefaults.standard.string(forKey: "androidScreen") == "dark": .setup
                    default: .home
                    }
                }()
            )
            model.phase = .running(.normal)
            if screen == "session-graphics-notice" { model.previewGraphicsNotice() }
            if screen == "session-edges-notice" { model.previewEdgesNotice() }
            if screen == "session-thermal-notice" || screen == "session-thermal-alert" { model.previewThermalNotice() }
            if screen == "session-network-cellular" { model.previewNetworkNotice(.cellular) }
            if screen == "session-network-wifi" { model.previewNetworkNotice(.wifi) }
            if screen == "session-camera-notice" { model.previewCameraNotice() }
            if screen == "session-camera-off-notice" { model.previewCameraNotice(.blockedInUse) }
            if screen == "session-location-off" { model.previewLocationNotice(.off) }
            if screen == "session-location-not-allowed" { model.previewLocationNotice(.notAllowed) }
            if screen == "session-location-services-off" { model.previewLocationNotice(.servicesOff) }
            if screen == "session-location-on" { model.previewLocationConfirmation() }
            if screen == "session-clipboard-offer" { model.previewClipboardOffer() }
            if screen == "session-clipboard-stopped" { model.previewClipboardSettingsNotice(.stopped) }
            if screen == "session-clipboard-asked" { model.previewClipboardSettingsNotice(.asked) }
            // A measuring run reads the screen reader card's words from the frames this writes.
            if voiceOver { Task { await NoticeReport.write(after: .seconds(1.5)) } }
        case "sms-bar", "sms-bar-typing", "sms-bar-near-limit", "sms-bar-sending", "sms-bar-sent",
            "sms-bar-not-confirmed", "sms-bar-delivered-earlier", "sms-bar-not-sent", "sms-bar-uncertain",
            "sms-bar-cut-off", "sms-bar-waiting", "sms-bar-bad-sender", "sms-bar-long-sender",
            "sms-bar-no-sender", "sms-bar-too-long", "sms-bar-unsendable", "sms-bar-paused":
            model.phase = .running(.normal)
            // `-androidScreen light` puts the bar over a light Android screen (the launcher's search).
            if UserDefaults.standard.string(forKey: "androidScreen") == "light" {
                model.sessionPreset = SessionPreset(guestScreen: .search)
            }
            model.previewTextMessage(screen)
        case "settings", "settings-medium", "settings-adb-off", "settings-adb-no-address", "settings-adb",
            "settings-adb-commands", "settings-stats",
            "settings-side-keys", "settings-feedback",
            "settings-text-message", "settings-accessibility",
            "settings-performance", "settings-performance-menu", "settings-performance-off",
            "settings-performance-hot", "settings-performance-hot-off", "settings-performance-120",
            "settings-background-pause", "settings-background-media", "settings-background-picture",
            "install-apk", "install-parts", "install-legacy", "install-done", "install-failed", "install-not-apk",
            "install-app-bundle", "bug-report", "install-data", "install-done-without-data",
            "install-done-data-not-placed", "install-done-container",
            "install-encrypted", "install-damaged-or-encrypted", "install-no-app", "install-damaged",
            "install-missing-split",
            "install-part-too-large", "install-legacy-hint", "install-legacy-hint-data",
            "settings-old-apps", "settings-old-apps-page", "settings-old-apps-turn-on",
            "settings-old-apps-turn-on-open",
            "settings-old-apps-turn-off", "settings-old-apps-refused", "settings-old-apps-empty",
            "settings-old-apps-failed", "settings-old-apps-loading",
            "settings-port-forwarding", "settings-port-forwarding-page",
            "settings-local-discovery", "settings-local-discovery-refused":
            let session = model.session
            switch screen {
            case "settings-adb", "settings-adb-commands":
                session.adb = true
                session.adbAddress = SessionState.previewAddress
            case "settings-adb-no-address":
                session.adb = true
            case "settings-adb-off":
                session.usbDebugging = false
            case "settings-background-pause":
                model.guest?.background = .pause
            case "settings-background-media":
                model.guest?.background = .media
            case "settings-background-picture":
                model.guest?.background = .pictureInPicture
            default:
                break
            }
            Self.playOldApps(screen: screen, in: model, play: play)
            Self.playPortForwarding(screen: screen, in: model)
            Self.playLocalDiscovery(screen: screen, in: model)
            // The guest operations play on the full-screen overlay with
            // Settings already gone.
            let operation = Self.operationScreens.contains(screen)
            var preset = SessionPreset(
                settings: !operation,
                settingsLarge: Self.settingsScrolls.keys.contains(screen) || screen == "settings"
                    || screen == "settings-port-forwarding-page",
                settingsScroll: Self.settingsScrolls[screen],
                oldAppsPage: screen.hasPrefix("settings-old-apps-")
            )
            if screen == "settings-port-forwarding-page" {
                let defaults = UserDefaults.standard
                preset.portForwardPage = true
                preset.portForwardOpen = defaults.string(forKey: "portForwardOpen").flatMap { Int($0) }
                preset.portForwardAdd = defaults.bool(forKey: "portForwardAdd")
            }
            model.sessionPreset = preset
            model.phase = .running(.normal)
            // The real operation lasts a few seconds, too short for a
            // screenshot to catch: hold its overlay part way unless `-play`.
            // A result is what the real operation leaves up, so it always
            // shows as it is.
            if operation && (freeze || Self.resultScreens.contains(screen)) {
                model.busy = Self.operationOverlay(for: screen, model: model)
            }
            // A measuring run reads the busy card's words from the frames this writes.
            if operation { Task { await NoticeReport.write(after: .seconds(1.5)) } }
        case "space-pause", "space-pause-short", "space-pause-shutting-down", "space-pause-pausing",
            "space-pause-running":
            model.phase = .running(.normal)
            model.spacePause =
                switch screen {
                case "space-pause-short": SpacePause(freeBytes: 1_200 * Limits.bytesPerMiB, stillShort: true)
                case "space-pause-shutting-down":
                    SpacePause(freeBytes: 820 * Limits.bytesPerMiB, working: .shuttingDown)
                case "space-pause-pausing": SpacePause(freeBytes: 820 * Limits.bytesPerMiB, stage: .pausing)
                case "space-pause-running": SpacePause(freeBytes: 820 * Limits.bytesPerMiB, stage: .notPaused)
                default: SpacePause(freeBytes: 820 * Limits.bytesPerMiB)
                }
            // A measuring run reads the card's words from the frames this writes.
            Task { await NoticeReport.write(after: .seconds(1.5)) }
        case let name where name.hasPrefix("files"):
            MockGuestFiles.present(name, browser: browser, files: files, model: model)
        case "recovery", "recovery-open", "recovery-open-left", "recovery-stats":
            model.session.sideKeysOpen = screen.hasPrefix("recovery-open")
            model.session.showStats = screen == "recovery-stats"
            model.sessionPreset = SessionPreset(leftEdge: screen == "recovery-open-left")
            model.phase = .running(.recovery)
        case "recovery-settings", "recovery-settings-adb", "recovery-settings-adb-off", "recovery-settings-adb-local",
            "recovery-settings-adb-local-off", "recovery-settings-adb-commands", "recovery-settings-adb-local-commands",
            "recovery-confirm-reboot", "recovery-confirm-reboot-recovery",
            "recovery-confirm-power-off", "recovery-confirm-force-stop":
            // Recovery's Settings: its own section, ADB over network (on or off) on the device alone or
            // on the local network, and each control's confirmation.
            if screen.hasPrefix("recovery-settings-adb") { model.session.adb = !screen.hasSuffix("-off") }
            if screen.hasPrefix("recovery-settings-adb-local") {
                model.session.recoveryAdbScope = .allInterfaces
                model.session.adbAddress = SessionState.previewAddress
            }
            var recoveryPreset = SessionPreset(
                settings: true, settingsLarge: true,
                settingsScroll: !screen.hasPrefix("recovery-settings-adb")
                    ? nil
                    : !screen.hasSuffix("-commands")
                        ? "developer"
                        : screen.hasPrefix("recovery-settings-adb-local") ? "adb-commands-network" : "adb-commands-usb")
            if screen.hasPrefix("recovery-confirm-") {
                recoveryPreset.recoveryConfirm = String(screen.dropFirst("recovery-confirm-".count))
            }
            model.sessionPreset = recoveryPreset
            model.phase = .running(.recovery)
        case "recovery-rebooting", "recovery-result-unknown", "recovery-stop-unknown", "recovery-saving-log":
            model.phase = .running(.recovery)
            model.busy = Self.operationOverlay(for: screen, model: model)
        case "failed":
            // The failure path a real run takes: a crash after 42 minutes.
            model.fail()
        case "failed-memory":
            // What a run ends with where the host would not map the guest's
            // memory: it never began. The size is the guest's own, as the
            // report's second line states it. The result is the runtime's
            // memory-refused one (-101); the screen shows the size.
            model.fail(
                RunEnd(
                    result: -101,
                    memoryRefusedMiB: model.guest?.memoryMiB ?? Limits.defaultMemoryRangeMiB.lowerBound),
                uptimeSeconds: nil)
        case "failed-no-room":
            // What a start ends with where the installation leaves the process no room for any virtual machine:
            // the guest's memory is zero, and the loader's refusal names no size. The words depend on what
            // the installation was signed without (`-entitlements`).
            model.guest?.memoryMiB = 0
            model.fail(
                RunEnd(
                    result: -1, startFailure: MemoryRefusal.reason(memoryMiB: 0, ceilingMiB: 0), memoryRefusedMiB: 0),
                uptimeSeconds: nil)
        case "stopped":
            // What Stop on the slow-start notice leaves: the run ended by the person.
            model.fail(RunEnd(result: -5, stoppedByUser: true), uptimeSeconds: 203)
        case "feedback-boot", "feedback-boot-filled", "feedback-boot-details", "feedback-boot-finished",
            "feedback-boot-removed":
            slowBoot(stage: 3, seconds: 197)
        case let name where AddToHomePreview.handles(name):
            AddToHomePreview.prepare(screen: name, model: model, freeze: freeze)
        default:
            break
        }
        if let jitStart { model.playJitStart(jitStart) }
        if let jitWaitEnds { model.playJitWaitEnds(after: jitWaitEnds) }
        #if !NO_JIT
        if let jitHost { model.jitHosting = .hosted(name: jitHost == "unnamed" ? nil : jitHost) }
        #endif
        HeatLimitPreview.apply(screen: screen, to: model)
        WideColourPreview.apply(screen: screen, to: model)
        WhatsNewPreview.apply(screen: screen, to: model)
        UpdatePreview.apply(screen: screen, to: model)
        RootPreview.apply(screen: screen, to: model, freeze: freeze)
        FaceIDPreview.apply(screen: screen, to: model)
        FailedStartPreview.apply(screen: screen, to: model)
        AndroidTurnPreview.apply(to: model)
        #if FEEDBACK_MAIL
        FeedbackPreview.configure(screen: screen, model: model)
        #endif
        if let statsReadings {
            model.session.readout = Readout(
                previewReadings: statsReadings,
                memoryMiB: model.guest?.memoryMiB ?? Limits.defaultMemoryRangeMiB.lowerBound
            )
            if let statsVramMiB { model.session.readout.vramUsedBytes = UInt64(statsVramMiB) * Limits.bytesPerMiB }
        }
        switch runEngine {
        case "jit"?: model.runStarted(on: .jit)
        case "gadgets"?: model.runStarted(on: .gadgets)
        default: break
        }
        if recordOpenedAddress { OpenedAddressProbe.install(on: model) }
        if systemMicrophone { useSystemMicrophone(in: model) }
        if systemLocation { useSystemLocation(in: model) }
        if systemCamera { useSystemCamera(in: model) }
        SnapshotPreview.apply(screen: screen, to: model)
        // A run in the preview reads the mock guest's screen reader as a run
        // does; under VoiceOver the card follows.
        if case .running = model.phase { model.screenReaderBootFinished() }
        return model
    }

    /// Old app compatibility's screens: the image's list the preview plays, and
    /// the state the page starts in.
    @MainActor
    private static func playOldApps(screen: String, in model: AppModel, play: Bool) {
        guard screen.hasPrefix("settings-old-apps") else { return }
        let scripted = ScriptedOldApps(open: ["com.example.rally"])
        model.scriptedOldApps = scripted
        let state = model.session.oldApps
        switch screen {
        case "settings-old-apps-empty":
            scripted.listingAnswer = .apps([])
            state.apply(.apps([]))
        case "settings-old-apps-failed":
            scripted.listingAnswer = .failed
            state.apply(.apps(ScriptedOldApps.sampleApps))
            state.apply(.failed)
        case "settings-old-apps-loading":
            // The list never comes: the page keeps saying it is looking.
            scripted.delay = .seconds(3600)
        case "settings-old-apps-refused":
            scripted.writeAnswer = .failed
            state.apply(.apps(ScriptedOldApps.sampleApps))
        default:
            state.apply(.apps(ScriptedOldApps.sampleApps))
        }
    }

    /// Port forwarding's screens: the forwards the runtime plays and how it
    /// answers. `-portForwardSample` picks the forwards (`sample`, with a port
    /// another app holds, `healthy`, `private` (none open to other devices),
    /// `none`, `many` for the limit), and the
    /// other launch arguments change one thing each: `-portForwardAllOff`,
    /// `-portForwardNoWifi`, `-portForwardBusyPorts 2222,8090`,
    /// `-portForwardNotAllowedPorts 80`, `-portForwardExpire`.
    @MainActor
    private static func playPortForwarding(screen: String, in model: AppModel) {
        guard screen.hasPrefix("settings-port-forwarding") else { return }
        let defaults = UserDefaults.standard
        let sample = defaults.string(forKey: "portForwardSample") ?? "sample"
        var forwards: [PortForward]
        switch sample {
        case "none": forwards = []
        case "private": forwards = ScriptedPortForwarding.sampleForwards.map { $0.with(otherDevices: false) }
        case "many":
            forwards = (0..<PortForwardLimits.maximumForwards).map { index in
                PortForward(name: "Server \(index + 1)", androidPort: 9000 + index, otherDevices: index % 3 == 0)
            }
        default: forwards = ScriptedPortForwarding.sampleForwards
        }
        let allOn = !defaults.bool(forKey: "portForwardAllOff")
        let scripted = ScriptedPortForwarding(forwards: forwards, allOn: allOn)
        if sample == "sample" { scripted.busyPorts[2222] = .tcp }
        func ports(_ key: String) -> [Int] {
            (defaults.string(forKey: key) ?? "").split(separator: ",").compactMap { Int($0) }
        }
        for port in ports("portForwardBusyPorts") { scripted.busyPorts[port] = .tcp }
        scripted.notAllowedPorts = Set(ports("portForwardNotAllowedPorts"))
        if defaults.bool(forKey: "portForwardNoWifi") { scripted.wifiAddress = nil }
        if defaults.bool(forKey: "portForwardExpire") { scripted.outcomeOverride = .expired }
        model.guest?.portForwards = forwards
        model.guest?.portForwardingOn = allOn
        model.scriptedPortForwarding = scripted
        model.refreshPortForwarding()
    }

    /// The device search's screens: the switch off, and on with the local
    /// network refused. `-localDiscovery YES` turns the switch on where iOS
    /// allows it.
    @MainActor
    private static func playLocalDiscovery(screen: String, in model: AppModel) {
        guard screen.hasPrefix("settings-local-discovery") else { return }
        let scripted = ScriptedLocalDiscovery()
        scripted.refuses = screen.hasSuffix("-refused")
        model.guest?.localDiscovery = scripted.refuses || UserDefaults.standard.bool(forKey: "localDiscovery")
        model.scriptedLocalDiscovery = scripted
    }

    /// The screens that show a guest operation on the full-screen overlay.
    private static let operationScreens: Set<String> = [
        "bug-report", "install-apk", "install-parts", "install-legacy", "install-done", "install-failed",
        "install-not-apk",
        "install-app-bundle", "install-data", "install-done-without-data", "install-done-data-not-placed",
        "install-done-container", "install-encrypted",
        "install-damaged-or-encrypted", "install-no-app", "install-damaged", "install-missing-split",
        "install-part-too-large",
        "install-legacy-hint", "install-legacy-hint-data",
    ]
    /// The ones that show how an install ended.
    private static let resultScreens: Set<String> = [
        "install-done", "install-failed", "install-not-apk", "install-app-bundle", "install-done-without-data",
        "install-done-data-not-placed", "install-encrypted", "install-damaged-or-encrypted", "install-no-app",
        "install-damaged",
        "install-missing-split", "install-part-too-large", "install-legacy-hint", "install-legacy-hint-data",
    ]

    /// A guest operation's overlay as it looks part way, or at its end: what
    /// `createBugReport` and `installPicked` show, held still.
    private static func operationOverlay(for screen: String, model: AppModel) -> BusyState {
        let cancel = BusyCancel {}
        let dismiss = BusyCancel { model.busy = nil }
        let file = PreviewData.sampleApkName
        let container = PreviewData.sampleContainerName
        switch screen {
        case "recovery-rebooting":
            return BusyState(
                title: String(localized: "Rebooting to Android"),
                detail: String(localized: "Waiting for Recovery\u{2026}"), progress: nil)
        case "recovery-result-unknown":
            return BusyState(
                title: String(localized: "Result unknown"),
                detail: String(localized: "The connection closed before Recovery replied. Check the Recovery screen."),
                result: BusyResult(style: .warning, dismiss: dismiss))
        case "recovery-stop-unknown":
            return BusyState(
                title: String(localized: "Result unknown"),
                detail: String(
                    localized:
                        "Recovery didn\u{2019}t stop in time. Close Andarium in the App Switcher, then open it again."),
                result: BusyResult(style: .warning, dismiss: dismiss))
        case "recovery-saving-log":
            return BusyState(
                title: String(localized: "Saving recovery log"),
                detail: String(localized: "Collecting logs from Recovery\u{2026}"), progress: nil, cancel: cancel)
        case "bug-report":
            return BusyState(
                title: String(localized: "Creating bug report"),
                detail: String(localized: "This can take several minutes."),
                progress: 0.6, cancel: cancel
            )
        case "install-parts":
            // An app in parts, part way through being sent.
            return BusyState(
                title: String(localized: "Installing app"),
                detail: String(localized: "Sending part \(2) of \(3)\u{2026}"),
                progress: 0.45, cancel: cancel
            )
        case "install-data":
            // The app is in; its data files are being copied, and Cancel is back for the copy.
            return BusyState(
                title: String(localized: "Installing app"),
                detail: String(localized: "Copying data file \(1) of \(2)\u{2026}"),
                progress: 0.6, cancel: cancel
            )
        case "install-legacy-hint", "install-legacy-hint-data":
            // After Install anyway of an app built for an Android before 4.0 that
            // Old app compatibility lists: the card says where its switch is.
            let outcome: ApkInstallOutcome = screen == "install-legacy-hint" ? .installed : .installedWithoutData
            let words = outcome.words(fileName: "pixel-knights.apk", oldAppHint: true)
            return BusyState(
                title: words.title, detail: words.detail, result: BusyResult(style: words.style, dismiss: dismiss)
            )
        case "install-done-without-data", "install-done-data-not-placed", "install-done-container":
            // What the install's own card says for each of these endings.
            let outcome: ApkInstallOutcome =
                switch screen {
                case "install-done-without-data": .installedWithoutData
                case "install-done-data-not-placed": .installedDataNotPlaced
                default: .installed
                }
            let words = outcome.words(fileName: container)
            return BusyState(
                title: words.title, detail: words.detail, result: BusyResult(style: words.style, dismiss: dismiss)
            )
        case "install-encrypted", "install-damaged-or-encrypted", "install-no-app", "install-damaged",
            "install-part-too-large":
            let refusal: InstallRefusal =
                switch screen {
                case "install-encrypted": .encrypted
                case "install-damaged-or-encrypted": .damagedOrEncrypted
                case "install-no-app": .noApp
                case "install-part-too-large": .partTooLarge
                default: .damaged
                }
            return BusyState(
                title: AppModel.installFailure, detail: refusal.message,
                result: BusyResult(failed: true, dismiss: dismiss)
            )
        case "install-missing-split":
            return BusyState(
                title: AppModel.installFailure, detail: PackageInstallMessages.message(forCode: "FAILED_MISSING_SPLIT"),
                result: BusyResult(failed: true, dismiss: dismiss)
            )
        case "install-legacy":
            // The first attempt is over and the question is up: the overlay
            // keeps its Cancel, which the alert covers.
            return BusyState(
                title: String(localized: "Installing app"),
                detail: MixedDirectionText.line([file, Formats.size(bytes: PreviewData.sampleApkSizeBytes)]),
                progress: 0.8, cancel: cancel
            )
        case "install-done":
            return BusyState(
                title: String(localized: "App installed"),
                detail: String(localized: "\(file) is installed in the virtual machine."),
                result: BusyResult(failed: false, dismiss: dismiss)
            )
        case "install-failed":
            return BusyState(
                title: AppModel.installFailure,
                detail: PackageInstallMessages.message(forCode: "FAILED_NO_MATCHING_ABIS"),
                result: BusyResult(failed: true, dismiss: dismiss)
            )
        case "install-not-apk":
            return BusyState(
                title: AppModel.installFailure, detail: InstallRefusal.notApk.message,
                result: BusyResult(failed: true, dismiss: dismiss)
            )
        case "install-app-bundle":
            return BusyState(
                title: AppModel.installFailure, detail: InstallRefusal.appBundle.message,
                result: BusyResult(failed: true, dismiss: dismiss)
            )
        default:
            return BusyState(
                title: String(localized: "Installing app"),
                detail: MixedDirectionText.line([file, Formats.size(bytes: PreviewData.sampleApkSizeBytes)]),
                progress: 0.45, cancel: cancel
            )
        }
    }

    /// Every window of the process takes `colorScheme`'s appearance as it
    /// becomes key, before its first frame.
    private func applyColorScheme() {
        let style: UIUserInterfaceStyle
        switch colorScheme {
        case "dark": style = .dark
        case "light": style = .light
        default: return
        }
        NotificationCenter.default.addObserver(
            forName: UIWindow.didBecomeKeyNotification, object: nil, queue: .main
        ) { _ in
            MainActor.assumeIsolated {
                for case let scene as UIWindowScene in UIApplication.shared.connectedScenes {
                    for window in scene.windows { window.overrideUserInterfaceStyle = style }
                }
            }
        }
    }

    /// The device's microphone conversation against the Simulator's
    /// permission, which is read again whenever the app becomes active.
    private func useSystemMicrophone(in model: AppModel) {
        model.microphone = MicrophoneController(model: model, source: SimulatorMicrophoneSource()) { _ in }
        NotificationCenter.default.addObserver(
            forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main
        ) { _ in
            Task { @MainActor in model.microphone?.refresh() }
        }
    }

    /// The device's location conversation against the Simulator's
    /// permission, which is read again whenever the app becomes active.
    private func useSystemLocation(in model: AppModel) {
        model.location = LocationController(model: model, source: SystemLocationAccess()) {}
        model.location?.refresh()
        NotificationCenter.default.addObserver(
            forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main
        ) { _ in
            Task { @MainActor in model.location?.refresh() }
        }
    }

    /// The device's camera conversation against the Simulator's permission,
    /// which is read again whenever the app becomes active. The Simulator has
    /// no camera and the conversation does not need one.
    private func useSystemCamera(in model: AppModel) {
        model.camera = CameraController(model: model, source: SystemCameraSource(requiresCamera: false))
        NotificationCenter.default.addObserver(
            forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main
        ) { _ in
            Task { @MainActor in model.camera?.refresh() }
        }
    }

    /// The resolution the launch chooses, the memory limit and the screen it
    /// states: the preview shows a 2.3 screen on any Simulator.
    @MainActor
    private func applyDisplay(to model: AppModel) {
        model.chosenScale = displayScale.flatMap { GuestDisplayScale(text: $0) }
        model.memoryLimitBytes = memoryLimitMiB.map { UInt64(max($0, 0)) << 20 } ?? 0
        if let native = displayNative.flatMap({ Double($0) }) {
            model.statedNativeScale = native
            model.screenDidChange(nativeScale: native)
        }
        if let displayPoints {
            let parts = displayPoints.lowercased().split(separator: "x").compactMap { Double($0) }
            if parts.count == 2 { model.statedDisplayPoints = CGSize(width: parts[0], height: parts[1]) }
        }
    }

    /// Sheets and dialogs open after the first frame so SwiftUI presents them
    /// the way a tap would.
    @MainActor
    func applyDeferred(to model: AppModel) async {
        try? await Task.sleep(for: .milliseconds(450))
        if let talkBackAct {
            for _ in 0..<40 where model.session.reader.state == nil {
                try? await Task.sleep(for: .milliseconds(100))
            }
            switch talkBackAct {
            case "change": model.setScreenReader(true)
            case "card": model.turnOnScreenReaderFromCard()
            default: break
            }
        }
        await AddToHomePreview.applyDeferred(screen: screen, model: model)
        UpdatePreview.applyDeferred(screen: screen, model: model)
        switch screen {
        case "create", "create-low-space":
            model.sheet = .create
        case "resize":
            model.sheet = .resize
        case "system-edit", "system-memory-warning":
            model.sheet = .system
        case "system-edit-camera":
            // The sheet shows what the runtime answers for the mock's cameras
            // when it opens, as the device's does after launch.
            let reserve = PreviewData.cameraReserveMiB(device: device)
            model.cameraReservePlanner = { policy in
                CameraReservePlan(policy: policy.withCameraReserve { _ in reserve }, exact: true)
            }
            await model.refreshCameraReserve().value
            model.sheet = .system
        case "display-sheet", "display-sheet-120", "display-sheet-120-on":
            model.sheet = .display
        case let name where WideColourPreview.sheetScreens.contains(name):
            model.sheet = .display
        case "home-mic-alert":
            model.setMicrophone(true)
        case "home-location-alert", "home-location-restricted-alert", "home-location-services-off-alert",
            "home-location-ask":
            model.setLocation(true)
        case "home-location-approximate-alert":
            model.permissionPrompt = .location
        case "home-camera-alert", "home-camera-restricted-alert", "home-camera-ask":
            model.setCamera(true)
        case "erase":
            model.confirmingErase = true
        case "info", "info-acknowledgements", "info-license", "info-license-gpl", "whatsnew-info",
            "whatsnew-history", "info-acknowledgements-root", "info-license-magisk":
            model.sheet = .info
        #if FEEDBACK_MAIL
        case "home-menu", "welcome-menu":
            // Home's toolbar menu open, as a tap leaves it.
            try? await Task.sleep(for: .milliseconds(600))
            PreviewMenu.openToolbarMenu()
        #endif
        case "whatsnew-open", "whatsnew-skipped-open", "whatsnew-unsupported-open":
            model.sheet = .whatsNew
        case "start-low-space":
            model.start(.normal)
        case "files-review":
            try? await Task.sleep(for: .milliseconds(1100))
            model.fileBrowser?.reviewingSelection = true
        case "files-share":
            try? await Task.sleep(for: .milliseconds(1100))
            if let browser = model.fileBrowser, let transfer = browser.transfer { browser.share(transfer) }
        case "alert-error":
            model.alert = AppAlert(
                title: String(localized: "Settings not saved"),
                message: CocoaError(.fileWriteOutOfSpace).localizedDescription
            )
        case "bug-report" where play:
            try? await Task.sleep(for: .milliseconds(450))
            model.createBugReport()
        case "install-apk" where play:
            try? await Task.sleep(for: .milliseconds(450))
            model.installPicked(PreviewData.sampleApk())
        case "settings-old-apps-turn-on", "settings-old-apps-turn-on-open", "settings-old-apps-turn-off",
            "settings-old-apps-refused":
            // The page is up behind the alert, as a tap on a switch leaves it.
            try? await Task.sleep(for: .milliseconds(1400))
            let pixel = ScriptedOldApps.sampleApps[0]
            let rally = ScriptedOldApps.sampleApps[1]
            model.session.oldApps.prompt =
                switch screen {
                case "settings-old-apps-turn-on": .turnOn(pixel, open: false)
                case "settings-old-apps-turn-on-open": .turnOn(pixel, open: true)
                case "settings-old-apps-turn-off": .turnOff(rally)
                default: .notChanged
                }
        case "install-legacy" where play:
            // The whole install: Android takes its time over the first
            // attempt (`-legacyRefusalSeconds`, 8 by default: long enough to
            // unfold a folding iPhone meanwhile) and refuses the app for its
            // version; the answer decides the rest.
            let refusalSeconds =
                UserDefaults.standard.string(forKey: "legacyRefusalSeconds").flatMap { Double($0) } ?? 8
            // The image lists one old app already; the one installed anyway joins it.
            let scripted = ScriptedOldApps(apps: [ScriptedOldApps.sampleApps[1]])
            model.scriptedOldApps = scripted
            model.previewInstallAttempt = { bypass, update in
                for step in 1...10 {
                    try await Task.sleep(for: .milliseconds(100))
                    update(BusyUpdate(progress: Double(step) / 10 * 0.8))
                }
                guard bypass else {
                    update(
                        BusyUpdate(
                            detail: String(localized: "The virtual machine is installing the app\u{2026}"),
                            cancellable: false))
                    try await Task.sleep(for: .seconds(refusalSeconds))
                    throw LegacyApkRefused(target: LegacyTarget(appLevel: 7, requiredLevel: 24))
                }
                try await Task.sleep(for: .milliseconds(1200))
                // The app is in, and the image's list has it now.
                await scripted.install(
                    OldApp(
                        package: "com.example.pixelknights", label: "Pixel Knights", isOn: false,
                        lastUpdate: Int(Date().timeIntervalSince1970)))
            }
            try? await Task.sleep(for: .milliseconds(450))
            model.installPicked(PreviewData.sampleApk())
        case "install-legacy":
            // What Android's refusal of an app built for API level 7 asks.
            try? await Task.sleep(for: .milliseconds(450))
            model.legacyInstallQuestion = LegacyInstallQuestion(target: LegacyTarget(appLevel: 7, requiredLevel: 24))
        default:
            MachinesPreview.applyDeferred(screen: screen, to: model)
            await SnapshotPreview.applyDeferred(screen: screen, to: model)
        }
    }
}

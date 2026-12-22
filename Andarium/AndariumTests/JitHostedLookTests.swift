// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import GuestHostCore
import Testing

@testable import Andarium

/// The words of Home's JIT status where another application hosts Andarium
/// (`JitHosting`): the three steps that send the person to StikDebug's list
/// change, with the host's name where it is read and without it where it is
/// not, and everything else, in a hosted run or an ordinary install, reads as
/// it did.
struct JitHostedLookTests {
    private static let named = JitHosting.hosted(name: "LiveContainer")
    private static let unnamed = JitHosting.hosted(name: nil)
    private static let ordinary: [JitStatus.State: String] = [
        .off: "To use JIT, open Andarium from StikDebug.",
        .needsReopen: "The CPU or memory changed. Close Andarium, then open it from StikDebug.",
        .failed: "Close Andarium, then open it from StikDebug with the universal script.",
    ]
    private static let allStates: [JitStatus.State] = [
        .off, .preparing, .active, .needsReopen, .failed, .waiting, .timedOut,
    ]

    // MARK: An ordinary install

    /// Today's words, byte for byte: stating that the install is no host's
    /// changes nothing.
    @Test func anOrdinaryInstallKeepsItsWordsByteForByte() {
        for (state, step) in Self.ordinary {
            #expect(state.look.step == step, "\(state)")
            #expect(state.look(hosting: .installed).step == step, "\(state)")
        }
        for state in Self.allStates {
            #expect(state.look(hosting: .installed) == state.look, "\(state)")
        }
    }

    // MARK: A hosted run

    @Test func hostedAndNamedTheThreeStepsSendThePersonThroughTheHost() {
        #expect(JitStatus.State.off.look(hosting: Self.named).step == "Tap Turn on JIT, then confirm in StikDebug.")
        #expect(
            JitStatus.State.needsReopen.look(hosting: Self.named).step
                == "The CPU or memory changed. Close and reopen LiveContainer, open Andarium inside it, then tap Turn on JIT."
        )
        #expect(
            JitStatus.State.failed.look(hosting: Self.named).step
                == "Close and reopen LiveContainer, open Andarium inside it, then tap Turn on JIT.")
    }

    @Test func hostedWithNoNameTheStepsSayTheAppThatRunsAndarium() {
        #expect(JitStatus.State.off.look(hosting: Self.unnamed).step == "Tap Turn on JIT, then confirm in StikDebug.")
        #expect(
            JitStatus.State.needsReopen.look(hosting: Self.unnamed).step
                == "The CPU or memory changed. Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT."
        )
        #expect(
            JitStatus.State.failed.look(hosting: Self.unnamed).step
                == "Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT.")
    }

    /// The host's name is a name, not a format: whatever it holds is drawn as
    /// it is. (A name of the other direction is isolated by the system's own
    /// formatting, which the comparison leaves out: iOS 27 as first-strong,
    /// iOS 26 as right to left.)
    @Test func aNameIsDrawnAsItIsWhateverItHolds() {
        for name in ["100%", "%@", "%d %s", "Live \"Container\"", "コンテナ", "حاوية"] {
            let hosting = JitHosting.hosted(name: name)
            let step = JitStatus.State.failed.look(hosting: hosting).step?
                .filter { !"\u{2066}\u{2067}\u{2068}\u{2069}".contains($0) }
            #expect(step == "Close and reopen \(name), open Andarium inside it, then tap Turn on JIT.", "\(name)")
        }
    }

    /// Only the words of the three steps change: the mark, the tone, the
    /// title and the page the row opens are the ordinary install's, and a step
    /// that names the host is still a link to the JIT notes.
    @Test func onlyTheStepIsHostedAndTheRowStillOpensTheJitNotes() {
        for hosting in [Self.named, Self.unnamed] {
            for state in [JitStatus.State.off, .needsReopen, .failed] {
                let hosted = state.look(hosting: hosting)
                var ordinary = state.look
                #expect(hosted.step != ordinary.step, "\(state)")
                #expect(hosted.opensGuide, "\(state)")
                ordinary.step = hosted.step
                #expect(hosted == ordinary, "\(state): more than the step changed")
            }
        }
        // The three steps differ from one another in a hosted run too.
        for hosting in [Self.named, Self.unnamed] {
            let steps = [JitStatus.State.off, .needsReopen, .failed].compactMap { $0.look(hosting: hosting).step }
            #expect(Set(steps).count == 3, "\(steps)")
        }
    }

    /// Every other state reads as it did, in a hosted run as anywhere: they do
    /// not send the person to StikDebug's list.
    @Test func theOtherStatesAreTheSameInAHostedRun() {
        for state in Self.allStates where Self.ordinary[state] == nil {
            for hosting in [Self.named, Self.unnamed] {
                #expect(state.look(hosting: hosting) == state.look, "\(state)")
            }
        }
        // StikDebug did not answer: its sentence is true wherever it is read.
        #expect(
            JitStatus.State.timedOut.look(hosting: Self.named).step == "StikDebug did not respond. Try again.")
    }

    /// A step that names the host is read as VoiceOver reads the row: the
    /// title, then the step.
    @Test func theRowIsSpokenWithItsHostedStep() {
        #expect(
            JitStatus.State.off.look(hosting: Self.named).spoken
                == "JIT is off, Tap Turn on JIT, then confirm in StikDebug.")
        #expect(
            JitStatus.State.failed.look(hosting: Self.unnamed).spoken
                == "JIT is off, Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT."
        )
    }

    // MARK: What the model says

    private let device = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    /// A device model with a debugger attached that answers as told, as
    /// `JitModelTests` has it.
    @MainActor
    private func model(_ hosting: JitHosting? = nil, answer: JitAnswer = .ready) -> (AppModel, StubDriver) {
        let model = AppModel(
            guest: Guest.fresh(on: device), host: device,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        driver.debuggerAttached = true
        driver.jitAnswer = answer
        model.driver = driver
        model.jit = JitStatus(available: true, policy: .automatic)
        if let hosting { model.jitHosting = hosting }
        return (model, driver)
    }

    @MainActor
    private var standard: JitShape {
        let fresh = Guest.fresh(on: device)
        return JitShape(memoryMiB: fresh.memoryMiB, processorCount: fresh.cores)
    }

    private static var stikDebug: StikDebugLink {
        StikDebugLink(
            canOpen: { true }, open: { _ in true }, bundleIdentifier: { "com.example.host" },
            processIdentifier: { 4242 })
    }

    /// A device model at Home with no debugger attached and `link` as the way
    /// to StikDebug, the attachment read as Home's row reads it, which is when
    /// the call's availability is known.
    @MainActor
    private func homeModel(
        _ hosting: JitHosting, policy: JitLaunchPolicy = .automatic, link: StikDebugLink?
    ) -> (AppModel, StubDriver) {
        let (model, driver) = model()
        driver.debuggerAttached = false
        model.jit = JitStatus(available: true, policy: policy)
        model.stikDebug = link
        model.jitHosting = hosting
        model.refreshJit()
        return (model, driver)
    }

    /// An application starts as an ordinary install; where it finds itself
    /// hosted it states so once, and Home's look follows from the status.
    @MainActor
    @Test func theModelWordsItsStatusByWhereItRuns() async {
        let (model, _) = homeModel(.installed, link: Self.stikDebug)
        #expect(model.jitHosting == .installed)
        #expect(model.jitStatus.state == .off)
        #expect(model.jitTurnOnOffered)
        #expect(model.jitLook.step == Self.ordinary[.off])
        model.jitHosting = Self.named
        #expect(model.jitLook.step == "Tap Turn on JIT, then confirm in StikDebug.")
        model.jitHosting = Self.unnamed
        #expect(model.jitLook.step == "Tap Turn on JIT, then confirm in StikDebug.")
        model.jitHosting = .installed
        #expect(model.jitLook.step == Self.ordinary[.off])
    }

    /// A launch that states the gadgets (`ANDARIUM_JIT=0`, or the runtime's
    /// own engine setting) is offered no call to StikDebug, so a hosted run
    /// reads the ordinary hint there: no sentence names a button that is not
    /// on Home.
    @MainActor
    @Test func aLaunchThatKeepsTheGadgetsIsNotToldToTapAButtonThatIsNotThere() async {
        for hosting in [Self.named, Self.unnamed] {
            let (model, _) = homeModel(hosting, policy: .forceGadgets, link: Self.stikDebug)
            #expect(model.jitStatus.state == .off)
            #expect(!model.jitTurnOnOffered)
            #expect(model.jitLook == JitStatus.State.off.look)
            #expect(model.jitLook.step == Self.ordinary[.off])
        }
        // The same launch with the gadgets not stated is offered the call and words it as a hosted run does.
        let (offered, _) = homeModel(Self.named, link: Self.stikDebug)
        #expect(offered.jitTurnOnOffered)
        #expect(offered.jitLook == JitStatus.State.off.look(hosting: Self.named))
    }

    /// A build whose gate counts no attached debugger as serving (Debug
    /// without `ANDARIUM_JIT_DEBUGGER=1`, or a Release build under Xcode) has
    /// no link to StikDebug and is offered no call, so a hosted run reads the
    /// ordinary hint there too.
    @MainActor
    @Test func aBuildThatCountsNoAttachedDebuggerIsNotToldToTapAButtonThatIsNotThere() async {
        let notServing: [([String: String], Bool)] = [
            ([:], true), (["ANDARIUM_JIT_DEBUGGER": "0"], true), (["ANDARIUM_JIT_DEBUGGER": "0"], false),
        ]
        for (environment, debugBuild) in notServing {
            let link = JitDebugger.offering(Self.stikDebug, in: environment, debugBuild: debugBuild)
            #expect(link == nil)
            for hosting in [Self.named, Self.unnamed] {
                let (model, _) = homeModel(hosting, link: link)
                #expect(model.jitStatus.state == .off)
                #expect(!model.jitTurnOnOffered)
                #expect(model.jitLook == JitStatus.State.off.look)
                #expect(model.jitLook.step == Self.ordinary[.off])
            }
        }
        // A build whose gate counts it serving has the link, and the call.
        let serving: [([String: String], Bool)] = [(["ANDARIUM_JIT_DEBUGGER": "1"], true), ([:], false)]
        for (environment, debugBuild) in serving {
            let link = JitDebugger.offering(Self.stikDebug, in: environment, debugBuild: debugBuild)
            #expect(link != nil)
            let (model, _) = homeModel(Self.named, link: link)
            #expect(model.jitTurnOnOffered)
            #expect(model.jitLook == JitStatus.State.off.look(hosting: Self.named))
        }
    }

    @MainActor
    @Test func aFailedPreparationIsWordedByWhereItRuns() async {
        let (model, _) = model(answer: .failed)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(model.jitStatus.state == .failed)
        #expect(model.jitLook.step == Self.ordinary[.failed])
        model.jitHosting = Self.named
        #expect(model.jitLook.step == "Close and reopen LiveContainer, open Andarium inside it, then tap Turn on JIT.")
        model.jitHosting = Self.unnamed
        #expect(
            model.jitLook.step
                == "Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT.")
    }

    @MainActor
    @Test func memoryPreparedForAnotherGuestIsWordedByWhereItRuns() async {
        let (model, _) = model()
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        model.guest?.memoryMiB -= 512
        #expect(model.jitStatus.state == .needsReopen)
        #expect(model.jitLook == JitStatus.State.needsReopen.look)
        model.jitHosting = Self.named
        #expect(
            model.jitLook.step
                == "The CPU or memory changed. Close and reopen LiveContainer, open Andarium inside it, then tap Turn on JIT."
        )
        model.jitHosting = Self.unnamed
        #expect(
            model.jitLook.step
                == "The CPU or memory changed. Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT."
        )
        model.jitHosting = .installed
        #expect(model.jitLook.step == Self.ordinary[.needsReopen])
    }

    /// A runtime that cannot prepare JIT memory at all has nothing to be
    /// mended by, hosted or not: its sentence stays.
    @MainActor
    @Test func aCopyThatCannotUseJitSaysSoWhereverItRuns() async {
        let (model, _) = model(answer: .unsupported)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(model.jitCoordinator.preparationUnsupported)
        #expect(model.jitLook == .unsupported)
        model.jitHosting = Self.named
        #expect(model.jitLook == .unsupported)
        model.jitHosting = Self.unnamed
        #expect(model.jitLook == .unsupported)
    }

    /// A host application's bundle on disk, as a container application keeps
    /// its own, with the executable the process was started from and the
    /// bundle the hosted application reports as its main bundle.
    private struct Host {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-host-\(UUID().uuidString)", isDirectory: true)
        let executable: String
        let hostedBundle: String

        init(infoPlist: [String: Any]?) {
            let bundle = directory.appendingPathComponent("Host.app", isDirectory: true)
            try? FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
            if let infoPlist,
                let data = try? PropertyListSerialization.data(fromPropertyList: infoPlist, format: .binary, options: 0)
            {
                try? data.write(to: bundle.appendingPathComponent("Info.plist"))
            }
            executable = bundle.appendingPathComponent("Host").path
            hostedBundle = directory.appendingPathComponent("Data/Documents/Applications/Andarium.app").path
        }

        func remove() {
            try? FileManager.default.removeItem(at: directory)
        }
    }

    /// What the application reads from the system at launch is turned into the
    /// state by one function: a process in another application's bundle is
    /// hosted, named by that application's own Info.plist, and one in its own
    /// bundle is an ordinary install.
    @Test func theLaunchReadsWhereTheProcessRunsFromItsPathsAndTheHostsInfoPlist() {
        let installed = (
            executable: "/var/containers/Bundle/Application/9F1C2D3E-0001/Andarium.app/Andarium",
            bundle: "/var/containers/Bundle/Application/9F1C2D3E-0001/Andarium.app"
        )
        #expect(JitHosting.of(executablePath: installed.executable, mainBundlePath: installed.bundle) == .installed)
        // No executable path is read: nothing says the process is hosted.
        #expect(JitHosting.of(executablePath: nil, mainBundlePath: installed.bundle) == .installed)

        for (plist, name) in [
            (["CFBundleIdentifier": "com.example.host", "CFBundleDisplayName": "LiveContainer"], "LiveContainer"),
            (["CFBundleIdentifier": "com.example.host", "CFBundleName": "Container"], "Container"),
        ] as [([String: Any], String)] {
            let host = Host(infoPlist: plist)
            defer { host.remove() }
            #expect(
                JitHosting.of(executablePath: host.executable, mainBundlePath: host.hostedBundle)
                    == .hosted(name: name))
        }
        // A host whose Info.plist names nothing, is not a property list, or is not there is hosted all the same.
        for plist in [["CFBundleIdentifier": "com.example.host"], nil] as [[String: Any]?] {
            let host = Host(infoPlist: plist)
            defer { host.remove() }
            #expect(
                JitHosting.of(executablePath: host.executable, mainBundlePath: host.hostedBundle)
                    == .hosted(name: nil))
        }
    }

    /// The process the tests run in is an ordinary install of itself.
    @Test func thisProcessIsAnOrdinaryInstall() {
        #expect(
            JitHosting.of(executablePath: ProcessExecutable.path(), mainBundlePath: Bundle.main.bundlePath)
                == .installed)
    }
}

/// The five new texts are in every language the application has, under the
/// keys the code asks for (an interpolated name is `%@` in the catalog), and a
/// name is put where the phrase for the app that runs Andarium stood.
struct JitHostedWordsTests {
    private static let languages = ShippedLanguages.translated

    private func text(_ key: String.LocalizationValue, in language: String) -> String {
        String(
            localized: LocalizedStringResource(key, table: "JIT", locale: Locale(identifier: language), bundle: .main))
    }

    @Test(arguments: JitHostedWordsTests.languages)
    func theHostedStepsAreTranslatedAndTheNameIsPutIn(language: String) {
        let name = "LiveContainer"
        let off: String.LocalizationValue = "Tap Turn on JIT, then confirm in StikDebug."
        let reopen: String.LocalizationValue =
            "The CPU or memory changed. Close and reopen \(name), open Andarium inside it, then tap Turn on JIT."
        let reopenGeneric: String.LocalizationValue =
            "The CPU or memory changed. Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT."
        let failed: String.LocalizationValue =
            "Close and reopen \(name), open Andarium inside it, then tap Turn on JIT."
        let failedGeneric: String.LocalizationValue =
            "Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT."
        for (key, english) in [
            (off, "Tap Turn on JIT, then confirm in StikDebug."),
            (
                reopen,
                "The CPU or memory changed. Close and reopen \(name), open Andarium inside it, then tap Turn on JIT."
            ),
            (
                reopenGeneric,
                "The CPU or memory changed. Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT."
            ),
            (failed, "Close and reopen \(name), open Andarium inside it, then tap Turn on JIT."),
            (
                failedGeneric,
                "Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT."
            ),
        ] {
            #expect(text(key, in: "en") == english)
            let translated = text(key, in: language)
            #expect(translated != english, "\(language) says it in English: \(english)")
            #expect(translated.contains("StikDebug") || !english.contains("StikDebug"), "\(language): \(translated)")
            #expect(translated.contains("Andarium") || !english.contains("Andarium"), "\(language): \(translated)")
            // The button the step names is the button as it is written there.
            #expect(translated.contains(text("Turn on JIT", in: language)), "\(language): \(translated)")
        }
        // The name is in the sentence once, and no placeholder is left.
        for key in [reopen, failed] {
            let translated = text(key, in: language)
            #expect(translated.contains(name), "\(language): \(translated)")
            #expect(!translated.contains("%@"), "\(language): \(translated)")
            #expect(translated.components(separatedBy: name).count == 2, "\(language): \(translated)")
        }
        for key in [reopenGeneric, failedGeneric, off] {
            #expect(!text(key, in: language).contains(name), "\(language)")
        }
    }
}

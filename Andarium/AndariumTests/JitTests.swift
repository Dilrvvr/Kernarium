// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// A defaults database of its own for one test, removed after it.
private func withDefaults<Result>(_ body: (UserDefaults) throws -> Result) rethrows -> Result {
    let directory = FileManager.default.temporaryDirectory
        .appendingPathComponent("andarium-jit-\(UUID().uuidString)")
    try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    let name = directory.appendingPathComponent("defaults").path
    let defaults = UserDefaults(suiteName: name)!
    defer {
        defaults.removePersistentDomain(forName: name)
        try? FileManager.default.removeItem(at: directory)
    }
    return try body(defaults)
}

/// What a launch says about the engine: `ANDARIUM_JIT` first, then the
/// runtime's own engine selection, and nothing for a person's launch.
struct JitLaunchPolicyTests {
    @Test func theJitSettingStatesThePolicyOrNothing() {
        #expect(JitLaunchPolicy.stated(in: ["ANDARIUM_JIT": "1"]) == .requireJit)
        #expect(JitLaunchPolicy.stated(in: ["ANDARIUM_JIT": "0"]) == .forceGadgets)
        #expect(JitLaunchPolicy.stated(in: ["ANDARIUM_JIT": "yes"]) == nil)
        #expect(JitLaunchPolicy.stated(in: [:]) == nil)
    }

    @Test func aPersonsLaunchFollowsTheDebugger() {
        #expect(JitLaunchPolicy.launch(in: [:]) == .automatic)
        #expect(JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "yes"]) == .automatic)
        #expect(JitLaunchPolicy.launch(in: ["KERNARIUM_EXECUTION_ENGINE": "auto"]) == .automatic)
        #expect(JitLaunchPolicy.launch(in: ["KERNARIUM_EXECUTION_ENGINE": "jit"]) == .automatic)
    }

    @Test func aHarnessKeepsItsEngine() {
        #expect(JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "0"]) == .forceGadgets)
        #expect(JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "1"]) == .requireJit)
        // The runtime's own selection of the gadgets keeps the run off the JIT
        // when the launch says nothing of ANDARIUM_JIT.
        #expect(JitLaunchPolicy.launch(in: ["KERNARIUM_EXECUTION_ENGINE": "gadgets"]) == .forceGadgets)
    }

    /// A gadgets statement by either setting wins: the run keeps the gadgets,
    /// and a launch that required the JIT still logs that it ran without it.
    @Test func aGadgetsStatementByEitherSettingWins() {
        #expect(
            JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "1", "KERNARIUM_EXECUTION_ENGINE": "gadgets"])
                == .requireJitBeatenByGadgets)
        #expect(
            JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "0", "KERNARIUM_EXECUTION_ENGINE": "jit"]) == .forceGadgets)
        #expect(
            JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "0", "KERNARIUM_EXECUTION_ENGINE": "auto"]) == .forceGadgets)
        #expect(
            JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "1", "KERNARIUM_EXECUTION_ENGINE": "jit"]) == .requireJit)
        #expect(
            JitLaunchPolicy.launch(in: ["ANDARIUM_JIT": "1", "KERNARIUM_EXECUTION_ENGINE": "auto"]) == .requireJit)
    }

    /// A start states the engine it runs on to the runtime, either way, and
    /// the start record names the same one.
    @Test func aStartStatesTheEngineItRunsOnAsTheRecordNamesIt() {
        #expect(StartEngine(jit: true) == .jit)
        #expect(StartEngine(jit: false) == .gadgets)
        #expect(StartEngine.jit.record == .jit)
        #expect(StartEngine.gadgets.record == .gadgets)
        // KERNARIUM_RUNTIME_ENGINE_JIT and _GADGETS; zero would state nothing.
        #expect(StartEngine.jit.statement == 1)
        #expect(StartEngine.gadgets.statement == 2)
    }

    @Test func theEngineSelectionAloneIsNoStatementOfTheJit() {
        // It does not mark the launch as a harness's for the release notes.
        #expect(JitLaunchPolicy.stated(in: ["KERNARIUM_EXECUTION_ENGINE": "gadgets"]) == nil)
    }
}

struct JitAnswerTests {
    @Test func theRuntimeValuesMapToTheirAnswers() {
        #expect(JitAnswer(runtimeValue: 0) == .ready)
        #expect(JitAnswer(runtimeValue: 1) == .unsupported)
        #expect(JitAnswer(runtimeValue: 2) == .noDebugger)
        #expect(JitAnswer(runtimeValue: 3) == .failed)
        #expect(JitAnswer(runtimeValue: 4) == .otherSettings)
        #expect(JitAnswer(runtimeValue: 5) == .disabled)
        // An answer a later runtime adds is a failure, never a ready JIT.
        #expect(JitAnswer(runtimeValue: 6) == .failed)
        #expect(JitAnswer(runtimeValue: -1) == .failed)
    }

    /// The benchmark tooling reads the line a run that required the JIT logs
    /// (`tests/perf/run_ios_device_android.py`).
    @Test func onlyAFallBackHasALogLine() {
        #expect(JitAnswer.ready.fallbackLog == nil)
        #expect(JitAnswer.disabled.fallbackLog == "Started without JIT: the launch keeps the gadget engine.")
        #expect(JitAnswer.noDebugger.fallbackLog == "Started without JIT: StikDebug is not connected.")
        #expect(JitAnswer.failed.fallbackLog == "Started without JIT: StikDebug could not prepare it.")
        for answer in [JitAnswer.otherSettings, .unsupported] {
            #expect(answer.fallbackLog?.hasPrefix("Started without JIT: ") == true)
        }
    }
}

/// Which hosts offer the JIT at all: an iPhone or an iPad device. The
/// Simulator, the iPad app on a Mac and on a Vision Pro show no row and ask no
/// debugger anything.
struct JitAvailabilityTests {
    @Test func onlyADeviceBuildOnAnIPhoneOrIPadOffersIt() {
        let iPad = IPadAppHost(isiOSAppOnMac: false, isiOSAppOnVision: false)
        let mac = IPadAppHost(isiOSAppOnMac: true, isiOSAppOnVision: false)
        let vision = IPadAppHost(isiOSAppOnMac: false, isiOSAppOnVision: true)
        #expect(JitStatus.available(simulator: false, host: iPad))
        #expect(!JitStatus.available(simulator: false, host: mac))
        #expect(!JitStatus.available(simulator: false, host: vision))
        // The Simulator, whatever it says it runs on.
        for host in [iPad, mac, vision] {
            #expect(!JitStatus.available(simulator: true, host: host))
        }
    }

    @Test func aVisionProThatTheSystemDoesNotAnswerForIsToldByItsHardware() {
        let vision = IPadAppHost(isiOSAppOnMac: false, visionAnswer: nil, machine: "RealityDevice14,1")
        #expect(!JitStatus.available(simulator: false, host: vision))
    }
}

/// Whether an attached debugger is asked at all: a debugger that does not
/// serve the request would stop every thread at the breakpoint.
struct JitDebuggerGateTests {
    @Test func aDebugBuildAsksOnlyWhenTheLaunchSaysADebuggerServes() {
        #expect(JitDebugger.serves(in: ["ANDARIUM_JIT_DEBUGGER": "1"], debugBuild: true))
        let others: [[String: String]] = [
            [:], ["ANDARIUM_JIT_DEBUGGER": "0"], ["ANDARIUM_JIT_DEBUGGER": "yes"], ["ANDARIUM_JIT_DEBUGGER": ""],
        ]
        for environment in others {
            #expect(!JitDebugger.serves(in: environment, debugBuild: true), "\(environment)")
        }
    }

    @Test func aReleaseBuildAsksUnlessTheLaunchSaysNo() {
        #expect(JitDebugger.serves(in: [:], debugBuild: false))
        #expect(JitDebugger.serves(in: ["ANDARIUM_JIT_DEBUGGER": "1"], debugBuild: false))
        #expect(JitDebugger.serves(in: ["ANDARIUM_JIT_DEBUGGER": "yes"], debugBuild: false))
        // A developer who runs a Release build under Xcode says so.
        #expect(!JitDebugger.serves(in: ["ANDARIUM_JIT_DEBUGGER": "0"], debugBuild: false))
    }

    @Test func theGateReadsTheEnvironmentItWasGiven() {
        #if DEBUG
        #expect(JitDebugger(environment: ["ANDARIUM_JIT_DEBUGGER": "1"]).serves)
        #expect(!JitDebugger(environment: [:]).serves)
        #else
        #expect(JitDebugger(environment: [:]).serves)
        #expect(!JitDebugger(environment: ["ANDARIUM_JIT_DEBUGGER": "0"]).serves)
        #endif
    }

    @Test func withoutAServingDebuggerNoRequestReachesTheRuntime() async {
        // Neither a request to prepare nor one to detach: the gate says no.
        #if DEBUG
        let closed = JitDebugger(environment: [:])
        #else
        let closed = JitDebugger(environment: ["ANDARIUM_JIT_DEBUGGER": "0"])
        #endif
        let shape = JitShape(memoryMiB: 4096, processorCount: 4)
        #expect(!closed.attached())
        #expect(await closed.prepare(wanted: true, shape: shape, flavor: 1) == .noDebugger)
        #expect(await closed.prepare(wanted: false, shape: shape, flavor: 1) == .disabled)
    }

    @Test func withNoRuntimeLoadedNothingFitsAndNothingIsAsked() {
        // The query neither loads a runtime nor reaches a debugger.
        #expect(!JitDebugger(environment: [:]).memoryFits(JitShape(memoryMiB: 4096, processorCount: 4)))
    }
}

/// The value the switch of earlier versions stored.
struct RetiredJitSwitchTests {
    @Test func aPersonsLaunchRemovesTheStoredValue() {
        withDefaults { defaults in
            defaults.set(true, forKey: RetiredJitSwitch.key)
            defaults.set(true, forKey: "andarium.unrelated")
            RetiredJitSwitch(defaults: defaults).remove()
            #expect(defaults.object(forKey: RetiredJitSwitch.key) == nil)
            #expect(defaults.bool(forKey: "andarium.unrelated"))
            // Once is enough: a second launch finds nothing.
            RetiredJitSwitch(defaults: defaults).remove()
            #expect(defaults.object(forKey: RetiredJitSwitch.key) == nil)
        }
    }

    @Test func theKeyIsTheOneEarlierVersionsWrote() {
        #expect(RetiredJitSwitch.key == "andarium.jit")
        #expect(RetiredJitSwitch.key != StatsPreference.key)
    }
}

/// Every transition of the one value that says where the JIT stands.
struct JitStatusTests {
    private let guest = JitShape(memoryMiB: 4096, processorCount: 4)
    private let standard = JitShape(memoryMiB: 1536, processorCount: 6)

    /// A device build with a guest and what is read as given.
    private func status(
        _ policy: JitLaunchPolicy = .automatic, attached: Bool = false, fits: Bool = false
    ) -> JitStatus {
        var status = JitStatus(available: true, policy: policy)
        status.read(debuggerAttached: attached, guest: guest, memoryFitsGuest: fits)
        return status
    }

    // MARK: The five states

    @Test func withNothingAttachedItIsOff() {
        let status = status()
        #expect(status.state == .off)
        #expect(!status.nextStartUsesJit)
        #expect(status.request(for: guest) == nil)
    }

    @Test func aDebuggerThatIsAttachedMeansPreparingAtOnce() {
        let status = status(attached: true)
        #expect(status.state == .preparing)
        #expect(!status.nextStartUsesJit)
        #expect(status.request(for: guest) == .prepare(guest))
    }

    @Test func theRequestAsksForTheGuestItWasGiven() {
        let status = status(attached: true)
        #expect(status.request(for: standard) == .prepare(standard))
    }

    @Test func aRequestUnderWayIsPreparingAndIsNotAskedAgain() {
        var status = status(attached: true)
        status.began(.prepare(guest))
        #expect(status.region == .preparing(guest))
        #expect(status.state == .preparing)
        #expect(status.request(for: guest) == nil)
        // Even when the debugger reads as gone, the request is still under way.
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(status.state == .preparing)
    }

    @Test func aReadyAnswerMakesItActiveWhileTheGuestFits() {
        var status = status(attached: true)
        let request = JitRequest.prepare(guest)
        status.began(request)
        status.ended(request, with: .ready)
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: true)
        #expect(status.region == .prepared)
        #expect(status.state == .active)
        #expect(status.nextStartUsesJit)
    }

    @Test func aGuestThatNoLongerFitsNeedsTheApplicationToBeOpenedAgain() {
        var status = status(attached: false, fits: true)
        status.region = .prepared
        #expect(status.state == .active)
        // The CPU or memory changed after the memory was prepared.
        let changed = JitShape(memoryMiB: 4096, processorCount: 6)
        status.read(debuggerAttached: false, guest: changed, memoryFitsGuest: false)
        #expect(status.state == .needsReopen)
        #expect(!status.nextStartUsesJit)
        // A debugger that attaches now does not help: the memory is prepared once.
        status.read(debuggerAttached: true, guest: changed, memoryFitsGuest: false)
        #expect(status.state == .needsReopen)
        #expect(status.request(for: guest) == nil)
        // Put back, and the same memory serves again.
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: true)
        #expect(status.state == .active)
    }

    @Test func aMemoryOfAnotherShapeIsPreparedAndNeedsReopen() {
        var status = status(attached: true)
        let request = JitRequest.prepare(guest)
        status.began(request)
        status.ended(request, with: .otherSettings)
        #expect(status.region == .prepared)
        #expect(status.state == .needsReopen)
    }

    @Test func aDebuggerThatDidNotPrepareItIsFailedForTheProcess() {
        for answer in [JitAnswer.failed, .unsupported] {
            var status = status(attached: true)
            let request = JitRequest.prepare(guest)
            status.began(request)
            status.ended(request, with: answer)
            #expect(status.region == .failed, "\(answer)")
            #expect(status.state == .failed, "\(answer)")
            #expect(!status.nextStartUsesJit)
            // One attempt: a debugger that attaches again is not asked again.
            status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
            #expect(status.request(for: guest) == nil, "\(answer)")
            #expect(status.state == .failed, "\(answer)")
        }
    }

    @Test func aDebuggerThatLeftBeforeItServedIsOffAndTheNextOneIsAskedAgain() {
        var status = status(attached: true)
        let request = JitRequest.prepare(guest)
        status.began(request)
        status.ended(request, with: .noDebugger)
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(status.region == .unprepared)
        #expect(status.state == .off)
        // The memory was given back and nothing was spent: another debugger is served.
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        #expect(status.state == .preparing)
        #expect(status.request(for: guest) == .prepare(guest))
    }

    // MARK: The build and the launch

    @Test func aBuildWithoutTheJitIsOffAndAsksNothing() {
        var status = JitStatus(available: false)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: true)
        status.region = .prepared
        #expect(status.state == .off)
        #expect(!status.nextStartUsesJit)
        #expect(status.request(for: guest) == nil)
        // Where the JIT is not offered, that is the reason a start ran without it.
        #expect(status.fallbackWhenNotUsed == .unsupported)
        #expect(status.fallbackLogWhenNotUsed == nil)
    }

    @Test func aLaunchThatKeepsTheGadgetsIsOffWhateverIsAttachedOrPrepared() {
        var status = status(.forceGadgets, attached: true, fits: true)
        #expect(status.state == .off)
        status.region = .prepared
        #expect(status.state == .off)
        #expect(!status.nextStartUsesJit)
        // The launch asked for the gadgets: that is the reason, and an ordinary
        // launch that keeps them says nothing of it.
        #expect(status.fallbackWhenNotUsed == .disabled)
        #expect(status.fallbackLogWhenNotUsed == nil)
    }

    /// A debugger told to leave for a launch that keeps the gadgets is told
    /// again when another one attaches later: the detach is per attachment.
    @Test func aDebuggerThatAttachesLaterIsToldToLeaveToo() {
        var status = status(.forceGadgets, attached: true)
        #expect(status.request(for: guest) == .detach)
        status.began(.detach)
        #expect(status.request(for: guest) == nil)
        // The first one left; a second attaches.
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(status.request(for: guest) == nil)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        #expect(status.request(for: guest) == .detach)
    }

    /// A second helper that attached before any read saw the first one go is
    /// told to leave too; a debugger that stays is asked once more, not on and
    /// on.
    @Test func aSecondHelperThatAttachedBeforeTheAnswerWasReadIsToldToLeaveToo() {
        var status = status(.forceGadgets, attached: true)
        status.began(.detach)
        status.ended(.detach, with: .disabled)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        #expect(status.request(for: guest) == .detach)
        status.began(.detach)
        status.ended(.detach, with: .disabled)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        #expect(status.request(for: guest) == nil)
        // A read that saw it go starts over with the next attachment.
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        #expect(status.request(for: guest) == .detach)
    }

    /// A launch that required the JIT and keeps the gadgets for an engine
    /// setting, or runs where the JIT is not offered, says why it ran without.
    @Test func aRequiredJitThatCannotRunSaysWhy() {
        #expect(
            status(.requireJitBeatenByGadgets).fallbackLogWhenNotUsed
                == "Started without JIT: the launch keeps the gadget engine.")
        var unavailable = JitStatus(available: false, policy: .requireJit)
        unavailable.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(unavailable.fallbackLogWhenNotUsed == "Started without JIT: this copy of Andarium cannot use it.")
        // An ordinary launch says nothing where the JIT is not offered.
        #expect(JitStatus(available: false).fallbackLogWhenNotUsed == nil)
    }

    @Test func aLaunchThatKeepsTheGadgetsTellsADebuggerToLeaveOnce() {
        var status = status(.forceGadgets, attached: true)
        #expect(status.request(for: guest) == .detach)
        status.began(.detach)
        #expect(status.request(for: guest) == nil)
        status.ended(.detach, with: .disabled)
        // Nothing prepared, nothing spent.
        #expect(status.region == .unprepared)
        #expect(status.state == .off)
        // And nobody to tell when none is attached.
        let unattached = self.status(.forceGadgets, attached: false)
        #expect(unattached.request(for: guest) == nil)
    }

    @Test func aLaunchThatRequiresTheJitFollowsTheDebuggerLikeAPersonsLaunch() {
        for policy in [JitLaunchPolicy.automatic, .requireJit] {
            #expect(status(policy).state == .off)
            #expect(status(policy, attached: true).state == .preparing)
            #expect(status(policy, attached: true).request(for: guest) == .prepare(guest))
            var prepared = status(policy, fits: true)
            prepared.region = .prepared
            #expect(prepared.state == .active)
        }
    }

    // MARK: Why a start did not use it

    @Test func theReasonAStartRanOnGadgetsIsWhatTheStateSays() {
        var status = status(fits: true)
        status.region = .prepared
        #expect(status.fallbackWhenNotUsed == nil)
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(status.fallbackWhenNotUsed == .otherSettings)
        status.region = .failed
        #expect(status.fallbackWhenNotUsed == .failed)
        status.region = .unprepared
        #expect(status.fallbackWhenNotUsed == .noDebugger)
        // Every reason is a line the benchmark tooling can read.
        for reason in [JitAnswer.otherSettings, .failed, .noDebugger] {
            #expect(reason.fallbackLog?.hasPrefix("Started without JIT: ") == true)
        }
    }

    @Test func onlyALaunchThatRequiresTheJitLogsAFallBack() {
        // A person's launch that runs on gadgets for want of a debugger is no
        // fall-back: it logs nothing.
        #expect(status(.automatic).fallbackLogWhenNotUsed == nil)
        #expect(status(.forceGadgets).fallbackLogWhenNotUsed == nil)
        #expect(status(.requireJit).fallbackLogWhenNotUsed == "Started without JIT: StikDebug is not connected.")
        // Nothing to say when the start used the JIT.
        var prepared = status(.requireJit, fits: true)
        prepared.region = .prepared
        #expect(prepared.fallbackLogWhenNotUsed == nil)
    }
}

/// What Home draws for each state: the design's looks, and the page the rows
/// with a step open.
struct JitStatusLookTests {
    @Test func everyStateHasItsOwnLook() {
        let states: [JitStatus.State] = [.off, .preparing, .active, .needsReopen, .failed]
        for state in states {
            // The status maps to the look of its state, one to one.
            let look = state.look
            #expect(!look.title.isEmpty)
        }
        #expect(JitStatus.State.active.look.title == "JIT is on")
        #expect(JitStatus.State.preparing.look.title == "Preparing JIT")
        for state in [JitStatus.State.off, .needsReopen, .failed] {
            #expect(state.look.title == "JIT is off", "\(state)")
        }
    }

    @Test func onlyTheStatesThatCanBeMendedHaveAStepAndOpenThePage() {
        for state in [JitStatus.State.off, .needsReopen, .failed] {
            #expect(state.look.step != nil, "\(state)")
            #expect(state.look.opensGuide, "\(state)")
        }
        for state in [JitStatus.State.preparing, .active] {
            #expect(state.look.step == nil, "\(state)")
            #expect(!state.look.opensGuide, "\(state)")
        }
        // Three different steps for the three that have one.
        let steps = [JitStatus.State.off, .needsReopen, .failed].compactMap { $0.look.step }
        #expect(Set(steps).count == 3)
    }

    @Test func theStepsThatTellWhatToOpenSayStikDebug() {
        #expect(JitStatus.State.off.look.step == "To use JIT, open Andarium from StikDebug.")
        #expect(JitStatus.State.needsReopen.look.step?.contains("StikDebug") == true)
        // "Universal script" is StikDebug's own name and stays English everywhere.
        #expect(JitStatus.State.failed.look.step?.contains("universal script") == true)
    }

    @Test func theRowOpensTheJitPageOfTheProjectsWiki() {
        #expect(JitStatusLook.guidePage == "wiki/JIT")
        #expect(JitStatusLook.guideURL == InfoSheet.projectURL.appending(path: "wiki/JIT"))
        // The page is a sibling of the sideloading page: the same wiki.
        let sideloading = EntitlementNotice.guideURL(in: InfoSheet.projectURL)
        #expect(JitStatusLook.guideURL.deletingLastPathComponent() == sideloading.deletingLastPathComponent())
    }

    @Test func aRowWithAStepIsReadAsOneElement() {
        let look = JitStatus.State.off.look
        #expect(look.spoken == "JIT is off, To use JIT, open Andarium from StikDebug.")
        #expect(JitStatus.State.active.look.spoken == "JIT is on")
    }
}

/// What the application asks of an attached debugger and when, and what a
/// start then does about it, against a stub that stands for the runtime.
@MainActor
struct JitModelTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private var standard: JitShape {
        let fresh = Guest.fresh(on: host)
        return JitShape(memoryMiB: fresh.memoryMiB, processorCount: fresh.cores)
    }

    /// A device model, as opened from StikDebug unless told otherwise.
    private func model(
        guest: Bool = true, policy: JitLaunchPolicy = .automatic, attached: Bool = true, available: Bool = true
    ) -> (AppModel, StubDriver) {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
            appVersion: "1")
        let model = AppModel(
            guest: guest ? Guest.fresh(on: host) : nil, host: host, system: system, capabilities: .device,
            createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        driver.debuggerAttached = attached
        model.driver = driver
        model.jit = JitStatus(available: available, policy: policy)
        return (model, driver)
    }

    // MARK: Launch

    @Test func openedFromStikDebugTheMemoryIsPreparedAtOnceForTheGuest() async {
        let (model, driver) = model()
        model.prepareJitIfAttached(standard: standard)
        #expect(model.jitStatus.state == .preparing)
        await model.waitForJit()
        #expect(driver.jitAsked.count == 1)
        #expect(driver.jitAsked.first?.wanted == true)
        #expect(driver.jitAsked.first?.shape == standard)
        // The debugger has left; the memory stays prepared for this guest.
        #expect(model.jitStatus.state == .active)
        #expect(model.jitStatus.nextStartUsesJit)
    }

    @Test func openedWithNothingAttachedNothingIsAskedAndTheStateIsOff() async {
        let (model, driver) = model(attached: false)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.isEmpty)
        #expect(model.jitStatus.state == .off)
    }

    @Test func withoutAGuestTheMemoryIsPreparedForTheOneCreateOffers() async {
        let (model, driver) = model(guest: false)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.first?.shape == standard)
        // A guest made as offered finds it ready; another needs a new process.
        model.guest = Guest.fresh(on: host)
        #expect(model.jitStatus.state == .active)
        model.guest?.memoryMiB -= 512
        #expect(model.jitStatus.state == .needsReopen)
    }

    @Test func aGuestTheLaunchIsAboutToMakeIsTheOneThatIsPreparedFor() async {
        let (model, driver) = model()
        let other = JitShape(memoryMiB: 1024, processorCount: 2)
        model.prepareJitIfAttached(standard: other, replacingGuest: true)
        await model.waitForJit()
        #expect(driver.jitAsked.first?.shape == other)
    }

    @Test func aBuildWithoutTheJitAsksNothingAtAnyTime() async {
        let (model, driver) = model(available: false)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        model.applicationActive = false
        model.applicationActive = true
        _ = await model.startOnJit(standard)
        #expect(driver.jitAsked.isEmpty)
        #expect(model.jitStatus.state == .off)
    }

    // MARK: Attached later

    @Test func aDebuggerAttachedWhileAndariumWasAwayIsServedWhenItBecomesActiveWithHomeShowing() async {
        let (model, driver) = model(attached: false)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.isEmpty)
        // StikDebug attaches to the running process, and the person comes back.
        model.applicationActive = false
        driver.debuggerAttached = true
        model.applicationActive = true
        await model.waitForJit()
        #expect(driver.jitAsked.count == 1)
        #expect(model.jitStatus.state == .active)
    }

    @Test func aDebuggerAttachedWhileTheGuestRunsWaitsForHome() async {
        let (model, driver) = model(attached: false)
        model.prepareJitIfAttached(standard: standard)
        model.phase = .running(.normal)
        model.applicationActive = false
        driver.debuggerAttached = true
        model.applicationActive = true
        await model.waitForJit()
        #expect(driver.jitAsked.isEmpty, "a request was made while the guest ran")
        // Home shows again with the debugger still attached: it is served then.
        model.phase = .home
        model.prepareJitIfAttached()
        await model.waitForJit()
        #expect(driver.jitAsked.count == 1)
        #expect(model.jitStatus.state == .active)
    }

    @Test func theRequestIsMadeOnceHoweverOftenHomeAsks() async {
        let (model, driver) = model()
        driver.holdsJit = true
        model.prepareJitIfAttached(standard: standard)
        await Task.yield()
        // Under way: another sign of Home asks nothing more.
        model.prepareJitIfAttached()
        model.applicationActive = false
        model.applicationActive = true
        #expect(driver.jitAsked.count == 1)
        driver.releaseJit()
        await model.waitForJit()
        // Prepared: it asks nothing more either.
        model.prepareJitIfAttached()
        driver.debuggerAttached = true
        model.prepareJitIfAttached()
        await model.waitForJit()
        #expect(driver.jitAsked.count == 1)
    }

    // MARK: Answers

    @Test func aDebuggerThatLeftBeforeItServedLeavesTheStateOffAndTheNextOneIsServed() async {
        let (model, driver) = model()
        driver.jitAnswer = .noDebugger
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        driver.debuggerAttached = false
        model.refreshJit()
        #expect(model.jitStatus.state == .off)
        // Another debugger attaches, and answers.
        driver.jitAnswer = .ready
        driver.debuggerAttached = true
        model.prepareJitIfAttached()
        await model.waitForJit()
        #expect(driver.jitAsked.count == 2)
        #expect(model.jitStatus.state == .active)
    }

    @Test func aDebuggerThatAnsweredAndFailedLeavesTheStateFailedForTheProcess() async {
        let (model, driver) = model()
        driver.jitAnswer = .failed
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(model.jitStatus.state == .failed)
        // Attached again, it is not asked again, and a start runs on gadgets.
        driver.debuggerAttached = true
        model.prepareJitIfAttached()
        model.applicationActive = false
        model.applicationActive = true
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(driver.jitAsked.count == 1)
        #expect(model.jitStatus.state == .failed)
    }

    // MARK: A start

    @Test func aStartUsesTheMemoryPreparedBeforeWithoutAskingAgain() async {
        let (model, driver) = model()
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        let onJit = await model.startOnJit(standard)
        #expect(onJit)
        #expect(driver.jitAsked.count == 1)
        #expect(!model.preparingJit)
    }

    @Test func aDebuggerAttachedWithoutAnySignIsServedByTheStart() async {
        // Split View gives no didBecomeActive: the start catches it.
        let (model, driver) = model(attached: false)
        model.prepareJitIfAttached(standard: standard)
        driver.debuggerAttached = true
        let onJit = await model.startOnJit(standard)
        #expect(onJit)
        #expect(driver.jitAsked.count == 1)
        #expect(driver.jitAsked.first?.wanted == true)
    }

    @Test func aStartThatComesWhileTheRequestRunsWaitsForItAndSaysSo() async {
        let (model, driver) = model()
        driver.holdsJit = true
        model.prepareJitIfAttached(standard: standard)
        await Task.yield()
        #expect(driver.jitAsked.count == 1)

        let start = Task { await model.startOnJit(standard) }
        await Task.yield()
        #expect(model.preparingJit)
        driver.releaseJit()
        let onJit = await start.value
        #expect(onJit)
        // Only the first request reached the debugger.
        #expect(driver.jitAsked.count == 1)
        #expect(!model.preparingJit)
    }

    @Test func aStartWithNothingAttachedRunsOnGadgetsAndAsksNothing() async {
        let (model, driver) = model(attached: false)
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(driver.jitAsked.isEmpty)
        #expect(model.jitStatus.state == .off)
    }

    // MARK: Start and the debugger that comes and goes

    /// The debugger attached while Home was open without a sign is asked when
    /// the start is accepted, before the layout and the disk work that come
    /// ahead of the runtime's own check can outlast it.
    @Test func aStartAsksTheAttachedDebuggerWhenItIsAccepted() async {
        let (model, driver) = model(attached: false)
        model.refreshPlan()
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.isEmpty)
        // The helper attaches with no change of foreground, and Start is tapped.
        driver.debuggerAttached = true
        model.start(.normal)
        await model.waitForJit()
        #expect(driver.jitAsked.count == 1, "the start did not ask the attached debugger")
        // The runtime's check later finds the memory prepared and asks nothing more.
        let onJit = await model.startOnJit(standard)
        #expect(onJit)
        #expect(driver.jitAsked.count == 1)
    }

    /// A start that joined a request which ended because its debugger had gone
    /// asks once more when another has attached meanwhile.
    @Test func aDebuggerThatAttachedWhileTheAnswerWasOnItsWayIsAskedOnce() async {
        let (model, driver) = model()
        driver.jitAnswersFirst = [.noDebugger]
        let onJit = await model.startOnJit(standard)
        #expect(driver.jitAsked.count == 2, "the second debugger was never asked")
        #expect(onJit)
        #expect(model.jitStatus.state == .active)
    }

    @Test func noOtherDebuggerMeansNoSecondRequest() async {
        let (model, driver) = model()
        driver.jitAnswersFirst = [.noDebugger]
        driver.onPrepareJit = { driver.debuggerAttached = false }
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(driver.jitAsked.count == 1)
        #expect(model.jitStatus.state == .off)
    }

    @Test func theRetryIsOnceWhateverTheAnswersAre() async {
        let (model, driver) = model()
        driver.jitAnswer = .noDebugger
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(driver.jitAsked.count == 2)
    }

    // MARK: Where the JIT is not offered

    @Test func whereTheJitIsNotOfferedTheAttachmentIsNeverRead() async {
        let (model, driver) = model(available: false)
        model.prepareJitIfAttached(standard: standard)
        model.applicationActive = false
        model.applicationActive = true
        model.refreshJit()
        _ = await model.startOnJit(standard)
        #expect(driver.attachmentReads == 0, "the process was probed where the JIT is not offered")
        #expect(driver.jitAsked.isEmpty)
        // The counter counts where it is offered.
        let (offered, offeredDriver) = self.model()
        offered.applicationActive = false
        offered.applicationActive = true
        #expect(offeredDriver.attachmentReads > 0)
    }

    @Test func aLaunchThatRequiresTheJitWhereItIsNotOfferedLogsTheFallBackOnce() async {
        let (model, _) = model(policy: .requireJit, available: false)
        var lines: [String] = []
        model.jitLog = { lines.append($0) }
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(lines == ["Started without JIT: this copy of Andarium cannot use it."])
        // An ordinary launch says nothing there.
        let (ordinary, _) = self.model(available: false)
        var ordinaryLines: [String] = []
        ordinary.jitLog = { ordinaryLines.append($0) }
        _ = await ordinary.startOnJit(standard)
        #expect(ordinaryLines.isEmpty)
    }

    @Test func aRequiredJitBeatenByTheGadgetsRunsThemAndSaysWhy() async {
        let (model, driver) = model(policy: .requireJitBeatenByGadgets)
        var lines: [String] = []
        model.jitLog = { lines.append($0) }
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(lines == ["Started without JIT: the launch keeps the gadget engine."])
        // The attached helper was told to leave, and nothing was prepared.
        #expect(driver.jitAsked.map(\.wanted) == [false])
    }

    /// The helper that was told to leave left, and another attached before the
    /// application read the answer: it is told to leave too.
    @Test func aSecondHelperThatAttachesBeforeTheAnswerIsProcessedIsToldToLeaveToo() async {
        let (model, driver) = model(policy: .forceGadgets)
        driver.afterPrepareJit = { driver.debuggerAttached = true }
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        // The application never read the first helper gone.
        #expect(driver.jitAsked.map(\.wanted) == [false])
        #expect(driver.debuggerAttached)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.map(\.wanted) == [false, false])
        #expect(!driver.debuggerAttached)
        // Nothing is asked once nothing is attached.
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.count == 2)
    }

    // MARK: One engine decision for every launch

    /// What a start comes to: the engine its record names, the value the
    /// runtime is stated (`use_jit`), and the lines about a fall-back.
    private struct Outcome {
        var record: StartRecord.Engine
        var statement: UInt32
        var lines: Int
    }
    private static let onJit = Outcome(record: .jit, statement: 1, lines: 0)
    private static let onGadgets = Outcome(record: .gadgets, statement: 2, lines: 0)
    private static let onGadgetsWithALine = Outcome(record: .gadgets, statement: 2, lines: 1)

    /// The nine launches the two settings can state, and what a start does in
    /// each: with the JIT prepared for its guest, with nothing prepared and no
    /// debugger, and on a host that does not offer the JIT.
    private static let launches: [(jit: String?, engine: String?, prepared: Outcome, cold: Outcome, notOffered: Outcome)] = [
        (nil, nil, onJit, onGadgets, onGadgets),
        (nil, "gadgets", onGadgets, onGadgets, onGadgets),
        (nil, "jit", onJit, onGadgets, onGadgets),
        ("0", nil, onGadgets, onGadgets, onGadgets),
        ("0", "gadgets", onGadgets, onGadgets, onGadgets),
        ("0", "jit", onGadgets, onGadgets, onGadgets),
        ("1", nil, onJit, onGadgetsWithALine, onGadgetsWithALine),
        ("1", "gadgets", onGadgetsWithALine, onGadgetsWithALine, onGadgetsWithALine),
        ("1", "jit", onJit, onGadgetsWithALine, onGadgetsWithALine),
    ]

    /// What the runtime and the emulator do with the engine a start states
    /// (Kernarium/Runtime/KernariumEngine.hpp): a request that states one
    /// starts from the gadgets and takes the JIT only when its memory is ready,
    /// and one that states nothing takes `KERNARIUM_EXECUTION_ENGINE`; the
    /// emulator refuses the JIT where no memory was prepared (nil).
    private func runtimeEngine(statement: UInt32, preparedMemory: Bool, environment: String?) -> StartRecord.Engine? {
        let jit = statement == 0 ? environment == "jit" : statement == 1 && preparedMemory
        if jit, !preparedMemory { return nil }
        return jit ? .jit : .gadgets
    }

    @Test func everyLaunchStatesTheEngineItsStartRunsOnAndBoots() async {
        for row in Self.launches {
            var environment: [String: String] = [:]
            if let jit = row.jit { environment["ANDARIUM_JIT"] = jit }
            if let engine = row.engine { environment["KERNARIUM_EXECUTION_ENGINE"] = engine }
            let policy = JitLaunchPolicy.launch(in: environment)
            let cells = [
                ("prepared", true, true, row.prepared), ("cold", false, true, row.cold),
                ("not offered", true, false, row.notOffered), ("not offered, cold", false, false, row.notOffered),
            ]
            for (column, attached, available, expected) in cells {
                let label = "ANDARIUM_JIT=\(row.jit ?? "unset") KERNARIUM_EXECUTION_ENGINE=\(row.engine ?? "unset"), \(column)"
                let (model, _) = model(policy: policy, attached: attached, available: available)
                var lines: [String] = []
                model.jitLog = { lines.append($0) }
                let onJit = await model.startOnJit(standard)
                let engine = StartEngine(jit: onJit)
                #expect(engine.record == expected.record, "the record names the wrong engine: \(label)")
                #expect(engine.statement == expected.statement, "the runtime is stated the wrong engine: \(label)")
                #expect(lines.count == expected.lines, "\(lines.count) fall-back lines: \(label)")
                // The start boots, on the engine the record names.
                let ran = runtimeEngine(
                    statement: engine.statement, preparedMemory: model.jit.region == .prepared, environment: row.engine)
                #expect(ran == expected.record, "the start is refused or runs another engine: \(label)")
            }
        }
    }

    @Test func aGuestChangedAfterThePreparationBootsOnGadgetsAndSaysToReopen() async {
        let (model, driver) = model()
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        model.guest?.cores += 1
        #expect(model.jitStatus.state == .needsReopen)
        let changed = JitShape(memoryMiB: standard.memoryMiB, processorCount: standard.processorCount + 1)
        let onJit = await model.startOnJit(changed)
        #expect(!onJit)
        // The debugger had left: the start did not ask again.
        #expect(driver.jitAsked.count == 1)
        #expect(model.jitStatus.state == .needsReopen)
    }

    /// Setting the CPU and memory back to what the memory was prepared for
    /// clears the row, however the start in between ended: the status is read
    /// from the prepared memory and the guest each time, and no record of the
    /// start that fell back stays on Home.
    @Test func settingTheValuesBackAfterAFallBackAndAPowerOffReturnsToActive() async {
        let (model, driver) = model()
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(model.jitStatus.state == .active)
        // The CPU is changed, and the start that follows runs on gadgets.
        model.guest?.cores += 1
        let changed = JitShape(memoryMiB: standard.memoryMiB, processorCount: standard.processorCount + 1)
        model.phase = .running(.normal)
        let onJit = await model.startOnJit(changed)
        #expect(!onJit)
        // A clean power-off returns to Home, still asking to open Andarium again.
        model.powerOff()
        #expect(model.phase == .home)
        #expect(model.jitStatus.state == .needsReopen)
        #expect(model.jitStatus.state.look.step?.contains("StikDebug") == true)
        // The values set back: the row says JIT is on, and the next start uses it.
        model.guest?.cores = standard.processorCount
        #expect(model.jitStatus.state == .active)
        #expect(model.jitStatus.state.look.title == "JIT is on")
        #expect(model.jitStatus.state.look.step == nil)
        let again = await model.startOnJit(standard)
        #expect(again)
        // Nothing was asked of the debugger on the way: the memory was never lost.
        #expect(driver.jitAsked.count == 1)
    }

    // MARK: A fresh process with no debugger

    /// What a person who does not want the JIT gets: Andarium opened from the
    /// Home Screen shows it off with the step that says how to turn it on, and
    /// starts on the built-in engine without a word about it.
    @Test func aFreshProcessWithNoDebuggerIsOffAndStartsOnTheBuiltInEngineSilently() async {
        let (model, driver) = model(attached: false)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        let status = model.jitStatus
        #expect(status.state == .off)
        #expect(status.state.look.title == "JIT is off")
        #expect(status.state.look.step == "To use JIT, open Andarium from StikDebug.")
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        // The boot never says it is preparing the JIT, nothing was asked of
        // any debugger, and the start logs no fall-back.
        #expect(!model.preparingJit)
        #expect(driver.jitAsked.isEmpty)
        #expect(model.jitStatus.fallbackLogWhenNotUsed == nil)
        #expect(model.jitStatus.state == .off)
    }

    // MARK: What the guest's settings do to it

    /// The runtime's rule is that the gadget cache's budget stops growing with
    /// memory, so a change of memory alone keeps the prepared memory valid
    /// while a change of vCPU count does not (`jit_matches_prepared`); the
    /// stub holds the same rule.
    @Test func aChangeOfMemoryAloneKeepsItActiveAndAChangeOfCoresDoesNot() async {
        let (model, driver) = model()
        driver.jitHolds = { prepared, guest in
            prepared.processorCount == guest.processorCount && guest.memoryMiB >= 1536
        }
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(model.jitStatus.state == .active)
        model.guest?.memoryMiB = 1536
        #expect(model.jitStatus.state == .active)
        model.guest?.memoryMiB = standard.memoryMiB
        model.guest?.cores = standard.processorCount - 1
        #expect(model.jitStatus.state == .needsReopen)
        model.guest?.cores = standard.processorCount
        #expect(model.jitStatus.state == .active)
    }

    // MARK: Launches that state their engine

    @Test func aLaunchThatKeepsTheGadgetsTellsTheDebuggerToLeaveAndNeverPrepares() async {
        let (model, driver) = model(policy: .forceGadgets)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.map(\.wanted) == [false])
        #expect(!driver.debuggerAttached)
        #expect(model.jitStatus.state == .off)
        // A debugger that attaches later is another attachment, told to leave as
        // the first was; a start and later returns then ask nothing more.
        driver.debuggerAttached = true
        model.applicationActive = false
        model.applicationActive = true
        await model.waitForJit()
        #expect(driver.jitAsked.map(\.wanted) == [false, false])
        #expect(!driver.debuggerAttached)
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        model.applicationActive = false
        model.applicationActive = true
        await model.waitForJit()
        #expect(driver.jitAsked.count == 2)
        #expect(model.jitStatus.state == .off)
    }

    @Test func aLaunchThatKeepsTheGadgetsWithNoDebuggerAsksNothing() async {
        let (model, driver) = model(policy: .forceGadgets, attached: false)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(driver.jitAsked.isEmpty)
    }

    @Test func aLaunchThatRequiresTheJitPreparesLikeAPersonsLaunch() async {
        let (model, driver) = model(policy: .requireJit)
        model.prepareJitIfAttached(standard: standard)
        await model.waitForJit()
        #expect(driver.jitAsked.map(\.wanted) == [true])
        let onJit = await model.startOnJit(standard)
        #expect(onJit)
    }

    @Test func aLaunchThatRequiresTheJitStillRunsOnGadgetsWhenNothingIsAttached() async {
        // The run logs why (`JitAnswer.fallbackLog`); it never fails.
        let (model, driver) = model(policy: .requireJit, attached: false)
        let onJit = await model.startOnJit(standard)
        #expect(!onJit)
        #expect(driver.jitAsked.isEmpty)
    }
}

// MARK: Home's call to StikDebug

/// The one URL Andarium sends StikDebug, and what the build declares so that
/// the system says whether StikDebug can be opened.
struct StikDebugRequestTests {
    @Test func theUrlNamesTheProcessAndTheScriptAndNothingElse() {
        let url = StikDebugRequest.url(bundleIdentifier: "com.imxieyi.andarium", processIdentifier: 4242)
        #expect(
            url?.absoluteString
                == "stikdebug://enable-jit?bundle-id=com.imxieyi.andarium&pid=4242&script-name=universal.js")
    }

    /// A sideloading tool signs a copy under another identifier: the call
    /// names the one this process has.
    @Test func aReSignedCopyNamesItsOwnIdentifier() {
        let url = StikDebugRequest.url(bundleIdentifier: "com.imxieyi.andarium.XYZ12ABC34", processIdentifier: 77)
        #expect(
            url?.absoluteString
                == "stikdebug://enable-jit?bundle-id=com.imxieyi.andarium.XYZ12ABC34&pid=77&script-name=universal.js")
    }

    @Test func anIdentifierThatNeedsEscapingIsEscapedAndNoIdentifierIsNoCall() {
        let url = StikDebugRequest.url(bundleIdentifier: "a b&c=d", processIdentifier: 1)
        #expect(url?.absoluteString == "stikdebug://enable-jit?bundle-id=a%20b%26c%3Dd&pid=1&script-name=universal.js")
        #expect(StikDebugRequest.url(bundleIdentifier: "", processIdentifier: 1) == nil)
    }

    @Test func theWaitIsNinetySecondsAtMostHalfASecondApart() {
        #expect(StikDebugRequest.waitLimit == 90)
        #expect(StikDebugRequest.pollInterval <= .milliseconds(500))
    }

    @Test func theProbeAsksOnlyForTheScheme() {
        #expect(StikDebugRequest.scheme == "stikdebug")
        #expect(StikDebugRequest.probe.absoluteString == "stikdebug://")
    }

    /// Without the scheme in `LSApplicationQueriesSchemes` the system answers
    /// no to `canOpenURL`, and the control never shows. Every build declares it,
    /// whether or not it reads a version file for updates.
    @Test func theApplicationDeclaresTheSchemeItProbes() throws {
        let info = try #require(Bundle.main.infoDictionary)
        let schemes = try #require(info["LSApplicationQueriesSchemes"] as? [String])
        #expect(schemes.contains(StikDebugRequest.scheme))
    }
}

/// Every step of the call that the status holds as one value, and where Home
/// offers it.
struct StikDebugCallStatusTests {
    private let guest = JitShape(memoryMiB: 4096, processorCount: 4)

    private func status(
        _ policy: JitLaunchPolicy = .automatic, available: Bool = true, attached: Bool = false, fits: Bool = false
    ) -> JitStatus {
        var status = JitStatus(available: available, policy: policy)
        status.read(debuggerAttached: attached, guest: guest, memoryFitsGuest: fits)
        return status
    }

    private func offered(_ status: JitStatus, openable: Bool = true, home: Bool = true) -> Bool {
        status.offersTurnOn(stikDebugOpenable: openable, homeShowing: home)
    }

    // MARK: Where it is offered

    @Test func itIsOfferedWhenTheStateIsOffAndStikDebugCanBeOpenedOnHome() {
        let status = status()
        #expect(status.state == .off)
        #expect(offered(status))
    }

    @Test func itIsNotOfferedWithoutStikDebugOrOffHomeOrWhereTheJitIsNotOffered() {
        #expect(!offered(status(), openable: false))
        #expect(!offered(status(), home: false))
        #expect(!offered(status(available: false)))
        // A launch that keeps the gadgets turns nothing on.
        #expect(!offered(status(.forceGadgets)))
        #expect(!offered(status(.requireJitBeatenByGadgets)))
        // A launch that states the JIT follows the debugger like a person's.
        #expect(offered(status(.requireJit)))
    }

    @Test func itIsNotOfferedWhileADebuggerIsAttachedOrPreparing() {
        let attached = status(attached: true)
        #expect(attached.state == .preparing)
        #expect(!offered(attached))
        var preparing = status(attached: true)
        preparing.began(.prepare(guest))
        preparing.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(preparing.state == .preparing)
        #expect(!offered(preparing))
    }

    @Test func itIsNotOfferedWhenTheJitIsOnNeedsAReopenOrFailed() {
        var on = status(fits: true)
        on.region = .prepared
        #expect(on.state == .active)
        #expect(!offered(on))
        var reopen = status(fits: false)
        reopen.region = .prepared
        #expect(reopen.state == .needsReopen)
        #expect(!offered(reopen))
        var failed = status()
        failed.region = .failed
        #expect(failed.state == .failed)
        #expect(!offered(failed))
    }

    // MARK: The wait

    @Test func aCallWaitsUntilNinetySecondsAfterTheAsk() {
        var status = status()
        let asked = status.askStikDebug(at: 10, stikDebugOpenable: true, homeShowing: true)
        #expect(asked)
        #expect(status.call == .waiting(until: 100))
        #expect(status.state == .waiting)
        // A status that waits offers no second call.
        #expect(!offered(status))
        let asked2 = status.askStikDebug(at: 11, stikDebugOpenable: true, homeShowing: true)
        #expect(!asked2)
        #expect(status.call == .waiting(until: 100))
    }

    @Test func aCallWhereItIsNotOfferedChangesNothing() {
        let refused = [status(available: false), status(.forceGadgets), status(attached: true)]
        for before in refused {
            var status = before
            let asked = status.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
            #expect(!asked)
            #expect(status == before)
        }
        // Where the state is Off, without StikDebug or off Home.
        for (openable, home) in [(false, true), (true, false)] {
            var status = self.status()
            let before = status
            let asked2 = status.askStikDebug(at: 0, stikDebugOpenable: openable, homeShowing: home)
            #expect(!asked2)
            #expect(status == before)
        }
    }

    @Test func theWaitKeepsGoingUntilTheDeadlineAndThenTimesOut() {
        var status = status()
        status.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        let waitResult = status.waited(at: 0, homeShowing: true)
        #expect(waitResult == .keepWaiting)
        let waitResult2 = status.waited(at: 89.5, homeShowing: true)
        #expect(waitResult2 == .keepWaiting)
        #expect(status.state == .waiting)
        let waitResult3 = status.waited(at: 90, homeShowing: true)
        #expect(waitResult3 == .over)
        #expect(status.call == .timedOut)
        #expect(status.state == .timedOut)
        // It is the state Off with a sentence: the next start runs on gadgets,
        // and the call is offered again.
        #expect(!status.nextStartUsesJit)
        #expect(offered(status))
        // A look after the end finds nothing to wait for.
        let waitResult4 = status.waited(at: 91, homeShowing: true)
        #expect(waitResult4 == .over)
        #expect(status.state == .timedOut)
    }

    @Test func aDebuggerThatAttachesEndsTheWaitAndThePreparationTakesOver() {
        var status = status()
        status.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        #expect(status.state == .preparing)
        let waitResult = status.waited(at: 3, homeShowing: true)
        #expect(waitResult == .debuggerAttached)
        #expect(status.call == .none)
        #expect(status.request(for: guest) == .prepare(guest))
        status.began(.prepare(guest))
        status.ended(.prepare(guest), with: .ready)
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: true)
        #expect(status.state == .active)
        #expect(status.call == .none)
    }

    /// One attached read is enough, even at the deadline: the person's tap on
    /// StikDebug's own button can take until then.
    @Test func aDebuggerThatAttachedByTheDeadlineIsPreferredToTheTimeout() {
        var status = status()
        status.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        let waitResult = status.waited(at: 95, homeShowing: true)
        #expect(waitResult == .debuggerAttached)
        #expect(status.state == .preparing)
    }

    /// A debugger that left before it served leaves the state off, and no wait
    /// resumes by itself: the control is offered again.
    @Test func aDebuggerThatLeftBeforeItServedLeavesTheStateOffWithNothingWaiting() {
        var status = status()
        status.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        _ = status.waited(at: 1, homeShowing: true)
        status.began(.prepare(guest))
        status.ended(.prepare(guest), with: .noDebugger)
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(status.state == .off)
        #expect(offered(status))
    }

    @Test func preparingTheMemoryEndsTheWaitWhateverSawTheDebuggerFirst() {
        // The existing check on becoming active asks the debugger before a look
        // of the wait does.
        var status = status()
        status.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        status.read(debuggerAttached: true, guest: guest, memoryFitsGuest: false)
        status.began(.prepare(guest))
        #expect(status.call == .none)
        let waitResult = status.waited(at: 2, homeShowing: true)
        #expect(waitResult == .over)
        status.ended(.prepare(guest), with: .noDebugger)
        status.read(debuggerAttached: false, guest: guest, memoryFitsGuest: false)
        #expect(status.state == .off)
    }

    @Test func aWaitEndsQuietlyWhenHomeIsNotShowingOrTheStatusCannotTakeTheMemory() {
        var away = status()
        away.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        let waitResult = away.waited(at: 1, homeShowing: false)
        #expect(waitResult == .over)
        #expect(away.call == .none)
        #expect(away.state == .off)

        var failed = status()
        failed.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        failed.region = .failed
        let waitResult2 = failed.waited(at: 1, homeShowing: true)
        #expect(waitResult2 == .over)
        #expect(failed.call == .none)
    }

    // MARK: The call that cannot be made, and a start

    @Test func aCallThatCouldNotBeMadeIsATimeoutAtOnce() {
        var status = status()
        status.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        status.stikDebugDidNotOpen()
        #expect(status.state == .timedOut)
        // Where nothing waits, there is nothing to fail.
        var idle = self.status()
        idle.stikDebugDidNotOpen()
        #expect(idle.call == .none)
        #expect(idle.state == .off)
    }

    @Test func aStartEndsTheWaitAndTheTimeoutsWords() {
        var waiting = status()
        waiting.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        waiting.endedWait()
        #expect(waiting.state == .off)
        var timedOut = status()
        timedOut.askStikDebug(at: 0, stikDebugOpenable: true, homeShowing: true)
        _ = timedOut.waited(at: 90, homeShowing: true)
        timedOut.endedWait()
        #expect(timedOut.state == .off)
    }

    @Test func theCallShowsOnlyWhereNothingIsPreparedOrAttached() {
        var gadgets = status(.forceGadgets)
        gadgets.call = .waiting(until: 90)
        #expect(gadgets.state == .off)
        var unavailable = status(available: false)
        unavailable.call = .timedOut
        #expect(unavailable.state == .off)
        var prepared = status(fits: true)
        prepared.region = .prepared
        prepared.call = .waiting(until: 90)
        #expect(prepared.state == .active)
    }
}

/// The three looks of Home's JIT row for the call, and the control's words.
struct StikDebugCallLookTests {
    @Test func theWaitingLookHasTheWaitingWordsASpinnerAndNoStep() {
        let look = JitStatus.State.waiting.look
        #expect(look.title == "Waiting for StikDebug")
        #expect(look.tone == .working)
        #expect(look.step == nil)
        #expect(!look.opensGuide)
        #expect(look.spoken == "Waiting for StikDebug")
    }

    @Test func theTimeoutLookIsOffWithTheTimeoutsSentenceAndKeepsTheGuide() {
        let look = JitStatus.State.timedOut.look
        #expect(look.title == "JIT is off")
        #expect(look.step == "StikDebug did not respond. Try again.")
        #expect(look.tone == .attention)
        // A StikDebug that is not set up is mended on the JIT page.
        #expect(look.opensGuide)
        #expect(look.spoken == "JIT is off, StikDebug did not respond. Try again.")
    }

    @Test func theControlsWordsAreTheOwners() {
        #expect(JitStatusLook.turnOn == "Turn on JIT")
    }

    @Test func theExistingLooksAreAsTheyWere() {
        #expect(JitStatus.State.off.look.step == "To use JIT, open Andarium from StikDebug.")
        #expect(JitStatus.State.off.look.opensGuide)
        #expect(JitStatus.State.preparing.look.title == "Preparing JIT")
        #expect(JitStatus.State.active.look.title == "JIT is on")
    }
}

/// The wait's clock and sleeps, kept by the test: each sleep moves the clock
/// on by the time it was asked for, runs what the test arranged for that
/// moment, and returns after a yield or, while held, when the test lets it go
/// or its task is cancelled.
@MainActor
private final class WaitPacer {
    private(set) var now: TimeInterval = 0
    private(set) var waits: [Duration] = []
    /// The sleeps that are held and have not returned.
    private(set) var sleepers = 0
    var holds = false
    var atSleep: @MainActor (Int) -> Void = { _ in }
    private var held: [Int: CheckedContinuation<Void, Never>] = [:]
    private var next = 0

    func sleep(_ duration: Duration) async {
        waits.append(duration)
        now += Double(duration.components.seconds) + Double(duration.components.attoseconds) / 1e18
        atSleep(waits.count)
        guard holds else {
            await Task.yield()
            return
        }
        next += 1
        let id = next
        sleepers += 1
        await withTaskCancellationHandler {
            await withCheckedContinuation { held[id] = $0 }
        } onCancel: {
            Task { @MainActor in self.release(id) }
        }
        sleepers -= 1
    }

    /// Lets every held sleep go, or the one `id` names.
    func release(_ id: Int? = nil) {
        var going: [Int: CheckedContinuation<Void, Never>] = [:]
        if let id {
            if let continuation = held[id] { going[id] = continuation }
        } else {
            going = held
        }
        for key in going.keys { held[key] = nil }
        for continuation in going.values { continuation.resume() }
    }

    /// Time that passes with no sleep: the device slept, or Andarium was away.
    func advance(_ seconds: TimeInterval) {
        now += seconds
    }
}

/// StikDebug as the system would have it, without another application: whether
/// it can be opened, what was opened, whether the system ever says so, and what
/// this process says it is.
@MainActor
private final class StikDebugStandIn {
    var installed = true
    var opens = true
    /// The system takes the call and does not answer until `answer`.
    var hangs = false
    var bundleIdentifier: String? = "com.imxieyi.andarium"
    var processIdentifier: Int32 = 4242
    private(set) var opened: [URL] = []
    private(set) var canOpenCalls = 0
    private var answering: CheckedContinuation<Bool, Never>?

    var link: StikDebugLink {
        StikDebugLink(
            canOpen: {
                self.canOpenCalls += 1
                return self.installed
            },
            open: { url in
                self.opened.append(url)
                if self.hangs { return await withCheckedContinuation { self.answering = $0 } }
                return self.opens
            },
            bundleIdentifier: { self.bundleIdentifier },
            processIdentifier: { self.processIdentifier })
    }

    /// The answer of a call that was left hanging.
    func answer(_ opened: Bool) {
        let continuation = answering
        answering = nil
        continuation?.resume(returning: opened)
    }
}

/// What the model said to VoiceOver, kept by the test.
@MainActor
private final class Announcements {
    var texts: [String] = []
}

/// What the application does from the tap on "Turn on JIT" to the memory
/// prepared, a timeout or a start, with no device: the wait is paced by the
/// test and StikDebug is a stand-in.
@MainActor
struct StikDebugCallModelTests {
    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private var standard: JitShape {
        let fresh = Guest.fresh(on: host)
        return JitShape(memoryMiB: fresh.memoryMiB, processorCount: fresh.cores)
    }
    private let ordinaryURL = URL(
        string: "stikdebug://enable-jit?bundle-id=com.imxieyi.andarium&pid=4242&script-name=universal.js")!

    private struct Rig {
        let model: AppModel
        let driver: StubDriver
        let stik: StikDebugStandIn
        let pacer: WaitPacer
    }

    /// A device model with a guest and nothing attached, Home showing, and
    /// StikDebug installed unless told otherwise.
    private func rig(
        policy: JitLaunchPolicy = .automatic, available: Bool = true, installed: Bool = true, attached: Bool = false
    ) -> Rig {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages",
            appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device,
            createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        driver.debuggerAttached = attached
        model.driver = driver
        model.jit = JitStatus(available: available, policy: policy)
        let stik = StikDebugStandIn()
        stik.installed = installed
        model.stikDebug = stik.link
        let pacer = WaitPacer()
        model.jitWaitClock = { pacer.now }
        model.jitWaitSleep = { await pacer.sleep($0) }
        // What Home's row does when it shows.
        model.refreshJit()
        return Rig(model: model, driver: driver, stik: stik, pacer: pacer)
    }

    /// A few turns of the main actor, for what was started and has not run.
    private func settle() async {
        for _ in 0..<20 { await Task.yield() }
    }

    // MARK: The happy path

    @Test func tapThenWaitingThenAttachedThenPreparingThenOn() async {
        let r = rig()
        #expect(r.model.jitStatus.state == .off)
        #expect(r.model.jitTurnOnOffered)

        // StikDebug attaches after the third wait; the attachment is read at
        // every turn of the poll and the memory is prepared on the first read
        // that sees it.
        r.pacer.atSleep = { count in if count == 3 { r.driver.debuggerAttached = true } }
        r.driver.holdsJit = true
        r.model.turnOnJit()
        #expect(r.model.jitStatus.state == .waiting)
        #expect(r.model.jitStatus.state.look.title == "Waiting for StikDebug")
        #expect(!r.model.jitTurnOnOffered)
        await r.model.waitForStikDebugCall()

        #expect(r.stik.opened == [ordinaryURL])
        #expect(r.pacer.waits.count == 3)
        #expect(r.model.jitStatus.state == .preparing)
        #expect(r.model.jitStatus.state.look.title == "Preparing JIT")
        await settle()
        #expect(r.driver.jitAsked.count == 1)
        #expect(r.driver.jitAsked.first?.wanted == true)
        #expect(r.driver.jitAsked.first?.shape == standard)

        r.driver.releaseJit()
        await r.model.waitForJit()
        #expect(r.model.jitStatus.state == .active)
        #expect(r.model.jitStatus.state.look.title == "JIT is on")
        #expect(r.model.jitStatus.nextStartUsesJit)
        #expect(!r.model.jitTurnOnOffered)
        // The poll ended with the attachment: nothing reads or sleeps on.
        let reads = r.driver.attachmentReads
        await settle()
        #expect(r.driver.attachmentReads == reads)
        #expect(r.pacer.waits.count == 3)
    }

    @Test func aDebuggerThatIsAlreadyThereIsPreparedAtTheFirstRead() async {
        let r = rig()
        r.model.turnOnJit()
        r.driver.debuggerAttached = true
        await r.model.waitForStikDebugCall()
        await r.model.waitForJit()
        #expect(r.pacer.waits.isEmpty)
        #expect(r.model.jitStatus.state == .active)
        #expect(r.driver.jitAsked.count == 1)
    }

    /// The existing check on becoming active stays, and the wait ends with it.
    @Test func theCheckOnBecomingActiveServesADebuggerWhileTheWaitSleeps() async {
        let r = rig()
        r.pacer.holds = true
        r.model.turnOnJit()
        for _ in 0..<50 where r.pacer.waits.isEmpty { await Task.yield() }
        #expect(r.pacer.waits.count == 1)
        // StikDebug brings Andarium back with the debugger attached.
        r.driver.debuggerAttached = true
        r.model.applicationActive = false
        r.model.applicationActive = true
        await r.model.waitForJit()
        #expect(r.model.jitStatus.state == .active)
        r.pacer.release()
        await r.model.waitForStikDebugCall()
        #expect(r.driver.jitAsked.count == 1, "the wait asked the debugger a second time")
        #expect(r.pacer.waits.count == 1)
        #expect(r.model.jitStatus.state == .active)
    }

    // MARK: The deadline, a call that fails, and a second tap

    @Test func aWaitThatGetsNoDebuggerEndsAtNinetySecondsWithTheTimeoutWords() async {
        let r = rig()
        r.model.turnOnJit()
        await r.model.waitForStikDebugCall()
        // Every half second for ninety seconds, and not a read more.
        #expect(r.pacer.waits.count == 180)
        #expect(r.pacer.waits.allSatisfy { $0 == .milliseconds(500) })
        #expect(r.model.jitStatus.state == .timedOut)
        let look = r.model.jitStatus.state.look
        #expect(look.title == "JIT is off")
        #expect(look.step == "StikDebug did not respond. Try again.")
        #expect(r.driver.jitAsked.isEmpty)
        // The control is offered again, and no timer is left running.
        #expect(r.model.jitTurnOnOffered)
        let reads = r.driver.attachmentReads
        await settle()
        #expect(r.driver.attachmentReads == reads)
        #expect(r.pacer.waits.count == 180)

        // Another tap is another call, with another ninety seconds.
        r.model.turnOnJit()
        #expect(r.model.jitStatus.state == .waiting)
        await r.model.waitForStikDebugCall()
        #expect(r.stik.opened == [ordinaryURL, ordinaryURL])
        #expect(r.pacer.waits.count == 360)
        #expect(r.model.jitStatus.state == .timedOut)
    }

    @Test func aCallThatStikDebugDidNotOpenIsATimeoutAndOffersTheControlAgain() async {
        let r = rig()
        r.stik.opens = false
        r.model.turnOnJit()
        #expect(r.model.jitStatus.state == .waiting)
        await r.model.waitForStikDebugCall()
        #expect(r.stik.opened == [ordinaryURL])
        #expect(r.pacer.waits.isEmpty)
        #expect(r.model.jitStatus.state == .timedOut)
        #expect(r.model.jitTurnOnOffered)
        await settle()
        #expect(r.pacer.waits.isEmpty)
    }

    @Test func aProcessThatCannotNameItselfMakesNoCall() async {
        let r = rig()
        r.stik.bundleIdentifier = nil
        r.model.turnOnJit()
        #expect(r.stik.opened.isEmpty)
        #expect(r.model.jitStatus.state == .timedOut)
        #expect(r.pacer.waits.isEmpty)
    }

    @Test func theCallNamesTheBundleIdentifierAndPidItHasWhenTheTapComes() async {
        let r = rig()
        r.stik.bundleIdentifier = "com.imxieyi.andarium.ABCDE12345"
        r.stik.processIdentifier = 91
        r.model.turnOnJit()
        await r.model.waitForStikDebugCall()
        #expect(
            r.stik.opened.map(\.absoluteString)
                == ["stikdebug://enable-jit?bundle-id=com.imxieyi.andarium.ABCDE12345&pid=91&script-name=universal.js"])
    }

    // MARK: Where it is not offered

    private func expectNoCall(_ r: Rig, _ label: String) async {
        #expect(!r.model.jitTurnOnOffered, "offered \(label)")
        let before = r.model.jitStatus
        r.model.turnOnJit()
        await settle()
        #expect(r.stik.opened.isEmpty, "opened StikDebug \(label)")
        #expect(r.pacer.waits.isEmpty, "waited \(label)")
        #expect(r.model.jitStatus == before, "changed the status \(label)")
    }

    @Test func itIsNotOfferedWithoutStikDebug() async {
        await expectNoCall(rig(installed: false), "without StikDebug")
        // And it is, once StikDebug can be opened and Andarium looks again.
        let r = rig(installed: false)
        r.stik.installed = true
        r.model.applicationActive = false
        r.model.applicationActive = true
        #expect(r.model.jitTurnOnOffered)
    }

    @Test func itIsNotOfferedWhereTheJitIsNotOfferedOrTheLaunchKeepsTheGadgets() async {
        await expectNoCall(rig(available: false), "where the JIT is not offered")
        await expectNoCall(rig(policy: .forceGadgets), "for a launch that keeps the gadgets")
    }

    @Test func itIsNotOfferedWhileAGuestRunsOrBoots() async {
        for phase in [Phase.booting(.normal), .running(.normal), .failed] {
            let r = rig()
            r.model.phase = phase
            await expectNoCall(r, "while the phase is \(phase)")
        }
    }

    @Test func itIsNotOfferedWhileADebuggerIsAttachedPreparingOrTheStateIsNotOff() async {
        // Attached, preparing.
        let attached = rig(attached: true)
        attached.driver.holdsJit = true
        attached.model.prepareJitIfAttached(standard: standard)
        await settle()
        #expect(attached.model.jitStatus.state == .preparing)
        await expectNoCall(attached, "while preparing")
        attached.driver.releaseJit()
        await attached.model.waitForJit()
        // On.
        #expect(attached.model.jitStatus.state == .active)
        await expectNoCall(attached, "while JIT is on")
        // Needs a reopen: the guest changed after the memory was prepared.
        attached.model.guest?.cores += 1
        #expect(attached.model.jitStatus.state == .needsReopen)
        await expectNoCall(attached, "while the status needs a reopen")
        // Failed.
        let failed = rig(attached: true)
        failed.driver.jitAnswer = .failed
        failed.model.prepareJitIfAttached(standard: standard)
        await failed.model.waitForJit()
        #expect(failed.model.jitStatus.state == .failed)
        await expectNoCall(failed, "when the debugger could not prepare the memory")
    }

    @Test func aSecondTapDuringTheWaitCallsNothingMore() async {
        let r = rig()
        r.pacer.holds = true
        r.model.turnOnJit()
        for _ in 0..<50 where r.pacer.waits.isEmpty { await Task.yield() }
        r.model.turnOnJit()
        await settle()
        #expect(r.stik.opened == [ordinaryURL])
        #expect(r.model.jitStatus.state == .waiting)
        r.pacer.holds = false
        r.pacer.release()
        await r.model.waitForStikDebugCall()
    }

    // MARK: A start, and Home going away

    /// A Start during the wait ends it: the guest starts on the interpreter
    /// engine as it does without the call, and nothing polls while it runs.
    @Test func aStartDuringTheWaitEndsItAndStartsOnTheInterpreter() async {
        let r = rig()
        r.pacer.holds = true
        r.model.refreshPlan()
        r.model.turnOnJit()
        for _ in 0..<50 where r.pacer.waits.isEmpty { await Task.yield() }
        #expect(r.pacer.waits.count == 1)
        #expect(r.model.jitStatus.state == .waiting)

        r.model.start(.normal)
        #expect(r.model.jitStatus.state == .off, "the wait went on after the start")
        #expect(r.model.jitStatus.state.look.step == "To use JIT, open Andarium from StikDebug.")
        await r.model.waitForStikDebugCall()
        let onJit = await r.model.startOnJit(standard)
        #expect(!onJit)
        #expect(r.driver.jitAsked.isEmpty)

        // The cancelled sleep ended with it: no timer is left running.
        let reads = r.driver.attachmentReads
        let waits = r.pacer.waits.count
        await settle()
        #expect(r.driver.attachmentReads == reads)
        #expect(r.pacer.waits.count == waits)
        #expect(waits == 1)
        // A debugger that attaches now is the start's to find, not the wait's.
        r.driver.debuggerAttached = true
        await settle()
        #expect(r.driver.attachmentReads == reads)
    }

    @Test func theWaitNeverRunsWhileAGuestRuns() async {
        let r = rig()
        r.pacer.holds = true
        r.model.turnOnJit()
        for _ in 0..<50 where r.pacer.waits.isEmpty { await Task.yield() }
        // The guest runs by another way than Start, and a debugger is attached.
        r.model.phase = .running(.normal)
        r.driver.debuggerAttached = true
        r.pacer.release()
        await r.model.waitForStikDebugCall()
        #expect(r.driver.jitAsked.isEmpty, "the wait asked a debugger while the guest ran")
        #expect(r.pacer.waits.count == 1)
        // No words of a wait or a timeout are left for when Home shows again.
        #expect(r.model.jit.call == .none)
    }

    // MARK: Andarium leaves the front, Home is left, the virtual machine goes

    /// Turns of the main actor, for as long as `condition` is false (and at
    /// most a few thousand): a wait that never reaches it ends the test with
    /// the failed expectation rather than waiting for ever.
    private func until(_ condition: () -> Bool) async {
        for _ in 0..<5000 where !condition() { await Task.yield() }
    }

    /// The tap's own switch to StikDebug makes Andarium inactive, with the call
    /// in flight: the wait survives it and reads nothing until the return, and
    /// then goes on to its deadline.
    @Test func theWaitPausesWhileAndariumIsNotTheActiveApplicationAndGoesOnAtTheReturn() async {
        let r = rig()
        r.pacer.holds = true
        r.model.turnOnJit()
        await until { r.pacer.sleepers == 1 }
        #expect(r.pacer.waits.count == 1)

        r.model.applicationActive = false
        #expect(r.model.jitStatus.state == .waiting, "the switch to StikDebug ended the wait")
        r.pacer.holds = false
        r.pacer.release()
        let reads = r.driver.attachmentReads
        let waits = r.pacer.waits.count
        await settle()
        #expect(r.driver.attachmentReads == reads, "read the attachment while Andarium was not active")
        #expect(r.pacer.waits.count == waits, "slept on while Andarium was not active")
        #expect(r.model.jitStatus.state == .waiting)

        // Back at the front with nothing attached: the wait goes on to the
        // deadline it had, 90 seconds after the tap.
        r.model.applicationActive = true
        await until { r.model.jitStatus.state == .timedOut }
        #expect(r.model.jitStatus.state == .timedOut)
        #expect(r.pacer.waits.count == 180)
        #expect(r.driver.jitAsked.isEmpty)
    }

    /// A debugger that attached while Andarium was away is served at the
    /// return, as it is without the call, and the wait does not go on after it.
    @Test func aDebuggerThatAttachedWhileAwayIsServedAtTheReturnAndTheWaitDoesNotGoOn() async {
        let r = rig()
        r.pacer.holds = true
        r.driver.holdsJit = true
        r.model.turnOnJit()
        await until { r.pacer.sleepers == 1 }
        r.model.applicationActive = false
        r.driver.debuggerAttached = true
        r.pacer.holds = false
        r.pacer.release()
        await settle()
        #expect(r.driver.jitAsked.isEmpty, "the memory was prepared while Andarium was away")

        r.model.applicationActive = true
        await settle()
        #expect(r.driver.jitAsked.count == 1)
        #expect(r.model.jitStatus.state == .preparing)
        r.driver.releaseJit()
        await r.model.waitForJit()
        #expect(r.model.jitStatus.state == .active)
        let reads = r.driver.attachmentReads
        await settle()
        #expect(r.driver.attachmentReads == reads, "the wait went on after the preparation began")
    }

    /// The call that the system has not answered when the tap's switch comes
    /// is still heard: a "no" while Andarium is away ends in the timeout.
    @Test func aCallInFlightSurvivesTheSwitchAndItsRefusalIsHeard() async {
        let r = rig()
        r.stik.hangs = true
        r.model.turnOnJit()
        r.model.applicationActive = false
        await settle()
        #expect(r.model.jitStatus.state == .waiting)
        r.stik.answer(false)
        await until { r.model.jitStatus.state == .timedOut }
        #expect(r.model.jitStatus.state == .timedOut)
        r.model.applicationActive = true
        await settle()
        #expect(r.model.jitStatus.state == .timedOut, "the return took the timeout back")
        #expect(r.model.jitTurnOnOffered)
    }

    @Test func leavingHomeEndsTheWaitAtOnce() async {
        for phase in [Phase.booting(.normal), .running(.normal), .failed] {
            let r = rig()
            r.pacer.holds = true
            r.model.turnOnJit()
            await until { r.pacer.sleepers == 1 }
            r.model.phase = phase
            #expect(r.model.jit.call == .none, "the wait went on after Home was left for \(phase)")
            #expect(r.model.jitStatus.state == .off)
            r.pacer.holds = false
            r.pacer.release()
            let reads = r.driver.attachmentReads
            await settle()
            #expect(r.driver.attachmentReads == reads, "read the attachment after Home was left for \(phase)")
        }
    }

    @Test func erasingTheVirtualMachineEndsTheWaitAtOnce() async {
        let r = rig()
        r.pacer.holds = true
        r.model.turnOnJit()
        await until { r.pacer.sleepers == 1 }
        r.model.guest = nil
        #expect(r.model.jit.call == .none, "the wait went on with no virtual machine to start")
        r.pacer.holds = false
        r.pacer.release()
        let reads = r.driver.attachmentReads
        await settle()
        #expect(r.driver.attachmentReads == reads, "read the attachment on the welcome screen")
        // A virtual machine made afterwards finds Home as without the call.
        r.model.guest = Guest.fresh(on: host)
        #expect(r.model.jitStatus.state == .off)
        #expect(r.model.jitTurnOnOffered)
    }

    // MARK: The deadline holds, one poll at most

    /// The system takes the call and never says whether StikDebug opened: the
    /// 90 seconds still end the wait in the timeout.
    @Test func theDeadlineHoldsWhileTheSystemHasNotAnsweredTheCall() async {
        let r = rig()
        r.stik.hangs = true
        r.model.turnOnJit()
        #expect(r.model.jitStatus.state == .waiting)
        await until { r.model.jitStatus.state == .timedOut }
        #expect(r.model.jitStatus.state == .timedOut, "stuck waiting for a call the system never answered")
        #expect(r.pacer.waits.count == 180)
        #expect(r.model.jitTurnOnOffered)
        // The answer that comes late changes nothing.
        r.stik.answer(true)
        await settle()
        #expect(r.model.jitStatus.state == .timedOut)
    }

    /// A refusal that comes after the deadline has ended the wait is no second
    /// timeout: VoiceOver is not told again.
    @Test func aRefusalThatComesAfterTheTimeoutIsNotAnnouncedAgain() async {
        let r = rig()
        let said = Announcements()
        r.model.announcer = { text, _, _ in said.texts.append(text) }
        r.stik.hangs = true
        r.model.turnOnJit()
        await until { r.model.jitStatus.state == .timedOut }
        #expect(said.texts == [JitStatusLook.timedOut.spoken])
        r.stik.answer(false)
        await settle()
        #expect(r.model.jitStatus.state == .timedOut)
        #expect(said.texts.count == 1, "said \(said.texts)")
    }

    /// A return after the deadline, with the call still unanswered, ends the
    /// wait at the first look.
    @Test func aReturnAfterTheDeadlineEndsTheWaitAtTheFirstLookWhateverTheSystemSaid() async {
        let r = rig()
        r.stik.hangs = true
        r.pacer.holds = true
        r.model.turnOnJit()
        await until { r.pacer.sleepers == 1 }
        r.model.applicationActive = false
        r.pacer.advance(200)
        r.pacer.holds = false
        r.pacer.release()
        await settle()
        #expect(r.model.jitStatus.state == .waiting)
        r.model.applicationActive = true
        await until { r.model.jitStatus.state == .timedOut }
        #expect(r.model.jitStatus.state == .timedOut)
        #expect(r.pacer.waits.count == 1, "slept again after the deadline had passed")
        r.stik.answer(true)
    }

    /// A debugger that vanished while the first poll slept, a second tap, and
    /// the first poll waking: one poll reads, not two.
    @Test func aRetryAfterNoDebuggerLeavesOnePollAndAStartLeavesNone() async {
        let r = rig()
        r.pacer.holds = true
        r.model.turnOnJit()
        await until { r.pacer.sleepers == 1 }
        // StikDebug was attached for a moment: the return's check asks it, and
        // it is gone by the answer.
        r.driver.debuggerAttached = true
        r.driver.jitAnswer = .noDebugger
        r.model.applicationActive = false
        r.model.applicationActive = true
        await r.model.waitForJit()
        // StikDebug is gone: what Home reads when its row shows.
        r.driver.debuggerAttached = false
        r.model.refreshJit()
        #expect(r.model.jitStatus.state == .off)
        #expect(r.model.jitTurnOnOffered)

        r.model.turnOnJit()
        await until { r.pacer.sleepers >= 1 }
        await settle()
        #expect(r.model.jitStatus.state == .waiting)
        #expect(r.pacer.sleepers == 1, "two polls are asleep")

        // A start ends the call; the poll that is left wakes to nothing.
        r.model.refreshPlan()
        r.model.start(.normal)
        await settle()
        let reads = r.driver.attachmentReads
        r.pacer.holds = false
        r.pacer.release()
        await settle()
        #expect(r.driver.attachmentReads == reads, "a poll read the attachment after the start")
        #expect(r.pacer.sleepers == 0)
    }

    // MARK: What the people and the process see

    /// The poll holds the model only while it looks, not across its sleep.
    @Test func aModelThatGoesAwayTakesItsWaitWithIt() async {
        var rigged: Rig? = rig()
        let pacer = rigged!.pacer
        pacer.holds = true
        weak let weakModel = rigged!.model
        rigged!.model.turnOnJit()
        await until { pacer.sleepers == 1 }
        rigged = nil
        await settle()
        #expect(weakModel == nil, "the wait kept the model alive")
        pacer.release()
    }

    /// Whether StikDebug can be opened is not asked at every turn of the wait.
    @Test func theWaitDoesNotAskWhetherStikDebugCanBeOpenedAtEveryLook() async {
        let r = rig()
        let asked = r.stik.canOpenCalls
        r.model.turnOnJit()
        await r.model.waitForStikDebugCall()
        #expect(r.model.jitStatus.state == .timedOut)
        #expect(r.pacer.waits.count == 180)
        #expect(r.stik.canOpenCalls == asked, "asked \(r.stik.canOpenCalls - asked) times during the wait")
    }

    /// VoiceOver hears the timeout, once, whichever way the call ends in it.
    @Test func theTimeoutIsAnnouncedOnceWhicheverWayItComes() async {
        let said = Announcements()
        let timeout = JitStatusLook.timedOut.spoken
        // The deadline.
        let late = rig()
        late.model.announcer = { text, _, _ in said.texts.append(text) }
        late.model.turnOnJit()
        await late.model.waitForStikDebugCall()
        #expect(said.texts == [timeout])
        // A call the system refused.
        let refused = rig()
        refused.model.announcer = { text, _, _ in said.texts.append(text) }
        refused.stik.opens = false
        refused.model.turnOnJit()
        await refused.model.waitForStikDebugCall()
        await settle()
        #expect(said.texts == [timeout, timeout])
        // A process that cannot name itself.
        let nameless = rig()
        nameless.model.announcer = { text, _, _ in said.texts.append(text) }
        nameless.stik.bundleIdentifier = nil
        nameless.model.turnOnJit()
        #expect(said.texts == [timeout, timeout, timeout])
        // Nothing is said where the wait ends in a debugger or a start.
        let attached = rig()
        attached.model.announcer = { text, _, _ in said.texts.append(text) }
        attached.model.turnOnJit()
        attached.driver.debuggerAttached = true
        await attached.model.waitForStikDebugCall()
        await attached.model.waitForJit()
        let started = rig()
        started.model.announcer = { text, _, _ in said.texts.append(text) }
        started.pacer.holds = true
        started.model.turnOnJit()
        await until { started.pacer.sleepers == 1 }
        started.model.refreshPlan()
        started.model.start(.normal)
        started.pacer.holds = false
        started.pacer.release()
        await settle()
        #expect(said.texts.count == 3, "said \(said.texts)")
    }

    /// A timeout whose control is gone (StikDebug was removed) does not stay
    /// on Home as words with nothing to press.
    @Test func aTimeoutDoesNotOutliveTheStikDebugThatCouldBeCalledAgain() async {
        let r = rig()
        r.model.turnOnJit()
        await r.model.waitForStikDebugCall()
        r.model.refreshJit()
        #expect(r.model.jitStatus.state == .timedOut, "a look at the same Home lost the timeout")
        #expect(r.model.jitTurnOnOffered)

        r.stik.installed = false
        r.model.refreshJit()
        #expect(r.model.jitStatus.state == .off)
        #expect(!r.model.jitTurnOnOffered)
        // Installed again, the Off row offers the call, with no timeout's words.
        r.stik.installed = true
        r.model.refreshJit()
        #expect(r.model.jitStatus.state == .off)
        #expect(r.model.jitTurnOnOffered)
    }

    // MARK: A relaunch of the application

    @Test func aFreshProcessHasNoCallAndTheRowAsItWas() {
        let r = rig()
        #expect(r.model.jit.call == .none)
        #expect(r.model.jitStatus.state.look == JitStatus.State.off.look)
    }
}

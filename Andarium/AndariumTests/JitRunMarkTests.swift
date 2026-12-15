// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import GuestHostCore
import Observation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The engine the running guest is on, kept by the model once per start, and
/// what the views say of it (`JitRunMark`): a tag on Settings' CPU row, a small
/// bolt in the CPU title's row of the statistics capsule and of the cover
/// strip. Where this build has no JIT nothing is drawn and nothing is spoken,
/// and the capsule keeps its size.
@MainActor
@Suite(.serialized)
struct JitRunMarkTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 41_000_000_000)
    private let system = SystemInfo(
        version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1")

    private func model(jitAvailable: Bool = true) -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        model.jitAvailable = jitAvailable
        model.refreshPlan()
        model.start(.normal)
        model.finishBoot(.normal)
        return model
    }

    // MARK: What the model keeps

    @Test func theModelKnowsNoEngineUntilAStartLaunchedTheRuntime() {
        let model = model()
        #expect(model.runEngine == nil)
        #expect(model.runOnJit == nil)
    }

    @Test func aStartKeepsItsEngineWhetherItIsTheJitOrTheGadgets() {
        let model = model()
        model.runStarted(on: .jit)
        #expect(model.runOnJit == true)
        model.runEnded(RunEnd(result: 0), uptimeSeconds: nil)
        model.runStarted(on: .gadgets)
        #expect(model.runOnJit == false)
    }

    @Test func aBuildWithNoJitKeepsAnEngineButSaysNothing() {
        let model = model(jitAvailable: false)
        model.runStarted(on: .gadgets)
        #expect(model.runEngine == .gadgets)
        #expect(model.runOnJit == nil)
        model.runStarted(on: .jit)
        #expect(model.runOnJit == nil)
    }

    @Test func aRunKeepsItsEngineThroughAnAndroidRestartInsideIt() {
        for engine in [StartEngine.jit, .gadgets] {
            let model = model()
            model.runStarted(on: engine)
            model.restart()
            model.finishBoot(.restart)
            model.restart()
            #expect(model.runEngine == engine)
            #expect(model.runOnJit == (engine == .jit))
        }
    }

    @Test func theEndOfTheRunClearsItWhicheverWayTheRunEnds() {
        let ends = [
            RunEnd(result: 0), RunEnd(result: -11), RunEnd(result: -5, stoppedByUser: true),
            RunEnd(result: 0, stoppedByUser: true, beforeRuntime: true),
            RunEnd(result: -1, startFailure: "the display is not ready"),
        ]
        for end in ends {
            let model = model()
            model.runStarted(on: .jit)
            model.runEnded(end, uptimeSeconds: nil)
            #expect(model.runEngine == nil, "\(end)")
            #expect(model.runOnJit == nil, "\(end)")
        }
        let model = model()
        model.runStarted(on: .gadgets)
        model.powerOff()
        #expect(model.runOnJit == nil)
    }

    /// Home's status is for the next start and moves while the guest runs: a
    /// debugger that attaches and prepares the memory makes Home say the next
    /// start is on the JIT, and one that leaves says it is not. The run is on
    /// what its own start decided.
    @Test func aDebuggerThatComesOrGoesDuringTheRunDoesNotChangeIt() {
        let gadgets = model()
        gadgets.runStarted(on: .gadgets)
        gadgets.jit.debuggerAttached = true
        gadgets.jit.region = .prepared
        gadgets.jit.memoryFitsGuest = true
        #expect(gadgets.jit.nextStartUsesJit, "Home now says the next start is on the JIT")
        #expect(gadgets.runOnJit == false)
        gadgets.jit.debuggerAttached = false
        #expect(gadgets.runOnJit == false)

        let jit = model()
        jit.runStarted(on: .jit)
        jit.jit.region = .unprepared
        jit.jit.memoryFitsGuest = false
        jit.jit.debuggerAttached = false
        #expect(!jit.jit.nextStartUsesJit, "Home says the next start is not on the JIT")
        #expect(jit.runOnJit == true)
    }

    /// A change the observation reports: a test cannot capture a variable in
    /// the `@Sendable` closure the tracking takes.
    private nonisolated final class Fired: @unchecked Sendable {
        nonisolated(unsafe) var yes = false
    }

    /// The views that say the engine read what the start stored, and nothing
    /// of Home's status: that is written while the guest runs (a debugger
    /// attaching, the app coming back to the front) and a view that read
    /// `jitAvailable` through it would redraw for each write. The run's end
    /// does reach them.
    @Test func theViewsDoNotWatchHomesStatusWhileTheGuestRuns() {
        let model = model()
        model.runStarted(on: .jit)

        let control = Fired()
        withObservationTracking { _ = model.jitAvailable } onChange: { control.yes = true }
        model.jit.debuggerAttached = true
        #expect(control.yes, "a reader of the status is told of a write to it")

        let views = Fired()
        withObservationTracking { _ = model.runOnJit } onChange: { views.yes = true }
        model.jit.debuggerAttached = false
        model.jit.region = .prepared
        model.jit.memoryFitsGuest = true
        model.jit.debuggerAttached = true
        #expect(!views.yes, "the views redrew for Home's status")
        #expect(model.runOnJit == true)

        model.runEnded(RunEnd(result: 0), uptimeSeconds: nil)
        #expect(views.yes, "the run's end reaches the views")
    }

    // MARK: A start on the real runtime

    /// A run's stand-in that holds the run until the test lets it end.
    private final class RunGate: @unchecked Sendable {
        private let began = DispatchSemaphore(value: 0)
        private let release = DispatchSemaphore(value: 0)
        nonisolated func run() -> Int32 {
            began.signal()
            release.wait()
            return 0
        }
        nonisolated func end() { release.signal() }
        nonisolated func waitForBegin() -> Bool { began.wait(timeout: .now() + 20) == .success }
    }

    private func until(_ seconds: Double = 20, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while !condition() && ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(10)) }
        return condition()
    }

    /// The real runtime's start decides the engine once and states it: the
    /// model holds exactly that for as long as the run lasts, and nothing after.
    @Test func theRealStartKeepsTheEngineItStatedToTheRuntimeUntilTheRunEnds() async throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let systemDirectory = try #require(Bundle.main.resourceURL).appendingPathComponent(SystemFolder.name)
        let release = try SystemFolder.release(in: systemDirectory)
        let storage = TwoDiskStorage(
            locations: GuestLocations(directory: directory), release: release.identity, releaseDirectory: systemDirectory)
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        model.launchApplied = true
        model.jitAvailable = true
        let runtime = LiveRuntime(
            model: model, storage: storage, marker: PauseMarker(url: directory.appendingPathComponent("pause.json")),
            sessionRecord: directory.appendingPathComponent("session.txt"))
        model.driver = runtime
        model.snapshotDriver = runtime
        let gate = RunGate()
        runtime.guestRunOverride = { gate.run() }

        model.start(.normal)
        #expect(model.runOnJit == nil, "the start has not launched the runtime")
        runtime.viewDidLayout(
            GuestMetalView(frame: .zero, device: nil),
            GuestDisplayGeometry(pixelSize: CGSize(width: 100, height: 100), dotsPerInch: 160))
        let began = await Task.detached { gate.waitForBegin() }.value
        try #require(began, "the run never began")
        let stated = try #require(runtime.statedEngine)
        #expect(model.runEngine == stated)
        #expect(model.runOnJit == (stated == .jit))
        // No debugger is attached on a Simulator: the start is on the gadgets.
        #expect(model.runOnJit == false)

        gate.end()
        #expect(await until { !model.snapshotActivity.runtimeActive }, "the run never ended")
        #expect(model.runEngine == nil)
        #expect(model.runOnJit == nil)
    }

    // MARK: What the views draw and say

    /// A readout with every figure at its longest: three digits and a unit.
    private func widest() -> Readout {
        var readout = Readout(previewReadings: 10, memoryMiB: 8192)
        readout.cpu = 100
        readout.history = [100, 96, 100, 88, 100, 100, 92, 100, 100, 100]
        readout.memoryUsedBytes = 1000 * Limits.bytesPerMiB
        readout.vramUsedBytes = 1000 * Limits.bytesPerMiB
        readout.vramBudgetBytes = 1023 * Limits.bytesPerMiB
        readout.fps = 120
        return readout
    }

    private func size(of view: some View, width: CGFloat = 1000) -> CGSize {
        UIHostingController(rootView: view.dynamicTypeSize(.large)).sizeThatFits(in: CGSize(width: width, height: 400))
    }

    /// The capsule and the cover strip with every figure at its longest are as
    /// wide and as tall with the mark, in either state, as without it: the
    /// bolt sits in the CPU title's row, which the figures' column and the
    /// title's own height already hold.
    @Test func theCapsuleKeepsItsWidthAndHeightWithTheMarkInEveryForm() {
        for recovery in [false, true] {
            let readout = widest()
            let plain = size(of: StatsPill(readout: readout, memoryMiB: 8192, recovery: recovery))
            #expect(plain.height == StatsPlacement.height, "recovery \(recovery)")
            for jit in [true, false] {
                let marked = size(of: StatsPill(readout: readout, memoryMiB: 8192, recovery: recovery, jit: jit))
                #expect(marked == plain, "capsule, recovery \(recovery), jit \(jit): \(marked) against \(plain)")
            }
        }
    }

    @Test func theCoverStripKeepsItsWidthAndHeightWithTheMarkInEveryForm() {
        for recovery in [false, true] {
            let plain = model()
            plain.session.readout = widest()
            let base = size(of: RailStats(memoryMiB: 8192, recovery: recovery).environment(plain), width: 70)
            #expect(base.width == 70)
            for engine in [StartEngine.jit, .gadgets] {
                let marked = model()
                marked.session.readout = widest()
                marked.runStarted(on: engine)
                let found = size(of: RailStats(memoryMiB: 8192, recovery: recovery).environment(marked), width: 70)
                #expect(found == base, "cover strip, recovery \(recovery), \(engine): \(found) against \(base)")
            }
        }
    }

    /// What VoiceOver reads on the capsule, the cover strip and Settings' CPU
    /// row, as the accessibility tree has it.
    private static func labels(in root: UIView) -> [String] {
        var found: [String] = []
        for node in ScreenTree.distinctNodes(in: root) {
            if let label = node.accessibilityLabel, !label.isEmpty {
                found.append([label, node.accessibilityValue].compactMap { $0 }.joined(separator: ", "))
            }
        }
        return found
    }

    /// What `view` says once drawn in the window: every label, after the tree
    /// has settled.
    private func spoken(by view: some View, width: CGFloat = 390, height: CGFloat = 2600) async throws -> [String] {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let hosting = UIHostingController(rootView: view.dynamicTypeSize(.large))
        container.addChild(hosting)
        hosting.view.frame = CGRect(x: 0, y: 0, width: width, height: height)
        container.view.addSubview(hosting.view)
        hosting.didMove(toParent: container)
        defer {
            hosting.willMove(toParent: nil)
            hosting.view.removeFromSuperview()
            hosting.removeFromParent()
        }
        var found: [String] = []
        var steady = 0
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline, steady < 4 {
            try await Task.sleep(for: .milliseconds(250))
            hosting.view.setNeedsLayout()
            hosting.view.layoutIfNeeded()
            let labels = Self.labels(in: hosting.view)
            steady = !labels.isEmpty && labels == found ? steady + 1 : 0
            found = labels
        }
        return found
    }

    /// The label the capsule has with no engine to say, with the state said
    /// right after the CPU figure: "CPU 100%, JIT on, memory ...".
    private func label(_ plain: String, saying words: String) -> String {
        plain.replacingOccurrences(of: "CPU 100%, ", with: "CPU 100%, \(words), ")
    }

    @Test func theCapsuleSaysItsEngineInWordsAfterTheCpuFigure() async throws {
        for recovery in [false, true] {
            let figures = widest().spoken(memoryMiB: 8192, recovery: recovery)
            #expect(figures.hasPrefix("CPU 100%, "), "\(figures)")
            for (jit, words) in [(true, "JIT on"), (false, "JIT off")] {
                let said = try await spoken(
                    by: StatsPill(readout: widest(), memoryMiB: 8192, recovery: recovery, jit: jit), width: 400, height: 100)
                #expect(said.contains(label(figures, saying: words)), "recovery \(recovery), jit \(jit): \(said)")
                #expect(label(figures, saying: words).hasPrefix("CPU 100%, \(words), memory"))
            }
            let none = try await spoken(
                by: StatsPill(readout: widest(), memoryMiB: 8192, recovery: recovery), width: 400, height: 100)
            #expect(none.contains(figures) && none.allSatisfy { !$0.contains("JIT") }, "no engine known: \(none)")
        }
    }

    @Test func theCoverStripSaysItsEngineInWordsAfterTheCpuFigure() async throws {
        for recovery in [false, true] {
            let figures = widest().spoken(memoryMiB: 8192, recovery: recovery)
            for engine in [StartEngine.jit, .gadgets] {
                let model = model()
                model.session.readout = widest()
                model.runStarted(on: engine)
                let said = try await spoken(
                    by: RailStats(memoryMiB: 8192, recovery: recovery).environment(model), width: 70, height: 300)
                let words = engine == .jit ? "JIT on" : "JIT off"
                #expect(said.contains(label(figures, saying: words)), "recovery \(recovery), \(engine): \(said)")
            }
        }
    }

    /// Settings' CPU row says the engine in words, between its title and its
    /// figure, as VoiceOver reads the row left to right; without an engine to
    /// say, or where the build has no JIT, Settings reads as it always did.
    @Test func settingsCpuRowSaysItsEngineInWordsWhereThereIsOneToSay() async throws {
        func settings(_ model: AppModel) async throws -> [String] {
            model.session.readout = widest()
            return try await spoken(by: SessionSettingsSheet(large: true).environment(model))
        }
        /// The row's words: its title and what follows to the figure.
        func row(_ labels: [String]) throws -> [String] {
            let start = try #require(labels.firstIndex(of: "CPU"), "no CPU row: \(labels)")
            let end = try #require(labels[start...].firstIndex { $0.hasSuffix("%") }, "no CPU figure: \(labels)")
            return Array(labels[start...end])
        }
        let on = model()
        on.runStarted(on: .jit)
        #expect(try row(try await settings(on)) == ["CPU", "JIT on", "100%"])
        let off = model()
        off.runStarted(on: .gadgets)
        #expect(try row(try await settings(off)) == ["CPU", "JIT off", "100%"])
        let unknown = try await settings(model())
        #expect(try row(unknown) == ["CPU", "100%"], "no engine known: \(unknown)")
        #expect(unknown.allSatisfy { !$0.contains("JIT") })
        let unavailable = model(jitAvailable: false)
        unavailable.runStarted(on: .jit)
        #expect(try await settings(unavailable) == unknown, "a build with no JIT reads as before")
    }

    /// The Settings tag is Caption 2, which is 11 pt at the default size: it is
    /// as large there as it was when it was fixed at 11 pt, and it grows with
    /// the text size as the row's own title and figure do.
    @Test func theSettingsTagIsAsLargeAsBeforeAtTheDefaultSizeAndGrowsWithTheTextSize() {
        func fitted(_ view: some View, _ size: DynamicTypeSize) -> CGSize {
            UIHostingController(rootView: view.dynamicTypeSize(size)).sizeThatFits(in: CGSize(width: 600, height: 600))
        }
        let before = fitted(
            Text(verbatim: "JIT").font(.system(size: 11, weight: .bold, design: .rounded))
                .padding(.horizontal, 5).padding(.vertical, 1.5).fixedSize(),
            .large)
        for jit in [true, false] {
            #expect(fitted(JitTag(jit: jit), .large) == before, "jit \(jit)")
            let sizes = [DynamicTypeSize.large, .xxxLarge, .accessibility3].map { fitted(JitTag(jit: jit), $0) }
            #expect(sizes[1].width > sizes[0].width && sizes[1].height > sizes[0].height, "jit \(jit): \(sizes)")
            #expect(sizes[2].width > sizes[1].width && sizes[2].height > sizes[1].height, "jit \(jit): \(sizes)")
        }
    }

    /// Where there is no JIT, neither the capsule nor the cover strip says
    /// anything of it: what a person hears is what they heard before.
    @Test func whereTheBuildHasNoJitTheCapsuleAndTheStripSayNothingOfIt() async throws {
        let figures = widest().spoken(memoryMiB: 8192, recovery: false)
        let model = model(jitAvailable: false)
        model.session.readout = widest()
        model.runStarted(on: .gadgets)
        let strip = try await spoken(by: RailStats(memoryMiB: 8192).environment(model), width: 70, height: 300)
        #expect(strip.contains(figures) && strip.allSatisfy { !$0.contains("JIT") }, "\(strip)")
        let pill = try await spoken(
            by: StatsPill(readout: widest(), memoryMiB: 8192, jit: model.runOnJit), width: 400, height: 100)
        #expect(pill.contains(figures) && pill.allSatisfy { !$0.contains("JIT") }, "\(pill)")
    }
}

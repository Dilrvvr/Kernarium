// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import GuestHostCore
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Home's Performance section as the application draws it and VoiceOver reads
/// it: JIT's status with its note, where a build can have it, and the section
/// when at least one row is there, whatever the screen shows ("120 Hz" is in
/// the Display sheet, `DisplaySheetTests`). AOT has no row, whether the build
/// carries the translated libraries or not. SwiftUI publishes its
/// accessibility elements only while application accessibility is on (the
/// Simulator preference `ApplicationAccessibilityEnabled`, as `Kernarium/
/// scripts/run-ios-simulator-tests.sh` sets it).
@MainActor
@Suite(.serialized)
struct HomePerformanceTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )
    private let footnote = "Smoother motion, more battery use."
    /// What VoiceOver reads for the JIT status while nothing is attached: the
    /// state, then the one step.
    private var jitOffLabel: String { JitStatus.State.off.look.spoken }

    /// A model with the rows' conditions stated: a screen that shows 120
    /// frames a second or 60, which changes nothing in the section, a build
    /// that has the JIT row or not, and one that carries the translated
    /// libraries (AOT) or not, which changes nothing either.
    private func model(highRefresh: Bool, jit: Bool, guest: Bool = true, aot: Bool = false) -> AppModel {
        let model = AppModel(
            guest: guest ? Guest.fresh(on: host) : nil, host: host,
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1
        )
        model.driver = StubDriver(plan: .normal)
        model.statedNativeScale = 3
        model.statedDisplayPoints = CGSize(width: 402, height: 778)
        model.screenDidChange(nativeScale: 3, maximumFramesPerSecond: highRefresh ? 120 : 60)
        model.displayPointsDidChange(CGSize(width: 402, height: 778))
        model.launchApplied = true
        model.jitAvailable = jit
        model.translatedLibrariesAvailable = aot
        return model
    }

    /// Every accessibility node under `node`.
    private func nodes(in node: NSObject, depth: Int = 0) -> [NSObject] {
        guard depth < 64 else { return [] }
        var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
        if let view = node as? UIView { children += view.subviews }
        return [node] + children.flatMap { nodes(in: $0, depth: depth + 1) }
    }

    /// The labels of `section` once it has laid out: they are read after the
    /// label `expected` is there, or after the layout has had its time when
    /// nothing is expected (a section that is not drawn).
    private func labels<Content: View>(
        of section: Content, model: AppModel, expecting expected: String?, in lease: HostWindow.Lease
    ) async throws -> [String] {
        let controller = UIHostingController(rootView: section.environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        var found: [String] = []
        let deadline = ContinuousClock.now + .seconds(expected == nil ? 1 : 10)
        repeat {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            found = nodes(in: controller.view).compactMap(\.accessibilityLabel)
            if let expected, found.contains(expected) { break }
            try await Task.sleep(for: .milliseconds(50))
        } while ContinuousClock.now < deadline
        if expected != nil {
            try #require(!found.isEmpty, "no label is exposed; is ApplicationAccessibilityEnabled on?")
        }
        return found
    }

    /// What the Display sheet's row of 120 Hz reads as, which no row of this
    /// section does.
    private var refreshLabel: String { "\(footnote), 120 Hz" }

    /// The sentence under JIT's status, as the owner worded it.
    private let jitNote = "JIT is experimental: faster at heavy work, but apps may start more slowly."
    /// Whether a label belongs to a group the translated libraries once had.
    private func isAot(_ label: String) -> Bool {
        label.hasPrefix("AOT") || label.contains("Translated system libraries")
    }

    /// The section hosted on the window and laid out once every label in
    /// `expected` is there, for a test that reads frames as well as labels.
    private func hosted(
        _ model: AppModel, expecting expected: [String], in lease: HostWindow.Lease
    ) async throws -> UIHostingController<some View> {
        let controller = UIHostingController(rootView: HomePerformanceSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        let deadline = ContinuousClock.now + .seconds(10)
        repeat {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            let found = Set(nodes(in: controller.view).compactMap(\.accessibilityLabel))
            if expected.allSatisfy(found.contains) { break }
            try await Task.sleep(for: .milliseconds(50))
        } while ContinuousClock.now < deadline
        return controller
    }

    /// The first node labelled `label` under `view`, as it lays out now.
    private func nodeLabelled(_ label: String, in view: UIView) -> NSObject? {
        view.setNeedsLayout()
        view.layoutIfNeeded()
        return nodes(in: view).first { $0.accessibilityLabel == label }
    }

    /// One section under one heading, JIT's status and then its note beneath
    /// it, on a screen that shows 120 Hz as on one that does not; a build that
    /// carries the translated libraries has no row of theirs.
    @Test func theSectionIsOneHeadingWithJitsStatusAndItsNoteLast() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = model(highRefresh: true, jit: true, aot: true)
        let controller = try await hosted(model, expecting: [jitNote], in: lease)
        let all = nodes(in: controller.view).compactMap(\.accessibilityLabel)
        let header = try #require(all.firstIndex(of: "Performance"), "\(all)")
        let jit = try #require(all.firstIndex(of: jitOffLabel), "\(all)")
        let note = try #require(all.firstIndex(of: jitNote), "\(all)")
        #expect(header < jit && jit < note, "the order is not Performance, JIT, its note: \(all)")
        #expect(all.filter { $0 == "Performance" }.count == 1, "one section: \(all)")
        #expect(all.filter { $0 == jitNote }.count == 1, "one note: \(all)")
        #expect(!all.contains(where: isAot), "a row of the translated libraries: \(all)")
        #expect(!all.contains { $0.contains("120 Hz") }, "the 120 Hz row is back: \(all)")
        // On the screen as well: each row ends above the next one begins.
        let frames = try [jitOffLabel, jitNote].map { label in
            try #require(nodeLabelled(label, in: controller.view), "no \(label)").accessibilityFrame
        }
        for (above, below) in zip(frames, frames.dropFirst()) {
            #expect(above.maxY <= below.minY, "\(frames)")
        }
    }

    /// The section is the same whether the build carries the translated
    /// libraries or not, on a screen that shows 120 Hz and on one that shows 60.
    @Test func theSectionIsTheSameWhetherOrNotTheBuildCarriesTheTranslatedLibraries() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        for highRefresh in [true, false] {
            let without = try await labels(
                of: HomePerformanceSection(), model: model(highRefresh: highRefresh, jit: true), expecting: jitNote,
                in: lease)
            let carrying = try await labels(
                of: HomePerformanceSection(), model: model(highRefresh: highRefresh, jit: true, aot: true),
                expecting: jitNote, in: lease)
            #expect(without == carrying, "120 Hz \(highRefresh): \(without) against \(carrying)")
            #expect(!carrying.contains(where: isAot), "\(carrying)")
            #expect(!carrying.contains(refreshLabel), "\(carrying)")
        }
    }

    /// The note is the sentence the owner chose, in English, in the table the
    /// JIT texts are in.
    @Test func theNoteIsTheChosenSentence() {
        #expect(JitStatusLook.experimentalNote == jitNote)
    }

    /// Where the status is in each of its states, with and without the control
    /// that calls StikDebug: the note is drawn once, as a line of its own
    /// beneath the status and the control, and is no part of what VoiceOver
    /// reads for the status.
    @Test func theNoteIsBeneathTheJitGroupInEveryStateOfTheStatus() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        // The state, a device that has StikDebug or not, and whether Home offers
        // "Turn on JIT" there.
        let cases: [(state: JitStatus.State, stikDebug: Bool, control: Bool)] = [
            (.off, false, false), (.off, true, true), (.preparing, false, false), (.active, false, false),
            (.needsReopen, false, false), (.failed, false, false), (.waiting, true, false), (.timedOut, true, true),
        ]
        for (state, stikDebug, control) in cases {
            let name = "\(state), StikDebug \(stikDebug)"
            let model = model(highRefresh: false, jit: true)
            if stikDebug { model.stikDebug = stikDebugInstalled }
            let driver = try #require(model.driver as? StubDriver)
            switch state {
            case .off: break
            case .preparing: model.jit.region = .preparing(JitShape(memoryMiB: 2048, processorCount: 4))
            case .active, .needsReopen:
                driver.debuggerAttached = true
                model.prepareJitIfAttached()
                await model.waitForJit()
                if state == .needsReopen { model.guest?.memoryMiB -= 512 }
            case .failed: model.jit.region = .failed
            case .waiting: model.jit.call = .waiting(until: .greatestFiniteMagnitude)
            case .timedOut: model.jit.call = .timedOut
            }
            #expect(model.jitStatus.state == state, "\(name): the model is in \(model.jitStatus.state)")
            let statusLabel = state.look.spoken
            let controller = try await hosted(
                model, expecting: [statusLabel, jitNote] + (control ? [JitStatusLook.turnOn] : []), in: lease)
            let all = nodes(in: controller.view).compactMap(\.accessibilityLabel)
            #expect(all.filter { $0 == jitNote }.count == 1, "\(name): the note is not drawn once: \(all)")
            #expect(!statusLabel.contains(jitNote), "\(name): the status reads the note as well")
            let status = try #require(nodeLabelled(statusLabel, in: controller.view), "\(name): no status in \(all)")
            let note = try #require(nodeLabelled(jitNote, in: controller.view), "\(name): no note")
            #expect(status.accessibilityFrame.maxY <= note.accessibilityFrame.minY, "\(name): the note is not below the status")
            if control {
                let button = try #require(nodeLabelled(JitStatusLook.turnOn, in: controller.view), "\(name): the control is missing")
                #expect(button.accessibilityFrame.maxY <= note.accessibilityFrame.minY, "\(name): the note is not below the control")
            }
            // A note, not a control: it carries no button or link trait.
            #expect(!note.accessibilityTraits.contains(.button) && !note.accessibilityTraits.contains(.link), "\(name)")
        }
    }

    @Test func theSectionHoldsJitAloneOnAScreenThatShowsSixtyAndOnOneThatShowsMore() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        for highRefresh in [false, true] {
            let model = model(highRefresh: highRefresh, jit: true, aot: true)
            let all = try await labels(of: HomePerformanceSection(), model: model, expecting: jitOffLabel, in: lease)
            #expect(all.contains("Performance") && all.contains(jitOffLabel), "\(all)")
            #expect(!all.contains { $0.contains("120 Hz") }, "120 Hz \(highRefresh): \(all)")
        }
    }

    /// The rows the section draws are what decides whether it is drawn: no
    /// row leaves no section, heading included, on a screen that shows 120 Hz
    /// as on one that does not (the 120 Hz row is the Display sheet's).
    @Test func withNoRowThereIsNoSection() async throws {
        #expect(HomePerformanceSection.rows(jitAvailable: true, offersJit: true) == [.jit])
        #expect(HomePerformanceSection.rows(jitAvailable: false, offersJit: true).isEmpty)
        // A build without the JIT (the AltStore configuration's `NO_JIT`) has no JIT row, whatever the runtime
        // offers, and no 120 Hz row either: on a screen that shows 120 Hz it has no Performance section at all.
        #expect(HomePerformanceSection.rows(jitAvailable: true, offersJit: false).isEmpty)
        #expect(HomePerformanceSection.rows(jitAvailable: false, offersJit: false).isEmpty)
        #if NO_JIT
        #expect(!model(highRefresh: true, jit: true, aot: true).offersJit, "the build has no JIT")
        #else
        #expect(model(highRefresh: true, jit: true, aot: true).offersJit, "the build has the JIT")
        #endif
        let lease = try await HostWindow.take()
        defer { lease.give() }
        // The translated libraries are no row: a build that carries them and has
        // no JIT draws nothing either.
        for highRefresh in [false, true] {
            let all = try await labels(
                of: HomePerformanceSection(), model: model(highRefresh: highRefresh, jit: false, aot: true),
                expecting: nil, in: lease)
            #expect(!all.contains("Performance"), "an empty section, 120 Hz \(highRefresh): \(all)")
            #expect(all.isEmpty, "120 Hz \(highRefresh): \(all)")
        }
    }

    @Test func withNoGuestThereIsNoSection() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let all = try await labels(
            of: HomePerformanceSection(), model: model(highRefresh: true, jit: true, guest: false), expecting: nil, in: lease)
        #expect(all.isEmpty, "\(all)")
    }

    @Test func theHundredAndTwentyHertzRowIsNotInVirtualMachineAnyMore() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = model(highRefresh: true, jit: true)
        let all = try await labels(of: SystemSection(), model: model, expecting: "Edit system", in: lease)
        #expect(all.contains { $0.hasPrefix("Display") }, "\(all)")
        #expect(!all.contains { $0.contains("120 Hz") }, "Virtual machine still has the row: \(all)")
    }

    @Test func jitHasNoSwitchAndTheSectionHasNoSwitchOfAnyOtherRow() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = model(highRefresh: true, jit: true)
        let controller = UIHostingController(rootView: HomePerformanceSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        func node(_ label: String) async throws -> NSObject {
            var found: NSObject?
            let deadline = ContinuousClock.now + .seconds(10)
            repeat {
                controller.view.setNeedsLayout()
                controller.view.layoutIfNeeded()
                found = nodes(in: controller.view).first { $0.accessibilityLabel == label }
                if found == nil { try await Task.sleep(for: .milliseconds(50)) }
            } while found == nil && ContinuousClock.now < deadline
            return try #require(found, "no \(label): \(nodes(in: controller.view).compactMap(\.accessibilityLabel))")
        }
        // JIT's status is no control: no value, and no switch at all, with 120 Hz on as well.
        model.setHighRefresh(true)
        let jit = try await node(jitOffLabel)
        #expect(jit.accessibilityValue == nil)
        #expect(!nodes(in: controller.view).contains { $0 is UISwitch }, "a switch in the section")
    }

    /// A row with a step opens the project's wiki page, and VoiceOver reads it
    /// as one link with a hint; a row without one is plain text.
    @Test func aStatusWithAStepIsOneLinkAndOneWithoutIsPlainText() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = model(highRefresh: false, jit: true)
        let controller = UIHostingController(rootView: HomePerformanceSection().environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        func node(_ label: String) async throws -> NSObject {
            var found: NSObject?
            let deadline = ContinuousClock.now + .seconds(10)
            repeat {
                controller.view.setNeedsLayout()
                controller.view.layoutIfNeeded()
                found = nodes(in: controller.view).first { $0.accessibilityLabel == label }
                if found == nil { try await Task.sleep(for: .milliseconds(50)) }
            } while found == nil && ContinuousClock.now < deadline
            return try #require(found, "no \(label): \(nodes(in: controller.view).compactMap(\.accessibilityLabel))")
        }
        let off = try await node(jitOffLabel)
        #expect(off.accessibilityTraits.contains(.link))
        #expect(!off.accessibilityTraits.contains(.button))
        #expect(off.accessibilityHint == "Opens the JIT notes on GitHub.")
        // A debugger prepares the memory for the guest.
        let driver = try #require(model.driver as? StubDriver)
        driver.debuggerAttached = true
        model.prepareJitIfAttached()
        await model.waitForJit()
        let on = try await node(JitStatus.State.active.look.spoken)
        #expect(!on.accessibilityTraits.contains(.link))
        #expect((on.accessibilityHint ?? "").isEmpty)
    }

    /// StikDebug as the system would answer for it: installed, and nothing is
    /// opened.
    private var stikDebugInstalled: StikDebugLink {
        StikDebugLink(canOpen: { true }, open: { _ in true }, bundleIdentifier: { "com.example.app" }, processIdentifier: { 1 })
    }

    /// The row where StikDebug can be opened: "Turn on JIT" under the status,
    /// as one button, beside the status as it was; the waiting words with no
    /// control while a call waits; and the timeout's sentence with the control
    /// again. Where StikDebug cannot be opened the row is as it was.
    @Test func whereStikDebugCanBeOpenedTheRowOffersTurnOnJitAndShowsTheWaitAndTheTimeout() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let control = JitStatusLook.turnOn
        let section = HomePerformanceSection()

        // No StikDebug: the row alone.
        let plain = self.model(highRefresh: false, jit: true)
        let without = try await labels(of: section, model: plain, expecting: jitOffLabel, in: lease)
        #expect(!without.contains(control), "a control without StikDebug: \(without)")

        // StikDebug: the status, and the control as a button.
        let model = self.model(highRefresh: false, jit: true)
        model.stikDebug = stikDebugInstalled
        let controller = UIHostingController(rootView: section.environment(model).frame(width: 390))
        lease.window.rootViewController = controller
        func node(_ label: String) async throws -> NSObject {
            var found: NSObject?
            let deadline = ContinuousClock.now + .seconds(10)
            repeat {
                controller.view.setNeedsLayout()
                controller.view.layoutIfNeeded()
                found = nodes(in: controller.view).first { $0.accessibilityLabel == label }
                if found == nil { try await Task.sleep(for: .milliseconds(50)) }
            } while found == nil && ContinuousClock.now < deadline
            return try #require(found, "no \(label): \(nodes(in: controller.view).compactMap(\.accessibilityLabel))")
        }
        func labelsNow() -> [String] {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            return nodes(in: controller.view).compactMap(\.accessibilityLabel)
        }
        let button = try await node(control)
        #expect(button.accessibilityTraits.contains(.button))
        #expect(labelsNow().contains(jitOffLabel), "the status is gone: \(labelsNow())")

        // Waiting: the words, no control, and nothing to follow to the wiki.
        let waitingLabel = JitStatus.State.waiting.look.spoken
        model.jit.call = .waiting(until: .greatestFiniteMagnitude)
        let waiting = try await node(waitingLabel)
        #expect(!waiting.accessibilityTraits.contains(.link))
        let whileWaiting = labelsNow()
        #expect(!whileWaiting.contains(control), "a control while waiting: \(whileWaiting)")
        #expect(!whileWaiting.contains(jitOffLabel), "the off row while waiting: \(whileWaiting)")

        // Timed out: the sentence under JIT is off, and the control again.
        let timeoutLabel = JitStatus.State.timedOut.look.spoken
        #expect(timeoutLabel == "JIT is off, StikDebug did not respond. Try again.")
        model.jit.call = .timedOut
        let timedOut = try await node(timeoutLabel)
        #expect(timedOut.accessibilityTraits.contains(.link), "the timeout row lost the way to the JIT page")
        _ = try await node(control)
        #expect(!labelsNow().contains(waitingLabel))
    }

    /// The control is offered on Home only: a guest that runs or boots has
    /// none, whatever the status says.
    @Test func theControlIsNotInTheRowWhileAGuestRuns() async throws {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = model(highRefresh: false, jit: true)
        model.stikDebug = stikDebugInstalled
        model.phase = .running(.normal)
        let all = try await labels(of: HomePerformanceSection(), model: model, expecting: jitOffLabel, in: lease)
        #expect(!all.contains(JitStatusLook.turnOn), "\(all)")
    }
}

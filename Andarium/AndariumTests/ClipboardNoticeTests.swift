// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// Holds the clipboard notice's waits until a test ends them one by one.
@MainActor
final class ClipboardNoticePace {
    private(set) var waits: [Duration] = []
    private var held: [CheckedContinuation<Void, Never>?] = []
    private(set) var told: [String] = []

    func attach(to model: AppModel) {
        model.clipboardNoticeSleep = { [self] duration in await sleep(duration) }
        model.announcer = { [self] text, _, _ in told.append(text) }
    }

    private func sleep(_ duration: Duration) async {
        waits.append(duration)
        await withCheckedContinuation { held.append($0) }
    }

    /// The `index`th wait ends.
    func release(_ index: Int) {
        guard held.indices.contains(index), let continuation = held[index] else { return }
        held[index] = nil
        continuation.resume()
    }

    static func until(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(5)
        while !condition() {
            if ContinuousClock.now > deadline { return false }
            try? await Task.sleep(for: .milliseconds(1))
        }
        return true
    }
}

/// What the person is told about a paste: a refused or failed one (K8) and a tap of the Paste control that went
/// through (C3) each show one notice over the session, in the words of `ClipboardWords`, which goes by itself, is
/// replaced by the next outcome and goes with the run.
@MainActor
struct ClipboardNoticeTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    private func setup() -> (model: AppModel, pace: ClipboardNoticePace) {
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let pace = ClipboardNoticePace()
        pace.attach(to: model)
        return (model, pace)
    }

    @Test func aFailedPasteShowsOneNoticeAndVoiceOverIsToldOnce() async {
        let (model, pace) = setup()
        #expect(model.clipboardNotice == nil)
        model.clipboardPasteFailed()
        #expect(model.clipboardNotice == .failed)
        #expect(pace.told == [ClipboardWords.pasteFailed])
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        #expect(pace.waits == [ClipboardNotice.lingerFor])
    }

    @Test func aTapThatWentThroughShowsItsOwnNotice() async {
        let (model, pace) = setup()
        model.clipboardPasteSent()
        #expect(model.clipboardNotice == .sent)
        #expect(pace.told == [ClipboardWords.pasteSent])
        #expect(ClipboardWords.pasteSent != ClipboardWords.pasteFailed)
    }

    @Test func theNoticeGoesByItselfWhenItsTimeEnds() async {
        let (model, pace) = setup()
        model.clipboardPasteFailed()
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        pace.release(0)
        #expect(await ClipboardNoticePace.until { model.clipboardNotice == nil })
    }

    @Test func aLaterOutcomeReplacesTheNoticeAndTheEarlierTimeDoesNotTakeTheLaterOneAway() async {
        let (model, pace) = setup()
        model.clipboardPasteFailed()
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        model.clipboardPasteSent()
        #expect(model.clipboardNotice == .sent, "one notice at a time: the later outcome is the one shown")
        #expect(pace.told == [ClipboardWords.pasteFailed, ClipboardWords.pasteSent], "each outcome is told once")
        #expect(await ClipboardNoticePace.until { pace.waits.count == 2 })
        pace.release(0)
        try? await Task.sleep(for: .milliseconds(30))
        #expect(model.clipboardNotice == .sent, "the first notice's time ended: the second has its own whole time")
        pace.release(1)
        #expect(await ClipboardNoticePace.until { model.clipboardNotice == nil })
    }

    @Test func twoOutcomesOfOneKindEachAreToldAndEachGetTheirWholeTime() async {
        let (model, pace) = setup()
        model.clipboardPasteFailed()
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        model.clipboardPasteFailed()
        #expect(pace.told == [ClipboardWords.pasteFailed, ClipboardWords.pasteFailed])
        #expect(await ClipboardNoticePace.until { pace.waits.count == 2 })
        pace.release(0)
        try? await Task.sleep(for: .milliseconds(30))
        #expect(model.clipboardNotice == .failed)
    }

    @Test func theEndOfTheRunTakesTheNoticeAway() async {
        let (model, pace) = setup()
        model.clipboardPasteFailed()
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        model.endClipboardNotice()
        #expect(model.clipboardNotice == nil)
        model.clipboardPasteSent()
        model.runEnded(RunEnd(result: 0), uptimeSeconds: nil)
        #expect(model.clipboardNotice == nil, "the model's run end clears it too")
    }

    /// The Settings sheet can cover the notice for the whole of its four seconds, so a confirmation that comes while
    /// Settings is open is shown, told and timed when it closes. A refusal is not held: nothing it says is asked of
    /// the sheet.
    @Test func aConfirmationThatComesWhileSettingsIsOpenShowsWhenItCloses() async {
        let (model, pace) = setup()
        let reader = model.settingsOpened()
        model.clipboardPasteSent()
        try? await Task.sleep(for: .milliseconds(30))
        #expect(model.clipboardNotice == nil, "the notice rose under the sheet")
        #expect(pace.told.isEmpty, "VoiceOver was told while the sheet was up")
        #expect(pace.waits.isEmpty, "the notice's time began under the sheet")
        model.settingsClosed(reader)
        #expect(model.clipboardNotice == .sent)
        #expect(pace.told == [ClipboardWords.pasteSent])
        #expect(await ClipboardNoticePace.until { pace.waits == [ClipboardNotice.lingerFor] })
        // Shown once: a later close shows nothing again.
        model.settingsClosed(model.settingsOpened())
        #expect(pace.told == [ClipboardWords.pasteSent])
    }

    @Test func aHeldConfirmationIsDiscardedWithTheRunAndARefusalIsNotHeld() async {
        let (model, pace) = setup()
        var reader = model.settingsOpened()
        model.clipboardPasteSent()
        model.endClipboardNotice()
        model.settingsClosed(reader)
        try? await Task.sleep(for: .milliseconds(30))
        #expect(model.clipboardNotice == nil, "a notice of an ended run showed")
        #expect(pace.told.isEmpty)
        reader = model.settingsOpened()
        model.clipboardPasteFailed()
        #expect(model.clipboardNotice == .failed, "a refusal is shown as it comes")
        model.settingsClosed(reader)
    }

    @Test func theWordsAreShortPlainSentencesThatSayAndroidNotTheGuest() {
        for words in [ClipboardWords.pasteFailed, ClipboardWords.pasteSent] {
            #expect(words.hasSuffix("."))
            #expect(!words.lowercased().contains("guest"))
            #expect(words.contains("Android"))
            #expect(words.count <= 40)
        }
    }

    // MARK: The screen

    private func find(in node: NSObject, _ match: (NSObject) -> Bool) -> NSObject? {
        ScreenTree.first(in: node, where: match)
    }

    private func waitFor(_ controller: UIViewController, _ match: (NSObject) -> Bool) async -> NSObject? {
        let deadline = ContinuousClock.now + .seconds(5)
        while ContinuousClock.now < deadline {
            controller.view.layoutIfNeeded()
            if let found = find(in: controller.view, match) { return found }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return nil
    }

    /// The notice drawn in a window as the session draws it: its one line, and gone with the model's notice.
    /// Accessibility must be on in the Simulator (`ApplicationAccessibilityEnabled`), or nothing is found.
    @Test func theNoticeOnTheScreenHasItsLineAndLeavesWithTheModelsNotice() async throws {
        let (model, pace) = setup()
        model.phase = .running(.normal)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(
            rootView: SessionNoticesOverlay().environment(model).dynamicTypeSize(.large).frame(width: 390))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        model.clipboardPasteFailed()
        guard
            let shown = await waitFor(
                controller, { $0.accessibilityLabel?.contains(ClipboardWords.pasteFailed) == true })
        else {
            Issue.record("The notice was not found: is application accessibility on in this Simulator?")
            return
        }
        #expect(shown.accessibilityLabel == ClipboardWords.pasteFailed)
        #expect(await ClipboardNoticePace.until { pace.waits.count == 1 })
        pace.release(0)
        #expect(await ClipboardNoticePace.until { model.clipboardNotice == nil })
        var gone = false
        let deadline = ContinuousClock.now + .seconds(5)
        while ContinuousClock.now < deadline, !gone {
            controller.view.layoutIfNeeded()
            gone = find(in: controller.view, { $0.accessibilityLabel == ClipboardWords.pasteFailed }) == nil
            if !gone { try await Task.sleep(for: .milliseconds(50)) }
        }
        #expect(gone, "the line is off the screen")
    }
}

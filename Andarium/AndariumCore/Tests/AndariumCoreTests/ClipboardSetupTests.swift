// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The guided setup of the Clipboard switch: where it starts, each branch of the first paste, and the person's return
/// from Settings.
struct ClipboardSetupTests {
    private static let text = ClipboardSetup.Look(hasStrings: true, ownWrite: false)

    /// A first switch-on: iOS has never asked.
    private func ready() -> ClipboardSetup {
        var setup = ClipboardSetup()
        setup.start(Self.text, active: true, last: .unknown, iOSHasAsked: false)
        return setup
    }

    private func pasted(
        took: Int64, hasText: Bool, background: Bool = false, changed: Bool = false, iOSHasAsked: Bool = false
    ) -> (ClipboardSetup, ClipboardSetup.Outcome?) {
        var setup = ready()
        let may = setup.paste(active: true)
        #expect(may)
        let outcome = setup.pasted(
            .init(took: took, hasText: hasText, background: background, changed: changed), iOSHasAsked: iOSHasAsked)
        return (setup, outcome)
    }

    @Test func onlyAnotherApplicationsTextIsThereToPaste() {
        #expect(ready().step == .readyToPaste)
        for look in [
            ClipboardSetup.Look(hasStrings: false, ownWrite: false), .init(hasStrings: false, ownWrite: true),
            .init(hasStrings: true, ownWrite: true),
        ] {
            var setup = ClipboardSetup()
            setup.start(look, active: true, last: .unknown, iOSHasAsked: false)
            #expect(setup.step == .nothingToPaste, "\(look)")
            let may = setup.paste(active: true)
            #expect(!may)
        }
    }

    @Test func theLastAnswerAndWhetherIosHasAskedTellWhereItStarts() {
        let rows: [(last: ClipboardAccessPreference.State, asked: Bool, step: ClipboardSetup.Step)] = [
            (.unknown, false, .readyToPaste), (.allowed, false, .idle), (.asked, false, .readyToPaste),
            (.denied, false, .readyToPaste),
            (.unknown, true, .idle), (.allowed, true, .idle), (.asked, true, .result(.asked)),
            (.denied, true, .result(.denied)),
        ]
        for row in rows {
            var setup = ClipboardSetup()
            setup.start(Self.text, active: true, last: row.last, iOSHasAsked: row.asked)
            #expect(setup.step == row.step, "\(row)")
        }
        // Settings is offered where there is nothing to paste.
        var nothing = ClipboardSetup()
        nothing.start(.init(hasStrings: false, ownWrite: false), active: true, last: .denied, iOSHasAsked: true)
        #expect(nothing.step == .result(.denied))
    }

    @Test func nothingStartsOrReadsBeforeTheApplicationIsActive() {
        var setup = ClipboardSetup()
        setup.start(Self.text, active: false, last: .unknown, iOSHasAsked: false)
        #expect(setup.step == .idle)
        var may = setup.paste(active: true)
        #expect(!may)
        var waiting = ready()
        may = waiting.paste(active: false)
        #expect(!may)
        #expect(waiting.step == .readyToPaste)
        may = waiting.paste(active: true)
        #expect(may)
        #expect(waiting.step == .pasting)
        may = waiting.paste(active: true)
        #expect(!may)
    }

    @Test func theTimeOfTheReadTellsItsAnswer() {
        let rows: [(took: Int64, hasText: Bool, asked: Bool, outcome: ClipboardSetup.Outcome)] = [
            (30, true, false, .allowed), (500, true, true, .allowed), (501, true, false, .asked),
            (5_000, true, true, .asked), (10, false, true, .denied), (500, false, true, .denied),
            (501, false, false, .asked), (5_000, false, true, .asked),
        ]
        for row in rows {
            let (setup, outcome) = pasted(took: row.took, hasText: row.hasText, iOSHasAsked: row.asked)
            #expect(outcome == row.outcome, "\(row)")
            #expect(setup.step == .result(row.outcome))
        }
    }

    @Test func beforeIosHasAskedAQuickEmptyAnswerIsNothingToPaste() {
        for took: Int64 in [10, 500] {
            let (setup, outcome) = pasted(took: took, hasText: false)
            #expect(outcome == nil)
            #expect(setup.step == .nothingToPaste)
        }
    }

    @Test func aReadThatShowsNothingIsMadeAgain() {
        for (background, changed) in [(true, false), (false, true), (true, true)] {
            let (setup, outcome) = pasted(took: 5_000, hasText: false, background: background, changed: changed)
            #expect(outcome == nil)
            #expect(setup.step == .readyToPaste)
        }
        var late = pasted(took: 5_000, hasText: false, changed: true).0
        let second = late.pasted(.init(took: 10, hasText: true), iOSHasAsked: true)
        #expect(second == nil)
        #expect(late.step == .readyToPaste)
    }

    @Test func settingsAreOfferedWhereTheReadWasNotLetThrough() {
        for took: Int64 in [10, 5_000] {
            var setup = pasted(took: took, hasText: false, iOSHasAsked: true).0
            var opens = setup.openSettings()
            #expect(opens)
            #expect(setup.step == .inSettings)
            setup.becameActive(Self.text)
            #expect(setup.step == .returned)
            // Nothing is claimed of what was done there, and Settings can be opened again.
            opens = setup.openSettings()
            #expect(opens)
        }
        var allowed = pasted(took: 30, hasText: true).0
        var opens = allowed.openSettings()
        #expect(!opens)
        #expect(allowed.step == .result(.allowed))
        var waiting = ready()
        opens = waiting.openSettings()
        #expect(!opens)
        #expect(waiting.step == .readyToPaste)
    }

    @Test func aCopyMadeWhileNothingWasThereIsFoundOnReturn() {
        var setup = ClipboardSetup()
        setup.start(.init(hasStrings: false, ownWrite: false), active: true, last: .unknown, iOSHasAsked: false)
        setup.becameActive(.init(hasStrings: true, ownWrite: true))
        #expect(setup.step == .nothingToPaste)
        setup.becameActive(Self.text)
        #expect(setup.step == .readyToPaste)
        var result = pasted(took: 10, hasText: false, iOSHasAsked: true).0
        result.becameActive(Self.text)
        #expect(result.step == .result(.denied))
    }

    @Test func theOutcomesAreKeptAsTheReadShowedThem() {
        #expect(ClipboardAccessPreference.State(.allowed) == .allowed)
        #expect(ClipboardAccessPreference.State(.asked) == .asked)
        #expect(ClipboardAccessPreference.State(.denied) == .denied)
    }

    @Test func aRunsReadShowsTheAnswerWhereTheSetupWaits() {
        var idle = ClipboardSetup()
        idle.observed(.asked)
        #expect(idle.step == .idle, "a setup with nothing to guide stays so")
        var nothing = ClipboardSetup()
        nothing.start(.init(hasStrings: false, ownWrite: false), active: true, last: .unknown, iOSHasAsked: false)
        nothing.observed(.denied)
        #expect(nothing.step == .result(.denied))
        var waiting = ready()
        waiting.observed(.asked)
        #expect(waiting.step == .result(.asked))
        waiting.observed(.denied)
        #expect(waiting.step == .result(.asked), "the first answer stands")
        var pasting = ready()
        let may = pasting.paste(active: true)
        #expect(may)
        pasting.observed(.denied)
        #expect(pasting.step == .pasting)
        var over = ready()
        over.skip()
        over.observed(.asked)
        #expect(over.step == .skipped)
    }

    @Test func doneAndSkippedAreTheEnd() {
        var setup = ready()
        setup.finish()
        #expect(setup.step == .done)
        setup.skip()
        #expect(setup.step == .done)
        var skipped = ready()
        skipped.skip()
        #expect(skipped.step == .skipped)
        skipped.finish()
        #expect(skipped.step == .skipped)
        var idle = ClipboardSetup()
        idle.finish()
        idle.skip()
        #expect(idle.step == .idle)
    }

    @Test func whatIsKeptAboutTheReadsOutlivesARun() throws {
        let name = "clipboard-setup-\(UUID().uuidString)"
        let defaults = try #require(UserDefaults(suiteName: name))
        defer { defaults.removePersistentDomain(forName: name) }
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(name)
        defer { try? FileManager.default.removeItem(at: directory) }
        let kept = ClipboardAccessPreference(defaults: defaults, directory: directory)
        #expect(kept.state == .unknown && !kept.stopped && !kept.guideOver && kept.ownWrite == nil)
        #expect(!kept.iOSHasAsked)
        for state in [ClipboardAccessPreference.State.allowed, .asked, .denied] {
            kept.keep(state)
            #expect(ClipboardAccessPreference(defaults: defaults, directory: directory).state == state)
        }
        kept.keep(.unknown)
        #expect(defaults.object(forKey: ClipboardAccessPreference.key) == nil)
        kept.keepStopped(true)
        #expect(ClipboardAccessPreference(defaults: defaults, directory: directory).stopped)
        kept.keepStopped(false)
        #expect(defaults.object(forKey: ClipboardAccessPreference.stoppedKey) == nil)
        kept.keepGuideOver(true)
        #expect(ClipboardAccessPreference(defaults: defaults, directory: directory).guideOver)
        kept.keepGuideOver(false)
        #expect(defaults.object(forKey: ClipboardAccessPreference.guideKey) == nil)
        kept.keepOwnWrite(7)
        #expect(ClipboardAccessPreference(defaults: defaults, directory: directory).ownWrite == 7)
        // That iOS has asked is kept in a file left out of backups, and nothing takes it back.
        kept.keepIOSHasAsked()
        kept.keepIOSHasAsked()
        #expect(ClipboardAccessPreference(defaults: defaults, directory: directory).iOSHasAsked)
        let marker = directory.appendingPathComponent(ClipboardAccessPreference.askedFileName)
        #expect(try marker.resourceValues(forKeys: [.isExcludedFromBackupKey]).isExcludedFromBackup == true)
        kept.keep(.unknown)
        kept.keepStopped(false)
        #expect(kept.iOSHasAsked)
    }
}

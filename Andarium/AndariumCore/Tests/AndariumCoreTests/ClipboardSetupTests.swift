// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The guided setup of the Clipboard switch: where it starts, each branch of the first paste, the Copy page where
/// there is nothing to paste, the person's return from Settings, and the screen each step shows.
struct ClipboardSetupTests {
    private static let text = ClipboardSetup.Look(hasStrings: true, ownWrite: false)
    private static let nothing = ClipboardSetup.Look(hasStrings: false, ownWrite: false, empty: true)
    private static let own = ClipboardSetup.Look(hasStrings: true, ownWrite: true)
    private static let picture = ClipboardSetup.Look(hasStrings: false, ownWrite: false)
    private static let ownPicture = ClipboardSetup.Look(hasStrings: false, ownWrite: true)

    private func started(
        _ look: ClipboardSetup.Look, last: ClipboardAccessPreference.State = .unknown, asked: Bool = false
    ) -> ClipboardSetup {
        var setup = ClipboardSetup()
        setup.start(look, active: true, last: last, iOSHasAsked: asked)
        return setup
    }

    /// A first switch-on: iOS has never asked.
    private func ready() -> ClipboardSetup { started(Self.text) }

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

    /// The Copy page up.
    private func paging() -> ClipboardSetup {
        var setup = started(Self.nothing)
        let may = setup.openCopyPage(active: true)
        #expect(may)
        return setup
    }

    @Test func whatTheSwitchFindsTellsWhichScreenComes() {
        #expect(ready().screen == .firstPaste && ready().step == .readyToPaste)
        for look in [Self.nothing, Self.own] {
            let setup = started(look)
            #expect(setup.step == .readyToCopy && setup.screen == .firstPaste, "\(look)")
        }
        // Anything else is never overwritten: the end, which says that iOS asks at the first copy.
        for look in [Self.picture, Self.ownPicture] {
            var setup = started(look)
            #expect(setup.step == .nothingToPaste && setup.screen == .end(.later), "\(look)")
            let pastes = setup.paste(active: true)
            let opens = setup.openCopyPage(active: true)
            #expect(!pastes && !opens)
        }
        // A page is opened only for what may be replaced, and a paste only for another application's text.
        var waiting = ready()
        var opens = waiting.openCopyPage(active: true)
        #expect(!opens)
        var copy = started(Self.nothing)
        let pastes = copy.paste(active: true)
        opens = copy.openCopyPage(active: true)
        #expect(!pastes && opens && copy.step == .copyPage && copy.screen == .firstPaste)
    }

    @Test func theLastAnswerAndWhetherIosHasAskedTellWhereItStarts() {
        let rows: [(last: ClipboardAccessPreference.State, asked: Bool, step: ClipboardSetup.Step)] = [
            (.unknown, false, .readyToPaste), (.allowed, false, .idle), (.asked, false, .readyToPaste),
            (.denied, false, .readyToPaste),
            (.unknown, true, .idle), (.allowed, true, .idle), (.asked, true, .result(.asked)),
            (.denied, true, .result(.denied)),
        ]
        for row in rows {
            #expect(started(Self.text, last: row.last, asked: row.asked).step == row.step, "\(row)")
        }
        // Settings is offered where there is nothing to paste, and where there is something too.
        for look in [Self.nothing, Self.picture, Self.text, Self.own] {
            #expect(started(look, last: .denied, asked: true).screen == .settings(.none, denied: true))
            #expect(started(look, last: .asked, asked: true).screen == .settings(.none, denied: false))
            #expect(started(look, last: .unknown, asked: true).screen == nil)
        }
    }

    @Test func nothingStartsOrReadsBeforeTheApplicationIsActive() {
        var setup = ClipboardSetup()
        setup.start(Self.text, active: false, last: .unknown, iOSHasAsked: false)
        #expect(setup.step == .idle && setup.screen == nil)
        var may = setup.paste(active: true)
        #expect(!may)
        var waiting = ready()
        may = waiting.paste(active: false)
        #expect(!may)
        #expect(waiting.step == .readyToPaste && !waiting.busy)
        may = waiting.paste(active: true)
        #expect(may)
        #expect(waiting.step == .pasting && waiting.busy && waiting.screen == .firstPaste)
        may = waiting.paste(active: true)
        #expect(!may)
        var copy = started(Self.nothing)
        may = copy.openCopyPage(active: false)
        #expect(!may && copy.step == .readyToCopy)
        copy = paging()
        may = copy.copied(active: false)
        #expect(!may && copy.step == .copyPage && copy.busy)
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

    @Test func theScreenAfterTheFirstPasteTellsWhatBecameOfIt() {
        let asked = pasted(took: 5_000, hasText: true).0
        #expect(asked.screen == .settings(.done, denied: false) && !asked.busy)
        let refused = pasted(took: 5_000, hasText: false).0
        #expect(refused.screen == .settings(.notDone, denied: false))
        #expect(pasted(took: 10, hasText: true).0.screen == .end(.allowed))
        #expect(pasted(took: 10, hasText: false).0.screen == .end(.later))
        #expect(pasted(took: 10, hasText: false, iOSHasAsked: true).0.screen == .settings(.notDone, denied: true))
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
            #expect(setup.step == .readyToPaste && setup.screen == .firstPaste)
            var copy = paging()
            let may = copy.copied(active: true)
            #expect(may)
            let second = copy.pasted(
                .init(took: 5_000, hasText: true, background: background, changed: changed), iOSHasAsked: false)
            #expect(second == nil)
            #expect(copy.step == .readyToCopy && copy.screen == .firstPaste, "the page again")
        }
        var late = pasted(took: 5_000, hasText: false, changed: true).0
        let second = late.pasted(.init(took: 10, hasText: true), iOSHasAsked: true)
        #expect(second == nil)
        #expect(late.step == .readyToPaste)
    }

    @Test func theCopyPageClosedGoesBackAndTheOneThatFailsEnds() {
        var copy = paging()
        copy.copyPageClosed()
        #expect(copy.step == .readyToCopy && copy.screen == .firstPaste)
        let may = copy.openCopyPage(active: true)
        #expect(may)
        copy.copyPageFailed()
        #expect(copy.step == .nothingToPaste && copy.screen == .end(.later))
        // Neither means anything elsewhere.
        var waiting = ready()
        waiting.copyPageClosed()
        waiting.copyPageFailed()
        #expect(waiting.step == .readyToPaste)
    }

    @Test func theCopiedWordsReadLeadsToSettingsWhateverTheAnswer() {
        for hasText in [true, false] {
            var copy = paging()
            let may = copy.copied(active: true)
            #expect(may)
            #expect(copy.step == .pasting && copy.screen == .firstPaste)
            let outcome = copy.pasted(.init(took: 5_000, hasText: hasText), iOSHasAsked: false)
            #expect(outcome == .asked)
            #expect(copy.screen == .settings(hasText ? .done : .notDone, denied: false))
        }
        var idle = paging()
        idle.skip()
        let may = idle.copied(active: true)
        #expect(!may)
    }

    @Test func whatAnotherApplicationCopiedBeforeThePageIsNotOverwritten() {
        for (look, step): (ClipboardSetup.Look, ClipboardSetup.Step) in [
            (Self.text, .readyToPaste), (Self.picture, .nothingToPaste), (Self.ownPicture, .nothingToPaste),
            (Self.nothing, .copyPage), (Self.own, .copyPage),
        ] {
            var copy = paging()
            copy.looked(beforeCopyPage: look)
            #expect(copy.step == step, "\(look)")
        }
        var waiting = ready()
        waiting.looked(beforeCopyPage: Self.picture)
        #expect(waiting.step == .readyToPaste)
    }

    @Test func settingsAreOfferedWhereTheReadWasNotLetThrough() {
        for took: Int64 in [10, 5_000] {
            var setup = pasted(took: took, hasText: false, iOSHasAsked: true).0
            let before = setup.screen
            var opens = setup.openSettings()
            #expect(opens)
            #expect(setup.step == .inSettings)
            #expect(setup.screen == before, "the screen stands while the person is in Settings")
            setup.becameActive(Self.text)
            #expect(setup.step == .returned && setup.screen == .end(.returned))
            // Nothing is claimed of what was done there, and Settings can be opened again.
            opens = setup.openSettings()
            #expect(opens)
            #expect(setup.screen == .end(.returned))
            setup.becameActive(Self.text)
            #expect(setup.step == .returned)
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

    /// What was to be pasted is gone: the button is then the Copy page's, or there is an end where something that
    /// is no text took its place.
    @Test func aTextGoneBeforeThePasteLeavesNoDeadButton() {
        for (look, step) in [
            (Self.nothing, ClipboardSetup.Step.readyToCopy), (Self.own, .readyToCopy),
            (Self.picture, .nothingToPaste), (Self.text, .readyToPaste),
        ] {
            var setup = ready()
            setup.becameActive(look)
            #expect(setup.step == step, "\(look)")
        }
    }

    @Test func aCopyMadeWhileNothingWasThereIsFoundOnReturn() {
        var setup = started(Self.picture)
        setup.becameActive(Self.own)
        #expect(setup.step == .nothingToPaste)
        setup.becameActive(Self.nothing)
        #expect(setup.step == .nothingToPaste, "the end does not turn back into the page")
        setup.becameActive(Self.text)
        #expect(setup.step == .readyToPaste && setup.screen == .firstPaste)
        var copy = started(Self.nothing)
        copy.becameActive(Self.own)
        #expect(copy.step == .readyToCopy)
        copy.becameActive(Self.text)
        #expect(copy.step == .readyToPaste)
        copy = started(Self.nothing)
        copy.becameActive(Self.picture)
        #expect(copy.step == .nothingToPaste)
        // The page's own copy is told by the read, not here.
        copy = paging()
        copy.becameActive(Self.text)
        #expect(copy.step == .copyPage)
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
        var nothing = started(Self.picture)
        nothing.observed(.denied)
        #expect(nothing.step == .result(.denied) && nothing.screen == .settings(.none, denied: true))
        var copy = started(Self.nothing)
        copy.observed(.asked)
        #expect(copy.screen == .settings(.none, denied: false))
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

    @Test func theSettingsStepAloneIsShownForTheLineOnHome() {
        var idle = ClipboardSetup()
        idle.showSettings()
        #expect(idle.step == .result(.asked) && idle.screen == .settings(.none, denied: false))
        for var over in [ready(), pasted(took: 5_000, hasText: true).0] {
            over.skip()
            over.showSettings()
            #expect(over.screen == .settings(.none, denied: false), "nothing of the last setup is told")
        }
        var waiting = ready()
        waiting.showSettings()
        #expect(waiting.step == .readyToPaste, "a setup that is up stays")
    }

    @Test func doneAndSkippedAreTheEnd() {
        var setup = ready()
        setup.finish()
        #expect(setup.step == .done && setup.screen == nil)
        setup.skip()
        #expect(setup.step == .done)
        var skipped = ready()
        skipped.skip()
        #expect(skipped.step == .skipped && skipped.screen == nil)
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

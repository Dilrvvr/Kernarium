// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// Every sequence that the reviews of the rebuilt core replayed, as a named
// test. Each runs through the same harness as the bounded search, so every
// invariant and oracle holds after each step, and then states what the
// sequence is about. The words follow the reviews: BG and FG are the edges,
// A and B the selected sessions, "end(yes)" an interruption that may resume.

struct MediaReviewReplayTests {
    private func replay(_ events: [Ev], logging: Bool = false) -> Sim {
        var sim = Sim.started()
        sim.logEffects = logging
        for event in events {
            let applied = sim.apply(event)
            #expect(applied, "\(event) was not applicable")
        }
        #expect(sim.violations.isEmpty, "\(sim.violations)")
        return sim
    }

    /// Applies `events` and leaves the judging to the caller (a known issue
    /// may fail the oracles too).
    private func run(_ events: [Ev], logging: Bool = false) -> Sim {
        var sim = Sim.started()
        sim.logEffects = logging
        for event in events {
            let applied = sim.apply(event)
            #expect(applied, "\(event) was not applicable")
        }
        return sim
    }

    /// What the oracles say when the last event's output also carries
    /// `injected` (`Sim.injected`): an oracle judged against an output it must
    /// refuse. The events before it are the machine's own, and clean.
    private func violations(of events: [Ev], injecting injected: [Sim.M.Effect]) -> [String] {
        var sim = Sim.started()
        for (index, event) in events.enumerated() {
            if index == events.count - 1 { sim.injected = injected }
            let applied = sim.apply(event)
            #expect(applied, "\(event) was not applicable")
            if index < events.count - 1 { #expect(sim.violations.isEmpty, "\(sim.violations) before the injection") }
        }
        return sim.violations
    }

    /// The quiesces the machine asked of the runtime, in the effect log.
    private func quiesces(_ sim: Sim) -> Int { quiesces(sim.effectLog) }

    private func quiesces(_ effects: [Sim.M.Effect]) -> Int {
        effects.filter { if case .quiesce = $0 { true } else { false } }.count
    }

    private func count(_ sim: Sim, _ op: AndroidMediaOp, to package: String? = nil) -> Int {
        sim.dispatched.filter { $0.0 == op && (package == nil || $0.1 == package) }.count
    }

    private func ended(_ sim: Sim, _ package: String = Frames.a) -> Int {
        count(sim, .pause, to: package) + count(sim, .stop, to: package)
    }

    private var pausedBehindTheEdge: (Sim) -> Bool {
        { sim in
            if case .backgroundPaused = sim.machine.run { return true }
            return false
        }
    }

    // MARK: Codex

    @Test func codexI1AGuestThatStartsAfterTerminateDoesNotTakeTheHoldTwice() {
        let sim = replay([.enterBackground, .terminate, .start, .enterBackground])
        #expect(sim.world.gpuHeld == sim.machine.gpuHeld)
    }

    @Test func codexI4AJustCancelledWakeKeepsItsTargetAndPausesNoOtherSession() {
        // The person paused A during the wake; B plays when the resume returns.
        let sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .cmdPause, .bPlay, .resumeReturns])
        #expect(count(sim, .pause, to: Frames.b) == 0 && count(sim, .stop, to: Frames.b) == 0)
        #expect(pausedBehindTheEdge(sim))
    }

    @Test func codexI4TheCommandsOfAWokenGuestGoOutWhenTheGuestCanBeAsked() {
        var sim = Sim.started()
        for event in [Ev.aPlay, .started, .aPause, .enterBackground, .cmdPlay] {
            let applied = sim.apply(event)
            #expect(applied)
        }
        // While it resumes nothing can be asked; once it is back the commands
        // go out, and the public predicate says the guest can be asked.
        #expect(!sim.machine.guestCanBeAsked)
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        #expect(count(sim, .play, to: Frames.a) == 1)
        #expect(sim.machine.guestCanBeAsked)
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }

    @Test func codexI5AndI6APauseCancelsTheRecoveryThatAnEdgeWouldReconstruct() {
        let sim = replay([.enterBackground, .enterForeground, .aBuffer, .intBegan, .cmdPause, .enterBackground,
                          .enterForeground, .intEndedYes, .resumeReturns])
        #expect(count(sim, .play) == 0)
    }

    @Test func codexI7ARouteLostDuringAResumeIsPausedWhateverTheEdgesInBetween() {
        let sim = replay([.enterBackground, .enterForeground, .aBuffer, .routeLost, .enterBackground, .enterForeground,
                          .resumeReturns])
        #expect(ended(sim) >= 1)
    }

    @Test func codexI7ARouteLostIsNotReplayedByTheInterruptionThatFollows() {
        let sim = replay([.aPlay, .routeLost, .intBegan, .aPause, .intEndedYes])
        #expect(count(sim, .play) == 0)
    }

    @Test func codexI8AnInterruptionBehindTheEdgeKeepsTheProcessScheduledUntilTheQuiesceIsIssued() {
        var sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .intBegan], logging: true)
        #expect(sim.world.assertions == [.mediaQuiesce])
        #expect(sim.machine.resumesInFlight == 1)
        // The wake's resume runs the guest, and nothing has suspended it again.
        #expect(!sim.world.guestSuspended)
        let mark = sim.effectLog.count
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        // The resume's return issues the quiesce, and only then lets the
        // assertion go: the process stays scheduled until the guest is paused.
        let tail = Array(sim.effectLog[mark...])
        let issued = tail.firstIndex { if case .quiesce = $0 { true } else { false } }
        let released = tail.firstIndex(of: .endAssertion(.mediaQuiesce))
        #expect(issued != nil, "the resume's return did not quiesce the guest: \(tail)")
        #expect(released != nil, "the assertion outlived the quiesce: \(tail)")
        if let issued, let released { #expect(issued < released, "the assertion ended before the quiesce: \(tail)") }
        #expect(quiesces(tail) == 1)
        #expect(sim.world.guestSuspended)
        #expect(sim.world.assertions.isEmpty)
        #expect(sim.machine.resumesInFlight == 0)
        if case .backgroundPaused(_, 0, nil) = sim.machine.run {} else { Issue.record("not quiesced: \(sim.machine.run)") }
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }

    @Test func codexI9ReleasingASilentStreamIsNoFreshEvidence() {
        let sim = replay([.silence, .aBuffer, .started, .wait700, .released, .routeLost])
        #expect(count(sim, .pause) == 0)
        let stopped = replay([.aBuffer, .started, .silence, .wait700, .stopped, .routeLost])
        #expect(count(stopped, .pause) == 0)
        let interrupted = replay([.aBuffer, .started, .silence, .wait700, .stopped, .intBegan])
        #expect(count(interrupted, .pause) == 0)
    }

    /// OQ4: playback resumes whenever the system says it should, however long
    /// the interruption lasted. The claim and the card stand for as long as the
    /// interruption does, in front and behind the edge; the ten minutes are an
    /// ordinary pause's. What never played is nothing to resume.
    @Test func oq4AnInterruptionThatEndedBehindTheEdgeLongAgoStillPlaysAtTheReturn() {
        var sim = replay([.aPlay, .started, .enterBackground, .intBegan, .wait700, .intEndedYes, .enterForeground])
        // The settle is made into a recovery that waits for the resume.
        if case .awaitingForegroundResume = sim.machine.interruption {} else { Issue.record("the held card was not made a recovery") }
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        #expect(count(sim, .play, to: Frames.a) == 1)
        // A session that said it played, and that the interruption paused, is
        // resumed as well: the claim is the interruption's, not the sound's.
        let neverSounded = replay([.aPlay, .intBegan, .enterBackground, .intEndedYes, .enterForeground, .resumeReturns])
        #expect(count(neverSounded, .play, to: Frames.a) == 1)
    }

    @Test func oq4AnInterruptionThatEndedBehindTheEdgeLongAgoWakesTheGuestAndPlays() {
        var sim = replay([.aPlay, .started, .enterBackground, .intBegan, .wait700, .intEndedYes, .wait06])
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        #expect(count(sim, .play, to: Frames.a) == 1)
    }

    @Test func oq4AnInterruptionOf700SecondsInFrontPlaysWhenItEnds() {
        let sim = replay([.aPlay, .started, .intBegan, .aPause, .wait700, .intEndedYes])
        #expect(count(sim, .play, to: Frames.a) == 1)
    }

    @Test func oq4TheCardOfAnInterruptedSessionStandsForAsLongAsTheInterruptionDoes() {
        let held = replay([.aPlay, .started, .intBegan, .aPause, .wait700, .wait700])
        #expect(held.machine.media.cardIsKept(at: held.now))
        // An ordinary pause keeps its card ten minutes, and an interruption that
        // ended without advising to resume is an ordinary pause from its end.
        let ordinary = replay([.aPlay, .started, .aPause, .wait700])
        #expect(!ordinary.machine.media.cardIsKept(at: ordinary.now))
        let declined = replay([.aPlay, .started, .intBegan, .aPause, .wait700, .intEndedNo])
        #expect(!declined.machine.media.cardIsKept(at: declined.now))
        let later = replay([.aPlay, .started, .intBegan, .aPause, .intEndedNo, .wait700])
        #expect(!later.machine.media.cardIsKept(at: later.now))
    }

    @Test func codexI10AGraceThatEndsAlwaysDeliversItsQuiesce() {
        var sim = replay([.enterBackground, .enterForeground, .aPlay, .started, .enterBackground, .stopped, .wait15])
        // The resume that is outstanding keeps the quiesce owed, and an
        // assertion keeps the process scheduled until it is issued.
        #expect(!sim.world.assertions.isEmpty)
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        #expect(sim.world.assertions.isEmpty)
        if case .backgroundPaused(_, 0, nil) = sim.machine.run {} else { Issue.record("not quiesced: \(sim.machine.run)") }
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }

    @Test func codexI14SelectingAnotherSessionEndsTheCardOfTheFirst() {
        let sim = replay([.aPlay, .started, .bPause, .aPause, .enterBackground, .cmdPlay])
        if case .backgroundWaking = sim.machine.run { Issue.record("a guest was woken for a card that was gone") }
        #expect(!sim.machine.media.cardIsKept(at: sim.now))
    }

    @Test func codexR5AWaitingPlayForASessionIsDroppedWhenAnotherIsSelected() {
        let sim = replay([.aPlay, .started, .enterBackground, .intBegan, .intEndedYes, .wait06, .bPause, .aPause,
                          .resumeReturns])
        #expect(count(sim, .play) == 0)
        // Nothing is left to wake the guest for: it is paused when it is back,
        // and does not wait for output that was never asked for.
        #expect(pausedBehindTheEdge(sim))
    }

    @Test func codexD1ASecondInterruptionDoesNotReplayWhatThePersonPausedInTheFirst() {
        let sim = replay([.enterBackground, .enterForeground, .aBuffer, .intBegan, .cmdPause, .intEndedNo, .intBegan,
                          .aPause, .enterBackground, .enterForeground, .intEndedYes, .resumeReturns])
        #expect(count(sim, .play) == 0)
    }

    @Test func codexD2AnInterruptionThatPausedNothingAuthorisesNoPlayAfterTheEdges() {
        let sim = replay([.enterBackground, .enterForeground, .aBuffer, .intBegan, .enterBackground, .enterForeground,
                          .intEndedYes, .resumeReturns])
        #expect(count(sim, .play) == 0)
    }

    @Test func codexD3ARouteLostDuringAResumeIsNotForgottenAtTheNextForeground() {
        let sim = replay([.enterBackground, .enterForeground, .aBuffer, .routeLost, .enterBackground, .enterForeground,
                          .resumeReturns])
        #expect(ended(sim) >= 1)
        // And a loss owed in front, with the edge after it, never keeps the guest.
        let kept = replay([.enterBackground, .enterForeground, .aBuffer, .routeLost, .enterBackground])
        if case .backgroundMedia = kept.machine.run { Issue.record("kept with a Pause owed") }
    }

    @Test func codexD4AQueuedSeekDoesNotClearAPauseOwed() {
        let sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .aSeek, .started, .cmdPause, .cmdSkip,
                          .resumeReturns])
        #expect(pausedBehindTheEdge(sim))
        #expect(ended(sim) >= 1)
    }

    @Test func codexD4AFullQueueDoesNotLoseAPause() {
        var sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdNext, .cmdNext, .cmdNext, .cmdNext, .cmdPause,
                          .resumeReturns])
        #expect(ended(sim) >= 1)
        // Nothing played, so the wake times out and the guest is paused.
        let applied = sim.apply(.wait15)
        #expect(applied)
        #expect(pausedBehindTheEdge(sim))
    }

    /// The wake returns after a route loss that nothing could end: the guest
    /// is quiesced by an effect at that return, whatever was asked in between.
    private func expectQuiesceAtTheReturn(of prefix: [Ev]) {
        var sim = replay(prefix, logging: true)
        #expect(!sim.world.guestSuspended, "the guest was suspended again while its wake was outstanding")
        let mark = sim.effectLog.count
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        let tail = Array(sim.effectLog[mark...])
        let asked = quiesces(tail)
        #expect(asked == 1, "no quiesce at the return: \(tail)")
        #expect(sim.world.guestSuspended)
        #expect(pausedBehindTheEdge(sim))
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }

    /// The exact trace of the review: four Next fill the queue, A plays, the
    /// output starts, and the Stop is asked. The Stop goes out at the return,
    /// as a Stop, and nothing is waited for: the output started.
    @Test func codexD4AFullQueueDoesNotLoseAStop() {
        var sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdNext, .cmdNext, .cmdNext, .cmdNext, .aPlay,
                          .started, .cmdStop], logging: true)
        #expect(count(sim, .stop) == 0, "the Stop went out before the wake returned")
        let mark = sim.effectLog.count
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        let tail = Array(sim.effectLog[mark...])
        let stops = tail.filter { $0 == Sim.M.Effect.dispatch(.stop, package: Frames.a) }.count
        #expect(stops == 1, "the Stop to A did not go out once at the return: \(tail)")
        #expect(count(sim, .pause) == 0, "a Pause was sent in place of the Stop")
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }

    @Test func codexD7ALateNextDoesNotClearTheQuiesceARouteLossOwes() {
        expectQuiesceAtTheReturn(of: [.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .aNoActions, .started,
                                      .routeLost, .cmdNext])
    }

    @Test func codexD7ARejectedNextLeavesTheSameObligation() {
        expectQuiesceAtTheReturn(of: [.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .aNoActions, .started,
                                      .routeLost, .cmdSkip, .cmdNext])
    }

    @Test func codexAWaitThatIsNewCarriesItsOwnAge() {
        // PLAYING, 8 s, then BUFFERING: at 27 s the wait is 19 s old.
        let sim = replay([.aPlay, .wait4, .wait4, .aBuffer, .wait15, .wait4, .routeLost])
        #expect(ended(sim) == 1)
    }

    // MARK: Opus

    @Test func opusMust1ARouteLossInFrontOfASessionThatOffersNothingRefusesTheNextKeep() {
        let sim = replay([.aNoActions, .started, .routeLost, .enterBackground])
        #expect(pausedBehindTheEdge(sim))
        var later = sim
        let applied = later.apply(.wait15)
        #expect(applied)
        #expect(pausedBehindTheEdge(later))
        #expect(later.violations.isEmpty, "\(later.violations)")
    }

    @Test func opusARouteLossLongBeforeTheEdgeIsForgottenAndTheMediaKept() {
        let sim = replay([.aNoActions, .started, .routeLost, .wait15, .enterBackground])
        if case .backgroundMedia = sim.machine.run {} else { Issue.record("the loss outlived its bound: \(sim.machine.run)") }
    }

    @Test func opusShouldAAnInterruptionsSettleThatNeverFiredPlaysNothingAtTheReturn() {
        let sim = replay([.aPlay, .started, .enterBackground, .intBegan, .intEndedYes, .suspend15, .enterForeground,
                          .resumeReturns])
        #expect(count(sim, .play) == 0)
    }

    @Test func opusShouldAAnInterruptionsSettleThatFiresLateWakesNothing() {
        let sim = replay([.aPlay, .started, .enterBackground, .intBegan, .intEndedYes, .suspend15, .fireDue])
        #expect(count(sim, .play) == 0)
        if case .backgroundWaking = sim.machine.run { Issue.record("woken late") }
    }

    @Test func opusShouldAAnInterruptionThatEndsAtOnceStillPlaysBehindTheEdge() {
        // The guard against a late Play does not take the prompt one.
        var sim = replay([.aPlay, .started, .enterBackground, .intBegan, .intEndedYes])
        let applied = sim.apply(.wait06)
        #expect(applied)
        if case .backgroundWaking = sim.machine.run {} else { Issue.record("not woken: \(sim.machine.run)") }
    }

    // MARK: What an obligation is

    @Test func aPausePressedWhileTheGuestResumesInFrontIsDeliveredWhenItReturns() {
        let sim = replay([.aPlay, .enterBackground, .enterForeground, .cmdPause, .resumeReturns])
        #expect(ended(sim) == 1)
    }

    @Test func aPausePressedWhileTheGuestResumesInFrontSurvivesTheNextEdge() {
        let sim = replay([.aPlay, .enterBackground, .enterForeground, .started, .cmdPause, .enterBackground])
        #expect(pausedBehindTheEdge(sim))
    }

    @Test func aStopOnlySessionIsNotStoppedByAnInterruptionThatOwesOnlyAPause() {
        let sim = replay([.enterBackground, .enterForeground, .aStopOnly, .intBegan, .resumeReturns])
        #expect(count(sim, .stop) == 0)
    }

    @Test func aGuestThatStartsAfterTerminateEndsTheSpacePauseOfTheOldRun() {
        let sim = replay([.beginSpace, .terminate, .start])
        #expect(!sim.world.spacePauser)
    }

    // MARK: Found by the search while the machine was rebuilt

    @Test func foundARouteLossNothingCouldEndIsNotClearedByAPauseThatOffersNothing() {
        let sim = replay([.aNoActions, .started, .routeLost, .cmdPause, .enterBackground])
        #expect(pausedBehindTheEdge(sim))
    }

    @Test func foundARouteLossNothingCouldEndIsEndedWhenTheSessionOffersAWay() {
        let sim = replay([.aNoActions, .routeLost, .aPlay])
        #expect(ended(sim) == 1)
    }

    @Test func foundAToggleThatWakesTheGuestIsAPlayWhateverPlaysWhenItGoesOut() {
        let sim = replay([.aPlay, .started, .released, .wait4, .enterBackground, .cmdToggle, .started, .resumeReturns])
        #expect(count(sim, .pause) == 0)
    }

    @Test func foundAToggleOfWhatPlaysThatOffersNoPauseStillCancelsTheRecovery() {
        let sim = replay([.aPlay, .started, .intBegan, .aStopOnly, .cmdToggle, .aPlay, .intEndedYes])
        #expect(count(sim, .play) == 0)
    }

    @Test func foundAFrameThatSaysPausedEndsWhatAnInterruptionOwedAndItsRecovery() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .intBegan, .aPause, .resumeReturns, .intEndedYes])
        #expect(count(sim, .play) == 0)
    }

    @Test func foundAnEndThatAdvisesToResumePaysNothingOwedEvenAfterTheOutputStartedAgain() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .intBegan, .started, .intEndedYes, .resumeReturns])
        #expect(ended(sim) == 0)
        #expect(count(sim, .play) == 0)
    }

    @Test func foundThePersonsPauseAfterARouteLossStillEndsWhatOnlyAStopCanEnd() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .routeLost, .cmdPause, .aStopOnly, .resumeReturns])
        #expect(count(sim, .stop, to: Frames.a) == 1)
    }

    @Test func foundWhatIsOwedSurvivesTheSettingBeingSwitchedAndBack() {
        let sim = replay([.enterBackground, .enterForeground, .bPause, .cmdPause, .modePause, .modeMedia, .resumeReturns])
        #expect(ended(sim, Frames.b) == 1)
    }

    @Test func foundARecoveryKeepsItsCardWhileTheResumeRuns() {
        // The interruption held the card, so that the card that would have
        // expired a few seconds after the guest returned stands: the resume's
        // completion plays.
        var sim = replay([.aPlay, .started, .enterBackground, .intBegan])
        sim.now += 597
        for event in [Ev.intEndedYes, .enterForeground] {
            let applied = sim.apply(event)
            #expect(applied)
        }
        sim.now += 4
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        #expect(count(sim, .play) == 1)
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }

    // MARK: Closed open items
    //
    // The rulings' required behaviour, once recorded as known issues and now
    // ordinary tests.

    /// Codex I10, the exact seven inputs and no eighth: the restarted guest's
    /// grace ends, and the guest is quiesced then, not when a resume of the old
    /// kernel that is still outstanding returns (or never).
    @Test func i10TheRestartedGuestIsQuiescedWhenItsGraceEnds() {
        var sim = replay([.enterBackground, .enterForeground, .aPlay, .started, .enterBackground, .restart],
                         logging: true)
        let before = quiesces(sim)
        #expect(!sim.world.guestSuspended)
        let applied = sim.apply(.wait15)
        #expect(applied)
        #expect(quiesces(sim) == before + 1, "no quiesce for the restarted guest 15 s after the restart")
        #expect(sim.world.guestSuspended)
        #expect(sim.violations.isEmpty, "\(sim.violations)")
        // What the old kernel's resume returns changes nothing.
        let late = sim.apply(.oldResumeReturns)
        #expect(late)
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }

    /// Codex's causation order: the I8 prefix, the person returns before the
    /// interrupted wake completes, the resume completes, and the interruption
    /// ends advising to resume. The Pause this interruption owed was withdrawn
    /// with the quiesce at the return, and the session it inherited from an
    /// unsent user Play was never paused by it: no Play.
    @Test func d2AnInterruptionThatNeverPausedAnythingPlaysNothingAfterTheReturn() {
        let sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .intBegan, .enterForeground, .resumeReturns,
                          .intEndedYes])
        #expect(count(sim, .play) == 0, "a Play went out for an interruption that paused nothing")
    }

    /// D2 with the end before the return: the interruption begins behind the
    /// edge over a Play that waits for the wake, ends advising to resume, and
    /// the person returns before the settle timer. The interruption sent no
    /// Pause and the return withdrew the quiesce its claim stood on, so the
    /// end owes no Play either.
    @Test func finalAnInterruptionThatEndedBeforeTheReturnStillPlaysNothingWhenItPausedNothing() {
        let sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .intBegan, .intEndedYes,
                          .enterForeground, .resumeReturns])
        #expect(count(sim, .play) == 0, "a Play went out for an interruption that paused nothing")
        #expect(ended(sim) == 0, "the interruption's claim paid with a Pause it never sent")
    }

    /// The same, with a second interruption that overtakes the end that still
    /// waits: it inherits the first's claim, and the condition that nothing
    /// was paused yet goes with it.
    @Test func finalASecondInterruptionOverAnEndThatAwaitedTheQuiesceInheritsTheWait() {
        let sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .intBegan, .intEndedYes, .intBegan,
                          .intEndedYes, .enterForeground, .resumeReturns])
        #expect(count(sim, .play) == 0, "a Play went out for interruptions that paused nothing")
    }

    /// And the quiesce that does go out pays the claim: the end that waited
    /// for it plays the session when the guest wakes.
    @Test func finalTheQuiesceThatIsIssuedPaysTheClaimOfAnEndThatWaitedForIt() {
        let sim = replay([.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .intBegan, .intEndedYes, .resumeReturns,
                          .wait4, .resumeReturns], logging: true)
        #expect(quiesces(sim) >= 1, "the owed quiesce was not issued")
        #expect(count(sim, .play, to: Frames.a) >= 1, "the end that waited for the quiesce never played the session")
    }

    /// F-OWEDQ, found by the independent harness: the sound that starts while
    /// a quiesce is owed behind the edge reaches a guest the person can take
    /// back to the front before the resume returns. The machine knows the
    /// stream runs, so that a route loss in front ends the playback.
    @Test func fowedqTheSoundThatStartsWhileAQuiesceIsOwedIsNotForgotten() {
        let sim = replay([.aPlay, .enterBackground, .enterForeground, .enterBackground, .started, .enterForeground,
                          .resumeReturns, .routeLost])
        #expect(count(sim, .pause, to: Frames.a) == 1, "the route loss did not pause the playing session")
    }

    /// F-OWEDQ with an interruption: it begins while the quiesce is owed and
    /// the guest plays, the person takes the guest back to the front, and the
    /// playing session is paused when the resume returns, so that its end may
    /// play it again.
    @Test func fowedqAnInterruptionOverTheSoundOfAnOwedQuiesceIsPausedInFront() {
        let sim = replay([.aPlay, .enterBackground, .enterForeground, .enterBackground, .started, .intBegan,
                          .enterForeground, .resumeReturns])
        #expect(count(sim, .pause, to: Frames.a) == 1, "the interruption did not pause the playing session")
    }

    @Test func fowedqARouteLossOverTheSoundOfAnOwedQuiesceIsPausedInFront() {
        let sim = replay([.aPlay, .enterBackground, .enterForeground, .enterBackground, .started, .routeLost,
                          .enterForeground, .resumeReturns])
        #expect(count(sim, .pause, to: Frames.a) == 1, "the route loss did not pause the playing session")
    }

    @Test func fowedqAPausePressedOverTheSoundOfAnOwedQuiesceIsPausedInFront() {
        let sim = replay([.aPlay, .enterBackground, .enterForeground, .enterBackground, .started, .cmdPause,
                          .enterForeground, .resumeReturns])
        #expect(count(sim, .pause, to: Frames.a) == 1, "the person's Pause did not reach the playing session")
    }

    /// W1, found at depth 7 once an interruption held the card of a session
    /// that only buffered: a second interruption that begins while the guest
    /// that an interruption's end woke waits for the output of the Play that
    /// went out pauses that Play, and its own end may play again.
    @Test func w1AnInterruptionOverTheRecoveryPlayThatWaitsForItsOutputPausesIt() {
        for events in [
            [Ev.aBuffer, .intBegan, .enterBackground, .intEndedYes, .wait06, .resumeReturns, .intBegan],
            [.aPlay, .started, .enterBackground, .intBegan, .intEndedYes, .wait06, .resumeReturns, .intBegan],
        ] {
            let sim = replay(events)
            #expect(count(sim, .play, to: Frames.a) == 1, "the recovery's Play did not go out")
            #expect(count(sim, .pause, to: Frames.a) == 2, "the second interruption did not pause the Play in flight")
            if case .interrupted = sim.machine.interruption {} else { Issue.record("the second interruption holds no claim") }
        }
    }

    /// W1, the other half: a woken guest whose recovery was too old for its
    /// Play has no playback in flight, and an interruption pauses nothing.
    @Test func w1AnInterruptionOverAWakeWhoseRecoveryWasTooOldPausesNothing() {
        let sim = replay([.aBuffer, .intBegan, .enterBackground, .intEndedYes, .wait15, .resumeReturns, .intBegan])
        #expect(count(sim, .play, to: Frames.a) == 0)
        #expect(count(sim, .pause, to: Frames.a) == 1, "a Pause went out for a playback nothing asked for")
    }

    /// W2, found at depth 7: the person's Play (or a toggle that plays) ends
    /// the claim of the interruption whose recovery waits in the wake, though
    /// the setting meanwhile passes nothing to Android.
    @Test func w2APersonsPlayEndsTheRecoveryThatWaitsInTheWakeWhateverTheSetting() {
        let sim = replay([.aPlay, .intBegan, .enterBackground, .intEndedYes, .wait06, .modePause, .cmdToggle])
        #expect(sim.machine.heldPackage == nil, "the card is still held for an interruption that was ended by the person")
    }

    /// W3, found at depth 7: a Play of the person that waits in the wake for a
    /// session that is no longer the selected one is nothing for an
    /// interruption to claim; the session selected again later is not held.
    @Test func w3AnInterruptionClaimsOnlyAQueuedPlayOfTheSelectedSession() {
        let sim = replay([.aPlay, .intBegan, .enterBackground, .cmdPlay, .bPause, .intBegan, .aPause])
        #expect(sim.machine.heldPackage == nil, "an interruption holds a session that nothing paused for it")
    }

    /// Soak 51M: an interruption that overtakes the end of one still waiting
    /// inherits its claim, and with it the Pause that was sent for it, so
    /// that the end of the second plays the session the first paused.
    @Test func soak51AnInterruptionThatOvertakesAWaitingEndInheritsTheFirstsPause() {
        let sim = replay([.aPlay, .intBegan, .enterBackground, .intEndedYes, .intBegan, .enterForeground, .intEndedYes,
                          .resumeReturns])
        #expect(count(sim, .play, to: Frames.a) == 1, "the session that the first interruption paused was not played again")
    }

    /// Soak 51M: the Play that the person's command left behind the edge is in
    /// flight like an interruption's: a second interruption pauses it.
    @Test func soak51AnInterruptionOverAPlayThatAFastCommandLeftInFlightPausesIt() {
        let sim = replay([.aPlay, .cmdNext, .intBegan, .enterBackground, .intEndedYes, .wait4, .resumeReturns, .intBegan])
        #expect(count(sim, .pause, to: Frames.a) == 2, "the second interruption did not pause the Play in flight")
    }

    /// Soak 51M: the wait of a woken guest for its output ends with the
    /// return to the front, so an interruption in front owes no Pause for the
    /// Play that the wake sent.
    @Test func soak51TheReturnEndsTheWaitForTheOutputOfTheWakesPlay() {
        let sim = replay([.aBuffer, .started, .beginSpace, .spaceRunning, .enterBackground, .cmdPlay, .resumeReturns,
                          .enterForeground, .intBegan])
        #expect(count(sim, .play, to: Frames.a) == 1)
    }

    /// Soak 52M: the wait for the output of a wake's Play is `remoteStartWait`
    /// of the wake, even when the process was late and the timer that ends it
    /// has not been looked at.
    @Test func soak52ALatePlayInFlightIsNoPlayInFlightAnyMore() {
        let sim = replay([.aTitle, .started, .enterBackground, .intBegan, .cmdPlay, .resumeReturns, .suspend700, .intBegan])
        #expect(count(sim, .pause, to: Frames.a) == 1, "a Pause went out for a Play whose wait was long over")
    }

    /// The ledger: a quiesce that is issued pays what was owed to the media,
    /// so the return that follows asks the session for nothing.
    @Test func ledgerAQuiesceThatIsIssuedPaysWhatWasOwed() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .started, .routeLost, .enterBackground,
                          .resumeReturns, .enterForeground, .resumeReturns])
        #expect(count(sim, .pause, to: Frames.a) == 0, "a Pause went out after the quiesce that ended the playback")
        #expect(sim.machine.ledger.isEmpty)
    }

    // MARK: Found by the long random walks

    @Test func soakAPauseAskedTwiceWhileTheGuestWakesGoesOutOnce() {
        let sim = replay([.started, .aTitle, .aPause, .enterBackground, .cmdNext, .cmdPause, .cmdPause, .resumeReturns])
        #expect(count(sim, .pause, to: Frames.a) <= 1)
    }

    @Test func soakAStopQueuedForASessionThatAndroidThenPausedIsNotSent() {
        let sim = replay([.bPlay, .started, .bPause, .enterBackground, .cmdNext, .cmdStop, .bPause, .resumeReturns])
        #expect(count(sim, .stop, to: Frames.b) == 0)
    }

    @Test func soakAPlayAskedAfterAStopWhileTheGuestWakesLeavesNoStop() {
        let sim = replay([.aTitle, .started, .beginSpace, .enterBackground, .spaceRunning, .cmdNext, .cmdStop, .cmdPlay,
                          .resumeReturns])
        #expect(count(sim, .stop, to: Frames.a) == 0)
    }

    @Test func soakTheLastSoundThatStoppedStaysEvidenceAfterASilentStreamIsReleased() {
        let sim = replay([.aBuffer, .suspend700, .started, .released, .started, .silence, .released, .intBegan])
        #expect(count(sim, .pause, to: Frames.a) == 1)
    }

    @Test func soakAPauseQueuedForAWokenGuestIsStillOwedWhenThePersonReturns() {
        var sim = replay([.started, .bPlay, .silence, .enterBackground, .cmdNext, .started, .sound, .cmdToggle,
                          .enterForeground])
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        #expect(ended(sim, Frames.b) == 1)
    }

    @Test func soakAQuiesceThatIsOnlyOwedCarriesTheRouteLossThatNothingCouldEnd() {
        // The edge's quiesce waits for a resume, the person returns first, and
        // the next edge must still not keep the guest for the lost route.
        let sim = replay([.enterBackground, .aNoActions, .enterForeground, .started, .routeLost, .enterBackground,
                          .enterForeground, .started, .enterBackground])
        if case .backgroundMedia = sim.machine.run { Issue.record("the guest was kept for a session whose route was lost") }
    }

    @Test func soakARouteLossKeepsThePersonsPauseThatWaitedInTheWake() {
        var sim = replay([.started, .bPlay, .silence, .enterBackground, .cmdNext, .started, .cmdPause, .routeLost,
                          .enterForeground])
        let applied = sim.apply(.resumeReturns)
        #expect(applied)
        #expect(ended(sim, Frames.b) == 1)
    }

    @Test func soakAFrameThatArrivesJustPastTheSoundWindowEntersTheGraceItAsksFor() {
        // The window ends at 3 s after the stop; the sum of the waits is a
        // rounding past it, and the frame's verdict is the machine's own: the
        // oracle may excuse a late look, not a grace that the verdict asked for.
        let sim = replay([.aSeek, .started, .enterBackground, .stopped, .wait06, .wait06, .wait06, .wait06, .wait06,
                          .aStopOnly])
        if case .backgroundMedia(.inGrace, _) = sim.machine.run {} else { Issue.record("no grace past the sound window") }
    }

    @Test func soakARouteLossThatNothingCouldEndIsNotCarriedPastItsBound() {
        // The loss was carried while the guest woke, and the person left again
        // long after the bound: the owed quiesce must not carry a Pause for it.
        let sim = replay([.enterBackground, .enterForeground, .aNoActions, .routeLost, .wait700, .enterBackground,
                          .enterForeground, .aTitle, .resumeReturns])
        #expect(ended(sim) == 0)
    }

    @Test func soakAStopQueuedForAPlaybackThatAndroidThenBeginsAfreshIsNotSent() {
        // The Stop was asked of a session that did not play; Android then
        // begins a playback of its own, which the old Stop is not for.
        let sim = replay([.aTitle, .started, .aPause, .enterBackground, .cmdToggle, .cmdStop, .aPlay, .resumeReturns])
        #expect(count(sim, .stop, to: Frames.a) == 0)
    }

    @Test func soakAnInterruptionOverASessionThePersonPausedOwesAPauseItsEndDrops() {
        // The person's Pause went out in front; the interruption that began in
        // the wake owes a Pause of its own, which its end drops unsent.
        let sim = replay([.aSeek, .cmdPause, .enterBackground, .enterForeground, .started, .intBegan, .intEndedYes,
                          .resumeReturns])
        #expect(count(sim, .pause, to: Frames.a) == 1)
    }

    @Test func soakAPauseThatTheSessionCouldNotBeAskedForIsDroppedWithTheInterruptionThatOwedIt() {
        let sim = replay([.enterBackground, .enterForeground, .aTitle, .intBegan, .aNoActions, .resumeReturns,
                          .intEndedYes, .aTitle])
        #expect(ended(sim) == 0)
    }

    @Test func soakAPlayAskedUnderAnotherSettingStillSupersedesTheStopThatWaitedInTheWake() {
        let sim = replay([.aTitle, .started, .released, .wait4, .enterBackground, .cmdPlay, .cmdStop, .modePause, .cmdPlay,
                          .started, .modeMedia, .resumeReturns])
        #expect(count(sim, .stop, to: Frames.a) == 0)
    }

    @Test func soakAStopThatWaitedInTheWakeAndIsNotOfferedWhenItGoesOutStaysOwed() {
        // The Stop was asked of a session that offered it; when the wake
        // returns the session offers none. It goes out when it offers it again.
        let sim = replay([.started, .aTitle, .enterBackground, .intBegan, .cmdNext, .cmdStop, .aNoActions,
                          .resumeReturns, .aStopOnly])
        #expect(count(sim, .stop, to: Frames.a) == 1)
    }

    @Test func soakAPauseAskedUnderASettingThatPassesNoMediaIsNotQueuedForTheWake() {
        // The person's Pause came while the setting passed no media: nothing is
        // owed the session, and the wake does not send it when the setting is back.
        let sim = replay([.started, .modePause, .aSeek, .enterBackground, .aPlay, .modeMedia, .cmdNext, .modePause,
                          .started, .cmdToggle, .modeMedia, .resumeReturns])
        #expect(count(sim, .pause, to: Frames.a) == 0)
    }

    @Test func soakAQuiesceFromAWokenGuestKeepsThePauseThePersonAsked() {
        let sim = replay([.started, .aStamped, .enterBackground, .intBegan, .cmdToggle, .cmdPause, .intBegan,
                          .enterForeground, .started, .enterBackground])
        if case .backgroundMedia = sim.machine.run { Issue.record("the guest was kept with the person's Pause owed") }
    }

    // MARK: Found by the record soak, closed by the ledger

    /// R1: a route loss that nothing could end is carried for a short bound.
    /// The bound is the entry's own: it stays with the loss through an edge
    /// and a return, so a resume that returns long after it sends the Stop that
    /// the session now offers to no playback that was lost.
    @Test func soakR1ARouteLossNothingCouldEndKeepsItsBoundThroughTheEdges() {
        let sim = replay([.enterBackground, .enterForeground, .aNoActions, .routeLost, .enterBackground, .aStopOnly,
                          .enterForeground, .suspend700, .resumeReturns])
        #expect(count(sim, .stop, to: Frames.a) == 0, "a Stop went out for a loss that had expired")
    }

    /// S2: what is owed to one session is one claim. The interruption that
    /// begins during the resume merges with the route loss that nothing could
    /// end instead of replacing it, so the Stop that the session offers later
    /// ends the playback the route lost.
    @Test func soakS2AnInterruptionDuringTheResumeDoesNotOverwriteAnUnpaidRouteLoss() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .intBegan, .aNoActions, .routeLost, .resumeReturns,
                          .aStopOnly])
        #expect(count(sim, .stop, to: Frames.a) == 1, "the route loss's Stop was not sent")
    }

    /// S2 with the wait: the route's authority to end the playback with a
    /// Stop lasts its bound, and merging it into the interruption's Pause
    /// keeps that deadline. The session that offers only Stop 15 s later is
    /// not stopped for a claim that asked for a Pause.
    @Test func finalTheStopFallbackOfARouteLossLapsesAlthoughItMergedWithAPause() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .intBegan, .aNoActions, .routeLost, .resumeReturns,
                          .wait15, .aStopOnly])
        #expect(count(sim, .stop, to: Frames.a) == 0, "a Stop went out after the route's authority to ask for it expired")
    }

    /// And inside the bound the fallback still serves.
    @Test func finalTheStopFallbackOfARouteLossStandsWithinItsBound() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .intBegan, .aNoActions, .routeLost, .resumeReturns,
                          .wait4, .aStopOnly])
        #expect(count(sim, .stop, to: Frames.a) == 1, "the route loss's Stop was not sent within its bound")
    }

    /// The depth-7 search, with the operation a debt asks for judged: the
    /// person's Stop merged into the Pause an interruption owed. The end of
    /// that interruption drops its own claim (nothing was paused), and what
    /// the person asked, a Stop, is what goes out.
    @Test func finalTheEndOfAnInterruptionDropsItsPauseAndLeavesThePersonsStop() {
        let sim = replay([.enterBackground, .enterForeground, .aPlay, .intBegan, .cmdStop, .intEndedYes, .resumeReturns])
        #expect(count(sim, .stop, to: Frames.a) == 1, "the person's Stop was not sent")
        #expect(count(sim, .pause, to: Frames.a) == 0, "a Pause went out for a Stop the person asked")
    }

    /// The soak, with the edge judged from the history: a route loss that
    /// nothing could end, owed behind the edge together with a quiesce that
    /// the return withdrew, lapses after its bound like the one owed in front.
    /// Long afterwards the next edge keeps the guest for the media that plays.
    @Test func finalARouteLossNothingCouldEndLapsesAlthoughItWaitedForAQuiesce() {
        // The reader's word just before the last edge: a session that was
        // last told 700 s ago is no word on what plays now.
        let sim = replay([.enterBackground, .enterForeground, .started, .aNoActions, .enterBackground, .routeLost,
                          .enterForeground, .wait700, .aNoActions, .enterBackground])
        guard case .backgroundMedia = sim.machine.run else {
            Issue.record("the guest was not kept for the media that plays: \(sim.machine.run)")
            return
        }
    }

    /// S3: a Pause that waited in the wake is for the session it was asked
    /// of: another session selected in between, and the first selected again,
    /// owes nothing.
    @Test func soakS3APauseThatWaitedInTheWakeIsNotOwedToASessionSelectedAgain() {
        let sim = replay([.started, .aSeek, .enterBackground, .intBegan, .cmdSkip, .cmdPause, .bPlay, .aNoActions,
                          .resumeReturns, .aSeek])
        // The one Pause is the interruption's own.
        #expect(count(sim, .pause, to: Frames.a) == 1, "a Pause that nothing asked of this playback went out")
    }

    // MARK: The oracles judge what they must refuse

    /// A Play that went out behind the edge is a playback in flight of that
    /// session only: the interruption that begins over another session within
    /// the wait has nothing to pause there, so a Pause to it is nobody's.
    @Test func finalAPauseToAnotherSessionIsNotAuthorisedByThePendingPlayOfTheFirst() {
        let events: [Ev] = [.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .resumeReturns, .bPause, .intBegan]
        #expect(count(replay(events), .pause) == 0, "the machine itself paused the other session")
        let found = violations(of: events, injecting: [.dispatch(.pause, package: Frames.b)])
        #expect(!found.isEmpty, "a Pause to a session that was not the pending Play's was accepted")
    }

    /// A hold that follows the screen's going off must wait for quiet, and the
    /// screen must have been asked to go off and waited for first: the key
    /// alone has toggled the model's display, so the oracle judges the
    /// screen as the edge found it.
    @Test func finalAHoldAfterThePowerKeyIsNotImmediateAndNotWithoutTheDisplayWait() {
        let events: [Ev] = [.aPlay, .started, .enterBackground]
        let sim = replay(events, logging: true)
        #expect(sim.effectLog.contains { if case .holdGPUWhenIdle = $0 { true } else { false } },
            "the machine's own keep did not wait for quiet")
        let armed = Sim.M.Effect.armGPUHold(after: 1.5)
        let immediate = violations(of: events, injecting: [armed, .pressPowerKey, .holdGPU])
        #expect(immediate.contains { $0.hasPrefix("I16") }, "an immediate hold after the power key was accepted")
        let noWait = violations(of: events, injecting: [armed, .pressPowerKey, .holdGPUWhenIdle(quiet: 0.2)])
        #expect(noWait.contains { $0.hasPrefix("I16") }, "a hold that waits for quiet with no wait for the display was accepted")
        let noKey = violations(of: events, injecting: [armed, .holdGPUWhenIdle(quiet: 0.2)])
        #expect(noKey.contains { $0.hasPrefix("I16") }, "a hold that waits for quiet on a lit screen with no key was accepted")
        let backwards = violations(of: events, injecting: [armed, .waitDisplayOff, .pressPowerKey, .holdGPUWhenIdle(quiet: 0.2)])
        #expect(backwards.contains { $0.hasPrefix("I16") }, "a wait before its key was accepted")
    }

    /// An end that sent its Play has spent its claim: the interruption that
    /// begins next, with the session still reporting paused, paused nothing,
    /// and its end owes no second Play.
    @Test func finalASecondPlayAfterTheFirstEndsRecoveryWasSpentIsRefused() {
        let events: [Ev] = [.aPlay, .started, .intBegan, .aPause, .intEndedYes, .intBegan, .intEndedYes]
        let sim = replay(events)
        #expect(count(sim, .play, to: Frames.a) == 1, "the machine itself played twice")
        let found = violations(of: events, injecting: [.dispatch(.play, package: Frames.a)])
        #expect(!found.isEmpty, "a second Play for a spent recovery was accepted")
    }

    /// The person's Play that waited in the wake never went out: the
    /// interruption's quiesce was owed, the person returned and withdrew it,
    /// and a Play at the return is the end's, which paused nothing.
    @Test func finalAPlayAtTheReturnIsNotTheOneThePersonAskedForBehindTheEdge() {
        let events: [Ev] = [.aPlay, .started, .aPause, .enterBackground, .cmdPlay, .intBegan, .intEndedYes,
                            .enterForeground, .resumeReturns]
        #expect(count(replay(events), .play) == 0, "the machine itself played")
        let found = violations(of: events, injecting: [.dispatch(.play, package: Frames.a)])
        #expect(!found.isEmpty, "a Play for an interruption that paused nothing was accepted after the person's Play")
    }
}

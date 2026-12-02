// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
@testable import AndariumCore

// The invariants of the design and the oracles of `MediaModelTests`: what must
// hold after every step of every sequence. An oracle reads the ghost (the
// history of inputs, `MediaModelGhost.swift`) and what the machine emitted; an
// invariant reads the shape of the state and of the world the effects built.
//
// What the expectations are built from: the lifecycle events (`Sim.front`),
// the guest's physical level (`World.guestSuspended`, set by the quiesce,
// space-pauser and resume effects and by the inputs that start a kernel) and
// the resumes outstanding. Whether the guest can be asked something, whether
// media plays and whether a card is kept come from those and the ghost; the
// machine's run is never consulted for them. What still reads the machine
// compares the output under test with itself (the shape checks of I12, the
// resume count, the position and the unchanged-state checks) or with the
// world (I1, I3, the suspension), or selects which events apply (the
// space-pause refusals, which the shell asks the machine first). Two of those
// reads are deliberate: I3's expected level takes the quiesce assertion as the
// sign of a quiesce that is owed (I8 judges from the inputs when it must be
// there), and the suspension level the effects build is the physical fact the
// decision to quiesce is judged against (I10 at the edge, the debts).

enum Oracles {
    enum Cause { case event(Ev), timerFired }

    /// How long after a route loss that nothing could end (a session that
    /// offers neither Pause nor Stop, in front) the next background edge still
    /// refuses to keep the guest running.
    static let carriedLossBound = 10.0

    static func check(_ cause: Cause, before: Sim, after: inout Sim, effects: [Sim.M.Effect]) {
        let machine = after.machine
        let now = after.now
        let dispatches = effects.compactMap { effect -> (AndroidMediaOp, String)? in
            if case .dispatch(let op, let package) = effect { return (op, package) }
            return nil
        }
        let hasPlay = dispatches.contains { $0.0 == .play }
        checkWake(&after, before: before, effects: effects)
        guard case .event(let ev) = cause else {
            // A timer fired: an automatic Play may come of the settle timer.
            if hasPlay { checkAutomaticPlay(&after, dispatches: dispatches, cause: "a timer") }
            return
        }

        // The position, from the history of inputs.
        if let expected = after.ghost.positionMs(at: now) {
            guard let actual = machine.media.positionSeconds(at: now) else {
                after.fail("N7/N13: the machine has no position, the history says \(expected / 1000)")
                return
            }
            if abs(actual * 1000 - expected) > 0.5 { after.fail("position \(actual) s, the history says \(expected / 1000) s") }
            let later = machine.media.positionSeconds(at: now + 100)!
            if !after.ghost.advancing, abs(later - actual) > 1e-9 { after.fail("a position that does not advance moved by \(later - actual)") }
            if after.ghost.advancing, after.ghost.anchorMs != nil,
               abs(later * 1000 - (after.ghost.positionMs(at: now + 100) ?? 0)) > 0.5 {
                after.fail("position at +100 s is \(later), the history says \((after.ghost.positionMs(at: now + 100) ?? 0) / 1000)")
            }
        } else if machine.media.positionSeconds(at: now) != nil, after.ghost.live {
            after.fail("the machine has a position the history does not")
        }

        // A relative skip lands where the position stands.
        if ev == .cmdSkip, let seek = dispatches.first, case .seek(let target) = seek.0, let ms = after.ghost.positionMs(at: now) {
            if abs(Double(target) - min(ms + 15_000, Ghost.duration)) > 1 { after.fail("N7: skip to \(target) from \(ms)") }
        }

        // An automatic Play is the end of an interruption that paused the
        // session, and only that.
        if hasPlay, !isUserCommand(ev) { checkAutomaticPlay(&after, dispatches: dispatches, cause: "\(ev)") }
        if hasPlay, isUserCommand(ev) { after.ghost.consumePlay() }

        // A route loss while the media plays on current evidence ends it, when
        // the guest can be asked: debts carry what it cannot do now.
        if ev == .routeLost {
            let ghost = before.ghost
            if before.askable, before.env.mode == .media, ghost.evidence(at: before.now), let frame = ghost.frame,
               frame.deliverable {
                let ended = dispatches.contains { $0.0 == .pause || $0.0 == .stop }
                if !ended { after.fail("I7: route lost while the media plays, and nothing ended it") }
            }
            if !ghost.evidence(at: before.now), dispatches.contains(where: { $0.0 == .pause }) {
                after.fail("I9: a route loss with no current evidence paused the session")
            }
        }
        // A BUFFERING frame that is new, and a route loss at once: a Pause,
        // whatever the machine's evidence says. A frame that repeats a wait
        // already reported renews nothing, and a masked output has none.
        if ev == .routeLost, before.previous == .aBuffer, before.front, before.askable,
           before.env.mode == .media, before.ghost.live, before.now - before.ghost.renewedAt < 1,
           !(before.ghost.silent && before.ghost.outputRunning) {
            if !dispatches.contains(where: { $0.0 == .pause && $0.1 == Frames.a }) {
                after.fail("N11: BUFFERING then a route loss sent no Pause")
            }
        }
        if ev == .intBegan, !before.ghost.pausable(at: before.now), dispatches.contains(where: { $0.0 == .pause }) {
            after.fail("I9: an interruption with no current evidence paused the session")
        }

        // I8: an interruption behind the edge always quiesces the guest, or
        // owes the quiesce until the resume that is outstanding returns. The
        // guest is behind the edge and not suspended (the world's level, from
        // the lifecycle events and the effects); afterwards it is suspended,
        // or a resume is outstanding and an assertion keeps the process
        // scheduled until the quiesce is issued.
        if ev == .intBegan, !before.front, before.ghost.live, !before.world.guestSuspended {
            let owed = !after.outstanding.isEmpty && after.world.assertions.contains(.mediaQuiesce)
            if !after.world.guestSuspended, !owed { after.fail("I8: a background interruption did not quiesce") }
        }

        // I10 at the edge, from the history alone: the guest is kept for
        // media that plays (sound reaches the output of a session that plays),
        // unless something owed to the session, a pause for space or a call
        // that stands ends it. The machine's phase after the edge is not
        // consulted; its effects are: no quiesce asked, none owed.
        if ev == .enterBackground, before.front, before.ghost.live, before.env.mode == .media, !before.world.spacePauser,
           !before.ghost.callStands,
           before.ghost.keeps(at: before.now), let frame = before.ghost.frame, frame.playing, before.ghost.askedEnd != frame.package,
           !before.ghost.debts.contains(where: { $0.package == frame.package }) {
            let quiesced = effects.contains { if case .quiesce = $0 { true } else { false } }
                || after.world.assertions.contains(.mediaQuiesce)
            if quiesced { after.fail("I10: the edge quiesced a guest whose media plays") }
        }

        // R1: a frame of an earlier run is not current.
        if ev == .staleFrame {
            if !effects.isEmpty || machine.media != before.machine.media { after.fail("R1: a stale frame was taken") }
        }
        // R3: a resume of an earlier run only arrives.
        if ev == .oldResumeReturns {
            if !effects.isEmpty || machine.run != before.machine.run || machine.interruption != before.machine.interruption {
                after.fail("R3: a resume of an earlier run changed the state")
            }
        }
        // N8: a Pause or Stop leaves nothing for an interruption's end to do.
        if ev == .cmdPause || ev == .cmdStop {
            if case .none = machine.interruption {} else { after.fail("N8: a Pause or Stop left a recovery") }
        }
        // D6: a guest that starts behind the edge is paused at once.
        if ev == .start, !before.front, !before.ghost.live {
            if !after.world.guestSuspended { after.fail("D6: a guest started behind the edge is not paused") }
        }
    }

    private static func isUserCommand(_ ev: Ev) -> Bool {
        switch ev {
        case .cmdPlay, .cmdToggle: true
        default: false
        }
    }

    private static func checkAutomaticPlay(_ sim: inout Sim, dispatches: [(AndroidMediaOp, String)], cause: String) {
        guard let play = dispatches.first(where: { $0.0 == .play }) else { return }
        let ghost = sim.ghost
        // The person's Play that waited in a wake goes out as it is: it is
        // spent, and so is any recovery that waited behind it.
        if ghost.userPlay {
            sim.ghost.consumePlay()
            return
        }
        defer { sim.ghost.consumePlay() }
        if !ghost.endedYes { sim.fail("I6: Play (\(cause)) with no interruption end that advised resuming") }
        if ghost.cancelSinceBegan { sim.fail("I5: Play (\(cause)) after a Pause, a Stop or a route loss") }
        if !sim.observed.paused { sim.fail("D2: Play (\(cause)) for an interruption that paused nothing") }
        if ghost.frame?.package != play.1 || ghost.beganPackage != play.1 || ghost.selectedOtherSinceBegan {
            sim.fail("R5: Play (\(cause)) to \(play.1), the session that was interrupted was \(ghost.beganPackage ?? "none")")
        }
        if sim.now - ghost.endedAt > Ghost.recoveryAge {
            sim.fail("I9: Play (\(cause)) \(sim.now - ghost.endedAt) s after the interruption ended")
        }
        // A Play is for a card that stands: kept, or held by the interruption
        // that paused it (however long that lasted: playback resumes whenever
        // the system says it should, in front or behind the edge).
        if !ghost.cardKept(for: play.1, at: sim.now) {
            sim.fail("I9: Play (\(cause)) with the card of \(play.1) expired")
        }
    }

    /// A guest paused behind the edge wakes only for a session whose card is
    /// kept (I14).
    private static func checkWake(_ sim: inout Sim, before: Sim, effects: [Sim.M.Effect]) {
        // A resume asked of a suspended guest while the application stays
        // behind the edge is a wake (the return to the front is not).
        guard effects.contains(where: { if case .resumeGuest = $0 { return true }; return false }),
              !before.front, !sim.front, before.world.guestSuspended
        else { return }
        guard let package = sim.ghost.frame?.package, before.ghost.cardKept(for: package, at: before.now) else {
            sim.fail("I14: the guest was woken for a session whose card is not kept")
            return
        }
    }

    // MARK: State invariants

    /// Whether a look that waits on the sound window has a window to wait on:
    /// the stream stopped within it (the look comes a little after it ends), or
    /// the look is overdue, which a process that ran late leaves.
    private static func recheckHasItsWindow(_ sim: Sim) -> Bool {
        if let due = sim.world.timers[.outputRecheck]?.due, due <= sim.now { return true }
        return sim.ghost.windowPending(at: sim.now - BackgroundMediaMachine.recheckSlack)
            || liftStands(sim, at: sim.now - BackgroundMediaMachine.recheckSlack)
    }

    /// Whether the person's Play still lifts the throttle at `time`: the look
    /// that ends the lift comes a little after its bound.
    private static func liftStands(_ sim: Sim, at time: Double) -> Bool {
        sim.observed.liftUntil.map { time <= $0 } ?? false
    }

    static func checkState(_ sim: inout Sim) {
        let m = sim.machine
        let w = sim.world
        func fail(_ text: String) { sim.violations.append(text) }

        if m.run.isTerminated {
            // Nothing is asked of a guest that will exit, and nothing waits.
            if !m.armedTimers.isEmpty { fail("I12: timers after terminate") }
            if !w.assertions.isEmpty { fail("I12: assertions after terminate") }
            return
        }
        // I1, I3.
        if w.gpuHeld != m.gpuHeld { fail("I1: the hold is \(w.gpuHeld), the state says \(m.gpuHeld)") }
        if m.audio != w.audio { fail("I3: the machine's audio level is not the one set") }
        // I17: what the output was told of the guest's session is the
        // machine's, and it is told paused only in the Keep media playing mode
        // and only while the guest's own session says it does not play.
        if w.mediaPaused != m.mediaPaused { fail("I17: the output's word and the state disagree") }
        if w.mediaPaused && w.audio != .media { fail("I17: the session is said paused outside the media mode") }
        if w.mediaPaused && sim.env.mode != .media { fail("I17: the session is said paused in the mode \(sim.env.mode)") }
        if w.mediaPaused, m.media.session?.isPlaying != false {
            fail("I17: the session is said paused while it says it plays")
        }
        if m.audio != m.desiredAudio { fail("I3: the audio level \(m.audio) is not \(m.desiredAudio)") }
        // And the level is the one the world's own facts call for: front in
        // front or with no guest; behind the edge for media while the guest
        // runs, paused once it is suspended or its quiesce is owed.
        let expectedAudio: AudioBackground = !sim.ghost.live || sim.front ? .front
            : (w.guestSuspended || w.assertions.contains(.mediaQuiesce) ? .paused : .media)
        if w.audio != expectedAudio { fail("I3: the audio level is \(w.audio), the world's facts say \(expectedAudio)") }
        // The state and the effects agree on whether the guest is suspended:
        // a state that says paused with no quiesce asked of the runtime, or
        // that keeps or runs the guest while it is suspended, is wrong.
        switch m.run {
        case .backgroundPaused(.none, let resuming, let owed):
            if resuming == 0, owed == nil, !w.guestSuspended { fail("the state says the guest is paused, and nothing suspended it") }
        case .backgroundMedia(_, let resuming):
            if resuming == 0, w.guestSuspended { fail("the state keeps the guest running, and it is suspended") }
        case .foreground(.awake, .none):
            if w.guestSuspended { fail("the state runs the guest in front, and it is suspended") }
        default:
            break
        }
        // The microphone.
        if w.micClosed != m.microphoneClosed { fail("mic: the effects and the state disagree") }
        if m.microphoneClosed {
            switch m.run {
            case .backgroundMedia, .backgroundWaking, .backgroundKept: break
            case .backgroundPaused: break
            // The microphone opens when the resume that brings the guest back
            // returns; the awake state below is the one that must have it.
            case .foreground(.resuming, .none): break
            // A guest paused for space in front has its screen and microphone
            // given back when the person resumes it.
            case .foreground(_, .paused): break
            default: fail("mic closed in \(m.run)")
            }
        }
        // I12: hygiene.
        let armed = m.armedTimers
        if Set(armed.keys) != Set(w.timers.keys) { fail("timers: the state says \(armed.keys), the effects \(w.timers.keys)") }
        for (kind, token) in armed where w.timers[kind]?.token != token { fail("timer \(kind) has a different token") }
        switch m.run {
        case .noGuest, .foreground, .terminated:
            if !armed.isEmpty { fail("I12: timers \(armed.keys) in \(m.run)") }
            if !w.assertions.isEmpty { fail("I12: assertions \(w.assertions) in \(m.run)") }
        case .backgroundMedia(let grace, _):
            for kind in armed.keys where kind != .grace && kind != .outputRecheck && kind != .pauseDeadline { fail("I12: timer \(kind) in backgroundMedia") }
            if w.assertions.contains(.mediaRemote) || w.assertions.contains(.mediaQuiesce) { fail("I12: a remote or interruption assertion in backgroundMedia") }
            switch grace {
            case .keeping:
                if armed[.grace] != nil || w.assertions.contains(.mediaGrace) { fail("I10: a grace while keeping") }
            case .inGrace(let lossAt, let duration, _):
                if armed[.grace] == nil || !w.assertions.contains(.mediaGrace) { fail("I10: a grace without its timer or assertion") }
                // A grace that a changed session shortens past now ends at once.
                if let due = w.timers[.grace]?.due, abs(due - max(lossAt + duration, sim.now)) > 1e-6, due >= sim.now {
                    fail("R11/I10: the grace ends at \(due - lossAt) s after the loss, not \(duration)")
                }
                if duration > 25 { fail("I10: a grace of \(duration) s") }
                // Only the throttle waits on a grace's sound window.
                if armed[.outputRecheck] != nil, !recheckHasItsWindow(sim) {
                    fail("I10: a recheck in a grace that no sound window waits in")
                }
            }
        case .backgroundKept(let kept, _):
            for kind in armed.keys where kind != .windowStart && kind != .pauseDeadline && kind != .outputRecheck {
                fail("I12: timer \(kind) in backgroundKept")
            }
            if armed[.outputRecheck] != nil, kept != .window || !recheckHasItsWindow(sim) {
                fail("I12: a recheck in a window that no sound window waits in")
            }
            if (armed[.windowStart] != nil) != (kept == .awaitingWindow) { fail("I12: the window's timer and its state disagree") }
            if w.assertions.contains(.window) != (kept == .awaitingWindow) { fail("I12: the window's assertion and its state disagree") }
            if w.assertions.contains(.mediaGrace) || w.assertions.contains(.mediaRemote) || w.assertions.contains(.mediaQuiesce) {
                fail("I12: a media assertion in backgroundKept")
            }
        case .backgroundWaking(let stage, _, _, _):
            for kind in armed.keys where kind != .remoteStartWait { fail("I12: timer \(kind) in backgroundWaking") }
            if !w.assertions.contains(.mediaRemote) { fail("I12: no remote assertion while waking") }
            if w.assertions.contains(.mediaGrace) || w.assertions.contains(.mediaQuiesce) { fail("I12: a grace or quiesce assertion while waking") }
            if case .waitingForOutput = stage {
                if armed[.remoteStartWait] == nil { fail("I12: waiting for output with no wait timer") }
            } else if armed[.remoteStartWait] != nil { fail("I12: a wait timer while resuming") }
        case .backgroundPaused(_, _, let owed):
            for kind in armed.keys where kind != .interruptionSettle { fail("I12: timer \(kind) in backgroundPaused") }
            if let owed {
                // A quiesce owed to a resume that is outstanding keeps the
                // process scheduled until it is issued (I8, I10).
                if w.assertions.isEmpty {
                    fail("I8/I10: a quiesce owed (\(owed.reason)) with no assertion keeping the process scheduled")
                }
            } else if !w.assertions.isEmpty {
                fail("I12: assertions \(w.assertions) in backgroundPaused with no quiesce owed")
            }
        }
        // Settle timer and its state go together.
        if case .settlingBackground = m.interruption {
            if armed[.interruptionSettle] == nil { fail("I12: settling with no timer") }
            if case .backgroundPaused(.none, _, _) = m.run {} else { fail("settling outside backgroundPaused") }
        } else if armed[.interruptionSettle] != nil { fail("I12: a settle timer with nothing settling") }
        if case .awaitingForegroundResume = m.interruption {
            if case .foreground(.resuming, _) = m.run {} else { fail("I6: awaiting a resume outside the foreground resume") }
        }
        // I10: behind the edge the rule decides, and holds a bound. The rule
        // is restated from the history: sound reaches the output, or reached
        // it within the window. A look that is overdue (a late timer) may not
        // have happened yet.
        if case .backgroundMedia(let grace, _) = m.run {
            // The look comes a little after the sound window ends
            // (`recheckSlack`): the verdict may lag that long.
            let keeps = sim.ghost.keeps(at: sim.now - BackgroundMediaMachine.recheckSlack)
            let overdue = w.timers.values.contains { $0.due <= sim.now }
            switch grace {
            case .keeping:
                if !keeps, !overdue { fail("I10: keeping on a verdict that refuses") }
                if case .stopped = m.media.output.stream, armed[.outputRecheck] == nil { fail("I10: a stopped stream and no look") }
            case .inGrace:
                // A grace is entered by an input at `now` that judges the
                // verdict itself, not by the look that comes after the slack.
                if sim.ghost.keeps(at: sim.now) { fail("I10: in a grace on a verdict that holds") }
            }
        }
        // I17: behind the edge the vCPUs run at background priority while
        // nothing is heard and at full speed while sound reaches the output,
        // restated from the history; a look that is overdue (a late timer) may
        // not have happened yet. Everywhere else they are not throttled.
        switch m.run {
        case .backgroundMedia, .backgroundKept(.window, _):
            let overdue = w.timers.values.contains { $0.due <= sim.now }
            if w.throttle != m.throttled { fail("I17: the effects and the state disagree on the throttle") }
            if w.throttle, sim.ghost.heard(at: sim.now) { fail("I17: the vCPUs are throttled while sound reaches the output") }
            if w.throttle, liftStands(sim, at: sim.now) { fail("I17: the vCPUs are throttled for the lift of the person's Play") }
            if !w.throttle, !sim.ghost.heard(at: sim.now - BackgroundMediaMachine.recheckSlack), !overdue,
               !liftStands(sim, at: sim.now - BackgroundMediaMachine.recheckSlack) {
                fail("I17: the vCPUs run at full speed while nothing is heard")
            }
        default:
            if w.throttle || m.throttled { fail("I17: throttled in \(m.run)") }
        }
        // Resumes outstanding are the runtime's, and bounded (D8).
        let outstanding = sim.outstanding.count
        if sim.ghost.live, m.resumesInFlight != outstanding { fail("resumes: the state says \(m.resumesInFlight), \(outstanding) are outstanding") }
        if !sim.ghost.live, m.resumesInFlight != 0 { fail("resumes counted with no guest") }
        if m.resumesInFlight > BackgroundMediaMachine.resumeBound { fail("D8: \(m.resumesInFlight) resumes outstanding") }
        if case .backgroundPaused(_, let resuming, let owed?) = m.run, resuming == 0 { fail("a quiesce owed with no resume outstanding: \(owed.reason)") }
        // Space.
        if w.spacePauser != m.isSpacePaused {
            // A pause that the pauser ended itself (settle returned running) is
            // fed back as `.spacePauseRunning`; until then they may differ.
            if !(m.isSpacePaused && !w.spacePauser) { fail("space: the pauser says \(w.spacePauser), the state \(m.isSpacePaused)") }
        }
        // I13 and the marker and the clock.
        switch m.run {
        case .foreground(.awake, .none):
            if w.marker { fail("the marker stays armed with the guest awake in front") }
            if w.clockPaused { fail("the run clock stops with the guest awake in front") }
            if m.screenTurnedOff { fail("I13: the screen is left off in front") }
        case .noGuest(true, _):
            if w.marker { fail("the marker stays armed in front with no guest") }
        case .backgroundPaused(.none, _, _):
            if !w.clockPaused { fail("the run clock runs with the guest paused") }
        case .foreground(.resuming, .none):
            if !w.clockPaused { fail("the run clock runs while the guest resumes") }
        default:
            break
        }
        // The card and the verdict read one state (I14).
        if m.media.session != nil, sim.ghost.live, let frame = sim.ghost.frame {
            // What plays is a session that says so with sound at the output
            // (the history's own windows); the rate is 1 unless it waits.
            let playing = sim.ghost.sounds(at: sim.now)
            let rate: Double = playing && frame.rate != 0 ? 1 : 0
            if let plan = NowPlayingPlan.make(state: m.media, mode: .media, now: sim.now) {
                if (plan.playback == .playing) != playing { fail("I14: the card and the state disagree on playing") }
                if plan.rate != rate { fail("I14: the card's rate is \(plan.rate), not \(rate)") }
            } else if playing, MediaRule.mediaRefusal(of: m.media.session!) == nil {
                // Sound reaches the output of a session that is local media:
                // it has its card, whatever the machine's own classifier says.
                fail("I14: the history says \(frame.package) plays, and no card is offered")
            }
        }
        // And the card is the history's: sound that reached the output, of the
        // session that still has it.
        if let session = m.media.session, sim.ghost.live, MediaRule.mediaRefusal(of: session) == nil {
            let kept = m.media.cardIsKept(at: sim.now)
            let expected = sim.ghost.cardKept(for: session.package, at: sim.now)
            // A card is never kept that the history never sounded (the model's
            // windows differ by the sound window at most).
            if kept, !expected, !sim.ghost.sounds(at: sim.now) { fail("I14: a card kept for \(session.package) that the history says is gone") }
            // And the other way: sound that reached the output of this
            // session within the retention (less the sound window the two
            // windows may differ by) leaves its card kept.
            let stands = sim.ghost.cardPackage == session.package
                && sim.now - sim.ghost.cardAt <= Ghost.cardRetention - Ghost.soundWindow
            if stands, !kept { fail("I14: the card of \(session.package) is gone, and the history says it sounded \(sim.now - sim.ghost.cardAt) s ago") }
        }
        // I11: a position that does not advance stands still.
        if let position = m.media.position, !position.isAdvancing {
            if let a = m.media.positionSeconds(at: sim.now), let b = m.media.positionSeconds(at: sim.now + 1_000), a != b {
                fail("I11: a position that does not advance moved")
            }
        }
        checkDebts(&sim)
    }

    /// What an input made owed is delivered when the guest can be asked, and
    /// no guest is kept running behind the edge with it still owed (D3, D4,
    /// D7, I7, Opus must-fix 1).
    private static func checkDebts(_ sim: inout Sim) {
        let m = sim.machine
        guard sim.env.mode == .media, let frame = sim.ghost.frame, frame.playing else { return }
        for debt in sim.ghost.debts where debt.package == frame.package {
            if debt.deliverable(by: frame), sim.askable {
                sim.fail("D3/D4/I7: a Pause owed to \(debt.package) (\(debt.kind)) was not delivered though the guest can be asked")
            }
            // The guest runs behind the edge for the media: awake, with no
            // resume outstanding, no wake under way and no quiesce owed.
            let kept = !sim.front && sim.askable && !sim.world.assertions.contains(.mediaRemote)
                && !sim.world.assertions.contains(.mediaQuiesce)
            if kept {
                let carried = !debt.deliverable(by: frame) && debt.kind == .routeLoss && sim.now - debt.since <= carriedLossBound
                if debt.deliverable(by: frame) || carried {
                    sim.fail("D7/D3: the guest is kept running behind the edge with the end of \(debt.package) owed (\(debt.kind))")
                }
            }
        }
    }
}

extension BackgroundMediaMachine.RunState {
    var isTerminated: Bool {
        if case .terminated = self { return true }
        return false
    }
}

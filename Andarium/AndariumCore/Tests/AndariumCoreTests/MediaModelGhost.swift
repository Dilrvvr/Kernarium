// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
@testable import AndariumCore

// The history the oracles of `MediaModelTests` read.
//
// The ghost is kept by rules of its own from the inputs the world gave the
// machine (frames, audio events, commands, edges), and by nothing the machine
// decided: it classifies Android's states by its own table, keeps its own
// notion of who is running, and of when the card of a session ends. What the
// machine did (the effects it emitted) is the output the oracles judge, and it
// reaches the ghost only through `Debt`: a Pause that an input made owed, and
// that an output must deliver or supersede.

enum GhostClass {
    /// PLAYING, FAST_FORWARDING, REWINDING, BUFFERING, CONNECTING and the three
    /// SKIPPING_TO_*: Android's own table, restated.
    static func playing(_ state: Int) -> Bool { [3, 4, 5, 6, 8, 9, 10, 11].contains(state) }
    /// BUFFERING and CONNECTING.
    static func waiting(_ state: Int) -> Bool { state == 6 || state == 8 }
}

struct GhostFrame: Equatable {
    var package: String
    var state: Int
    var positionMs: Int64
    var updatedMs: Int64
    var offersPause: Bool
    var offersStop: Bool

    var playing: Bool { GhostClass.playing(state) }
    var waiting: Bool { GhostClass.waiting(state) }
    var rate: Double { playing && !waiting ? 1 : 0 }
    var deliverable: Bool { offersPause || offersStop }
}

/// A playback that an input ended and that an output owes the end of.
struct Debt: Equatable {
    enum Kind: Equatable { case routeLoss, interruption, person }
    /// What ends it: the operation asked, or either of the two for a route.
    enum Needs: Equatable { case pause, stop, either }
    var package: String
    var kind: Kind
    var needs: Needs
    var since: Double
    /// Nothing could deliver it when it arose: the session offered neither
    /// Pause nor Stop, so only the guest's quiesce ends the playback.
    var undeliverable: Bool

    /// Whether the frame the session shows now offers what the debt needs.
    func deliverable(by frame: GhostFrame) -> Bool {
        switch needs {
        case .pause: frame.offersPause
        case .stop: frame.offersStop
        case .either: frame.offersPause || frame.offersStop
        }
    }
}

/// What the history of inputs says, kept by different rules from the
/// machine's own.
struct Ghost {
    /// A guest was started and has not ended.
    var live = false
    var frame: GhostFrame?
    var renewedAt = -1e9
    /// When the guest last told its session: nil until it does, and again
    /// once the guest is suspended.
    var readAt: Double?
    var outputRunning = false
    var stoppedAt = -1e9
    /// When a stream stopped (not released) and so still sounds for a moment.
    var windowFrom = -1e9
    var silent = false
    var clock: (ms: Int64, at: Double)?
    // The position.
    var anchorMs: Double?
    var since = 0.0
    var advancing = false
    // What a person and an interruption owe.
    var personPaused = false
    var beganSinceStart = false
    /// A call, Siri or another app's audio has interrupted the session and
    /// has not ended: the machine does not keep a guest running into it.
    var callStands = false
    var cancelSinceBegan = false
    var endedYes = false
    var endedAt = -1e9
    var beganPackage: String?
    var selectedOtherSinceBegan = false
    /// The person's Play (or a command that wakes the guest) waits in a wake
    /// behind the edge: it has not gone out and has not been withdrawn by a
    /// quiesce, the return to the front or the person's own Pause.
    var userPlay = false
    /// The package whose media sounded last, and when: its card.
    var cardPackage: String?
    var cardAt = -1e9
    var debts: [Debt] = []
    /// The session that an interruption or a route loss was sent a Pause for,
    /// and that has gone on playing since: the Pause went out, and nothing
    /// says it was obeyed.
    var askedEnd: String?
    /// The session an interruption that paused it still holds (its claim and
    /// its card stand for as long as the interruption does), and whether the
    /// interruption ended advising to resume while it held it.
    var held: String?
    var heldAtEnd = false
    /// A Play that an interruption's end sent behind the edge, and when: the
    /// session is about to play until the output answers or `playWait` ends.
    var playSent: (package: String, at: Double)?
    /// The last Play or Pause the machine sent or kept waiting in a wake, with
    /// the state of the session it saw then (`seen`, of `package`), until a
    /// frame of another session, or one that leaves the state it asked for or
    /// contradicts it (`answered`: the session already moved to it) or
    /// `commandBound` passes: a Toggle meanwhile asks for the opposite of it.
    var sentTransport: (plays: Bool, at: Double, seen: Bool?, package: String?, answered: Bool)?

    static let duration = 3_600_000.0
    static let soundWindow = 3.0
    /// How long what the guest last told of its session stands.
    static let readingLifetime = 40.0
    static let cardRetention = 600.0
    /// How old the end of an interruption may be when its Play is sent.
    static let recoveryAge = 5.0
    /// How long a woken guest has to start the output of the Play it was woken
    /// for.
    static let playWait = 8.0
    /// How long a command stands for what the session will do.
    static let commandBound = 2.0

    func positionMs(at now: Double) -> Double? {
        guard let anchorMs else { return nil }
        guard advancing else { return anchorMs }
        return min(max(anchorMs + max(now - since, 0) * 1000, 0), Self.duration)
    }

    /// Whether a Toggle at `now` finds the session playing: what was last
    /// asked of it, while that stands, else the sound that reaches the output.
    func togglePlays(at now: Double) -> Bool {
        if let sentTransport, max(now - sentTransport.at, 0) <= Self.commandBound { return sentTransport.plays }
        return sounds(at: now) && frame?.playing == true
    }

    /// Whether the history says the media plays on current evidence.
    func evidence(at now: Double) -> Bool {
        guard live, let frame, frame.playing else { return false }
        // A silent output masks the evidence; a session that waits with no
        // stream running is silent as a matter of course and keeps its wait.
        if silent && (!frame.waiting || outputRunning) { return false }
        if outputRunning { return true }
        let bound = frame.waiting ? 25.0 : 10.0
        return now - renewedAt <= bound || now - stoppedAt <= bound
    }

    /// Whether a Play sent behind the edge still waits for its output, of the
    /// session it was sent to: the Play of one session says nothing of the
    /// playback of another that was selected since.
    func playPending(at now: Double) -> Bool {
        guard live, !outputRunning, let playSent, frame?.package == playSent.package else { return false }
        return now - playSent.at <= Self.playWait
    }

    /// A Play that went out (an interruption's end, or the person's) is
    /// spent: it ends the recovery that waited for it, and what the person's
    /// Play had waiting. A second Play needs a second end.
    mutating func consumePlay() {
        userPlay = false
        endedYes = false
        held = nil
        heldAtEnd = false
    }

    /// What an interruption pauses: the media that plays on current evidence,
    /// and the playback a Play behind the edge has asked for and not yet
    /// started.
    func pausable(at now: Double) -> Bool { evidence(at: now) || playPending(at: now) }

    /// Whether sound reaches the output at `now`.
    func sounds(at now: Double) -> Bool {
        guard live, let frame, frame.playing, !silent else { return false }
        return outputRunning || now - windowFrom <= Self.soundWindow
    }

    /// Whether a stream that stopped is still inside its sound window at
    /// `now`, with the output not silent.
    func windowPending(at now: Double) -> Bool {
        live && !silent && !outputRunning && now - windowFrom <= Self.soundWindow
    }

    /// Whether sound reaches the output at `now`, whichever session plays or
    /// none: a stream that runs, or stopped within the sound window, and the
    /// output not silent. What the vCPUs' priority follows.
    func heard(at now: Double) -> Bool {
        guard live, !silent else { return false }
        return outputRunning || now - windowFrom <= Self.soundWindow
    }

    /// Whether the guest told its session within the reading's lifetime.
    func readingStands(at now: Double) -> Bool {
        guard let readAt else { return false }
        return now - readAt <= Self.readingLifetime
    }

    /// Whether the rule keeps the guest running at `now`: sound reaches the
    /// output of the session that plays, on a reading that stands.
    func keeps(at now: Double) -> Bool { sounds(at: now) && readingStands(at: now) }

    /// Whether the session `package` still has its card at `now`.
    func cardKept(for package: String, at now: Double) -> Bool {
        if held == package { return true }
        if heldAtEnd, endedYes, frame?.package == package { return true }
        return cardPackage == package && now - cardAt <= Self.cardRetention + Self.soundWindow + 0.5
    }
}

// MARK: Following the inputs

extension Sim {
    /// Whether the guest's own sound counts: a guest lives and its processes
    /// are not suspended. The level is the world's, built from the effects
    /// that suspend and resume the guest and the inputs that start a kernel;
    /// no state of the machine is read.
    static func audible(_ sim: Sim) -> Bool {
        sim.ghost.live && !sim.world.guestSuspended
    }

    /// How many Plays wait in a wake's queue.
    static func waitingPlays(_ run: M.RunState) -> Int {
        guard case .backgroundWaking(.resuming(_, let queue, _, _), _, _, _) = run else { return 0 }
        return queue.filter { $0.command == .play }.count
    }

    /// Updates the history the oracles read, by rules of its own, and settles
    /// the debts against what the machine emitted.
    mutating func ghostAfter(_ input: M.Input?, event: Ev? = nil, before: Sim, effects: [M.Effect]) {
        let wasLive = before.ghost.live
        let liveBefore = Self.audible(before)
        // A route loss that nothing could end is carried for a short while.
        ghost.debts.removeAll { $0.undeliverable && $0.kind == .routeLoss && now - $0.since > Oracles.carriedLossBound }
        // Freeze the position at the instant of the event, and credit the
        // card for what sounded until now.
        if ghost.advancing, let ms = ghost.positionMs(at: now) { ghost.anchorMs = ms }
        ghost.advancing = false
        if before.ghost.sounds(at: now), let package = before.ghost.frame?.package {
            ghost.cardPackage = package
            ghost.cardAt = now
        }

        switch event {
        case .some(.aPlay), .some(.aBuffer), .some(.aPause), .some(.aSeek), .some(.aStopOnly), .some(.aNoActions),
             .some(.aTitle), .some(.aStamped), .some(.bPause), .some(.bPlay), .some(.noSession):
            if wasLive { ghostFrame(event!, live: liveBefore) }
        case .some(.started):
            if liveBefore { ghost.outputRunning = true }
        case .some(.stopped), .some(.released):
            if ghost.outputRunning {
                // Letting go of a silent stream is no sound that stopped.
                if !ghost.silent { ghost.stoppedAt = now }
                ghost.windowFrom = now
            } else if event == .released {
                // A release inside the window of a stream that stopped keeps
                // the stop's own time: the guest's recovery from an
                // underrun starts again inside it, and a late release does
                // not stretch it. Past the window there is none.
                if now - ghost.windowFrom > Ghost.soundWindow { ghost.windowFrom = -1e9 }
            }
            ghost.outputRunning = false
        case .some(.silence): ghost.silent = true
        case .some(.sound): ghost.silent = false
        case .some(.intBegan):
            ghost.callStands = true
            ghost.beganSinceStart = true
            ghost.cancelSinceBegan = ghost.personPaused
            ghost.endedYes = false
            ghost.beganPackage = ghost.frame?.package
            ghost.selectedOtherSinceBegan = false
            observed.paused = false
            if wasLive, before.env.mode == .media, before.ghost.pausable(at: before.now),
               let frame = ghost.frame, frame.offersPause {
                // An interruption pauses what plays on current evidence and
                // offers a Pause, whoever paused it before (the frame may not
                // have said so yet); what it may play again is another matter.
                ghost.debts.append(Debt(package: frame.package, kind: .interruption, needs: .pause, since: now, undeliverable: false))
                // What the interruption paused it holds, unless the person had.
                ghost.held = ghost.personPaused ? nil : frame.package
            } else if wasLive, before.env.mode == .media, before.ghost.pausable(at: before.now), let frame = ghost.frame {
                // A session that offers no Pause is paused by the quiesce of a
                // guest behind the edge; it is held all the same. In front
                // nothing could be sent, and the host wants it ended: the
                // next edge keeps nothing that still plays under the call.
                ghost.held = ghost.personPaused ? nil : frame.package
                if case .foreground(.awake, .none) = before.machine.run { ghost.askedEnd = frame.package }
            } else {
                // An interruption that overtakes an end still waiting inherits
                // its claim; one that begins with nothing to pause has none.
                // The person's Play that the interruption overtakes is what its
                // end plays (the machine arms it from the wake's queue).
                let waiting = before.ghost.heldAtEnd && before.ghost.endedYes
                if waiting {
                    ghost.held = before.ghost.frame?.package
                    // The claim it inherits stands on the Pause that was sent
                    // for the interruption whose end it overtook.
                    observed.paused = before.observed.paused
                } else if before.ghost.userPlay, !ghost.personPaused {
                    ghost.held = ghost.frame?.package
                } else {
                    ghost.held = nil
                }
            }
            ghost.heldAtEnd = false
        case .some(.intEndedYes):
            ghost.callStands = false
            if ghost.beganSinceStart {
                ghost.endedYes = true
                ghost.endedAt = now
            }
            // A second end changes nothing of a recovery already waiting.
            ghost.heldAtEnd = ghost.held != nil || (before.ghost.heldAtEnd && before.ghost.endedYes)
            ghost.held = nil
            // An interruption that ends advising to resume before its Pause
            // was sent paused nothing: what is still owed is not paid.
            ghost.debts.removeAll { $0.kind == .interruption }
        case .some(.intEndedNo):
            ghost.callStands = false
            ghost.endedYes = false
            ghost.held = nil
            ghost.heldAtEnd = false
        case .some(.routeLost):
            ghost.cancelSinceBegan = true
            if wasLive, before.ghost.evidence(at: before.now) {
                // The playback ended by the route is not an interruption's to
                // replay, until the session plays afresh.
                ghost.personPaused = true
            }
            if wasLive, before.env.mode == .media, before.ghost.evidence(at: before.now), let frame = ghost.frame {
                ghost.debts.append(Debt(package: frame.package, kind: .routeLoss, needs: .either, since: now, undeliverable: !frame.deliverable))
            }
        case .some(.cmdPause), .some(.cmdStop):
            ghost.personPaused = true
            ghost.cancelSinceBegan = true
            ghost.userPlay = false
            personDebt(mode: before.env.mode, stop: event == .cmdStop, audible: liveBefore)
        case .some(.cmdToggle):
            // What plays is sound that reaches the output: a silent one does
            // not, and a toggle then asks for the Play. (A Play pressed in
            // front goes out at once or goes nowhere: it waits only behind
            // the edge.)
            if before.ghost.togglePlays(at: before.now) {
                // A toggle of what plays asks for a Pause. Where the session
                // offers none, nothing is sent and nothing is paused: only
                // what waited for the media to play is cancelled.
                ghost.cancelSinceBegan = true
                if ghost.frame?.offersPause == true {
                    ghost.personPaused = true
                    ghost.userPlay = false
                    personDebt(mode: before.env.mode, stop: false, audible: liveBefore)
                }
            } else {
                ghost.askedEnd = nil
                ghost.personPaused = false
                ghost.userPlay = wasLive && !before.front
                ghost.debts.removeAll()
            }
        case .some(.cmdPlay):
            ghost.askedEnd = nil
            ghost.personPaused = false
            ghost.userPlay = wasLive && !before.front
            ghost.debts.removeAll()
        case .some(.cmdNext), .some(.cmdSkip):
            ghost.userPlay = wasLive && !before.front
        case .some(.enterForeground):
            // The wait of a woken guest for its output ends with the return,
            // and so does what waited in the wake.
            ghost.playSent = nil
            ghost.userPlay = false
        case .some(.enterBackground):
            // A recovery that waited for a foreground does not outlive it.
            if before.front { ghost.endedYes = false }
        case .some(.restart), .some(.end), .some(.start), .some(.terminate):
            let alive = event == .restart ? wasLive : event == .start
            // A restarted guest is still in the same call.
            let stands = event == .restart && ghost.callStands
            ghostReset()
            ghost.live = alive
            ghost.callStands = stands
        default:
            break
        }
        // What the machine sent says what the session will do next.
        for case .dispatch(let op, _) in effects {
            if op == .play {
                ghost.sentTransport = (true, now, ghost.frame?.playing, ghost.frame?.package, false)
            } else if op == .pause {
                ghost.sentTransport = (false, now, ghost.frame?.playing, ghost.frame?.package, false)
            }
        }
        // A Play that waits in the wake is what the session will do next, and
        // a Pause that cancelled it is what it will do instead.
        if event == .cmdPlay || event == .cmdToggle {
            let sentNow = effects.contains { if case .dispatch(.play, _) = $0 { true } else { false } }
            if !sentNow, Self.waitingPlays(machine.run) > Self.waitingPlays(before.machine.run) {
                ghost.sentTransport = (true, now, ghost.frame?.playing, ghost.frame?.package, false)
            }
        }
        if event == .cmdPause || event == .cmdStop
            || (event == .cmdToggle && before.ghost.togglePlays(at: before.now)),
           before.env.mode.passesMediaThrough,
           event == .cmdStop ? ghost.frame?.offersStop == true : ghost.frame?.offersPause == true,
           case .backgroundWaking(.resuming, _, _, _) = before.machine.run,
           case .backgroundWaking(.resuming, _, _, _) = machine.run {
            ghost.sentTransport = (false, now, ghost.frame?.playing, ghost.frame?.package, false)
        }
        // Who ends an interruption's claim: the person's command, the route,
        // and (in the frames) another session or a playback that begins afresh.
        switch event {
        case .some(.routeLost), .some(.cmdPause), .some(.cmdStop), .some(.cmdToggle), .some(.cmdPlay):
            ghost.held = nil
            ghost.heldAtEnd = false
        case .some(.enterBackground):
            // An edge ends the claim of a recovery that waited for the front
            // (a wake that already began carries its Play on).
            if before.front { ghost.heldAtEnd = false }
        default:
            break
        }
        // A guest that is not live plays nothing, and what it played is gone
        // with it; its frame says nothing new until the session changes.
        if liveBefore, !Self.audible(self) {
            ghost.outputRunning = false
            ghost.renewedAt = -1e9
            ghost.stoppedAt = -1e9
            ghost.windowFrom = -1e9
            ghost.readAt = nil
            ghost.sentTransport = nil
        }
        let moves = Self.audible(self) && ghost.frame.map { $0.rate != 0 } == true
            && ghost.outputRunning && !ghost.silent && ghost.anchorMs != nil
        if moves { ghost.advancing = true; ghost.since = now }
        if ghost.sounds(at: now), let package = ghost.frame?.package {
            ghost.cardPackage = package
            ghost.cardAt = now
        }
        // A Play that the machine sent for an interruption's end, behind the
        // edge, is a playback in flight; a guest that is quiesced, or one that
        // starts, ends, or restarts, has none.
        if event == .resumeReturns, !before.front, ghost.live {
            for case .dispatch(.play, let package) in effects { ghost.playSent = (package, now) }
        }
        settleDebts(effects)
        trackPlayLift(before: before, event: event, effects: effects)
    }

    /// What the person's own Play does to a guest that runs unseen for media,
    /// from what the machine sent: a Play that went to the guest lifts the
    /// vCPUs' throttle until an output starts or the bound passes, and restarts
    /// the grace that runs, once. The lift is the Play's own: no report of the
    /// session ends it. It ends with an output's start and with the run behind
    /// the edge; a grace is a new one when the rule failed again after it held,
    /// and keeps its start otherwise.
    private mutating func trackPlayLift(before: Sim, event: Ev?, effects: [M.Effect]) {
        // A new kernel has nothing of the old one's, and the output's start is
        // the sound that was awaited.
        if event == .started || event == .restart { observed.liftUntil = nil }
        guard case .backgroundMedia(_, _) = machine.run else {
            observed.liftUntil = nil
            observed.graceRestarted = false
            return
        }
        let sentPlay = (event == .cmdPlay || event == .cmdToggle)
            && effects.contains { if case .dispatch(.play, _) = $0 { true } else { false } }
        var restarts = false
        // A guest that keeps its media plays already, and a grace that is due
        // is left to end: the Play does nothing there. In a grace that runs, it
        // lifts the throttle unless the output runs and sounds, and restarts the
        // grace once.
        if sentPlay, case .backgroundMedia(.inGrace(let start, let lasts, _), _) = before.machine.run, now < start + lasts {
            if !(before.ghost.live && before.ghost.outputRunning && !before.ghost.silent) {
                observed.liftUntil = now + M.soundExpectedBound
            }
            restarts = !before.observed.graceRestarted
        }
        if sentPlay, case .backgroundMedia(.inGrace, _) = before.machine.run {
            // The grace's timer is armed again by the Play that restarts it,
            // and by no other.
            let armed = effects.contains { if case .armTimer(.grace, _, _, _) = $0 { true } else { false } }
            if armed != restarts {
                fail("G1: the person's Play \(armed ? "armed" : "did not arm") the grace's timer, and \(restarts ? "restarts" : "does not restart") the grace")
            }
        }
        switch (before.machine.run, machine.run) {
        case (.backgroundMedia(.inGrace(let start, let duration, _), _), .backgroundMedia(.inGrace(let after, let lasts, _), _)):
            let expected = restarts ? now : start
            if abs(after - expected) > 1e-9 {
                fail("G1: the grace began at \(after), not at \(expected) (\(restarts ? "the person's Play restarts it once" : "nothing restarts it"))")
            }
            if lasts != duration, restarts { fail("G1: a restarted grace changed its length") }
            if restarts { observed.graceRestarted = true }
        case (_, .backgroundMedia(.inGrace, _)):
            // A grace that begins: it has not been restarted.
            observed.graceRestarted = false
        default:
            observed.graceRestarted = false
        }
    }

    /// The person's Pause (or Stop) is owed where the session offers it.
    /// A guest that is paused already has nothing to pause.
    private mutating func personDebt(mode: BackgroundMode, stop: Bool, audible: Bool) {
        guard mode == .media, audible, let frame = ghost.frame, stop ? frame.offersStop : frame.offersPause else { return }
        ghost.debts.append(Debt(package: frame.package, kind: .person, needs: stop ? .stop : .pause, since: now, undeliverable: false))
    }

    /// What the machine emitted discharges the debts it pays: a Pause or Stop
    /// to the session, or the guest's own quiesce. A Pause nobody asked for is
    /// a violation (I4).
    private mutating func settleDebts(_ effects: [M.Effect]) {
        for effect in effects {
            switch effect {
            case .dispatch(let op, let package) where op == .pause || op == .stop:
                let asked = ghost.debts.filter { $0.package == package }
                if asked.isEmpty {
                    fail("I4: \(op) to \(package), which nothing asked to end")
                } else if !asked.contains(where: { op == .pause ? $0.needs != .stop : $0.needs != .pause }) {
                    // What a claim asks is the operation it names, or either
                    // for a route that nothing else could end.
                    fail("I4: \(op) to \(package), which asked for the other")
                }
                observed.paused = true
                if asked.contains(where: { $0.kind != .person }) { ghost.askedEnd = package }
                ghost.debts.removeAll { $0.package == package }
            case .dispatch(.play, let package):
                // A Play the host sends answers the Pause it asked for.
                if ghost.askedEnd == package { ghost.askedEnd = nil }
            case .quiesce, .beginSpacePauser:
                observed.paused = true
                ghost.askedEnd = nil
                ghost.debts.removeAll()
                ghost.playSent = nil
                // The guest that is suspended takes nothing more from its wake.
                ghost.userPlay = false
            default:
                break
            }
        }
    }

    mutating func ghostReset() {
        let alive = ghost.live
        ghost = Ghost()
        ghost.live = alive
    }

    mutating func ghostFrame(_ ev: Ev, live: Bool) {
        let frame = Frames.of(ev)!
        ghost.readAt = now
        guard let session = frame.session else {
            ghost.askedEnd = nil
            ghost.sentTransport = nil
            ghost.frame = nil
            ghost.anchorMs = nil
            ghost.renewedAt = -1e9
            ghost.cardPackage = nil
            ghost.debts.removeAll()
            ghost.held = nil
            ghost.heldAtEnd = false
            return
        }
        let old = ghost.frame
        let new = GhostFrame(
            package: session.package, state: session.state, positionMs: session.positionMs,
            updatedMs: session.updatedMs, offersPause: session.actions.contains(.pause),
            offersStop: session.actions.contains(.stop))
        if let uptime = frame.uptimeMs { ghost.clock = (uptime, now) }
        // Evidence is renewed by a frame that says something new: a session
        // that plays afresh, or one that newly waits (and the wait starts
        // then, whatever came before it).
        if old == nil || old!.package != new.package || !old!.playing || new.waiting != old!.waiting && new.waiting {
            // A guest that is not awake to be heard gives no evidence.
            if new.playing, live { ghost.renewedAt = now }
        }
        if let paused = ghost.frame?.package, paused != new.package || (!(old?.playing ?? false) && new.playing) {
            ghost.personPaused = false
        } else if old == nil || (!(old?.playing ?? false) && new.playing) {
            ghost.personPaused = false
        }
        // Selecting another session invalidates the card and ends what was
        // owed to the first.
        if let old, old.package != new.package || (!old.playing && new.playing) {
            ghost.held = nil
            ghost.heldAtEnd = false
        }
        if let old, old.package != new.package {
            ghost.cardPackage = nil
            ghost.debts.removeAll { $0.package == old.package }
            if ghost.beganSinceStart { ghost.selectedOtherSinceBegan = true }
        }
        ghost.debts.removeAll { $0.package == new.package && (!new.playing || !(old?.playing ?? false)) }
        // A session that no longer plays, another one, or one that plays
        // afresh, answered the Pause.
        if let asked = ghost.askedEnd, asked != new.package || !new.playing || !(old?.playing ?? false) {
            ghost.askedEnd = nil
        }
        ghost.frame = new
        // A frame of another session, or one that contradicts the Play or the
        // Pause that was sent once the session moved to it (or when the session
        // already was in that state), has answered it: a frame that carries
        // news of the state the host saw is no answer.
        if var sent = ghost.sentTransport {
            if new.package != sent.package {
                ghost.sentTransport = nil
            } else if new.playing == sent.plays {
                sent.answered = sent.answered || sent.seen != sent.plays
                ghost.sentTransport = sent
            } else if sent.answered || sent.seen == sent.plays {
                ghost.sentTransport = nil
            }
        }
        if session.positionMs < 0 {
            ghost.anchorMs = nil
            return
        }
        if frame.uptimeMs == nil, session.updatedMs > 0, ghost.anchorMs != nil, let old, old.package == new.package,
           old.state == new.state, old.positionMs == new.positionMs, old.updatedMs == new.updatedMs {
            return
        }
        var carry = 0.0
        if session.updatedMs > 0, new.rate != 0 {
            var reference: Int64?
            if let uptime = frame.uptimeMs { reference = uptime } else if let clock = ghost.clock {
                reference = clock.ms + Int64(min(max(now - clock.at, 0), 86_400) * 1000)
            }
            if let reference, reference > session.updatedMs {
                carry = min(Double(reference - session.updatedMs), 86_400_000)
            }
        }
        ghost.anchorMs = min(max(Double(session.positionMs) + carry * new.rate, 0), Ghost.duration)
    }
}

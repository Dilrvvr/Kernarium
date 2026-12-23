// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// The bounded model check of `BackgroundMediaMachine`.
//
// It runs the production value type, with no mock and no sleep, over every
// sequence of at most `ModelLimits.depth` events from a started guest in
// front, drawn from an alphabet of inputs (frames of Android's session,
// output and system audio events, lock screen commands, lifecycle edges,
// resumes that return and ones from an earlier run, a space pause, the
// passing of time that fires the timers that are due, a change of the mode).
// States are deduplicated on a projection of the machine and of the world
// the effects build (ages in buckets that cross every bound the rules have).
// After every transition it asserts the invariants of the design and a set of
// oracles that are computed from the history of inputs, not from the machine:
// the position (`Ghost`), whether the evidence that media plays is current,
// and what a person's Pause, a route loss and an interruption owe.
//
// A violation prints the shortest sequence that reaches it. A sequence that
// has once been found is kept as a named test (`MediaModelFoundTests`).

// MARK: Limits

enum ModelLimits {
    /// The longest sequence of events explored.
    static var depth: Int { Int(ProcessInfo.processInfo.environment["MEDIA_MODEL_DEPTH"] ?? "") ?? 6 }
    /// A guard: the number of distinct states at which the exploration stops.
    static let stateCap = 3_000_000
}

// MARK: Events

enum Ev: Int, CaseIterable {
    // Android's session, as the bridge reports it.
    case aPlay, aBuffer, aPause, aSeek, aStopOnly, aNoActions, aTitle, aStamped, bPause, bPlay, noSession, staleFrame
    // The host's audio output and the system's.
    case started, stopped, released, silence, sound, intBegan, intEndedYes, intEndedNo, routeLost
    // The lock screen.
    case cmdPlay, cmdPause, cmdStop, cmdToggle, cmdNext, cmdSkip
    // The application and the guest.
    case resign, enterBackground, enterForeground, resumeReturns, oldResumeReturns, restart, end, start
    case beginSpace, spaceRunning, resumeSpace, spaceRetry, terminate
    // Time, and what is not an event of the world.
    case wait06, wait4, wait15, wait700, staleTimer, modePause, modeMedia
    // A process that ran late: time passes and the timers that came due wait
    // for the next look (`fireDue`, or any wait).
    case suspend15, suspend700, fireDue
}

// MARK: The world the effects build and the history the oracles read

/// What the machine did that the oracles judge, kept apart from the inputs.
struct Observed {
    /// A Pause or Stop was sent, or the guest quiesced, since the last
    /// interruption began.
    var paused = false
    /// Until when the vCPUs of a guest kept for media run at full speed for the
    /// person's Play that was sent to it: that Play's time and the lift's
    /// bound, until an output starts or the run leaves the media mode.
    var liftUntil: Double?
    /// The person's own Play has restarted the grace that runs.
    var graceRestarted = false
}

struct World {
    var gpuHeld = false
    var trim = false
    var throttle = false
    /// The vCPUs run at the user-initiated quality of service.
    var boost = false
    var micClosed = false
    var audio = AudioBackground.front
    /// What the output was last told about the kept card.
    var mediaPaused = false
    var display = true
    var assertions: Set<BackgroundMediaMachine.AssertionKind> = []
    var timers: [BackgroundMediaMachine.TimerKind: (token: Int, due: Double)] = [:]
    var marker = false
    var clockPaused = false
    var spacePauser = false
    /// Whether the guest's processes are physically suspended: set by the
    /// effects that suspend it (a quiesce, the space pauser's begin), cleared
    /// when a resume is asked of it, a new kernel starts, or the pauser reports
    /// that it left the guest running. The machine is never asked.
    var guestSuspended = false
}

// MARK: The frames

enum Frames {
    static let a = "com.example.a"
    static let b = "com.example.b"
    static let full: MediaActions = [.play, .pause, .stop, .skipToNext]
    static let seeking: MediaActions = [.play, .pause, .stop, .seekTo]

    static func session(
        _ package: String, _ state: Int, actions: MediaActions = full, positionMs: Int64 = 30_000,
        updatedMs: Int64 = 0, title: String = "t"
    ) -> MediaSession {
        MediaSession(
            package: package, state: state, positionMs: positionMs, speed: 1, updatedMs: updatedMs,
            actions: actions, usage: 1, playbackType: MediaSession.localPlayback, title: title,
            durationMs: 3_600_000, source: .bridge)
    }

    static func of(_ ev: Ev) -> (session: MediaSession?, uptimeMs: Int64?)? {
        switch ev {
        case .aPlay: return (session(a, AndroidPlayback.playing), nil)
        case .aBuffer: return (session(a, AndroidPlayback.buffering), nil)
        case .aPause: return (session(a, AndroidPlayback.paused), nil)
        case .aSeek: return (session(a, AndroidPlayback.playing, actions: seeking, positionMs: 60_000), nil)
        case .aStopOnly: return (session(a, AndroidPlayback.playing, actions: [.stop]), nil)
        case .aNoActions: return (session(a, AndroidPlayback.playing, actions: []), nil)
        case .aTitle: return (session(a, AndroidPlayback.playing, positionMs: 10_000, updatedMs: 500, title: "t2"), nil)
        case .aStamped: return (session(a, AndroidPlayback.playing, positionMs: 10_000, updatedMs: 500), 5_500)
        case .bPause: return (session(b, AndroidPlayback.paused), nil)
        case .bPlay: return (session(b, AndroidPlayback.playing), nil)
        case .noSession: return (nil, nil)
        case .staleFrame: return (session(a, AndroidPlayback.playing), nil)
        default: return nil
        }
    }
}

// MARK: The simulation

struct Sim {
    typealias M = BackgroundMediaMachine

    var machine = M()
    var env = M.Environment(mode: .media, run: MediaRunConditions(), displayActive: true)
    var now = 1_000.0
    var world = World()
    var ghost = Ghost()
    var observed = Observed()
    /// The guest run, as the world counts it: a frame carries the number it
    /// read before it read the guest.
    var runId = 0
    var outstanding: [Int] = []
    var orphans: [Int] = []
    var staleRun = -1
    /// The last token given to a frame of the bridge (`MediaSession.frame`).
    var lastFrame: UInt32 = 0
    var previous: Ev?
    var violations: [String] = []
    var trace: [Ev] = []
    var dispatched: [(AndroidMediaOp, String)] = []
    /// Whether the application is in front, from the lifecycle events alone.
    var front = true
    /// The application was told it will terminate: no lifecycle callback
    /// follows until a guest starts (the runtime does not know yet, and a
    /// guest that starts means the process lives on).
    var terminating = false
    /// Every effect, in order, for the tests that judge their order. Off in
    /// the search, which copies a `Sim` per state.
    var logEffects = false
    var effectLog: [M.Effect] = []
    /// For the tests of the oracles themselves: effects the next input's
    /// output is given besides what the machine emitted, so that an oracle is
    /// judged against an output it must refuse. Empty in the search.
    var injected: [M.Effect] = []

    /// Whether a guest is running that can be asked something: the history
    /// says it lives, the world's effects have not suspended it and no resume
    /// of it is outstanding.
    var askable: Bool { ghost.live && !world.guestSuspended && outstanding.isEmpty }

    /// A guest started and in front: the root of the exploration.
    static func started() -> Sim {
        var sim = Sim()
        _ = sim.feed(.guestDidStart)
        sim.runId = 1
        sim.ghost.live = true
        return sim
    }

    mutating func fail(_ message: String) { violations.append(message) }

    // MARK: Feeding the machine

    mutating func feed(_ input: M.Input) -> [M.Effect] {
        env.displayActive = world.display
        let before = machine
        let askableBefore = askable
        let spacePausedBefore = world.spacePauser
        // A new kernel runs; the inputs say so, not the machine.
        switch input {
        case .guestDidStart, .guestDidRestart, .guestDidEnd: world.guestSuspended = false
        default: break
        }
        // And its vCPUs have no priority policy: the effect is asked again.
        if case .guestDidRestart = input { world.throttle = false }
        var effects = machine.handle(input, env: env, at: now)
        if !injected.isEmpty {
            effects.insert(contentsOf: injected, at: 0)
            injected = []
        }
        if logEffects { effectLog += effects }
        absorb(effects, before: before, input: input, askableBefore: askableBefore, spacePausedBefore: spacePausedBefore)
        if case .guestDidEnd = input, world.boost { fail("I17: a raise outlived the guest") }
        // The page cache is trimmed with the measures, as before the raise: a
        // throttled or raised guest is trimmed, whatever the sound does.
        if world.throttle || world.boost, !world.trim { fail("I18: a throttled or raised guest is not trimmed") }
        return effects
    }

    /// The session the inputs have selected when this input is taken: the
    /// frame it carries, or the one the history holds.
    private func selectedPackage(by input: M.Input) -> String? {
        if case .mediaSession(let session, _, let run) = input, run == runId { return session?.package }
        return ghost.frame?.package
    }

    private mutating func absorb(
        _ effects: [M.Effect], before: M, input: M.Input, askableBefore: Bool, spacePausedBefore: Bool
    ) {
        for (index, effect) in effects.enumerated() {
            switch effect {
            case .holdGPU:
                if world.gpuHeld { fail("I1: holdGPU while held") }
                // A hold that follows the screen's going off in the same edge
                // is the hold that waits for quiet: the windows the screen
                // tears down are still finishing their requests. The key
                // alone is enough to tell, whether or not its wait was
                // emitted.
                let before = effects[..<index]
                if before.contains(.pressPowerKey) || before.contains(.waitDisplayOff) {
                    fail("I16: an immediate hold after the screen went off")
                }
                world.gpuHeld = true
            case .holdGPUWhenIdle:
                if world.gpuHeld { fail("I1: holdGPUWhenIdle while held") }
                // Its limit is the bound armed before anything can wait, and
                // the screen has been asked to go off before it lands.
                if !effects[..<index].contains(where: { if case .armGPUHold = $0 { true } else { false } }) {
                    fail("I16: a hold that waits for quiet with no bound armed")
                }
                // The screen as the edge found it: lit, and the key is
                // pressed and its wait comes before the hold; dark, and
                // neither is emitted (the key has toggled the world's display
                // by now, so the world's display is not the one to judge by).
                let before = effects[..<index]
                if env.displayActive == true {
                    guard let key = before.firstIndex(of: .pressPowerKey),
                        let wait = before.firstIndex(of: .waitDisplayOff), key < wait
                    else {
                        fail("I16: a hold that waits for quiet where the screen was not asked to go off")
                        world.gpuHeld = true
                        continue
                    }
                } else if before.contains(.pressPowerKey) || before.contains(.waitDisplayOff) {
                    fail("I16: a screen that was off already was asked to go off")
                }
                world.gpuHeld = true
            case .releaseGPU:
                if !world.gpuHeld { fail("I1: releaseGPU while not held") }
                world.gpuHeld = false
            case .quiesce, .beginSpacePauser:
                if world.trim || world.throttle || world.boost {
                    fail("I2: \(effect) while the guest is throttled, raised or trimmed")
                }
                world.guestSuspended = true
                if case .beginSpacePauser = effect { world.spacePauser = true }
                for kind in [M.AssertionKind.mediaGrace, .mediaRemote, .mediaQuiesce] where world.assertions.contains(kind) {
                    // A quiesce that is only now issued ends the assertion
                    // that waited for it.
                    // The assertion ends after the quiesce, in this list: it
                    // bridges until the guest is paused, and not past it.
                    let ends = effects[(index + 1)...].contains { $0 == .endAssertion(kind) }
                    if !ends { fail("I12: the \(kind) assertion outlives the quiesce") }
                }
            case .settleHost(let wait):
                // The host is settled for the end of a guest that was
                // suspended already, and the edge waits for it.
                if !world.guestSuspended { fail("I18: the host settled for the end of a guest that is not suspended") }
                if !wait { fail("I18: the host's settle for the end does not wait") }
            case .setTrim(let value): world.trim = value
            case .setThrottle(let value):
                if world.throttle == value { fail("redundant setThrottle(\(value))") }
                // The raise ends before the throttle holds the threads down.
                if value, world.boost { fail("I17: the throttle began while the vCPUs were raised") }
                world.throttle = value
            case .setBoost(let value):
                if world.boost == value { fail("redundant setBoost(\(value))") }
                // The raise is the lift of a guest that runs unseen under its
                // measures: never of a throttled guest, never without them.
                if value, world.throttle || !world.trim { fail("I17: a raise of a throttled guest or one with no measures") }
                world.boost = value
            case .setMicClosed(let value):
                if world.micClosed == value, !isRestartReapply(input) { fail("redundant setMicClosed(\(value))") }
                world.micClosed = value
            case .setAudio(let mode):
                // A run that starts in front says so, changed or not.
                if world.audio == mode, !(isRunStart(input) && mode == .front) { fail("redundant setAudio(\(mode))") }
                world.audio = mode
            case .setMediaPaused(let paused):
                if world.mediaPaused == paused { fail("redundant setMediaPaused(\(paused))") }
                if paused, world.audio != .media { fail("I17: the output was told the session is paused outside the media mode") }
                world.mediaPaused = paused
            // The model's world has no cushion: `MediaCushionPlanTests` and
            // `MediaCushionMachineTests` reach it.
            case .cushion: break
            case .pressPowerKey: world.display.toggle()
            case .waitDisplayOff: break
            // The model's world has no window: only the machine's own tests
            // (`PauseKeptTests`) reach a window or a task.
            case .stopWindow: break
            case .flush: break
            case .armGPUHold: break
            case .resumeGuest(let generation):
                outstanding.append(generation)
                world.guestSuspended = false
            case .wakeForSpaceRetry(let generation):
                // The pauser wakes the guest to suspend it again at once: it
                // stays the pauser's, and what it says in the meantime is
                // not the host's concern.
                outstanding.append(generation)
            case .resumeSpacePauser(let generation):
                outstanding.append(generation)
                world.guestSuspended = false
                world.spacePauser = false
            case .endSpacePauser: world.spacePauser = false
            case .armMarker: world.marker = true
            case .disarmMarker:
                if !world.marker { fail("disarm of a marker not armed") }
                world.marker = false
            case .pauseRunClock:
                if world.clockPaused { fail("pause of a clock paused") }
                world.clockPaused = true
            case .resumeRunClock:
                if !world.clockPaused { fail("resume of a clock running") }
                world.clockPaused = false
            case .beginAssertion(let kind):
                if world.assertions.contains(kind) { fail("assertion \(kind) begun twice") }
                world.assertions.insert(kind)
            case .endAssertion(let kind):
                if !world.assertions.contains(kind) { fail("assertion \(kind) ended but not held") }
                world.assertions.remove(kind)
            case .armTimer(let kind, let after, let token, _):
                if world.timers[kind] != nil { fail("timer \(kind) armed twice without a cancel") }
                world.timers[kind] = (token, now + after)
            case .cancelTimer(let kind):
                if world.timers[kind] == nil { fail("cancel of a timer not armed: \(kind)") }
                world.timers.removeValue(forKey: kind)
            case .dispatch(let op, let package):
                dispatched.append((op, package))
                if !env.mode.passesMediaThrough { fail("I4: dispatch in a mode that passes nothing") }
                if !env.run.allowsMedia { fail("I4: dispatch while the run forbids media") }
                if spacePausedBefore { fail("I4: dispatch to a guest paused for space") }
                if !ghost.live { fail("I4: dispatch with no guest") }
                // The guest can be asked when it was awake before the input or
                // is awake at the effect (the world's own level, in the
                // order the effects came): the resume that brings a woken
                // guest back makes it awake, and what it asks goes out then.
                if !(askableBefore || askable) {
                    fail("I4: dispatch while the guest cannot be asked (suspended \(world.guestSuspended), \(outstanding.count) resumes outstanding)")
                }
                if selectedPackage(by: input) != package { fail("I4: dispatch to a package that is not the session's") }
            }
        }
    }

    private func isRestartReapply(_ input: M.Input) -> Bool {
        if case .guestDidRestart = input { return true }
        return false
    }

    private func isRunStart(_ input: M.Input) -> Bool {
        if case .guestDidStart = input { return true }
        return false
    }

    // MARK: Time

    /// How often the reader tells the session while the guest's stream runs
    /// (`MediaReadScheduler.interval`).
    static let readInterval = 10.0

    /// When the reader tells the session next: it reads while the guest can be
    /// asked and a stream runs, ten seconds after its last word.
    private var nextReadDue: Double? {
        guard !terminating, askable, ghost.outputRunning, let session = machine.media.session, session.package.isEmpty == false,
              let readAt = machine.media.readAt else { return nil }
        return readAt + Self.readInterval
    }

    /// A frame the tool writes is a new frame for the host, whatever it says.
    mutating func stamped(_ session: MediaSession?) -> MediaSession? {
        guard var session else { return nil }
        lastFrame += 1
        session.frame = lastFrame
        return session
    }

    mutating func advance(by seconds: Double) {
        let target = now + seconds
        while true {
            let timer = world.timers.min(by: { $0.value.due < $1.value.due }).flatMap { $0.value.due <= target ? $0 : nil }
            if let read = nextReadDue, read <= target, timer == nil || read < timer!.value.due {
                now = max(now, read)
                let before = self
                // What the reader reads is the session as it stands: the bridge
                // writes a frame only when the session says something new, so
                // between frames it gives the frame it holds, with the position
                // that frame stated, and the host carries the position on.
                let session = machine.media.session
                let input = M.Input.mediaSession(session, uptimeMs: nil, guestRun: runId)
                let effects = feed(input)
                ghost.readAt = now
                ghostAfter(input, before: before, effects: effects)
                Oracles.check(.timerFired, before: before, after: &self, effects: effects)
                continue
            }
            guard let (kind, armed) = timer else { break }
            now = max(now, armed.due)
            world.timers.removeValue(forKey: kind)
            let before = self
            let effects = feed(.timer(kind, token: armed.token))
            ghostAfter(.timer(kind, token: armed.token), before: before, effects: effects)
            Oracles.check(.timerFired, before: before, after: &self, effects: effects)
        }
        now = target
    }

    // MARK: Applying one event

    /// Applies `ev`; false when the event is not possible in this state (a
    /// resume that is not outstanding cannot return).
    mutating func apply(_ ev: Ev) -> Bool {
        var before = self
        var effects: [M.Effect] = []
        switch ev {
        case .aPlay, .aBuffer, .aPause, .aSeek, .aStopOnly, .aNoActions, .aTitle, .aStamped, .bPause, .bPlay, .noSession:
            let frame = Frames.of(ev)!
            effects = feed(.mediaSession(stamped(frame.session), uptimeMs: frame.uptimeMs, guestRun: runId))
        case .staleFrame:
            guard staleRun >= 0 else { return false }
            let frame = Frames.of(ev)!
            effects = feed(.mediaSession(stamped(frame.session), uptimeMs: nil, guestRun: staleRun))
        case .started: effects = feed(.audio(.outputStarted))
        case .stopped: effects = feed(.audio(.outputStopped))
        case .released: effects = feed(.audio(.outputReleased))
        case .silence: effects = feed(.audio(.silence))
        case .sound: effects = feed(.audio(.sound))
        case .intBegan: effects = feed(.audio(.interruptionBegan))
        case .intEndedYes: effects = feed(.audio(.interruptionEnded(shouldResume: true)))
        case .intEndedNo: effects = feed(.audio(.interruptionEnded(shouldResume: false)))
        case .routeLost: effects = feed(.audio(.routeLost))
        case .cmdPlay: effects = feed(.remote(.play))
        case .cmdPause: effects = feed(.remote(.pause))
        case .cmdStop: effects = feed(.remote(.stop))
        case .cmdToggle: effects = feed(.remote(.togglePlayPause))
        case .cmdNext: effects = feed(.remote(.nextTrack))
        case .cmdSkip: effects = feed(.remote(.skipForward(seconds: 15)))
        case .resign:
            guard !terminating else { return false }
            effects = feed(.willResignActive)
        case .enterBackground:
            guard !terminating else { return false }
            front = false
            effects = feed(.didEnterBackground)
            if effects.contains(.waitDisplayOff) { effects += feed(.look) }
        case .enterForeground:
            guard !terminating else { return false }
            front = true
            effects = feed(.willEnterForeground)
        case .resumeReturns:
            guard !outstanding.isEmpty else { return false }
            let generation = outstanding.removeFirst()
            // The last resume returns: the guest runs, and the space pauser,
            // if it still holds the guest, suspends it again after a retry.
            if outstanding.isEmpty { world.guestSuspended = world.spacePauser }
            effects = feed(.resumeCompleted(generation: generation))
        case .oldResumeReturns:
            guard !orphans.isEmpty else { return false }
            effects = feed(.resumeCompleted(generation: orphans.removeFirst()))
        case .restart:
            // A guest reboots itself only while it runs (a resume that fails
            // to restore it comes back as a new kernel, and then it runs).
            guard ghost.live, !world.guestSuspended else { return false }
            staleRun = runId
            runId += 1
            effects = feed(.guestDidRestart)
            // The resumes asked of the old kernel are its own.
            orphans += outstanding
            outstanding = []
        case .end:
            guard ghost.live else { return false }
            staleRun = runId
            runId += 1
            effects = feed(.guestDidEnd)
            orphans += outstanding
            outstanding = []
        case .start:
            // A guest may start after the application was told it will
            // terminate: the runtime does not know yet.
            guard !ghost.live else { return false }
            terminating = false
            staleRun = runId
            runId += 1
            effects = feed(.guestDidStart)
            orphans += outstanding
            outstanding = []
        case .beginSpace:
            guard machine.canBeginSpacePause else { return false }
            effects = feed(.beginSpacePause)
        case .spaceRunning:
            guard world.spacePauser, machine.isSpacePaused else { return false }
            world.spacePauser = false
            world.guestSuspended = false
            effects = feed(.spacePauseRunning)
        case .resumeSpace:
            guard world.spacePauser, front, machine.canResumeFromSpacePause else { return false }
            effects = feed(.resumeFromSpacePause)
        case .spaceRetry:
            guard world.spacePauser, machine.canWakeForSpaceRetry else { return false }
            effects = feed(.spaceRetryWake)
        case .terminate:
            terminating = true
            effects = feed(.willTerminate)
            orphans += outstanding
            outstanding = []
        // What a wait leaves is judged from the state it ends in: the timers
        // that fired inside it (a Pause not obeyed, a stale reading) have
        // already changed the guest, and the history with it.
        case .wait06: advance(by: 0.6); effects = []; before = self
        case .wait4: advance(by: 4); effects = []; before = self
        case .wait15: advance(by: 15); effects = []; before = self
        case .wait700: advance(by: 700); effects = []; before = self
        case .suspend15: now += 15; effects = []
        case .suspend700: now += 700; effects = []
        case .fireDue: advance(by: 0); effects = []
        case .staleTimer: effects = feed(.timer(.grace, token: -1))
        // The setting is read at the next input, which here is a look.
        case .modePause:
            env.mode = .pause
            effects = feed(.look)
        case .modeMedia:
            env.mode = .media
            effects = feed(.look)
        }
        orphans = Array(orphans.suffix(2))
        trace.append(ev)
        ghostAfter(nil, event: ev, before: before, effects: effects)
        Oracles.check(.event(ev), before: before, after: &self, effects: effects)
        Oracles.checkState(&self)
        previous = ev
        return true
    }

}

// MARK: The explorer

struct ModelKey: Hashable {
    var text: String
}

enum Explorer {
    static func bucket(_ age: Double) -> Int {
        switch age {
        case ..<0.001: 0
        case ...3: 1
        case ...10: 2
        case ...25: 3
        case ...600: 4
        default: 5
        }
    }

    /// An age to a tenth of a second while it can still cross a bound the
    /// rules have (an evidence bound, the sound window, the card's retention),
    /// and one value past `cap`: where a step of 4 s matters, the key tells
    /// the histories apart.
    static func exact(_ age: Double, cap: Double) -> Int {
        age > cap ? -1 : Int((max(age, 0) * 10).rounded())
    }

    static func remaining(_ due: Double, _ now: Double) -> Int {
        switch due - now {
        case ..<0.001: 0
        case ...0.6: 1
        case ...3.1: 2
        case ...10.1: 3
        default: 4
        }
    }

    static func key(_ sim: Sim) -> ModelKey {
        let m = sim.machine
        var parts: [String] = []
        switch m.run {
        case .noGuest(let front, let held): parts.append("N\(front)\(held)")
        case .foreground(let resume, let space):
            switch resume {
            case .awake: parts.append("Fa\(space)")
            case .resuming(let n, _): parts.append("Fr\(n)\(space)")
            }
        case .backgroundPaused(let space, let n, let owed):
            parts.append("P\(space)\(n)\(owed.map { $0.reason } ?? "-")")
        case .backgroundMedia(let grace, let n):
            switch grace {
            case .keeping: parts.append("Mk\(n)")
            case .inGrace(let lossAt, let duration, _):
                parts.append("Mg\(n)d\(Int(duration))a\(exact(sim.now - lossAt, cap: 26))r\(sim.observed.graceRestarted)")
            }
        case .backgroundKept(let kept, let n): parts.append("K\(kept)\(n)")
        case .backgroundWaking(let stage, let origin, _, let n):
            switch stage {
            case .resuming(let early, let queue, let auto, let cancelled):
                let ends = cancelled ? "x" : "-"
                parts.append("Wr\(n)\(early)\(queue.map { "\($0.command)\($0.package.suffix(1))" })\(auto.map { "\($0.target.package.suffix(1))\(exact(sim.now - $0.endedAt, cap: 6))" } ?? "-")\(ends)\(origin)")
            case .waitingForOutput(let played): parts.append("Ww\(n)\(origin)\(played?.package.suffix(1) ?? "-")")
            }
        case .terminated: parts.append("T")
        }
        switch m.interruption {
        case .none: parts.append("i-")
        case .interrupted(let t, let awaiting): parts.append("ii\(t.package.suffix(1))\(t.run == m.runGeneration)\(awaiting)")
        case .settlingBackground(let r):
            parts.append("is\(r.target.package.suffix(1))\(r.target.run == m.runGeneration)\(exact(sim.now - r.endedAt, cap: 6))")
        case .awaitingForegroundResume(let r, let g):
            parts.append("ia\(r.target.package.suffix(1))\(r.target.run == m.runGeneration)\(g == m.resumeGeneration)\(exact(sim.now - r.endedAt, cap: 6))")
        }
        let media = m.media
        if let s = media.session { parts.append("s\(s.package.suffix(1))\(s.state)\(s.actions.rawValue)\(s.updatedMs > 0)") } else { parts.append("s-") }
        switch media.output.stream {
        case .idle: parts.append("o0")
        case .running: parts.append("o1")
        case .stopped(let at): parts.append("o2\(exact(sim.now - at, cap: 4))")
        }
        parts.append("\(media.output.silent)")
        switch media.evidence {
        case .none: parts.append("e-")
        case .sounding: parts.append("e!")
        // Evidence past its bound is as good as none, folded or not yet.
        case .fresh(let at, let bound):
            parts.append(sim.now - at > bound ? "e-" : "ef\(exact(sim.now - at, cap: 26))\(Int(bound))")
        }
        parts.append("fb\(media.fallbackEvidenceAt.map { exact(sim.now - $0, cap: 26) } ?? -2)")
        switch media.card {
        case .none: parts.append("c-")
        case .playing:
            // A card that played, with its stream stopped past the sound
            // window, is kept from the end of the window, folded or not yet.
            if case .stopped(let at) = media.output.stream, sim.now - at > OutputState.stopWindow {
                parts.append("ck\(media.session?.package.suffix(1) ?? "-")\(exact(sim.now - (at + OutputState.stopWindow), cap: 604))")
            } else {
                parts.append("cp")
            }
        case .kept(let package, let at): parts.append("ck\(package.suffix(1))\(exact(sim.now - at, cap: 604))")
        }
        parts.append("rd\(media.readAt.map { exact(sim.now - $0, cap: 41) } ?? -2)")
        parts.append("p\(media.position != nil)\(media.position?.isAdvancing ?? false)")
        parts.append("pp\(m.personPaused != nil)")
        let ledger = m.ledger.entries.filter { entry in entry.expires.map { sim.now <= $0 } ?? true }
        // Each claim of an entry has its own deadline.
        parts.append("up\(ledger.isEmpty ? "-" : ledger.map { entry in "\(entry.owed.target.package.suffix(1))" + entry.claims.map { "\($0.owed.origin)\($0.owed.ending)\($0.expires.map { Int((max($0 - sim.now, 0) * 10).rounded()) } ?? -1)" }.joined(separator: "+") }.joined(separator: ","))")
        for kind in BackgroundMediaMachine.TimerKind.allCases {
            if let armed = sim.world.timers[kind] { parts.append("t\(kind)\(remaining(armed.due, sim.now))") }
        }
        parts.append("w\(sim.world.display)\(sim.world.spacePauser)\(sim.outstanding.count)\(min(sim.orphans.count, 2))\(sim.staleRun >= 0)\(sim.world.guestSuspended)\(sim.front)")
        parts.append("th\(sim.world.throttle)\(sim.world.boost)")
        parts.append("lf\(sim.observed.liftUntil.map { sim.now <= $0 ? exact($0 - sim.now, cap: 2.1) : -3 } ?? -2)")
        parts.append("m\(sim.env.mode)")
        let g = sim.ghost
        parts.append("g\(g.live)\(g.outputRunning)\(g.silent)\(g.personPaused)\(g.beganSinceStart)\(g.cancelSinceBegan)\(g.endedYes)\(sim.observed.paused)\(g.userPlay)\(g.selectedOtherSinceBegan)\(g.beganPackage?.suffix(1) ?? "-")")
        parts.append("ga\(g.anchorMs != nil)\(g.advancing)\(exact(sim.now - g.renewedAt, cap: 26))\(g.outputRunning ? 0 : exact(sim.now - g.stoppedAt, cap: 26))\(exact(sim.now - g.windowFrom, cap: 4))\(g.clock != nil)")
        parts.append("gc\(g.cardPackage?.suffix(1) ?? "-")\(exact(sim.now - g.cardAt, cap: 604))e\(g.endedYes ? exact(sim.now - g.endedAt, cap: 6) : 0)")
        parts.append("gh\(g.held?.suffix(1) ?? "-")\(g.heldAtEnd)\(g.playSent.map { "\($0.package.suffix(1))\(exact(sim.now - $0.at, cap: 9))" } ?? "-")")
        parts.append("gd\(g.debts.map { "\($0.package.suffix(1))\($0.kind)\($0.undeliverable)\(exact(sim.now - $0.since, cap: 11))" })")
        parts.append("pv\(sim.previous == .aBuffer)")
        return ModelKey(text: parts.joined(separator: "|"))
    }

    struct Result {
        var states = 0
        var transitions = 0
        var maxDepth = 0
        var seconds = 0.0
        var violation: (trace: [Ev], messages: [String])?
        /// With `reporting`: the shortest sequence of each distinct violation.
        var violations: [String: [Ev]] = [:]
        /// Every state kept, for tests that start from them.
        var reached: [Sim] = []
    }

    /// What one level of the search gathers from the workers: each takes a
    /// slice of the frontier, expands it against the states already seen
    /// (read only while they work) and hands back what is new in its slice.
    private final class Gather: @unchecked Sendable {
        private let lock = NSLock()
        private(set) var found: [(key: ModelKey, sim: Sim)] = []
        private(set) var transitions = 0
        private(set) var violation: (trace: [Ev], messages: [String])?
        private(set) var violations: [String: [Ev]] = [:]

        func add(
            _ slice: [(key: ModelKey, sim: Sim)], transitions count: Int, violation new: (trace: [Ev], messages: [String])?,
            all: [String: [Ev]]
        ) {
            lock.lock()
            defer { lock.unlock() }
            found.append(contentsOf: slice)
            transitions += count
            for (message, trace) in all where violations[message] == nil || trace.count < violations[message]!.count
                || (trace.count == violations[message]!.count
                    && trace.map(\.rawValue).lexicographicallyPrecedes(violations[message]!.map(\.rawValue))) {
                violations[message] = trace
            }
            // The same sequence whichever worker finds it: the smallest.
            if let new, violation == nil || new.trace.map(\.rawValue).lexicographicallyPrecedes(violation!.trace.map(\.rawValue)) {
                violation = new
            }
        }
    }

    static func explore(depth limit: Int, cap: Int, keeping: Bool = false, reporting: Bool = false) -> Result {
        let started = Date()
        var result = Result()
        var seen: Set<ModelKey> = []
        var frontier = [Sim.started()]
        seen.insert(key(frontier[0]))
        if keeping { result.reached = frontier }
        var depth = 0
        let workers = max(min(ProcessInfo.processInfo.activeProcessorCount, 16), 1)
        while !frontier.isEmpty, depth < limit {
            depth += 1
            let gather = Gather()
            let level = frontier
            let known = seen
            DispatchQueue.concurrentPerform(iterations: workers) { worker in
                var mine: [(key: ModelKey, sim: Sim)] = []
                var local: Set<ModelKey> = []
                var count = 0
                var violation: (trace: [Ev], messages: [String])?
                var all: [String: [Ev]] = [:]
                var index = worker
                while index < level.count {
                    let sim = level[index]
                    index += workers
                    for ev in Ev.allCases {
                        var copy = sim
                        guard copy.apply(ev) else { continue }
                        count += 1
                        if !copy.violations.isEmpty {
                            violation = (copy.trace, copy.violations)
                            if reporting {
                                for message in copy.violations where all[message] == nil || copy.trace.count < all[message]!.count {
                                    all[message] = copy.trace
                                }
                            }
                            continue
                        }
                        let k = key(copy)
                        if !known.contains(k), local.insert(k).inserted { mine.append((k, copy)) }
                    }
                }
                gather.add(mine, transitions: count, violation: violation, all: all)
            }
            result.transitions += gather.transitions
            for (message, trace) in gather.violations where result.violations[message] == nil { result.violations[message] = trace }
            if let violation = gather.violation, !reporting {
                result.violation = violation
                result.states = seen.count
                result.seconds = Date().timeIntervalSince(started)
                return result
            }
            // The state kept for a key is the one with the smallest trace, so
            // that a run does not depend on which worker came first.
            let ordered = gather.found.sorted { $0.sim.trace.map(\.rawValue).lexicographicallyPrecedes($1.sim.trace.map(\.rawValue)) }
            var next: [Sim] = []
            for entry in ordered where seen.insert(entry.key).inserted { next.append(entry.sim) }
            if keeping { result.reached.append(contentsOf: next) }
            result.maxDepth = depth
            frontier = next
            if seen.count > cap { break }
        }
        result.states = seen.count
        result.seconds = Date().timeIntervalSince(started)
        return result
    }
}

// MARK: The tests

struct MediaModelTests {
    @Test func everySequenceHoldsTheInvariantsAndTheOracles() {
        let result = Explorer.explore(depth: ModelLimits.depth, cap: ModelLimits.stateCap)
        if let violation = result.violation {
            Issue.record("\(violation.messages.joined(separator: "; "))\n  after \(violation.trace.map { "\($0)" }.joined(separator: ", "))")
        }
        print("media model: depth \(result.maxDepth), \(result.states) states, \(result.transitions) transitions, \(String(format: "%.2f", result.seconds)) s")
        #expect(result.violation == nil)
        #expect(result.maxDepth == ModelLimits.depth)
    }

    /// Lists the shortest sequence of every distinct violation (a way to see
    /// what a change of the machine or of an oracle does at once).
    @Test(.enabled(if: ProcessInfo.processInfo.environment["MEDIA_MODEL_REPORT"] != nil))
    func reportsEveryViolation() {
        let result = Explorer.explore(depth: ModelLimits.depth, cap: ModelLimits.stateCap, reporting: true)
        for (message, trace) in result.violations.sorted(by: { ($0.value.count, $0.key) < ($1.value.count, $1.key) }) {
            print("REPORT \(trace.count) \(message) :: \(trace.map { "\($0)" }.joined(separator: ", "))")
        }
        print("REPORT total \(result.violations.count) distinct, \(result.states) states")
    }
}

// MARK: The parser's vectors

/// What the model feeds as frames is what the parser reads of a dump: the
/// vectors below are dump texts and the facts the machine's state takes of
/// them, so that the frames of the model and the parser cannot drift apart.
struct MediaParserVectorTests {
    private static func dump(uptime: String, state: String, position: Int, updated: Int, title: String) -> String {
        """
        \(uptime)
        MEDIA SESSION SERVICE (dumpsys media_session)

        User Records:
          Record for full_user=0
            Media button session is com.example.a/A (userId=0)
            Sessions Stack - have 1 sessions:
              A com.example.a/A (userId=0)
                ownerPid=2345, ownerUid=10123, userId=0
                package=com.example.a
                launchIntent=null
                mediaButtonReceiver=null
                active=true
                flags=3
                rating type=0
                controllers: 1
                state=PlaybackState {state=\(state), position=\(position), buffered position=0, speed=\(state.hasPrefix("PLAYING") ? "1.0" : "0.0"), updated=\(updated), actions=823, custom actions=[], active item id=-1, error=null}
                audioAttrs=AudioAttributes: usage=USAGE_MEDIA content=CONTENT_TYPE_MUSIC flags=0x0 tags= bundle=null
                volumeType=LOCAL, controlType=2, max=15, current=7
                metadata: size=3, description=\(title), Probe, Album
                queueTitle=null, size=0

        Audio playback (lastly played comes first)
          uid=10123 packages=com.example.a
        """
    }

    private func read(_ text: String) throws -> (session: MediaSession, uptimeMs: Int64?) {
        let parsed = MediaSessionDump.parse(text)
        let chosen = try #require(parsed.chosen)
        return (chosen.session, parsed.elapsedMs)
    }

    @Test func aTimestampedPlayingSessionIsCarriedForwardByTheUptime() throws {
        let (session, uptime) = try read(Self.dump(uptime: "5.50 9.0", state: "PLAYING(3)", position: 10_000, updated: 500, title: "T"))
        #expect(uptime == 5_500 && session.updatedMs == 500 && session.positionMs == 10_000)
        var state = MediaState()
        state.update(session: session, uptimeMs: uptime, at: 100)
        state.apply(.outputStarted, at: 100)
        #expect(state.positionSeconds(at: 100) == 15)
        #expect(state.positionSeconds(at: 102) == 17)
    }

    @Test func aMetadataOnlyReadingOfTheSameSessionKeepsThePositionOnItsWay() throws {
        let first = try read(Self.dump(uptime: "5.50 9.0", state: "PLAYING(3)", position: 10_000, updated: 500, title: "T"))
        let second = try read(Self.dump(uptime: "7.50 9.0", state: "PLAYING(3)", position: 10_000, updated: 500, title: "T2"))
        var state = MediaState()
        state.update(session: first.session, uptimeMs: first.uptimeMs, at: 100)
        state.apply(.outputStarted, at: 100)
        // The same timestamped position read two seconds later is the same
        // position: it neither jumps back nor counts the time twice.
        state.update(session: second.session, uptimeMs: second.uptimeMs, at: 102)
        #expect(state.positionSeconds(at: 102) == 17)
        #expect(state.session?.title == "T2")
        // And a reading with no uptime at all does not move it backward.
        state.update(session: second.session, uptimeMs: nil, at: 104)
        let later = try #require(state.positionSeconds(at: 104))
        #expect(later >= 17 && later <= 19.001)
    }

    @Test func aPausedSessionStandsStillWhateverTheUptime() throws {
        let (session, uptime) = try read(Self.dump(uptime: "50.00 90.0", state: "PAUSED(2)", position: 20_000, updated: 500, title: "T"))
        var state = MediaState()
        state.update(session: session, uptimeMs: uptime, at: 100)
        #expect(state.positionSeconds(at: 100) == 20)
        #expect(state.positionSeconds(at: 700) == 20)
    }

    @Test func aBufferingSessionIsAWaitAndStandsStill() throws {
        let (session, uptime) = try read(Self.dump(uptime: "5.50 9.0", state: "BUFFERING(6)", position: 8_000, updated: 500, title: "T"))
        #expect(AndroidPlayback.isWaiting(session.state))
        var state = MediaState()
        state.update(session: session, uptimeMs: uptime, at: 100)
        state.apply(.outputStarted, at: 100)
        #expect(state.positionSeconds(at: 100) == state.positionSeconds(at: 110))
    }
}

// MARK: Merged delivery

/// The runtime's audio facts are levels: a slow receiver sees a level change
/// only if the level differs when it looks, so a pair that undoes itself may
/// arrive as nothing. The machine gives the same result either way.
struct MediaMergedDeliveryTests {
    /// A pair of events that, from a state at the level it needs, ends at the
    /// level it began at.
    private static func pairs(for sim: Sim) -> [(Ev, Ev)] {
        var pairs: [(Ev, Ev)] = []
        let media = sim.machine.media
        if sim.ghost.live {
            // The output-wide silence is the level the runtime reports; a
            // silence that is gone when the receiver looks leaves no trace.
            // The other way round it does: what sounded for a moment is on
            // the card, and a stream that stops and starts again is a
            // history (a start after an interruption's pause says the
            // player resumed on its own).
            if !media.output.silent { pairs.append((.silence, .sound)) }
        }
        return pairs
    }

    /// What the machine answers to the questions that follow a delivery.
    private static func answers(_ sim: Sim) -> [String] {
        var out = [Explorer.key(sim).text.replacingOccurrences(of: #"pv(true|false)"#, with: "", options: .regularExpression)]
        for probe in [Ev.routeLost, .intBegan, .cmdToggle, .cmdNext, .enterBackground, .cmdSkip] {
            var copy = sim
            copy.previous = nil
            let applied = copy.apply(probe)
            out.append("\(probe):\(applied):\(copy.dispatched.map { "\($0.0)" }):\(copy.violations)")
            out.append(Explorer.key(copy).text.replacingOccurrences(of: #"pv(true|false)"#, with: "", options: .regularExpression))
        }
        return out
    }

    @Test func aPairOfLevelChangesThatUndoItselfChangesNothingWhetherOrNotItArrives() {
        let result = Explorer.explore(depth: 4, cap: ModelLimits.stateCap, keeping: true)
        var compared = 0
        for base in result.reached {
            // A look that is overdue (a process that ran late) is taken by the
            // first input that comes, merged or not: the pair is judged from
            // states whose looks are not due.
            if base.world.timers.values.contains(where: { $0.due <= base.now }) { continue }
            for (first, second) in Self.pairs(for: base) {
                var merged = base
                var unmerged = base
                guard unmerged.apply(first), unmerged.apply(second), unmerged.violations.isEmpty else { continue }
                merged.previous = nil
                unmerged.previous = nil
                compared += 1
                let expected = Self.answers(merged)
                let actual = Self.answers(unmerged)
                if expected != actual {
                    Issue.record("""
                        \(first) then \(second) differs from nothing after \(base.trace.map { "\($0)" }.joined(separator: ", "))
                        merged:   \(expected)
                        unmerged: \(actual)
                        """)
                    return
                }
            }
        }
        #expect(compared > 1000)
    }
}

// MARK: Sequences the model found

/// Each test replays a sequence the bounded search once reported, through the
/// same harness (every invariant and oracle runs at each step), and states
/// what the sequence shows.
struct MediaModelFoundTests {
    private func replay(_ events: [Ev]) -> Sim {
        var sim = Sim.started()
        for event in events {
            let applied = sim.apply(event)
            #expect(applied, "\(event) was not applicable")
        }
        #expect(sim.violations.isEmpty, "\(sim.violations)")
        return sim
    }

    private func pauses(_ sim: Sim) -> Int { sim.dispatched.filter { $0.0 == .pause || $0.0 == .stop }.count }

    /// The output counts an application as in front only once it was told, so
    /// each run that starts there says it, though the level does not change.
    @Test func aRunThatStartsInFrontSaysItsAudioLevel() {
        var sim = Sim()
        for _ in 0..<2 {
            #expect(sim.feed(.guestDidStart).filter { $0 == .setAudio(.front) }.count == 1)
            _ = sim.feed(.guestDidEnd)
        }
    }

    @Test func aWaitingSessionKeepsItsEvidenceThroughASilence() {
        // BUFFERING is silent as a matter of course: the silence says nothing
        // of the wait, and a route lost then still pauses it.
        let sim = replay([.aBuffer, .silence, .routeLost])
        #expect(pauses(sim) == 1)
    }

    @Test func aSilenceThatIsGoneBeforeTheReceiverLooksLeavesTheEvidence() {
        let sim = replay([.aPlay, .silence, .sound, .routeLost])
        #expect(pauses(sim) == 1)
    }

    @Test func aSilenceMasksTheEvidenceOfAFrameUntilTheSoundReturns() {
        let sim = replay([.aPlay, .silence, .routeLost])
        #expect(pauses(sim) == 0)
    }

    @Test func aGuestThatEndsWhileItsResumeReturnsLeavesNoMarker() {
        let sim = replay([.enterBackground, .enterForeground, .end])
        #expect(!sim.world.marker)
    }

    @Test func aWaitThatTheFrameRepeatsTenMinutesLaterRenewsNothing() {
        let sim = replay([.aBuffer, .wait700, .aBuffer, .intBegan])
        #expect(pauses(sim) == 0)
        let routeLost = replay([.aBuffer, .wait700, .aBuffer, .routeLost])
        #expect(pauses(routeLost) == 0)
    }

    @Test func aFrameReadOfAGuestThatIsPausedForSpaceIsNoEvidenceWhenItRunsAgain() {
        let first = replay([.beginSpace, .aPlay, .spaceRunning, .routeLost])
        #expect(pauses(first) == 0)
        let second = replay([.aPlay, .beginSpace, .spaceRunning, .routeLost])
        #expect(pauses(second) == 0)
    }

    @Test func aGraceThatAChangedSessionShortensPastNowEndsAtOnce() {
        let sim = replay([.aBuffer, .started, .stopped, .enterBackground, .wait15, .aPlay])
        guard case .backgroundMedia(.inGrace(_, let duration, _), _) = sim.machine.run else {
            Issue.record("not in a grace: \(sim.machine.run)")
            return
        }
        #expect(duration == 10)
        let due = sim.world.timers[.grace]?.due
        #expect(due != nil && due! <= sim.now + 1e-9)
    }

    @Test func aToggleOfASessionThatOffersNoPauseDoesNotMakeThePausePersonal() {
        // Nothing was paused by the person: the interruption's own Pause is
        // what its end undoes.
        let sim = replay([.aStopOnly, .started, .cmdToggle, .aPlay, .intBegan, .intEndedYes])
        #expect(sim.dispatched.last?.0 == .play)
    }

    @Test func aToggleOfAnOutputThatIsSilentAsksForThePlay() {
        let sim = replay([.aPlay, .started, .silence, .cmdToggle])
        #expect(sim.dispatched.last?.0 == .play)
    }

    @Test func aSecondToggleBeforeTheGuestAnswersAsksForTheOppositeOfTheFirst() {
        // The recording: the Pause the first Toggle asked for is not heard on
        // the output yet, and the session has not said it paused.
        let sim = replay([.aPlay, .started, .cmdToggle, .cmdToggle, .cmdToggle])
        #expect(sim.dispatched.map { $0.0 } == [.pause, .play, .pause])
    }

    @Test func aToggleAfterTheGuestPausedWhileItsSoundStillEndsPlays() {
        let sim = replay([.aPlay, .started, .cmdToggle, .aPause, .cmdToggle])
        #expect(sim.dispatched.map { $0.0 } == [.pause, .play])
    }

    @Test func aToggleAfterTheGuestsAnswerThatContradictsItFollowsTheSession() {
        // The person plays in Android's own app right after the Pause: the
        // next Toggle pauses.
        let sim = replay([.aPlay, .started, .cmdToggle, .aPause, .aPlay, .cmdToggle])
        #expect(sim.dispatched.map { $0.0 } == [.pause, .pause])
    }

    @Test func togglingTheSpacePauseFasterThanTheGuestWakesAsksForNoMoreThanTheBound() {
        var sim = Sim.started()
        for event in [Ev.enterBackground, .enterForeground, .beginSpace, .resumeSpace] {
            let applied = sim.apply(event)
            #expect(applied)
        }
        #expect(sim.machine.resumesInFlight == 2)
        // A third resume cannot be asked for: the pause does not begin.
        _ = sim.apply(.beginSpace)
        #expect(!sim.machine.isSpacePaused)
        #expect(sim.machine.resumesInFlight <= BackgroundMediaMachine.resumeBound)
        #expect(sim.violations.isEmpty, "\(sim.violations)")
    }
}

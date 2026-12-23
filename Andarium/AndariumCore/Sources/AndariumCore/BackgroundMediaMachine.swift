// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Everything Andarium decides about the guest across a lifecycle edge, as one
/// pure value: what the guest is doing (`RunState`), what an interruption owes
/// (`Interruption`), and what the host knows of Android's media
/// (`MediaState`). An input goes in with the application's settings and the
/// time, the state changes in one place, and a list of effects comes out for
/// `PauseController` to carry out. Nothing here calls the runtime, a timer or
/// the clock, so the whole of it is checked over every short sequence of
/// inputs (`MediaModelTests`).
///
/// A state that could not be reached is not representable: whether a guest
/// is kept, waking, paused or resuming is one case of `RunState`, an
/// interruption's recovery is one case of `Interruption`, and an automatic
/// Play exists only inside a case that can spend it. The rules, by owner:
///
/// - Picture in Picture keeps the guest running behind the edge for a window
///   of its own (`Kept`), whether or not media plays: the media rule does not
///   decide it, and no grace period ends it. What ends it is the window's close
///   or failure to show, a call, a route lost that nothing could end, a pause
///   for space, or the return. The media inputs act on them as they do on a guest
///   kept for media: commands reach Android, and an interruption pauses it.
/// - The media rule (`MediaRule`) keeps the guest running behind the edge
///   while Android's media plays, and its grace period (10 s, or 25 s while
///   the session waits) ends in a quiesce.
/// - An interruption pauses what plays now (current evidence, `MediaState`),
///   quiesces a guest kept behind the edge, and its end may play the same
///   session again if the end is recent (`recoveryAge`) and its card is still
///   kept (an interruption that is outstanding holds the card for as long as
///   it lasts, in front and behind the edge, so that playback resumes
///   whenever the system says it should; the ten minutes are an ordinary
///   pause's); a Pause or Stop by the person, a route loss, a new interruption,
///   another session or the next background edge ends that, and no Play goes
///   out for an interruption that paused nothing.
/// - A route loss must end playback whatever the session offers: Pause when
///   it offers it, else Stop, else the guest behind the edge is quiesced. In
///   front with neither offered, the loss stands for a short while
///   (`carriedLossBound`): the next edge does not keep the guest running for
///   that session.
/// - What the guest owes the media is never dropped, and lives in one place:
///   the ledger (`Ledger`), one claim per session. A Pause or Stop that an
///   interruption, the route or the person asked for while the guest could not
///   be asked (`OwedPause`) stays owed across a resume, an edge, a wake, and a
///   quiesce that waits for a resume (`OwedQuiesce`, with the process kept
///   scheduled meanwhile), and is paid as soon as the guest can be asked and
///   the session offers a way. It ends when it is sent, when the quiesce is
///   issued, or when the person asks for a Play, the session changes or
///   Android says it no longer plays.
/// - A guest paused behind the edge with a card that is kept wakes for a
///   remote command and waits `remoteStartWait` for its output.
/// - A quiesce asked while a resume is outstanding is owed until that resume
///   completes, and a return that finds a quiesce owed asks for no new resume,
///   so repeated edges cannot grow the runtime's queue: at most
///   `resumeBound` resumes are ever outstanding, the retry of a space pause
///   and the person's resume of one included, and a space pause that would ask
///   for one more does not begin.
struct BackgroundMediaMachine {
    // MARK: Constants

    /// The bound on the GPU hold at the edge: iOS first denies the GPU 2.7 s
    /// after the edge at the earliest, so the hold lands 1.5 s after it at the
    /// latest, whatever the main thread is doing.
    static let gpuHoldBound = 1.5
    /// How long the guest's GPU requests must have been quiet, after Android's
    /// screen is off, before the edge holds them (`holdGPUWhenIdle`): the
    /// screen's windows tear down just after it goes off, and a hold that
    /// lands in the middle leaves the application in front waiting on a
    /// fence that cannot signal until the return, which Android ends with
    /// its not-responding kill. The wait is inside `gpuHoldBound`, the limit
    /// at which the hold lands whatever the guest is doing.
    static let gpuIdleQuiet = 0.2
    /// How long a Play that woke a paused guest waits for the output to start
    /// before the guest is paused again.
    static let remoteStartWait = 8.0
    /// The commands that wait while a paused guest resumes.
    static let queuedCommandLimit = 4
    /// How long the end of an interruption behind the edge waits, in case
    /// another interruption begins at once, before it wakes the guest.
    static let interruptionSettle = 0.5
    /// Added to a wait for the output's verdict to change, so that the look
    /// comes after it.
    static let recheckSlack = 0.05
    /// How long a guest that runs unseen runs at full speed for a sound that
    /// is due and the output has not started: the guest's ring is half empty at
    /// the first start, and a vCPU at background priority is too slow to fill
    /// it. A window's guest is lifted for the session that the media reader
    /// reported playing, which comes before the guest's stream opens; a guest
    /// in a window, or in the grace of Keep media playing, is lifted for the
    /// person's own Play that went to it. A sound that does not come by then
    /// is throttled as any silent guest is. The bound is all the lift the reader's reports give
    /// until an output has started: a session that flaps between waiting and
    /// playing is not lifted again.
    static let soundExpectedBound = 2.0
    /// How old the end of an interruption may be when its Play goes out: a
    /// recovery that waited longer than this for a timer, a resume or an
    /// edge is no longer the person's moment.
    static let recoveryAge = 5.0
    /// How long a route loss that nothing could end (a session that offers
    /// neither Pause nor Stop, in front) still keeps the next edge from
    /// leaving the guest running.
    static let carriedLossBound = 10.0
    /// How long the host lets Android obey a Pause it asked for (a route
    /// lost, a call): a command that went out is not a command that was
    /// obeyed, and a guest kept for a session that still plays after this is
    /// paused by the host's own hand.
    static let pauseDeadline = 8.0
    /// How long iOS gets to show the Picture in Picture window before the
    /// guest is paused: it starts it about a second and a half after the
    /// application leaves.
    static let windowStartBudget = 3.0

    // MARK: Types

    enum TimerKind: Hashable, CaseIterable, Sendable {
        case outputRecheck, grace, interruptionSettle, remoteStartWait
        /// The Pause the host asked of the media it keeps has had its time.
        case pauseDeadline
        /// iOS has had `windowStartBudget` to show the window.
        case windowStart
        /// The guest has had `CushionPlan.pauseAnswerBound` to answer the
        /// person's Pause with a paused session.
        case cushionCheck
    }

    /// What keeps the process scheduled while the policy waits on iOS.
    enum AssertionKind: Equatable, Sendable {
        case mediaGrace, mediaRemote
        /// A quiesce is owed to a resume that is outstanding.
        case mediaQuiesce
        /// The process waits for iOS to show the Picture in Picture window.
        case window
    }

    enum SpaceState: Equatable, Sendable { case none, paused }

    /// A session of one guest run that something is about.
    struct Target: Equatable, Sendable {
        var package: String
        var run: Int
    }

    /// A Pause the guest owes the media but cannot be asked for yet. It ends
    /// when it is sent, or when the person asks for something else of the
    /// session; nothing else drops it.
    struct OwedPause: Equatable, Sendable {
        enum Origin: Equatable, Sendable {
            /// An interruption began while the guest resumed: its end may
            /// play the session again if the Pause really went out.
            case interruption
            /// The route was lost: nothing plays by itself afterwards, and a
            /// session that offers no way to end the playback is carried to
            /// the next edge.
            case routeLoss
            /// The person paused or stopped: nothing plays by itself.
            case person
        }
        /// What ends the playback: the operation that was asked, or the one
        /// that is the next best for a route loss.
        enum Ending: Equatable, Sendable {
            case pause, stop, pauseElseStop, stopElsePause

            fileprivate var stopsFirst: Bool { self == .stop || self == .stopElsePause }
        }
        var target: Target
        var origin: Origin
        var ending: Ending

        /// What is owed to one session is one Pause: whichever of the two ends
        /// the playback pays both, and the stronger claim names the origin (a
        /// route loss, then the person, then an interruption).
        func merged(with other: OwedPause) -> OwedPause {
            guard other.target == target else { return other }
            var result = self
            let rank: (Origin) -> Int = { $0 == .routeLoss ? 2 : $0 == .person ? 1 : 0 }
            if rank(other.origin) > rank(origin) { result.origin = other.origin }
            if other.ending != ending {
                result.ending = ending.stopsFirst && other.ending.stopsFirst ? .stopElsePause : .pauseElseStop
            }
            return result
        }
    }

    /// A quiesce the guest owes while a resume is outstanding. The Pause it
    /// stands for stays in the ledger: a guest that is not suspended after all
    /// (the person returned first) still owes the media that Pause.
    struct OwedQuiesce: Equatable, Sendable {
        var reason: String
    }

    /// The end of an interruption that may play the session again, and when
    /// it ended.
    struct Recovery: Equatable, Sendable {
        var target: Target
        var endedAt: Double
        /// The interruption that ended had paused nothing yet: a Play waited
        /// in the wake, and the quiesce the wake owes is all that pauses the
        /// guest (`Interruption.interrupted`). The condition outlives the
        /// end, until a physical quiesce or a Pause pays it; a return that
        /// withdraws the quiesce first leaves nothing for the end to replay.
        var awaitingQuiesce = false
    }

    /// What the guest owes the media, one claim per session and run: the
    /// Pause or Stop that an interruption, the route or the person asked for
    /// and that has not gone out. A claim is sent as soon as the guest can be
    /// asked and the session offers a way, and ends only then, when the guest
    /// is paused (the quiesce ends the playback), or when the session stops
    /// playing, changes, plays afresh, or the person asks for a Play. A route
    /// loss that nothing could end expires: it keeps the next edge from
    /// leaving the guest running for a short while only.
    struct Ledger: Equatable, Sendable {
        /// What is owed to one session is one entry, made of the claims that
        /// were merged into it. Each claim keeps its own deadline: a route
        /// loss that nothing could end lapses after its bound even though a
        /// claim without one (an interruption's Pause) keeps the entry, and
        /// the entry then asks for what the claims that remain ask for.
        struct Entry: Equatable, Sendable {
            struct Claim: Equatable, Sendable {
                var owed: OwedPause
                var expires: Double?
            }

            private(set) var claims: [Claim]
            var at: Double

            init(owed: OwedPause, at: Double, expires: Double?) {
                claims = [Claim(owed: owed, expires: expires)]
                self.at = at
            }

            /// The claims as one, in the order they came.
            var owed: OwedPause { claims.dropFirst().reduce(claims[0].owed) { $0.merged(with: $1.owed) } }
            /// When the entry lapses: never while a claim has no deadline.
            var expires: Double? {
                claims.contains { $0.expires == nil } ? nil : claims.compactMap(\.expires).max()
            }

            fileprivate mutating func merge(_ owed: OwedPause, at time: Double, expires: Double?) {
                claims.append(Claim(owed: owed, expires: expires))
                at = min(at, time)
            }

            /// Drops the claims `predicate` names; returns whether any went.
            fileprivate mutating func drop(where predicate: (Claim) -> Bool) -> Bool {
                let before = claims.count
                claims.removeAll(where: predicate)
                return claims.count != before
            }

            /// Drops the claims whose deadline passed; false when none is left.
            fileprivate mutating func lapse(at now: Double) -> Bool {
                claims.removeAll { claim in claim.expires.map { now > $0 } ?? false }
                return !claims.isEmpty
            }
        }

        private(set) var entries: [Entry] = []

        var isEmpty: Bool { entries.isEmpty }

        /// What is owed to `package` (the claims on one session are one).
        func owed(for package: String?) -> OwedPause? {
            guard let package else { return nil }
            return entries.first { $0.owed.target.package == package }?.owed
        }

        /// Owes `owed`: what is already owed to the same session is one entry
        /// with it, each claim in it lapsing on its own deadline.
        mutating func owe(_ owed: OwedPause, at: Double, expires: Double? = nil) {
            if let index = entries.firstIndex(where: { $0.owed.target == owed.target }) {
                entries[index].merge(owed, at: at, expires: expires)
            } else {
                entries.append(Entry(owed: owed, at: at, expires: expires))
            }
        }

        /// A Pause or Stop went out to `package`: nothing more is owed to it.
        mutating func settle(package: String) {
            entries.removeAll { $0.owed.target.package == package }
        }

        /// The guest is paused or ended, or the person asked for a Play:
        /// nothing is owed to anyone.
        mutating func discharge() { entries.removeAll() }

        mutating func expire(at now: Double) {
            for index in entries.indices.reversed() where !entries[index].lapse(at: now) {
                entries.remove(at: index)
            }
        }

        /// A frame of Android's session came: what was owed to another
        /// session, to one that plays afresh or to one that no longer plays is
        /// no longer owed.
        @discardableResult
        mutating func cancel(selected package: String?, playing: Bool, playsAfresh: Bool) -> Bool {
            let cancelled = entries.filter { $0.owed.target.package != package || playsAfresh || !playing }
            entries.removeAll { entry in cancelled.contains(entry) }
            return cancelled.contains { $0.owed.origin == .interruption }
        }

        /// An interruption's claim that was never sent is dropped by its end,
        /// and only that claim: what the person or the route asked of the
        /// session stays as they asked it. Returns whether one was dropped.
        mutating func dropInterruption() -> Bool {
            var dropped = false
            for index in entries.indices.reversed() {
                if entries[index].drop(where: { $0.owed.origin == .interruption }) { dropped = true }
                if entries[index].claims.isEmpty { entries.remove(at: index) }
            }
            return dropped
        }
    }

    /// What keeps a guest running behind the edge other than its media.
    enum Kept: Equatable, Sendable {
        /// Picture in Picture: the GPU is held and iOS is asked to show the
        /// window, which it does or does not within `windowStartBudget`.
        case awaitingWindow
        /// The window is up. iOS keeps the GPU and the process while it is, so
        /// the GPU is released, the guest runs at background priority with its
        /// cache trimmed, and Android's screen stays on in the window.
        case window
    }

    enum Resume: Equatable, Sendable {
        case awake
        case resuming(inFlight: Int, generation: Int)
    }

    enum Grace: Equatable, Sendable {
        /// The rule holds.
        case keeping
        /// The rule failed at `lossAt`, and the guest is quiesced `duration`
        /// after it unless the rule holds again. `restarted` says the person's
        /// own Play has already restarted this grace (`personPlayed`): it does
        /// so once.
        case inGrace(lossAt: Double, duration: Double, restarted: Bool = false)
    }

    enum WakeOrigin: Equatable, Sendable {
        case user
        /// The end of an interruption of this session's playback.
        case interruption(package: String)
    }

    /// The Play that went out when a wake completed.
    struct PlayedWake: Equatable, Sendable {
        var package: String
        var at: Double
    }

    enum WakeStage: Equatable, Sendable {
        /// The guest is coming back. `queue` is what the person asked and
        /// `autoPlay` the interruption's Play; both go out when it is back.
        /// `cancelled` says that the person (or the route) ended the wake
        /// meanwhile: the completion pays what the ledger owes, pauses the
        /// guest, and the commands behind it never go out.
        case resuming(startedEarly: Bool, queue: [PendingCommand], autoPlay: Recovery?, cancelled: Bool)
        /// The commands went out; the output has `remoteStartWait`. `played`
        /// is the Play that went out, and its session is about to play for as
        /// long as that wait lasts, a timer that has not been looked at yet
        /// included.
        case waitingForOutput(played: PlayedWake?)
    }

    /// What an interruption's end may do, and the one place it is recorded.
    enum Interruption: Equatable, Sendable {
        case none
        /// An interruption is under way and paused this session (or owes it
        /// the Pause, `OwedPause`): its end, with the system's advice, plays
        /// it again. `awaitingQuiesce` says that nothing was paused yet: a Play
        /// waited in the wake when the interruption began, and the quiesce that
        /// the wake owes is what pauses the guest. A return to the foreground
        /// that withdraws the quiesce leaves an interruption that paused
        /// nothing, and its end plays nothing.
        case interrupted(Target, awaitingQuiesce: Bool)
        /// The end came behind the edge: a short wait in case another
        /// interruption begins at once, then the guest wakes and plays.
        case settlingBackground(Recovery)
        /// The end came while the foreground resume was under way: the Play
        /// goes out when that resume (`generation`) completes, and no other.
        case awaitingForegroundResume(Recovery, generation: Int)
    }

    enum RunState: Equatable, Sendable {
        /// No guest runs. A guest that starts while the application is out of
        /// the foreground is paused at once.
        case noGuest(inForeground: Bool, gpuHeld: Bool)
        case foreground(resume: Resume, space: SpaceState)
        /// Out of the foreground with the guest paused. `resuming` counts the
        /// resumes still outstanding, and `owedQuiesce` the quiesce that waits
        /// for the last of them.
        case backgroundPaused(space: SpaceState, resuming: Int, owedQuiesce: OwedQuiesce?)
        /// Out of the foreground with the guest running behind its screen.
        case backgroundMedia(grace: Grace, resuming: Int)
        /// Out of the foreground with the guest running for the Picture in
        /// Picture window (`Kept`), whatever the media does.
        case backgroundKept(Kept, resuming: Int)
        /// Out of the foreground with the guest woken by a command.
        case backgroundWaking(stage: WakeStage, origin: WakeOrigin, generation: Int, resuming: Int)
        /// The application will exit. Where it was is kept: a guest that
        /// starts after this finds the screen and the GPU as they were.
        case terminated(inForeground: Bool, gpuHeld: Bool)
    }

    /// What the application says, read at each input.
    struct Environment: Equatable, Sendable {
        var mode: BackgroundMode = .pause
        var run = MediaRunConditions()
        /// Whether Android's display is on, or nil when the runtime cannot say.
        var displayActive: Bool?
        /// Whether the Picture in Picture window can show.
        var window = BackgroundWindowState.none
        /// Whether the system says a call is connected, read at every input;
        /// nil when it cannot say.
        var callActive: Bool?
        /// The depth of the output's media cushion in milliseconds, 0 for
        /// none (the policy then says nothing to it).
        var cushionMilliseconds = 0
    }

    enum Input {
        case guestDidStart, guestDidEnd, guestDidRestart
        case willResignActive, didEnterBackground, willEnterForeground, willTerminate
        case resumeCompleted(generation: Int)
        /// A session read from Android, from the guest run `guestRun`: a frame
        /// of an earlier run is not current.
        case mediaSession(MediaSession?, uptimeMs: Int64?, guestRun: Int)
        case audio(AudioEvent)
        case remote(RemoteCommand, card: RemoteCardBinding? = nil)
        case timer(TimerKind, token: Int)
        case beginSpacePause, spacePauseRunning, resumeFromSpacePause
        /// The pauser's retry wakes the guest before it suspends it once more.
        case spaceRetryWake
        /// Looks at the rule again, after the edge has waited for the screen.
        case look
        /// The Picture in Picture window is on screen, iOS would not show it,
        /// or the person closed it.
        case windowStarted, windowFailed, windowStopped
        /// The application is active again.
        case didBecomeActive
        /// The person chose another background mode while the guest runs. The
        /// mode is read where it decides (the next leave); what stands on the
        /// old one is let go of.
        case modeChanged
        /// The system's list of calls changed. Nothing is decided here but
        /// what every input decides: a guest kept running while the system
        /// says a call is connected is paused, which a call that takes no
        /// audio session never says otherwise.
        case callChanged
    }

    enum Effect: Equatable {
        case armGPUHold(after: Double)
        case pressPowerKey, waitDisplayOff
        case holdGPU, releaseGPU
        /// Holds the GPU once the guest's requests have been quiet for `quiet`
        /// seconds, or at the bound armed by `armGPUHold`, whichever comes
        /// first: the hold after Android's screen went off, whose windows are
        /// being torn down by requests that a hold would leave waiting.
        case holdGPUWhenIdle(quiet: Double)
        case flush(wait: Bool)
        case quiesce(reason: String, wait: Bool)
        /// Settles the host's GPU and video work for the process the system is
        /// about to end, without touching the guest: it is suspended already
        /// (paused for space or in the background), and a quiesce would write
        /// its RAM to a device short of space.
        case settleHost(wait: Bool)
        case resumeGuest(generation: Int)
        case beginSpacePauser, endSpacePauser, resumeSpacePauser(generation: Int)
        /// The retry's wake: a resume like any other, whose completion also
        /// lets the pauser go on.
        case wakeForSpaceRetry(generation: Int)
        case setTrim(Bool), setThrottle(Bool), setMicClosed(Bool), setAudio(AudioBackground)
        /// Raises the guest's vCPU threads to the system's user-initiated
        /// quality of service (true), or gives them back what they had.
        case setBoost(Bool)
        /// The guest's session says it is not playing in the Keep media
        /// playing mode (`mediaPaused`): the output rests its engine while
        /// the guest is silent.
        case setMediaPaused(Bool)
        /// The media's pause, its end, or a seek (`CushionPlan`): the output's
        /// cushion holds, plays on or drops the sound it keeps.
        case cushion(CushionCommand)
        case dispatch(AndroidMediaOp, package: String)
        /// Closes the Picture in Picture window if one is up.
        case stopWindow
        case armMarker, disarmMarker, pauseRunClock, resumeRunClock
        case beginAssertion(AssertionKind), endAssertion(AssertionKind)
        /// `deadline`, where there is one, is a time on the machine's clock the
        /// timer is for, and it is kept whatever the effects before this one
        /// took (a write-back that waits): the carrier arms it for what is left
        /// of the time, not for `after` from when it carries this out.
        case armTimer(TimerKind, after: Double, token: Int, deadline: Double? = nil)
        case cancelTimer(TimerKind)
    }

    // MARK: State

    private(set) var run = RunState.noGuest(inForeground: true, gpuHeld: false)
    private(set) var interruption = Interruption.none
    private(set) var media = MediaState()
    /// Bumped when a guest run begins, ends or restarts: what was asked of one
    /// guest is not asked of another, and a frame read of one is not current
    /// for the next.
    private(set) var runGeneration = 0
    private(set) var resumeGeneration = 0
    /// Resumes at or below this were asked of a run that is over: their
    /// completions only arrive.
    private var resumeFloor = 0
    private var timerToken = 0
    private(set) var screenTurnedOff = false
    private(set) var microphoneClosed = false
    private(set) var audio = AudioBackground.front
    /// What the output was last told of the guest's session: it says paused
    /// while the output is in the media mode (`syncMediaPaused`).
    private(set) var mediaPaused = false
    /// What the output's media cushion was last told (`CushionPlan`).
    private(set) var cushion = CushionPlan()
    /// What `send` dispatched while the input was handled: the cushion follows
    /// the same operations the guest was asked for.
    private var sentOps: [AndroidMediaOp] = []
    private(set) var armedTimers: [TimerKind: Int] = [:]
    private(set) var assertions: Set<AssertionKind> = []
    private(set) var markerArmed = false
    private(set) var clockPaused = false
    /// The session the person paused or stopped while it played, or whose
    /// playback a route loss ended: what an interruption does next does not
    /// make it theirs to resume.
    private(set) var personPaused: String?
    /// The playback the host asked to end (a route lost, a call) while the
    /// guest runs, and that its session has not stopped since: the command
    /// went out, and nothing says Android obeyed it. It refuses the keep at
    /// an edge and, behind the screen, is held to `pauseDeadline`.
    private(set) var askedToEnd: Target?
    /// A call, Siri or another app's audio has interrupted the session and
    /// has not ended: the host asked Android to pause, and iOS suspends an
    /// interrupted application that nothing else keeps. It stands across an
    /// edge (a guest is not kept running into a call) and goes with the
    /// guest's run and with the return to the foreground, which iOS reports
    /// no end of for an application that was suspended meanwhile.
    private(set) var callInProgress = false
    /// What was owed to the media and not paid (`Ledger`).
    private(set) var ledger = Ledger()
    /// Whether the guest's vCPUs run at the system's background priority: what
    /// the runtime was last told. A guest that runs unseen is throttled only
    /// while no sound reaches the output (`syncThrottle`).
    private(set) var throttled = false
    /// Whether the guest's vCPUs run at the system's user-initiated quality of
    /// service: what the runtime was last told. They do exactly while a guest
    /// that runs unseen has its measures and is not throttled, which is the
    /// lift for its sound (`syncBoost`), and are given back before the
    /// throttle holds them down and before the measures end.
    private(set) var boosted = false
    /// Whether the measures of a guest that runs unseen stand
    /// (`applyMeasures` to `removeMeasures`).
    private var measured = false
    /// Until when a window's vCPUs may be held at full speed for a sound that
    /// the media reader announced and the output has not started: set at the
    /// first announcement and kept until an output has started, whether the
    /// lift ended or not, so that no second lift is given
    /// (`soundExpectedBound`). Only the reader's reports write it.
    private var soundLiftEnd: Double?
    /// The reader's last word is that a sound is due, and the output has not
    /// started it.
    private var soundAnnounced = false
    /// Until when the person's own Play holds the vCPUs of a guest that runs
    /// unseen at full speed (`personPlayed`): a fresh bound at every such Play,
    /// whatever the reader announced or said since, and none of the reader's
    /// allowance is spent by it.
    private var playLiftEnd: Double?

    private var env = Environment()
    private var now = 0.0
    private var out: [Effect] = []

    // MARK: What the state says

    /// What the application shows as the phase.
    var phase: PauseController.Phase {
        switch run {
        case .noGuest(let inForeground, _): inForeground ? .foreground : .paused
        case .foreground: .foreground
        case .backgroundMedia: .media
        case .backgroundKept: .pictureInPicture
        case .backgroundPaused, .backgroundWaking, .terminated: .paused
        }
    }

    var inForeground: Bool {
        switch run {
        case .noGuest(let inForeground, _): inForeground
        case .foreground: true
        case .terminated(let inForeground, _): inForeground
        default: false
        }
    }

    var gpuHeld: Bool {
        switch run {
        case .noGuest(_, let held): held
        case .terminated(_, let held): held
        case .backgroundPaused, .backgroundMedia, .backgroundWaking: true
        // The window's start releases the GPU: iOS keeps it for the window.
        case .backgroundKept(let kept, _): kept != .window
        case .foreground: false
        }
    }

    var guestRunning: Bool {
        switch run {
        case .noGuest, .terminated: false
        default: true
        }
    }

    /// The application will exit: nothing it says after this is for the
    /// output to act on.
    var isTerminated: Bool {
        if case .terminated = run { true } else { false }
    }

    var isSpacePaused: Bool {
        switch run {
        case .foreground(_, .paused), .backgroundPaused(.paused, _, _): true
        default: false
        }
    }

    /// Resumes asked and not yet returned.
    var resumesInFlight: Int {
        switch run {
        case .foreground(.resuming(let inFlight, _), _): inFlight
        case .backgroundPaused(_, let resuming, _): resuming
        case .backgroundMedia(_, let resuming): resuming
        case .backgroundKept(_, let resuming): resuming
        case .backgroundWaking(.resuming, _, _, let resuming): resuming + 1
        case .backgroundWaking(.waitingForOutput, _, _, let resuming): resuming
        default: 0
        }
    }

    /// The session an interruption holds while it lasts, or its recovery
    /// waits (an interruption that ended and whose Play is still on its way):
    /// the interruption keeps its claim and the card past the retention of an
    /// ordinary pause, because playback resumes whenever the system says it
    /// should, however long the interruption was.
    var heldPackage: String? {
        switch interruption {
        case .interrupted(let target, _):
            return target.run == runGeneration ? target.package : nil
        case .settlingBackground(let recovery), .awaitingForegroundResume(let recovery, _):
            return recovery.target.run == runGeneration ? recovery.target.package : nil
        case .none:
            if case .backgroundWaking(.resuming(_, _, let autoPlay?, _), _, _, _) = run, autoPlay.target.run == runGeneration {
                return autoPlay.target.package
            }
            return nil
        }
    }

    /// Whether the guest's output counts: the guest runs, or is about to. A
    /// guest whose quiesce is owed to a resume still runs: its sound is real,
    /// and the person can take it back to the front before the quiesce is
    /// issued.
    var guestLiveForAudio: Bool {
        switch run {
        case .foreground(_, .none), .backgroundMedia, .backgroundKept, .backgroundWaking: true
        case .backgroundPaused(.none, _, .some): true
        default: false
        }
    }

    /// The guest is awake in front: nothing is still resuming and none is
    /// paused for space.
    var guestIsAwake: Bool {
        switch run {
        case .noGuest(true, _), .foreground(.awake, .none): true
        default: false
        }
    }

    /// The guest can be asked something over the adb connection, and a
    /// command can be sent to Android: it is awake in front, or it runs behind
    /// its screen for media (kept, or woken for a command and back) and no
    /// resume is under way.
    var guestCanBeAsked: Bool {
        switch run {
        case .foreground(.awake, .none): true
        case .backgroundMedia(_, let resuming): resuming == 0
        case .backgroundKept(_, let resuming): resuming == 0
        case .backgroundWaking(.waitingForOutput, _, _, let resuming): resuming == 0
        default: false
        }
    }

    /// The level the host's audio output must be at for this state.
    var desiredAudio: AudioBackground {
        switch run {
        case .noGuest, .foreground: .front
        case .backgroundMedia, .backgroundKept, .backgroundWaking: .media
        case .backgroundPaused: .paused
        case .terminated: audio
        }
    }

    private var effectiveRun: MediaRunConditions {
        var conditions = env.run
        if isSpacePaused { conditions.pausedForSpace = true }
        return conditions
    }

    /// What the rule says now.
    func verdict(run conditions: MediaRunConditions, at time: Double) -> MediaVerdict {
        var conditions = conditions
        if isSpacePaused { conditions.pausedForSpace = true }
        guard guestRunning else { return .refuse(.noSession) }
        return MediaRule.verdict(run: conditions, state: media, now: time)
    }

    /// How many resumes may be outstanding at once (D8): the runtime serves
    /// them in order, and a person who toggles the space pause faster than
    /// the guest wakes asks for no more of it.
    static let resumeBound = 2

    /// Whether `spacePause` can begin: the guest runs, is not paused, and has
    /// no more resumes outstanding than the bound lets one more follow.
    var canBeginSpacePause: Bool {
        guard resumesInFlight < Self.resumeBound else { return false }
        switch run {
        case .foreground(_, .none), .backgroundMedia, .backgroundKept, .backgroundWaking: return true
        default: return false
        }
    }

    /// Whether the person's resume of a space pause can begin: the resumes
    /// still outstanding leave room for one more.
    var canResumeFromSpacePause: Bool {
        guard resumesInFlight < Self.resumeBound else { return false }
        if case .foreground(_, .paused) = run { return true }
        return false
    }

    /// Whether the pauser's retry may wake the guest: the guest is paused for
    /// space, and its wake is one more resume the bound has room for.
    var canWakeForSpaceRetry: Bool {
        guard resumesInFlight < Self.resumeBound else { return false }
        switch run {
        case .foreground(_, .paused), .backgroundPaused(.paused, _, _): return true
        default: return false
        }
    }

    // MARK: Inputs

    mutating func handle(_ input: Input, env: Environment, at now: Double) -> [Effect] {
        self.env = env
        self.now = now
        out = []
        // A route loss that nothing could end is carried for a short bound,
        // whichever input comes first after it.
        ledger.expire(at: now)
        let sessionBefore = media.session
        sentOps = []
        switch input {
        case .guestDidStart: guestDidStart()
        case .guestDidEnd: guestDidEnd()
        case .guestDidRestart: guestDidRestart()
        case .willResignActive: willResignActive()
        case .didEnterBackground: didEnterBackground()
        case .willEnterForeground: willEnterForeground()
        case .willTerminate: willTerminate()
        case .resumeCompleted(let generation): resumeCompleted(generation)
        case .mediaSession(let session, let uptimeMs, let guestRun): mediaSessionDidChange(session, uptimeMs, guestRun)
        case .audio(let event): audioEvent(event)
        case .remote(let command, let card): remoteCommand(command, card: card)
        case .timer(let kind, let token): timerFired(kind, token)
        case .beginSpacePause: beginSpacePause()
        case .spacePauseRunning: spacePauseRunning()
        case .resumeFromSpacePause: resumeFromSpacePause()
        case .spaceRetryWake: spaceRetryWake()
        case .look: syncBackgroundMedia()
        case .windowStarted: windowStarted()
        case .windowFailed: windowFailed()
        case .windowStopped: windowStopped()
        case .didBecomeActive: didBecomeActive()
        case .modeChanged: modeChanged()
        case .callChanged: break
        }
        endAKeepWhileACallStands()
        payLedger()
        syncThrottle()
        media.held = heldPackage
        syncMediaPaused()
        syncCushion(input, before: sessionBefore)
        let effects = out
        out = []
        return effects
    }

    // MARK: Helpers

    /// The output rests its engine for a card that says paused, and for none
    /// else: the guest's own session says it does not play (a tap changes
    /// nothing until the guest says so, and a session that says it plays
    /// while its sound is silent is not one that paused), only in the Keep
    /// media playing mode (a Picture in Picture window passes the output
    /// through untouched), and not for a run that is ending. So a quiesce, a
    /// reset, a return to the front and the end of the session all clear it.
    private mutating func syncMediaPaused() {
        let paused = audio == .media && env.mode == .media && !isTerminated
            && media.session?.isPlaying == false
            && NowPlayingPlan.showsPaused(state: media, mode: env.mode, now: now)
        guard mediaPaused != paused else { return }
        mediaPaused = paused
        out.append(.setMediaPaused(paused))
    }

    /// The output's media cushion is told what the host asked of the guest's
    /// media and what the guest's session did (`CushionPlan`), when the output
    /// keeps one. What the host asked is what `send` dispatched: the one
    /// decision, whoever wanted it and whenever a queued command went out.
    private mutating func syncCushion(_ input: Input, before: MediaSession?) {
        let ops = sentOps
        sentOps = []
        let depth = env.cushionMilliseconds
        guard depth > 0 else { return }
        var commands: [CushionCommand] = []
        let waited = cushion.awaitingGuest
        for op in ops { commands += cushion.sent(op, at: now) }
        switch input {
        case .mediaSession(_, _, let guestRun):
            guard guestRunning, guestRun == runGeneration else { break }
            commands += cushion.session(from: before, to: media.session, depthMilliseconds: depth, at: now)
        case .guestDidStart, .guestDidEnd, .guestDidRestart, .willTerminate:
            commands += cushion.runEnded()
        case .modeChanged:
            // The mode that passes no media through keeps no cushion.
            if !env.mode.passesMediaThrough { commands += cushion.discard() }
        default:
            break
        }
        endCushionCheck(commands, waited: waited)
        for command in commands { out.append(.cushion(command)) }
    }

    /// The guest's answer to a Pause the person gave is waited for for a
    /// bound, and not after it was given or the hold ended.
    private mutating func endCushionCheck(_ commands: [CushionCommand], waited: Bool) {
        if commands.contains(.hold), cushion.awaitingGuest {
            armTimer(.cushionCheck, after: cushion.answerRemaining(at: now))
        } else if (waited && !cushion.awaitingGuest) || !cushion.held {
            cancelTimer(.cushionCheck)
        }
    }

    private mutating func emitAudio(_ mode: AudioBackground) {
        guard audio != mode else { return }
        sayAudio(mode)
    }

    /// The level, said whether or not it changes.
    private mutating func sayAudio(_ mode: AudioBackground) {
        audio = mode
        out.append(.setAudio(mode))
    }

    private mutating func armTimer(_ kind: TimerKind, after seconds: Double, deadline: Double? = nil) {
        if armedTimers[kind] != nil { out.append(.cancelTimer(kind)) }
        timerToken += 1
        armedTimers[kind] = timerToken
        out.append(.armTimer(kind, after: max(seconds, 0), token: timerToken, deadline: deadline))
    }

    private mutating func cancelTimer(_ kind: TimerKind) {
        guard armedTimers.removeValue(forKey: kind) != nil else { return }
        out.append(.cancelTimer(kind))
    }

    private mutating func beginAssertion(_ kind: AssertionKind) {
        if assertions.insert(kind).inserted { out.append(.beginAssertion(kind)) }
    }

    private mutating func endAssertion(_ kind: AssertionKind) {
        if assertions.remove(kind) != nil { out.append(.endAssertion(kind)) }
    }

    private mutating func setMarker(_ armed: Bool) {
        if armed {
            markerArmed = true
            out.append(.armMarker)
        } else if markerArmed {
            markerArmed = false
            out.append(.disarmMarker)
        }
    }

    private mutating func setClockPaused(_ paused: Bool) {
        if paused, !clockPaused {
            clockPaused = true
            out.append(.pauseRunClock)
        } else if !paused, clockPaused {
            clockPaused = false
            out.append(.resumeRunClock)
        }
        syncCushionGuest()
    }

    /// The guest answers the person's Pause only while it runs: the answer
    /// timer stops with the guest and goes on, with what was left of its
    /// bound, when the guest does.
    private mutating func syncCushionGuest() {
        cushion.guest(running: !clockPaused, at: now)
        guard cushion.held, cushion.awaitingGuest else { return }
        if clockPaused {
            cancelTimer(.cushionCheck)
        } else {
            armTimer(.cushionCheck, after: cushion.answerRemaining(at: now))
        }
    }

    private mutating func closeMicrophone() {
        guard !microphoneClosed else { return }
        microphoneClosed = true
        out.append(.setMicClosed(true))
    }

    private mutating func openMicrophone() {
        guard microphoneClosed else { return }
        microphoneClosed = false
        out.append(.setMicClosed(false))
    }

    /// What a guest that runs unseen runs under: its page cache trimmed and,
    /// while no sound reaches the output, its vCPUs at background priority; and
    /// while one does, its vCPUs raised to the user-initiated quality of
    /// service (`syncBoost`).
    private mutating func applyMeasures() {
        measured = true
        out.append(.setTrim(true))
        setThrottle(!soundPlays)
    }

    /// Whether the guest's sound reaches the output, on the output's own
    /// reckoning: a stream that runs or stopped within `OutputState.stopWindow`
    /// (Android's output standby, so a gap between two tracks is no gap), and
    /// that has not played 60 s of digital silence.
    private var soundPlays: Bool { media.output.isSounding(at: now) }

    /// Whether a sound that was announced (the media reader's report for a
    /// window, the person's Play) is still awaited at the output.
    private var soundExpected: Bool {
        (soundAnnounced && (soundLiftEnd.map { now <= $0 } ?? false)) || (playLiftEnd.map { now <= $0 } ?? false)
    }

    /// The ends of the lifts that stand: the reader's and the person's Play's.
    private var soundLiftsAhead: [Double] {
        var ends: [Double] = []
        if soundAnnounced, let end = soundLiftEnd, end >= now { ends.append(end) }
        if let end = playLiftEnd, end >= now { ends.append(end) }
        return ends
    }

    private mutating func forgetSoundExpected() {
        soundAnnounced = false
        soundLiftEnd = nil
        playLiftEnd = nil
    }

    private mutating func setThrottle(_ on: Bool) {
        if throttled != on {
            throttled = on
            // The raise ends before the throttle holds the threads down.
            if on { syncBoost() }
            out.append(.setThrottle(on))
        }
        // And begins after the throttle's end.
        syncBoost()
    }

    /// The vCPUs are raised exactly while the measures stand and the throttle
    /// is off: the same lift the throttle's rule decides (`setThrottle` is its
    /// only writer), so no second rule says when a guest's sound is lifted.
    private mutating func syncBoost() {
        let raised = measured && !throttled
        guard boosted != raised else { return }
        boosted = raised
        out.append(.setBoost(raised))
    }

    /// A guest that runs unseen is throttled while it plays nothing, and runs
    /// at full speed while sound reaches the output: the sound path has about
    /// 20 ms of slack, which a throttled vCPU does not keep; and while a sound
    /// that was announced is awaited. Looked at after every input, and at the
    /// end of the sound window and of the lift by the recheck timer.
    private mutating func syncThrottle() {
        switch run {
        case .backgroundMedia, .backgroundKept(.window, _): setThrottle(!(soundPlays || soundExpected))
        default: break
        }
    }

    /// Whether `session` is media that plays and is not waiting for something:
    /// the sound is due from it.
    private static func soundIsDue(of session: MediaSession?) -> Bool {
        guard let session, MediaRule.refusal(of: session) == nil else { return false }
        return !AndroidPlayback.isWaiting(session.state)
    }

    /// The media reader told the host's session. A window's vCPUs run at full
    /// speed from the reading that says media began to play (it comes before
    /// the guest's stream opens) until the output starts or
    /// `soundExpectedBound` has passed since the first such reading; a reading
    /// that says it plays no more ends the wait. Only a change counts, and only
    /// where no stream runs (the stop window of the one before does not count
    /// as one): a session that plays on, silent or not, is read again every few
    /// seconds and holds nothing, and a stream that runs is the output's own.
    private mutating func expectSound(from session: MediaSession?, wasDue: Bool) {
        guard case .backgroundKept(.window, _) = run else { return }
        guard Self.soundIsDue(of: session) else {
            soundAnnounced = false
            return
        }
        guard !wasDue, media.output.stream != .running else { return }
        soundAnnounced = true
        if soundLiftEnd == nil {
            soundLiftEnd = now + Self.soundExpectedBound
        }
    }

    /// The guest is quiesced: nothing plays, and no Pause is waited for.
    private mutating func quiescedMedia() {
        media.quiesced(at: now)
        endAskedToEnd()
    }

    /// Nothing is known of the media: the run ended or restarted.
    private mutating func resetMedia() {
        media.reset()
        endAskedToEnd()
    }

    private mutating func endAskedToEnd() {
        askedToEnd = nil
        cancelTimer(.pauseDeadline)
    }

    /// Whether the host asked the session that plays to end, and it has gone
    /// on playing since.
    private var askedToEndStands: Bool {
        guard let asked = askedToEnd, asked.run == runGeneration, let session = media.session,
              session.package == asked.package, session.isPlaying else { return false }
        return true
    }

    /// Whether a call stands now. The system's answer, asked again at every
    /// input and never remembered, is the call's own where it gives one: the
    /// audio session tells an application nothing of a call it was suspended
    /// through or that took no audio session, and may never deliver the end of
    /// an interruption the system says is over. Where the system cannot be
    /// asked (nil), the interruption the audio session reported stands until
    /// its own end.
    private var callStands: Bool {
        env.callActive ?? callInProgress
    }

    /// Whether what the host asked of the media stands at an edge: a call that
    /// has not ended, a Pause the session has not obeyed (a route lost, a call)
    /// and a route loss that nothing could end. It survives a return to the
    /// foreground and a second leave, whatever deadline ran behind the edge.
    private var keepIsRefusedByTheMedia: Bool {
        callStands || askedToEndStands || unpaidLossStands()
    }

    private mutating func removeMeasures() {
        cancelTimer(.outputRecheck)
        forgetSoundExpected()
        measured = false
        setThrottle(false)
        out.append(.setTrim(false))
    }

    /// What a kept guest runs under goes with the keep: a guest in a window is
    /// throttled and trimmed, and one still waiting for the window has neither.
    private mutating func removeKeptMeasures(_ kept: Kept) {
        switch kept {
        case .awaitingWindow: break
        case .window: removeMeasures()
        }
    }

    /// Ends what waited on a window that did not come, whatever ends it.
    private mutating func endWindowWait() {
        cancelTimer(.windowStart)
        endAssertion(.window)
    }

    /// Drops what an interruption's end would do, and its wait.
    private mutating func cancelInterruption() {
        if case .settlingBackground = interruption { cancelTimer(.interruptionSettle) }
        interruption = .none
    }

    /// Asks Android's session `package` for what `command` means now, if the
    /// guest can be asked and the session offers it.
    @discardableResult
    private mutating func send(_ command: RemoteCommand, to package: String) -> Bool {
        guard guestCanBeAsked, env.mode.passesMediaThrough, effectiveRun.allowsMedia,
              let session = media.session, session.package == package,
              let op = NowPlayingPlan.op(for: command, state: media, now: now)
        else { return false }
        out.append(.dispatch(op, package: package))
        sentOps.append(op)
        media.commandSent(op, at: now)
        // What ends the playback pays a route loss that was carried.
        if op == .pause || op == .stop { ledger.settle(package: package) }
        // A Play that iOS authorised, or the person asked for, answers the
        // Pause the host asked: it is no longer awaited.
        if op == .play, askedToEnd?.package == package { endAskedToEnd() }
        return true
    }

    /// The screen and the microphone come back once the guest runs in the
    /// foreground: the screen needs the GPU and a running guest. The power key
    /// is pressed only for a display read off: one that is on, or that cannot
    /// be read, would be turned off by it.
    private mutating func restoreForegroundMedia() {
        guard case .foreground(.awake, .none) = run else { return }
        if screenTurnedOff {
            screenTurnedOff = false
            if env.displayActive == false { out.append(.pressPowerKey) }
        }
        openMicrophone()
    }

    /// Pauses the guest, or owes the quiesce while a resume is outstanding:
    /// nothing can be asked of a guest that is coming back, and the process
    /// stays scheduled (`mediaQuiesce`) until the quiesce is issued. What the
    /// ledger owes the media is paid by the quiesce, and a return to the
    /// foreground before it is issued finds it still owed. Returns what is
    /// owed, to record in the state that follows.
    private mutating func suspend(reason: String, resuming: Int, wait: Bool = true) -> OwedQuiesce? {
        setClockPaused(true)
        guard resuming == 0 else {
            beginAssertion(.mediaQuiesce)
            return OwedQuiesce(reason: reason)
        }
        quiescedMedia()
        ledger.discharge()
        emitQuiesce(reason: reason, wait: wait)
        return nil
    }

    private mutating func emitQuiesce(reason: String, wait: Bool) {
        out.append(.quiesce(reason: reason, wait: wait))
    }

    // MARK: A guest's run

    private mutating func guestDidStart() {
        let inFront: Bool
        let held: Bool
        switch run {
        case .noGuest(let front, let gpu), .terminated(let front, let gpu): (inFront, held) = (front, gpu)
        default: return
        }
        runGeneration += 1
        resumeFloor = resumeGeneration
        resetMedia()
        personPaused = nil
        callInProgress = false
        ledger.discharge()
        interruption = .none
        screenTurnedOff = false
        openMicrophone()
        // Front is the level already, and is said all the same: the output
        // takes an application for one in front only once it has been told.
        if inFront { sayAudio(.front) }
        setClockPaused(false)
        run = .foreground(resume: .awake, space: .none)
        if inFront {
            if held { out.append(.releaseGPU) }
            return
        }
        // The application left while the guest was starting: nothing of it
        // existed to pause then, and the edge applies now.
        leaveForeground(resume: .awake, space: .none, gpuAlreadyHeld: held)
    }

    private mutating func guestDidEnd() {
        guard guestRunning else { return }
        let front = inForeground
        let held = gpuHeld
        let wasSpacePaused = isSpacePaused
        var hadMeasures = false
        if case .backgroundMedia = run { hadMeasures = true }
        for kind in TimerKind.allCases { cancelTimer(kind) }
        cancelInterruption()
        endAssertion(.mediaGrace)
        endAssertion(.mediaRemote)
        endAssertion(.mediaQuiesce)
        endAssertion(.window)
        if hadMeasures { removeMeasures() }
        if case .backgroundKept(let kept, _) = run { removeKeptMeasures(kept) }
        // No raise outlives the guest, whatever run it ended in.
        measured = false
        syncBoost()
        openMicrophone()
        screenTurnedOff = false
        emitAudio(.front)
        resetMedia()
        personPaused = nil
        callInProgress = false
        ledger.discharge()
        runGeneration += 1
        resumeFloor = resumeGeneration
        if wasSpacePaused {
            out.append(.endSpacePauser)
            setClockPaused(false)
        }
        // No guest is left to be found hibernated by a launch after this one.
        setMarker(false)
        run = .noGuest(inForeground: front, gpuHeld: held)
    }

    /// The guest restarted itself and its new kernel is up. Nothing the host
    /// knew of the old kernel's media holds: its session, its output and what
    /// waited for it are forgotten, and a guest kept running behind its screen
    /// needs fresh evidence within the grace period to be kept. What the
    /// policy applied belonged to the old kernel too: it is applied again. So
    /// do the resumes asked of the old kernel: the new kernel runs, whatever
    /// they return and whether they return at all, and the quiesce of a guest
    /// that the evidence does not keep is bound by its grace period, not by a
    /// resume that may never come back.
    private mutating func guestDidRestart() {
        guard guestRunning else { return }
        runGeneration += 1
        cancelInterruption()
        resetMedia()
        personPaused = nil
        ledger.discharge()
        // The new kernel's vCPUs have no policy, whatever the old one's had.
        throttled = false
        forgetSoundExpected()
        switch run {
        case .foreground(.resuming, .none):
            resumeFloor = resumeGeneration
            run = .foreground(resume: .awake, space: .none)
            setClockPaused(false)
            setMarker(false)
            restoreForegroundMedia()
        case .backgroundMedia(let grace, _):
            resumeFloor = resumeGeneration
            cancelTimer(.outputRecheck)
            setClockPaused(false)
            applyMeasures()
            if microphoneClosed { out.append(.setMicClosed(true)) }
            enterRestartGrace(from: grace, resuming: 0)
        case .backgroundKept(let kept, _):
            // The new kernel boots with none of what the old one was given.
            resumeFloor = resumeGeneration
            setClockPaused(false)
            switch kept {
            case .awaitingWindow: break
            case .window:
                cancelTimer(.outputRecheck)
                applyMeasures()
            }
            if microphoneClosed { out.append(.setMicClosed(true)) }
            run = .backgroundKept(kept, resuming: 0)
        case .backgroundWaking:
            resumeFloor = resumeGeneration
            cancelTimer(.remoteStartWait)
            endAssertion(.mediaRemote)
            setClockPaused(false)
            applyMeasures()
            if microphoneClosed { out.append(.setMicClosed(true)) }
            enterRestartGrace(from: .keeping, resuming: 0)
        case .backgroundPaused(.none, _, let owed?):
            // The guest runs behind the edge, and its quiesce no longer waits
            // for a resume of the old kernel.
            resumeFloor = resumeGeneration
            emitOwedQuiesce(owed)
            run = .backgroundPaused(space: .none, resuming: 0, owedQuiesce: nil)
        default:
            break
        }
    }

    /// A restarted guest has nothing to show: the grace runs from the loss,
    /// which a period already running keeps, shortened to the plain length.
    private mutating func enterRestartGrace(from grace: Grace, resuming: Int) {
        switch grace {
        case .inGrace(let lossAt, let duration, let restarted):
            run = .backgroundMedia(
                grace: .inGrace(lossAt: lossAt, duration: MediaRule.plainGrace, restarted: restarted), resuming: resuming)
            if duration != MediaRule.plainGrace { armTimer(.grace, after: lossAt + MediaRule.plainGrace - now) }
        case .keeping:
            beginAssertion(.mediaGrace)
            run = .backgroundMedia(grace: .inGrace(lossAt: now, duration: MediaRule.plainGrace), resuming: resuming)
            armTimer(.grace, after: MediaRule.plainGrace)
        }
    }

    // MARK: The edges

    private mutating func willResignActive() {
        guard case .foreground(_, .none) = run else { return }
        out.append(.flush(wait: false))
    }

    private mutating func didEnterBackground() {
        // A Play that an interruption's end left waiting for a resume or for
        // the settle belongs to that foreground: it does not outlive the edge.
        switch interruption {
        case .settlingBackground, .awaitingForegroundResume: cancelInterruption()
        case .none, .interrupted: break
        }
        switch run {
        case .noGuest(true, let held):
            run = .noGuest(inForeground: false, gpuHeld: held)
        case .foreground(let resume, let space):
            leaveForeground(resume: resume, space: space, gpuAlreadyHeld: false)
        default:
            break
        }
    }

    /// The edge of a guest that runs in front: keep it running behind the
    /// screen, pause it with its card kept, or pause it. The order of the first
    /// is: the bound on the hold is armed before anything can
    /// wait, Android's screen goes off before the hold lands (a screen that is
    /// drawing when it does leaves its threads waiting on a GPU that does not
    /// answer), the hold lands once the guest's GPU requests have been quiet
    /// (the windows the screen's going off tears down finish their requests
    /// first; the bound is the limit), and the guest's storage is written back
    /// last, inside the edge's budget. A Pause still owed from the foreground resume, and a
    /// route loss that nothing could end, refuse the keep: the guest is paused
    /// with the Pause carried to its quiesce.
    private mutating func leaveForeground(resume: Resume, space: SpaceState, gpuAlreadyHeld: Bool) {
        // The microphone is closed before anything can wait, on every path of
        // the edge: a guest that records keeps the host's input, and with it
        // the audio session, alive behind the screen (iOS does not suspend a
        // background audio app that is recording), whatever happens to the
        // guest. The return opens it again (`restoreForegroundMedia`).
        closeMicrophone()
        var resuming = 0
        if case .resuming(let inFlight, _) = resume { resuming = inFlight }
        // A Pause that the guest still owes while it resumes is carried to the
        // quiesce, and refuses the keep.
        let owedWhileResuming = resuming > 0 && media.session.flatMap { ledger.owed(for: $0.package) } != nil
        if space == .none, env.mode == .media, !owedWhileResuming {
            // A call, a route loss that nothing could end, and a Pause that
            // the host asked and the session has not obeyed (a route lost, a
            // call), are not the media to keep.
            let lost = keepIsRefusedByTheMedia
            var refused = false
            switch MediaRule.verdict(run: effectiveRun, state: media, now: now) {
            case .keep where !lost:
                emitAudio(.media)
                out.append(.armGPUHold(after: Self.gpuHoldBound))
                turnScreenOff()
                out.append(.holdGPUWhenIdle(quiet: Self.gpuIdleQuiet))
                out.append(.flush(wait: true))
                applyMeasures()
                run = .backgroundMedia(grace: .keeping, resuming: resuming)
                setMarker(true)
                // A stream that stopped just now is looked at again when its
                // sound window ends.
                syncRecheckTimer()
                return
            case .keep:
                refused = true
            case .refuse(.notPlaying), .refuse(.noSound), .refuse(.silent):
                refused = true
            default:
                break
            }
            if refused, media.cardIsKept(at: now) {
                out.append(.armGPUHold(after: Self.gpuHoldBound))
                turnScreenOff()
                out.append(.holdGPUWhenIdle(quiet: Self.gpuIdleQuiet))
                emitAudio(.paused)
                let pending = suspend(reason: "background", resuming: resuming)
                run = .backgroundPaused(space: .none, resuming: resuming, owedQuiesce: pending)
                setMarker(true)
                return
            }
        }
        // Picture in Picture keeps the guest for a window, whether or not
        // media plays. A guest paused for space has none, and neither has one
        // that a call or a route lost has stood in the way of: the host asked
        // Android to end what plays, and the guest is not kept for a window
        // while that stands.
        if space == .none, !keepIsRefusedByTheMedia {
            if env.mode == .pictureInPicture, env.window != .none {
                enterWindow(resuming: resuming, gpuAlreadyHeld: gpuAlreadyHeld)
                return
            }
        }
        if !gpuAlreadyHeld { out.append(.holdGPU) }
        emitAudio(.paused)
        var pending: OwedQuiesce?
        if space == .none {
            // The quiesce ends what plays, and so pays the Pause the guest
            // owed; if the person comes back before it is issued, that Pause
            // is owed again.
            pending = suspend(reason: "background", resuming: resuming)
        }
        run = .backgroundPaused(space: space, resuming: resuming, owedQuiesce: pending)
        setMarker(true)
    }

    /// The edge of a guest kept in the Picture in Picture window. The GPU is held
    /// first and the guest's storage written back inside the edge's budget, as
    /// at every edge; the window then has `windowStartBudget` to show, unless it
    /// is up already. Android's screen stays on: it is what the window shows.
    private mutating func enterWindow(resuming: Int, gpuAlreadyHeld: Bool) {
        emitAudio(.media)
        // The wait for the window counts from the leave: the hold and the
        // write-back take their time inside it, and a window that iOS shows is
        // shown whatever the edge's own work took.
        let waits = env.window != .active
        if waits {
            beginAssertion(.window)
            armTimer(.windowStart, after: Self.windowStartBudget)
        }
        if !gpuAlreadyHeld { out.append(.holdGPU) }
        out.append(.flush(wait: true))
        setMarker(true)
        if waits {
            run = .backgroundKept(.awaitingWindow, resuming: resuming)
        } else {
            out.append(.releaseGPU)
            applyMeasures()
            run = .backgroundKept(.window, resuming: resuming)
            syncRecheckTimer()
        }
    }

    /// The window is on screen: the host GPU stays available for it, and the
    /// guest may use it again.
    private mutating func windowStarted() {
        guard case .backgroundKept(.awaitingWindow, let resuming) = run else { return }
        endWindowWait()
        out.append(.releaseGPU)
        applyMeasures()
        run = .backgroundKept(.window, resuming: resuming)
        syncRecheckTimer()
    }

    /// iOS would not show the window.
    private mutating func windowFailed() {
        guard case .backgroundKept(.awaitingWindow, _) = run else { return }
        quiesceFromKept(reason: "picture in picture did not start", stopsWindow: false)
    }

    /// The person closed the window. In front that is the application's own
    /// doing and changes nothing; behind the edge nothing keeps the process
    /// running any more, so the guest is paused.
    private mutating func windowStopped() {
        switch run {
        case .backgroundKept(.awaitingWindow, _):
            windowFailed()
        case .backgroundKept(.window, _):
            quiesceFromKept(reason: "picture in picture closed", stopsWindow: false)
        default:
            break
        }
    }

    /// Another mode was chosen while the guest runs. Settings shows the choice
    /// in front, so nothing is kept behind an edge when it is made, and the
    /// mode is read at the next leave. What the change touches at once is what
    /// stood on the old mode: a window that is up in front is not wanted by any
    /// mode but Picture in Picture and is closed, and a guest that still is kept
    /// for a window its mode no longer names (a change that reached the machine
    /// behind the edge) is paused as when the window closes. A call, a route
    /// lost and what is owed to the media are not the mode's: they stand across
    /// the change. A guest kept for media follows the media rule, which no mode
    /// ends.
    private mutating func modeChanged() {
        if case .backgroundKept = run {
            if env.mode != .pictureInPicture { quiesceFromKept(reason: "background mode changed") }
            return
        }
        guard inForeground, guestRunning, env.mode != .pictureInPicture, env.window == .active else { return }
        out.append(.stopWindow)
    }

    /// The application is active: a window that is still up has done its work.
    private mutating func didBecomeActive() {
        guard inForeground, guestRunning, env.window == .active else { return }
        out.append(.stopWindow)
    }

    /// Whether a route loss that was not paid still stands for the session
    /// that plays.
    private func unpaidLossStands() -> Bool {
        guard let session = media.session, session.isPlaying else { return false }
        return ledger.entries.contains { entry in
            entry.owed.origin == .routeLoss && entry.owed.target.package == session.package
                && entry.expires.map { now <= $0 } ?? true
        }
    }

    private mutating func turnScreenOff() {
        guard env.displayActive != false else { return }
        out.append(.pressPowerKey)
        screenTurnedOff = true
        out.append(.waitDisplayOff)
    }

    /// Returns to the foreground. The marker stays while the resume is under
    /// way: a guest whose hibernated RAM cannot be restored ends the process
    /// inside it, and the next launch should still say the guest restarted.
    /// What was owed to the media (a Pause, a quiesce, a queued command that
    /// ends playback) is owed in front too, and goes out when the resume
    /// returns.
    private mutating func willEnterForeground() {
        // iOS reports no end of a call to an application that was suspended
        // through it, so a call this application heard begin may be over
        // without a word. The return ends what is known of it only when the
        // system says no call is connected; one that is still connected stands
        // across the return, and so does one the system cannot be asked about
        // (the call's end is then the interruption's own).
        if env.callActive == false { callInProgress = false }
        switch run {
        case .noGuest(false, let held):
            if held { out.append(.releaseGPU) }
            emitAudio(.front)
            run = .noGuest(inForeground: true, gpuHeld: false)
        case .backgroundMedia(_, let resuming):
            cancelTimer(.grace)
            cancelTimer(.outputRecheck)
            cancelTimer(.pauseDeadline)
            endAssertion(.mediaGrace)
            removeMeasures()
            emitAudio(.front)
            out.append(.releaseGPU)
            returnToForeground(resuming: resuming)
        case .backgroundKept(let kept, let resuming):
            endWindowWait()
            cancelTimer(.pauseDeadline)
            removeKeptMeasures(kept)
            emitAudio(.front)
            // A window that is up has released the GPU already.
            if kept != .window { out.append(.releaseGPU) }
            returnToForeground(resuming: resuming)
        case .backgroundWaking(let stage, _, _, let resuming):
            cancelTimer(.remoteStartWait)
            endAssertion(.mediaRemote)
            emitAudio(.front)
            out.append(.releaseGPU)
            var outstanding = resuming
            // What the person or the route ended while the guest woke is still
            // owed in front, once the guest is back.
            if case .resuming = stage { outstanding += 1 }
            returnToForeground(resuming: outstanding)
        case .backgroundPaused(let space, let resuming, let owedQuiesce):
            var settling: Recovery?
            if case .settlingBackground(let recovery) = interruption {
                cancelTimer(.interruptionSettle)
                interruption = .none
                // The same check as the timer's: a recovery that waited too
                // long, or for a card that is gone, plays nothing. One that
                // stood on a quiesce this return withdraws paused nothing,
                // unless it owes a Pause of its own.
                var stands = space == .none && recoveryStands(recovery) && media.cardIsKept(at: now)
                if stands, recovery.awaitingQuiesce, owedQuiesce != nil,
                   ledger.owed(for: recovery.target.package)?.origin != .interruption {
                    stands = false
                }
                if stands {
                    settling = recovery
                    settling?.awaitingQuiesce = false
                }
            }
            emitAudio(.front)
            out.append(.releaseGPU)
            if space == .none {
                var generation = resumeGeneration
                var outstanding = resuming
                if owedQuiesce != nil {
                    // The guest was never suspended: the resume it waits for
                    // is the only one needed, and what the quiesce stood for
                    // is a Pause that is still owed. An interruption that
                    // counted on the quiesce paused nothing unless it owes a
                    // Pause of its own.
                    if case .interrupted(let target, true) = interruption {
                        interruption = ledger.owed(for: target.package)?.origin == .interruption
                            ? .interrupted(target, awaitingQuiesce: false) : .none
                    }
                    endAssertion(.mediaQuiesce)
                } else {
                    resumeGeneration += 1
                    generation = resumeGeneration
                    outstanding += 1
                    out.append(.resumeGuest(generation: generation))
                }
                run = .foreground(resume: .resuming(inFlight: outstanding, generation: generation), space: .none)
                if let settling { interruption = .awaitingForegroundResume(settling, generation: generation) }
            } else {
                if resuming == 0 { setMarker(false) }
                run = .foreground(
                    resume: resuming > 0
                        ? .resuming(inFlight: resuming, generation: resumeGeneration) : .awake,
                    space: .paused)
            }
        case .foreground, .noGuest(true, _), .terminated:
            break
        }
    }

    /// Whether the end of an interruption is recent enough, and of this run,
    /// to play the session again.
    private func recoveryStands(_ recovery: Recovery) -> Bool {
        recovery.target.run == runGeneration && now - recovery.endedAt <= Self.recoveryAge
    }

    /// The guest ran behind the edge: it is back in front as soon as the
    /// resumes still outstanding return.
    private mutating func returnToForeground(resuming: Int) {
        if resuming > 0 {
            run = .foreground(resume: .resuming(inFlight: resuming, generation: resumeGeneration), space: .none)
        } else {
            run = .foreground(resume: .awake, space: .none)
            restoreForegroundMedia()
            setMarker(false)
        }
    }

    private mutating func willTerminate() {
        setMarker(false)
        for kind in TimerKind.allCases { cancelTimer(kind) }
        cancelInterruption()
        let front = inForeground
        let held = gpuHeld
        switch run {
        case .foreground(_, .none):
            quiescedMedia()
            emitQuiesce(reason: "terminating", wait: true)
            setClockPaused(true)
        case .backgroundMedia:
            removeMeasures()
            quiescedMedia()
            emitQuiesce(reason: "terminating", wait: true)
            setClockPaused(true)
        case .backgroundKept(let kept, _):
            removeKeptMeasures(kept)
            quiescedMedia()
            emitQuiesce(reason: "terminating", wait: true)
            setClockPaused(true)
        case .backgroundWaking:
            quiescedMedia()
            emitQuiesce(reason: "terminating", wait: true)
            setClockPaused(true)
        case .backgroundPaused(.none, _, let owed) where owed != nil:
            // The quiesce that waited for a resume cannot wait any longer.
            emitQuiesce(reason: "terminating", wait: true)
        case .foreground(_, .paused), .backgroundPaused(.paused, _, _):
            // The pause ends with the guest it held, which is written back
            // and suspended already; the host's work is not.
            out.append(.endSpacePauser)
            out.append(.settleHost(wait: true))
        case .backgroundPaused:
            // The guest was quiesced when the application left.
            out.append(.settleHost(wait: true))
        case .noGuest, .terminated:
            break
        }
        endAssertion(.mediaGrace)
        endAssertion(.mediaRemote)
        endAssertion(.mediaQuiesce)
        endAssertion(.window)
        ledger.discharge()
        run = .terminated(inForeground: front, gpuHeld: held)
    }

    // MARK: A resume returns

    private mutating func resumeCompleted(_ generation: Int) {
        guard generation > resumeFloor else { return }
        switch run {
        case .foreground(.resuming(let inFlight, let latest), let space):
            let remaining = max(inFlight - 1, 0)
            guard remaining == 0 else {
                run = .foreground(resume: .resuming(inFlight: remaining, generation: latest), space: space)
                return
            }
            run = .foreground(resume: .awake, space: space)
            if space == .none { setClockPaused(false) }
            setMarker(false)
            if space == .none { settleAfterForegroundResume(latest: latest) }
            if space == .none { restoreForegroundMedia() }
        case .backgroundWaking(.resuming(let startedEarly, let queue, let autoPlay, let cancelled), let origin, let wake, let resuming):
            guard generation == wake else {
                run = .backgroundWaking(
                    stage: .resuming(startedEarly: startedEarly, queue: queue, autoPlay: autoPlay, cancelled: cancelled),
                    origin: origin, generation: wake, resuming: max(resuming - 1, 0))
                return
            }
            if resuming == 0 { setClockPaused(false) }
            run = .backgroundWaking(stage: .waitingForOutput(played: nil), origin: origin, generation: wake, resuming: resuming)
            if cancelled {
                // Only the session that was ended is ended again: another
                // that plays now is none of this wake's business.
                if let session = media.session, let pause = ledger.owed(for: session.package),
                   pause.target.run == runGeneration, startedEarly || media.isActive(at: now) {
                    deliver(pause, to: session)
                }
                quiesceFromWaking(reason: "media did not start")
                return
            }
            var played: PlayedWake?
            if let autoPlay, recoveryStands(autoPlay), media.cardIsKept(at: now),
               send(.play, to: autoPlay.target.package) {
                played = PlayedWake(package: autoPlay.target.package, at: now)
            }
            for queued in queue {
                let plays = NowPlayingPlan.op(for: queued.command, state: media, now: now) == .play
                if send(queued.command, to: queued.package), plays { played = PlayedWake(package: queued.package, at: now) }
            }
            if played != nil {
                run = .backgroundWaking(stage: .waitingForOutput(played: played), origin: origin, generation: wake, resuming: resuming)
            }
            if startedEarly { promoteWakingToMedia() } else { armTimer(.remoteStartWait, after: Self.remoteStartWait) }
        case .backgroundPaused(let space, let resuming, let owedQuiesce):
            let remaining = max(resuming - 1, 0)
            var pending = owedQuiesce
            if remaining == 0, let owedQuiesce {
                emitOwedQuiesce(owedQuiesce)
                pending = nil
            }
            run = .backgroundPaused(space: space, resuming: remaining, owedQuiesce: pending)
        case .backgroundMedia(let grace, let resuming):
            let remaining = max(resuming - 1, 0)
            run = .backgroundMedia(grace: grace, resuming: remaining)
            if remaining == 0 { setClockPaused(false) }
        case .backgroundKept(let kept, let resuming):
            let remaining = max(resuming - 1, 0)
            run = .backgroundKept(kept, resuming: remaining)
            if remaining == 0 { setClockPaused(false) }
        case .backgroundWaking(.waitingForOutput(let played), let origin, let wake, let resuming):
            let remaining = max(resuming - 1, 0)
            run = .backgroundWaking(stage: .waitingForOutput(played: played), origin: origin, generation: wake, resuming: remaining)
            if remaining == 0 { setClockPaused(false) }
        default:
            break
        }
    }

    private mutating func emitOwedQuiesce(_ owed: OwedQuiesce) {
        ledger.discharge()
        // The quiesce is what paused the guest for an interruption that began
        // over a Play that waited.
        switch interruption {
        case .interrupted(let target, true):
            interruption = .interrupted(target, awaitingQuiesce: false)
        case .settlingBackground(var recovery) where recovery.awaitingQuiesce:
            recovery.awaitingQuiesce = false
            interruption = .settlingBackground(recovery)
        default:
            break
        }
        // Whatever the guest played while the quiesce waited ends with it.
        quiescedMedia()
        emitQuiesce(reason: owed.reason, wait: true)
        endAssertion(.mediaQuiesce)
    }

    /// The last foreground resume returned: what the guest owed goes out, and
    /// the Play that an interruption's end waited for if this is the resume it
    /// waited for.
    private mutating func settleAfterForegroundResume(latest: Int) {
        let package = media.session?.package
        let owed = package.flatMap { ledger.owed(for: $0) }
        payLedger()
        // What the session offers no way to end stays in the ledger.
        let paused = owed != nil && package.flatMap { ledger.owed(for: $0) } == nil
        switch interruption {
        case .awaitingForegroundResume(let recovery, let expected):
            interruption = .none
            // Only a Pause that went out was this interruption's: an end that
            // paused nothing plays nothing. A recovery that waited too long,
            // or for a card that is gone, plays nothing either.
            let paidIfOwed = owed?.origin != .interruption || paused
            if expected == latest, paidIfOwed, recoveryStands(recovery), media.cardIsKept(at: now) {
                send(.play, to: recovery.target.package)
            }
        case .interrupted:
            // The interruption is still under way. If it owed the Pause and
            // none went out (the session no longer plays), it paused nothing
            // and its end plays nothing.
            if let owed, owed.origin == .interruption, !paused { interruption = .none }
        case .none, .settlingBackground:
            break
        }
    }

    // MARK: Android's media

    private mutating func mediaSessionDidChange(_ session: MediaSession?, _ uptimeMs: Int64?, _ guestRun: Int) {
        guard guestRunning else { return }
        // A frame read of an earlier guest run says nothing of this one.
        guard guestRun == runGeneration else { return }
        let oldPlaying = media.session?.isPlaying ?? false
        let soundWasDue = Self.soundIsDue(of: media.session)
        media.update(session: session, uptimeMs: uptimeMs, guestLive: guestLiveForAudio, at: now)
        let package = session?.package
        let playsAfresh = !oldPlaying && (session?.isPlaying ?? false)
        expectSound(from: session, wasDue: soundWasDue)
        // A session that no longer plays, another one, or one that plays
        // afresh, answers the Pause the host asked: it is no longer awaited.
        if let asked = askedToEnd, asked.package != package || !(session?.isPlaying ?? false) || playsAfresh {
            endAskedToEnd()
        }
        if let paused = personPaused, package != paused || playsAfresh { personPaused = nil }
        // An interruption whose Pause Android did without paused nothing, and
        // its end plays nothing.
        if ledger.cancel(selected: package, playing: session?.isPlaying == true, playsAfresh: playsAfresh),
           case .interrupted = interruption {
            interruption = .none
        }
        switch interruption {
        case .interrupted(let target, _):
            if package != target.package || playsAfresh { interruption = .none }
        case .settlingBackground(let recovery), .awaitingForegroundResume(let recovery, _):
            if package != recovery.target.package || playsAfresh { cancelInterruption() }
        case .none:
            break
        }
        // What was owed to a session is not owed to another, nor to one that
        // plays afresh, nor to one that Android says no longer plays.
        switch run {
        case .backgroundWaking(.resuming(let startedEarly, let queue, var autoPlay, let cancelled), let origin, let wake, let resuming):
            // The Play that waits in the wake is for the session that was
            // interrupted, and is dropped when another is selected.
            if let play = autoPlay, package != play.target.package || playsAfresh { autoPlay = nil }
            let idle = queue.isEmpty && !cancelled && autoPlay == nil
            run = .backgroundWaking(
                stage: .resuming(
                    startedEarly: startedEarly, queue: queue, autoPlay: autoPlay,
                    cancelled: idle || cancelled),
                origin: origin, generation: wake, resuming: resuming)
        default:
            break
        }
        syncBackgroundMedia()
        if case .backgroundKept(.window, _) = run { syncRecheckTimer() }
    }

    /// What is unpaid is paid as soon as the guest can be asked and the session
    /// offers a way: after any input, whatever it was.
    private mutating func payLedger() {
        ledger.expire(at: now)
        guard guestCanBeAsked, let session = media.session else { return }
        for entry in ledger.entries
        where entry.owed.target.package == session.package && entry.owed.target.run == runGeneration
            && (session.isPlaying || entry.owed.origin == .person) {
            deliver(entry.owed, to: session)
        }
    }

    private mutating func audioEvent(_ event: AudioEvent) {
        guard guestRunning else { return }
        let wasActive = media.isActive(at: now)
        let before = media.output.stream
        media.apply(event, guestLive: guestLiveForAudio, at: now)
        switch event {
        case .outputStarted:
            // The sound a window waited for has started: its window is the
            // output's own from here.
            forgetSoundExpected()
            if before != .running, !media.output.silent, case .interrupted = interruption { interruption = .none }
            switch run {
            case .backgroundWaking(.resuming(_, let queue, let autoPlay, let cancelled), let origin, let wake, let resuming):
                run = .backgroundWaking(
                    stage: .resuming(startedEarly: true, queue: queue, autoPlay: autoPlay, cancelled: cancelled),
                    origin: origin, generation: wake, resuming: resuming)
            case .backgroundWaking(.waitingForOutput, _, _, _):
                promoteWakingToMedia()
            default:
                break
            }
        case .interruptionBegan:
            callInProgress = true
            interruptionBegan(wasActive: wasActive)
        case .interruptionEnded(let shouldResume):
            callInProgress = false
            interruptionEnded(shouldResume: shouldResume)
        case .routeLost: routeLost(wasActive: wasActive)
        case .outputStopped, .outputReleased, .silence, .sound: break
        }
        syncBackgroundMedia()
        // A window's guest is looked at again when the sound window of a
        // stream that stopped ends, as a guest kept for its media is.
        if case .backgroundKept(.window, _) = run { syncRecheckTimer() }
    }

    // MARK: A command from the lock screen

    /// It reaches the session the card names, and only if the session offers
    /// it. A command to a guest paused behind the edge resumes the guest
    /// first; a pause or a stop to one that is paused is already done. A
    /// command that waits for the resume is queued, and a Pause or Stop of the
    /// person cancels every recovery that was waiting; one that does not fit
    /// replaces the oldest.
    private mutating func remoteCommand(_ command: RemoteCommand, card: RemoteCardBinding?) {
        guard guestRunning else { return }
        // A command is for the card it was given for: one that waited while
        // another session became current, or the run changed, is dropped.
        if let card, card.package != media.session?.package || card.run != runGeneration { return }
        let ends = command == .pause || command == .stop
            || (command == .togglePlayPause && NowPlayingPlan.op(for: .togglePlayPause, state: media, now: now) == .pause)
        // A toggle of what plays asks for a pause, offered or not; only a
        // toggle of what does not play asks for a Play.
        let plays = command == .play || (command == .togglePlayPause && !media.togglePlays(at: now))
        // The person's own Play is the person's word over the host's Pause.
        if plays { endAskedToEnd() }
        // A command that waits is what the person meant when they gave it: a
        // toggle then is a Play or a Pause, whatever plays when it goes out.
        let asked: RemoteCommand = command == .togglePlayPause ? (ends ? .pause : .play) : command
        if ends {
            // Whoever pauses or stops the media has said it stays so: no Play
            // that an interruption's end has waiting is sent after it, in any
            // state, and an interruption that begins next does not make the
            // pause its own. What the person asked for is owed to the session
            // until it is done.
            let session = media.session
            if let session { personPaused = session.package }
            cancelInterruption()
            let owed = session.map {
                OwedPause(
                    target: Target(package: $0.package, run: runGeneration), origin: .person,
                    ending: command == .stop ? .stop : .pause)
            }
            let offered = env.mode.passesMediaThrough && effectiveRun.allowsMedia
                && NowPlayingPlan.op(for: command, state: media, now: now) != nil
            if endedByPerson(session, asked, owed, offered: offered) {
                // The Pause or the Stop cancelled the wake's Play: a Toggle
                // before the guest says anything finds it not playing, and
                // asks for the Play.
                if offered, asked == .pause || asked == .stop,
                   case .backgroundWaking(.resuming, _, _, _) = run {
                    media.commandSent(.pause, at: now)
                }
                return
            }
        } else if command == .togglePlayPause && !plays {
            // A toggle of what plays asks for a pause that the session does
            // not offer: it cancels what waited for the media to play, and
            // pauses nothing.
            cancelInterruption()
        } else if plays {
            cancelInterruption()
            personPaused = nil
            ledger.discharge()
            // The person's Play replaces the one that waited in the wake for an
            // interruption's end, whether or not it can be passed on.
            if case .backgroundWaking(.resuming(let startedEarly, let queue, .some, let cancelled), let origin, let wake, let resuming) = run {
                run = .backgroundWaking(
                    stage: .resuming(startedEarly: startedEarly, queue: queue, autoPlay: nil, cancelled: cancelled || queue.isEmpty),
                    origin: origin, generation: wake, resuming: resuming)
            }
        }
        guard env.mode.passesMediaThrough, let session = media.session else { return }
        switch run {
        case .foreground(.awake, .none), .backgroundMedia, .backgroundKept:
            if send(command, to: session.package), plays { personPlayed() }
        case .backgroundWaking(.resuming(let startedEarly, var queue, var autoPlay, var cancelled), let origin, let wake, let resuming):
            // A wake that was ended takes nothing more, but a Play brings it back.
            if cancelled, !plays { return }
            // A Toggle of what plays, with no Pause to ask for, leaves the Play
            // that waits as it is: the wake sends it once.
            if command == .togglePlayPause, !plays { return }
            if plays {
                // What the person asks last stands: the Pause or Stop before
                // it is not owed, and the Play that an interruption's end had
                // waiting is the person's now.
                autoPlay = nil
                cancelled = false
            }
            if queue.count + (autoPlay == nil ? 0 : 1) < Self.queuedCommandLimit {
                queue.append(PendingCommand(command: asked, package: session.package))
                // A Toggle that comes before the wake sends it finds it
                // playing, and asks for the Pause.
                if asked == .play { media.commandSent(.play, at: now) }
            }
            run = .backgroundWaking(
                stage: .resuming(startedEarly: startedEarly, queue: queue, autoPlay: autoPlay, cancelled: cancelled),
                origin: origin, generation: wake, resuming: resuming)
        case .backgroundWaking(.waitingForOutput, _, _, _):
            send(command, to: session.package)
        case .backgroundPaused(.none, let resuming, nil) where resuming == 0:
            startBackgroundWake(
                origin: .user, queue: [PendingCommand(command: asked, package: session.package)], autoPlay: nil)
            // A Toggle that comes before the wake sends the Play finds it
            // playing, and asks for the Pause.
            if asked == .play, case .backgroundWaking = run { media.commandSent(.play, at: now) }
        default:
            break
        }
    }

    /// The person's own Play (or a toggle of what does not play) went to a
    /// guest that runs unseen and plays nothing: a window's, or the one kept
    /// for media that is in its grace. The throttled guest needs time to start
    /// its stream, so its vCPUs run at full speed from now until the output
    /// starts or `soundExpectedBound` has passed (`playLiftEnd`, the person's
    /// own end: the reader's reports neither end it nor spend the reader's
    /// allowance); and the grace that the media's end started runs again from
    /// now, once: a second Play in the same grace restarts nothing, so that
    /// tapping Play cannot hold the guest awake for more than about two graces.
    /// A grace that is already due is left to end, a guest that keeps its media
    /// or whose output runs and sounds needs no lift, and a Play that waits for
    /// the guest to wake, a Pause, a skip and a toggle of what plays are not
    /// this.
    private mutating func personPlayed() {
        let lifts = !(media.output.stream == .running && soundPlays)
        switch run {
        case .backgroundMedia(.inGrace(let lossAt, let duration, let restarted), let resuming):
            guard now < lossAt + duration else { return }
            if !restarted {
                run = .backgroundMedia(
                    grace: .inGrace(lossAt: now, duration: duration, restarted: true), resuming: resuming)
                armTimer(.grace, after: duration)
            }
            if lifts { liftThrottle() }
        case .backgroundKept(.window, _):
            if lifts { liftThrottle() }
        default:
            break
        }
    }

    private mutating func liftThrottle() {
        playLiftEnd = now + Self.soundExpectedBound
        syncRecheckTimer()
    }

    /// Whether `command` is neither a Play nor a Pause or Stop: what a later
    /// Pause leaves queued ahead of it.
    private static func isNeitherPlayNorEnd(_ command: RemoteCommand) -> Bool {
        switch command {
        case .play, .togglePlayPause, .pause, .stop: false
        default: true
        }
    }

    /// The person paused or stopped. Where the guest cannot be asked the end is
    /// owed to the session, or the guest is quiesced; returns whether that
    /// settled the command (the rest of its handling is for a guest that can be
    /// asked).
    private mutating func endedByPerson(
        _ session: MediaSession?, _ command: RemoteCommand, _ owed: OwedPause?, offered: Bool
    ) -> Bool {
        switch run {
        case .foreground(.resuming, .none), .backgroundPaused(.none, _, .some):
            guard offered, let owed else { return false }
            ledger.owe(owed, at: now)
            return true
        case .backgroundMedia(_, let resuming) where resuming > 0:
            guard offered, let owed else { return false }
            quiesceFromMedia(reason: "media paused", pause: owed)
            return true
        case .backgroundKept(_, let resuming) where resuming > 0:
            // The guest is kept whatever the media does: the end is owed to the
            // session until the resume returns.
            guard offered, let owed else { return false }
            ledger.owe(owed, at: now)
            return true
        case .backgroundWaking(.resuming(let startedEarly, let queue, _, _), let origin, let wake, let resuming):
            // What was asked before it still goes out, and the Pause or Stop
            // goes out behind it; with nothing before it the wake is ended and
            // the completion pauses the guest. A setting that passes no media
            // owes the session nothing, and neither does a session that
            // offers no way to end it.
            let remaining = queue.filter { Self.isNeitherPlayNorEnd($0.command) }
            var next = remaining
            var cancelled = false
            if session == nil || remaining.isEmpty {
                next = []
                cancelled = true
            }
            if offered, let owed { ledger.owe(owed, at: now) }
            run = .backgroundWaking(
                stage: .resuming(startedEarly: startedEarly, queue: next, autoPlay: nil, cancelled: cancelled),
                origin: origin, generation: wake, resuming: resuming)
            return true
        case .backgroundWaking(.waitingForOutput, _, _, _):
            if let session { send(command, to: session.package) }
            quiesceFromWaking(reason: "media did not start", pause: offered ? owed : nil)
            return true
        default:
            return false
        }
    }

    // MARK: Timers

    private mutating func timerFired(_ kind: TimerKind, _ token: Int) {
        guard armedTimers[kind] == token else { return }
        armedTimers.removeValue(forKey: kind)
        switch kind {
        case .outputRecheck:
            syncBackgroundMedia()
            // A window has two things to look for again.
            if case .backgroundKept(.window, _) = run { syncRecheckTimer() }
        case .grace:
            guard case .backgroundMedia(.inGrace, let resuming) = run else { return }
            if MediaRule.verdict(run: effectiveRun, state: media, now: now).keeps {
                endAssertion(.mediaGrace)
                run = .backgroundMedia(grace: .keeping, resuming: resuming)
                syncRecheckTimer()
                return
            }
            quiesceFromMedia(reason: "media ended")
        case .pauseDeadline:
            // The deadline is final: a session that still plays when it comes
            // is not the media to keep, whatever the stream did meanwhile (a
            // grace that the stream's restart would end changes nothing).
            guard askedToEndStands, let asked = askedToEnd else { return }
            let owed = OwedPause(target: asked, origin: .routeLoss, ending: .pauseElseStop)
            switch run {
            case .backgroundMedia: quiesceFromMedia(reason: "pause not obeyed", pause: owed)
            case .backgroundKept: quiesceFromKept(reason: "pause not obeyed", pause: owed)
            default: return
            }
        case .windowStart:
            windowFailed()
        case .interruptionSettle:
            guard case .settlingBackground(let recovery) = interruption else { return }
            interruption = .none
            guard recoveryStands(recovery) else { return }
            startBackgroundWake(origin: .interruption(package: recovery.target.package), queue: [], autoPlay: recovery)
        case .remoteStartWait:
            guard case .backgroundWaking(.waitingForOutput, _, _, _) = run else { return }
            quiesceFromWaking(reason: "media did not start")
        case .cushionCheck:
            let commands = cushion.recheck(media.session, at: now)
            for command in commands { out.append(.cushion(command)) }
        }
    }

    // MARK: A space pause

    private mutating func beginSpacePause() {
        switch run {
        case .foreground(let resume, .none):
            cancelInterruption()
            ledger.discharge()
            out.append(.beginSpacePauser)
            quiescedMedia()
            setClockPaused(true)
            run = .foreground(resume: resume, space: .paused)
        case .backgroundMedia(_, let resuming):
            cancelTimer(.grace)
            cancelTimer(.outputRecheck)
            endAssertion(.mediaGrace)
            cancelInterruption()
            ledger.discharge()
            removeMeasures()
            emitAudio(.paused)
            out.append(.beginSpacePauser)
            quiescedMedia()
            setClockPaused(true)
            run = .backgroundPaused(space: .paused, resuming: resuming, owedQuiesce: nil)
        case .backgroundKept(let kept, let resuming):
            // The keep ends: whatever ran the guest unseen goes first, so the
            // suspension is not throttled, and the GPU is held again if the
            // window had released it.
            endWindowWait()
            cancelTimer(.pauseDeadline)
            cancelInterruption()
            ledger.discharge()
            removeKeptMeasures(kept)
            if kept == .window {
                out.append(.holdGPU)
                out.append(.stopWindow)
            }
            emitAudio(.paused)
            out.append(.beginSpacePauser)
            quiescedMedia()
            setClockPaused(true)
            run = .backgroundPaused(space: .paused, resuming: resuming, owedQuiesce: nil)
        case .backgroundWaking(let stage, _, _, let resuming):
            cancelTimer(.remoteStartWait)
            endAssertion(.mediaRemote)
            cancelInterruption()
            ledger.discharge()
            emitAudio(.paused)
            out.append(.beginSpacePauser)
            quiescedMedia()
            setClockPaused(true)
            var outstanding = resuming
            if case .resuming = stage { outstanding += 1 }
            run = .backgroundPaused(space: .paused, resuming: outstanding, owedQuiesce: nil)
        default:
            break
        }
    }

    /// The suspension of a space pause did not hold: the guest runs, and no
    /// longer counts as paused, so that the next edge treats it as any
    /// running guest.
    private mutating func spacePauseRunning() {
        switch run {
        case .foreground(let resume, .paused):
            run = .foreground(resume: resume, space: .none)
            if case .awake = resume {
                setClockPaused(false)
                restoreForegroundMedia()
            }
        case .backgroundPaused(.paused, let resuming, _):
            quiescedMedia()
            let pending = suspend(reason: "background", resuming: resuming, wait: false)
            run = .backgroundPaused(space: .none, resuming: resuming, owedQuiesce: pending)
        default:
            break
        }
    }

    private mutating func resumeFromSpacePause() {
        guard canResumeFromSpacePause, case .foreground(let resume, .paused) = run else { return }
        var existing = 0
        if case .resuming(let inFlight, _) = resume { existing = inFlight }
        resumeGeneration += 1
        out.append(.resumeSpacePauser(generation: resumeGeneration))
        run = .foreground(
            resume: .resuming(inFlight: existing + 1, generation: resumeGeneration), space: .none)
    }

    /// The pauser's retry wakes the guest before it suspends it again. The
    /// wake is a resume like another, and counts toward the bound; with no
    /// room for it the retry is refused, and the pause gives up.
    private mutating func spaceRetryWake() {
        guard canWakeForSpaceRetry else { return }
        resumeGeneration += 1
        out.append(.wakeForSpaceRetry(generation: resumeGeneration))
        switch run {
        case .foreground(let resume, .paused):
            var existing = 0
            if case .resuming(let inFlight, _) = resume { existing = inFlight }
            run = .foreground(
                resume: .resuming(inFlight: existing + 1, generation: resumeGeneration), space: .paused)
        case .backgroundPaused(.paused, let resuming, let owedQuiesce):
            run = .backgroundPaused(space: .paused, resuming: resuming + 1, owedQuiesce: owedQuiesce)
        default:
            break
        }
    }

    // MARK: Interruptions

    /// Another app, a call or Siri took the audio session. If Android's media
    /// plays, it is paused: in front by asking Android, and behind the edge by
    /// pausing the guest at once, under an assertion, because iOS suspends an
    /// interrupted background audio app and a guest must not freeze
    /// mid-write. Each beginning decides afresh whether its end may play the
    /// session again, except one that overtakes an end still waiting, which
    /// inherits it. An interruption makes the pause its own only when the
    /// media played on current evidence, the person had not paused it, no
    /// route loss was already ending it, and the Pause really went out (or
    /// the guest was quiesced).
    private mutating func interruptionBegan(wasActive: Bool) {
        var overtaken: Target?
        // The end that is overtaken may still stand on a quiesce (a Play
        // waited in the wake): its wait goes on with the claim.
        var overtakenAwaits = false
        switch interruption {
        case .settlingBackground(let recovery):
            cancelTimer(.interruptionSettle)
            overtaken = recovery.target
            overtakenAwaits = recovery.awaitingQuiesce
        case .awaitingForegroundResume(let recovery, _):
            overtaken = recovery.target
        case .none, .interrupted:
            break
        }
        interruption = .none
        let session = media.session
        let authorised = wasActive && session != nil && session!.package != personPaused
        // The Pause the interruption makes owed where the guest cannot be
        // asked: it is the interruption's whoever paused before it (the end
        // of the interruption drops it unsent), and its recovery is armed
        // only if the session was the media's to resume.
        var owedPause: OwedPause?
        if wasActive, let session, env.mode.passesMediaThrough, effectiveRun.allowsMedia, offers(.pause) {
            owedPause = OwedPause(
                target: Target(package: session.package, run: runGeneration), origin: .interruption, ending: .pause)
        }
        switch run {
        case .foreground(.awake, .none):
            var sent = false
            if wasActive, let session, env.mode.passesMediaThrough, effectiveRun.allowsMedia {
                sent = send(.pause, to: session.package)
                // The host wants it ended. Whether Android obeys is not known,
                // and a session that offers no Pause plays on under the call:
                // the next edge keeps nothing that still plays.
                askedToEnd = Target(package: session.package, run: runGeneration)
            }
            if sent, authorised, let session {
                interruption = .interrupted(Target(package: session.package, run: runGeneration), awaitingQuiesce: false)
            } else if let overtaken {
                interruption = .interrupted(overtaken, awaitingQuiesce: false)
            }
        case .foreground(.resuming, .none), .backgroundPaused(.none, _, .some):
            // The guest cannot be asked: the Pause is owed until it can, or
            // until the quiesce that waits for the resume is issued (a guest
            // behind the edge whose quiesce is owed still runs, and the person
            // may take it back).
            if let owedPause {
                // What was owed to the session stays one Pause; the person's
                // or the route's claim keeps its name, and no recovery is
                // armed under it.
                ledger.owe(owedPause, at: now)
                if authorised, ledger.owed(for: owedPause.target.package)?.origin == .interruption {
                    interruption = .interrupted(owedPause.target, awaitingQuiesce: false)
                }
            } else if let overtaken {
                interruption = .interrupted(overtaken, awaitingQuiesce: overtakenAwaits)
            }
        case .backgroundMedia:
            var armed: Target?
            if wasActive, let session, env.mode.passesMediaThrough {
                send(.pause, to: session.package)
                if authorised { armed = Target(package: session.package, run: runGeneration) }
            }
            quiesceFromMedia(reason: "interruption", pause: owedPause, guarded: true)
            interruption = armed.map { .interrupted($0, awaitingQuiesce: false) }
                ?? overtaken.map { .interrupted($0, awaitingQuiesce: false) } ?? .none
        case .backgroundKept:
            // A call, Siri or another app's audio pauses the guest, as it does
            // a guest kept for media: iOS suspends an interrupted background
            // application, and a guest must not freeze mid-write.
            var armed: Target?
            if wasActive, let session, env.mode.passesMediaThrough {
                send(.pause, to: session.package)
                if authorised { armed = Target(package: session.package, run: runGeneration) }
            }
            quiesceFromKept(reason: "interruption", pause: owedPause, guarded: true)
            interruption = armed.map { .interrupted($0, awaitingQuiesce: false) }
                ?? overtaken.map { .interrupted($0, awaitingQuiesce: false) } ?? .none
        case .backgroundWaking(let stage, _, _, _):
            var armed: Target?
            var awaitsQuiesce = false
            switch stage {
            case .resuming(_, let queue, let autoPlay, let cancelled):
                if !cancelled {
                    if let autoPlay {
                        armed = autoPlay.target
                    } else if let play = queue.first(where: {
                        ($0.command == .play || $0.command == .togglePlayPause) && $0.package == session?.package
                    }) {
                        // A Play for a session that is not the selected one
                        // goes nowhere when the wake completes.
                        armed = Target(package: play.package, run: runGeneration)
                    }
                    // The Play that waits was not sent: the quiesce the wake
                    // owes is all that pauses the guest.
                    awaitsQuiesce = armed != nil
                }
            case .waitingForOutput(let played):
                if let session, env.mode.passesMediaThrough {
                    // A guest woken for a Play that went out has a playback in
                    // flight to pause, whoever asked for it.
                    let inFlight = played.map { $0.package == session.package && now - $0.at <= Self.remoteStartWait } ?? false
                    if wasActive || inFlight {
                        send(.pause, to: session.package)
                        if session.package != personPaused { armed = Target(package: session.package, run: runGeneration) }
                    }
                }
            }
            cancelTimer(.remoteStartWait)
            quiesceFromWaking(reason: "interruption", pause: owedPause, guarded: true)
            interruption = armed.map { .interrupted($0, awaitingQuiesce: awaitsQuiesce) }
                ?? overtaken.map { .interrupted($0, awaitingQuiesce: false) } ?? .none
        case .backgroundPaused, .foreground, .noGuest, .terminated:
            if let overtaken { interruption = .interrupted(overtaken, awaitingQuiesce: false) }
        }
    }

    /// The interruption ended. Media that it paused plays again when iOS says
    /// it should: at once in front, and behind the edge by waking the guest
    /// first, as a remote Play does, after a short wait for another
    /// interruption that may follow at once. The Play needs the Pause that
    /// this interruption really sent, a recovery that is recent and a card
    /// that is still kept.
    private mutating func interruptionEnded(shouldResume: Bool) {
        // An end that advises to resume pays nothing that is still owed.
        // An interruption that ends advising to resume, before the Pause it
        // owed was sent, never paused anything: the Pause is not sent and
        // nothing plays again.
        let unsent = shouldResume && ledger.dropInterruption()
        guard case .interrupted(let target, let awaitingQuiesce) = interruption else {
            if !shouldResume {
                switch interruption {
                case .settlingBackground, .awaitingForegroundResume: cancelInterruption()
                case .none, .interrupted: break
                }
                // The Play that waits in a wake for it is no longer wanted.
                if case .backgroundWaking(.resuming(let early, let queue, .some, let cancelled), let origin, let wake, let resuming) = run {
                    let idle = queue.isEmpty && !cancelled
                    run = .backgroundWaking(
                        stage: .resuming(startedEarly: early, queue: queue, autoPlay: nil, cancelled: idle || cancelled),
                        origin: origin, generation: wake, resuming: resuming)
                }
            }
            return
        }
        guard shouldResume, target.run == runGeneration, !unsent else {
            interruption = .none
            return
        }
        let recovery = Recovery(target: target, endedAt: now, awaitingQuiesce: awaitingQuiesce)
        switch run {
        case .foreground(.awake, .none), .backgroundMedia, .backgroundKept:
            interruption = .none
            send(.play, to: target.package)
        case .foreground(.resuming(_, let generation), .none):
            interruption = .awaitingForegroundResume(recovery, generation: generation)
        case .backgroundPaused(.none, _, _):
            guard env.mode == .media else {
                interruption = .none
                return
            }
            interruption = .settlingBackground(recovery)
            armTimer(.interruptionSettle, after: Self.interruptionSettle)
        default:
            interruption = .none
        }
    }

    /// Headphones gone: the iOS convention is to pause, and nothing plays by
    /// itself afterwards. The playback ends whatever the session offers: Pause,
    /// else Stop, else the guest behind the edge is quiesced.
    private mutating func routeLost(wasActive: Bool) {
        cancelInterruption()
        let session = media.session
        // The playback the route ended is not an interruption's to replay.
        if wasActive, let session { personPaused = session.package }
        let owed = (wasActive ? session : nil).map {
            OwedPause(
                target: Target(package: $0.package, run: runGeneration), origin: .routeLoss, ending: .pauseElseStop)
        }
        // What nothing can end stands for the next edge only, wherever it is
        // owed: a quiesce that waits for a resume and is withdrawn by the
        // return leaves the loss owed in front.
        let bound = offers(.pause) || offers(.stop) ? nil : now + Self.carriedLossBound
        switch run {
        case .foreground(.awake, .none):
            if wasActive, let session, let owed {
                if endPlayback(of: session) {
                    // The command went out; the next edge keeps nothing that
                    // still plays.
                    askedToEnd = Target(package: session.package, run: runGeneration)
                } else if env.mode.passesMediaThrough, effectiveRun.allowsMedia {
                    // Nothing could end it: it stands for the next edge.
                    ledger.owe(owed, at: now, expires: now + Self.carriedLossBound)
                }
            }
        case .backgroundMedia, .backgroundKept:
            if wasActive, let session {
                if endPlayback(of: session) {
                    // The command went out. Android has `pauseDeadline` to obey
                    // it; then the host pauses the guest whether it did or not.
                    askedToEnd = Target(package: session.package, run: runGeneration)
                    armTimer(.pauseDeadline, after: Self.pauseDeadline)
                } else if case .backgroundKept = run {
                    quiesceFromKept(reason: "route lost", pause: owed, pauseExpires: bound)
                } else {
                    quiesceFromMedia(reason: "route lost", pause: owed, pauseExpires: bound)
                }
            }
        case .foreground(.resuming, .none), .backgroundPaused(.none, _, .some):
            if let owed, env.mode.passesMediaThrough {
                // What nothing can end stands for the next edge only, and what
                // was owed before stays owed.
                let ends = offers(.pause) || offers(.stop)
                ledger.owe(owed, at: now, expires: ends ? nil : now + Self.carriedLossBound)
            }
        case .backgroundWaking(.resuming(let startedEarly, let queue, _, let cancelled), let origin, let wake, let resuming):
            if startedEarly || wasActive {
                // Audio already started or buffers: the completion pauses it
                // and quiesces the guest.
                if let owed { ledger.owe(owed, at: now, expires: bound) }
                run = .backgroundWaking(
                    stage: .resuming(startedEarly: startedEarly, queue: [], autoPlay: nil, cancelled: true),
                    origin: origin, generation: wake, resuming: resuming)
            } else {
                let remaining = queue.filter { $0.command != .play && $0.command != .togglePlayPause }
                run = .backgroundWaking(
                    stage: .resuming(
                        startedEarly: false, queue: remaining, autoPlay: nil,
                        cancelled: remaining.isEmpty || cancelled),
                    origin: origin, generation: wake, resuming: resuming)
            }
        case .backgroundWaking(.waitingForOutput, _, _, _):
            if wasActive, let session { endPlayback(of: session) }
            quiesceFromWaking(reason: "media did not start", pause: owed, pauseExpires: bound)
        default:
            break
        }
    }

    /// Ends the playback of `session` as far as the session lets the host:
    /// Pause if it offers it, else Stop. Returns whether a command went out.
    @discardableResult
    private mutating func endPlayback(of session: MediaSession) -> Bool {
        send(.pause, to: session.package) || send(.stop, to: session.package)
    }

    /// Sends what an owed Pause asks, to the session it was owed to.
    @discardableResult
    private mutating func deliver(_ owed: OwedPause, to session: MediaSession) -> Bool {
        switch owed.ending {
        case .pause: send(.pause, to: session.package)
        case .stop: send(.stop, to: session.package)
        case .pauseElseStop: send(.pause, to: session.package) || send(.stop, to: session.package)
        case .stopElsePause: send(.stop, to: session.package) || send(.pause, to: session.package)
        }
    }

    /// Whether the session offers what `command` asks.
    private func offers(_ command: RemoteCommand) -> Bool {
        NowPlayingPlan.op(for: command, state: media, now: now) != nil
    }

    // MARK: Behind the edge

    /// A command or an interruption's end wakes the guest paused behind the
    /// edge: the sink claims the audio session first, the guest resumes under
    /// an assertion, what waits goes out, and the output has `remoteStartWait`
    /// to start.
    private mutating func startBackgroundWake(origin: WakeOrigin, queue: [PendingCommand], autoPlay: Recovery?) {
        guard case .backgroundPaused(.none, 0, nil) = run,
              env.mode == .media, effectiveRun.allowsMedia, media.cardIsKept(at: now),
              let session = media.session
        else { return }
        let trigger: RemoteCommand
        if let autoPlay {
            guard autoPlay.target.run == runGeneration, autoPlay.target.package == session.package else { return }
            trigger = .play
        } else if let first = queue.first {
            guard first.package == session.package else { return }
            trigger = first.command
        } else {
            return
        }
        guard let op = NowPlayingPlan.op(for: trigger, state: media, now: now), op != .pause, op != .stop else { return }
        cancelInterruption()
        resumeGeneration += 1
        let generation = resumeGeneration
        beginAssertion(.mediaRemote)
        emitAudio(.media)
        closeMicrophone()
        out.append(.resumeGuest(generation: generation))
        run = .backgroundWaking(
            stage: .resuming(startedEarly: false, queue: queue, autoPlay: autoPlay, cancelled: false),
            origin: origin, generation: generation, resuming: 0)
    }

    private mutating func promoteWakingToMedia() {
        guard case .backgroundWaking(_, _, _, let resuming) = run else { return }
        cancelTimer(.remoteStartWait)
        endAssertion(.mediaRemote)
        applyMeasures()
        run = .backgroundMedia(grace: .keeping, resuming: resuming)
        syncBackgroundMedia()
    }

    /// A guest is not kept running while the system says a call is connected,
    /// whatever kept it and whatever the audio session has reported: the
    /// admissions at the edge ask the same question, and this is the answer for
    /// the rest (a stream that starts, a call that connects without an
    /// interruption). A call that ends starts nothing: the system's answer is
    /// read at the inputs that come, and no input is made of it.
    private mutating func endAKeepWhileACallStands() {
        guard env.callActive == true else { return }
        switch run {
        case .backgroundMedia: quiesceFromMedia(reason: "call", guarded: true)
        case .backgroundKept: quiesceFromKept(reason: "call", guarded: true)
        default: break
        }
    }

    /// Asks the guest nothing more and pauses it, with the whole of the edge's
    /// budget from now.
    private mutating func quiesceFromMedia(
        reason: String, pause: OwedPause? = nil, pauseExpires: Double? = nil, guarded: Bool = false
    ) {
        guard case .backgroundMedia(_, let outstanding) = run else { return }
        if let pause { ledger.owe(pause, at: now, expires: pauseExpires) }
        // The process stays scheduled across a quiesce that an interruption
        // asks for: iOS may suspend an interrupted application.
        if guarded { beginAssertion(.mediaQuiesce) }
        cancelTimer(.grace)
        cancelTimer(.outputRecheck)
        removeMeasures()
        emitAudio(.paused)
        let pending = suspend(reason: reason, resuming: outstanding)
        run = .backgroundPaused(space: .none, resuming: outstanding, owedQuiesce: pending)
        if guarded, pending == nil { endAssertion(.mediaQuiesce) }
        endAssertion(.mediaGrace)
    }

    /// Pauses a guest kept for a window, with the whole of the edge's
    /// budget from now. What ran it unseen goes first, so that the quiesce is not
    /// throttled; a window that released the GPU gets it held again, and the
    /// window itself is closed (unless it is the one that just closed), so that it
    /// does not go on showing a picture that no longer moves.
    private mutating func quiesceFromKept(
        reason: String, pause: OwedPause? = nil, pauseExpires: Double? = nil, guarded: Bool = false,
        stopsWindow: Bool = true
    ) {
        guard case .backgroundKept(let kept, let outstanding) = run else { return }
        if let pause { ledger.owe(pause, at: now, expires: pauseExpires) }
        // The process stays scheduled across a quiesce that an interruption
        // asks for: iOS may suspend an interrupted application.
        if guarded { beginAssertion(.mediaQuiesce) }
        endWindowWait()
        removeKeptMeasures(kept)
        if kept == .window {
            out.append(.holdGPU)
            if stopsWindow { out.append(.stopWindow) }
        }
        emitAudio(.paused)
        let pending = suspend(reason: reason, resuming: outstanding)
        run = .backgroundPaused(space: .none, resuming: outstanding, owedQuiesce: pending)
        if guarded, pending == nil { endAssertion(.mediaQuiesce) }
    }

    private mutating func quiesceFromWaking(
        reason: String, pause: OwedPause? = nil, pauseExpires: Double? = nil, guarded: Bool = false
    ) {
        guard case .backgroundWaking(let stage, _, _, let resuming) = run else { return }
        if guarded { beginAssertion(.mediaQuiesce) }
        cancelTimer(.remoteStartWait)
        emitAudio(.paused)
        var outstanding = resuming
        if case .resuming = stage { outstanding += 1 }
        if let pause { ledger.owe(pause, at: now, expires: pauseExpires) }
        let pending = suspend(reason: reason, resuming: outstanding)
        run = .backgroundPaused(space: .none, resuming: outstanding, owedQuiesce: pending)
        if guarded, pending == nil { endAssertion(.mediaQuiesce) }
        endAssertion(.mediaRemote)
    }

    /// Looks at the rule again and starts or ends the grace period. Only a
    /// guest kept running has one: a verdict that fails starts it, and a
    /// verdict that holds again ends it. A period that is running changes
    /// length when the session's state does (25 s while it waits for
    /// something), and the new length counts from when the media was lost.
    private mutating func syncBackgroundMedia() {
        guard case .backgroundMedia(let grace, let resuming) = run else { return }
        if MediaRule.verdict(run: effectiveRun, state: media, now: now).keeps {
            if case .inGrace = grace {
                cancelTimer(.grace)
                endAssertion(.mediaGrace)
                run = .backgroundMedia(grace: .keeping, resuming: resuming)
            }
            syncRecheckTimer()
            return
        }
        cancelTimer(.outputRecheck)
        let duration = MediaRule.grace(for: media.session)
        switch grace {
        case .keeping:
            beginAssertion(.mediaGrace)
            run = .backgroundMedia(grace: .inGrace(lossAt: now, duration: duration), resuming: resuming)
            armTimer(.grace, after: duration)
        case .inGrace(let lossAt, let current, let restarted):
            if current != duration {
                run = .backgroundMedia(
                    grace: .inGrace(lossAt: lossAt, duration: duration, restarted: restarted), resuming: resuming)
                armTimer(.grace, after: lossAt + duration - now)
            }
        }
        syncRecheckTimer()
    }

    /// Looks again when the verdict next changes by itself: the sound window
    /// of a stopped stream ends, or the reading of the session stops being
    /// current (the guest told nothing more). A guest in its grace or kept for
    /// its window has no verdict to change, but its vCPUs return to background
    /// priority when the sound window ends.
    private mutating func syncRecheckTimer() {
        let next: Double?
        switch run {
        case .backgroundMedia(.keeping, _):
            next = ([media.output.soundWindowExpiresAt(at: now), media.readingExpiresAt].compactMap({ $0 }) + soundLiftsAhead)
                .min()
        case .backgroundMedia(.inGrace, _):
            // Nothing but the throttle waits on the sound window of a guest
            // that is in its grace, or on a Play that lifted it.
            next = ([media.output.soundWindowExpiresAt(at: now)].compactMap({ $0 }) + soundLiftsAhead).min()
        case .backgroundKept(.window, _):
            // The throttle of a guest kept for its window waits on the sound
            // window, and on a sound that the reader announced and the output
            // has not started.
            next = ([media.output.soundWindowExpiresAt(at: now)].compactMap({ $0 }) + soundLiftsAhead).min()
        default:
            next = nil
        }
        guard let next else {
            cancelTimer(.outputRecheck)
            return
        }
        // The sound window ends at a time, whatever an edge's write-back takes
        // before this is carried out.
        armTimer(
            .outputRecheck, after: max(next - now, 0) + Self.recheckSlack, deadline: max(next, now) + Self.recheckSlack)
    }
}

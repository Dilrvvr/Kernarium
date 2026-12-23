// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The host's half of the clipboard bridge: every row and procedure of the
/// host table (H), the keyboard rows (K) and the Paste control's (C), in one
/// state machine with no clock, socket, pasteboard or UIKit of its own. The
/// application feeds it events on the main thread, one per turn, and it acts
/// through a `ClipboardHostEnvironment`; time is the environment's `now` in
/// milliseconds, and `nextWake` says when to call `advance` again. A row's id
/// is in a comment beside its code.
///
/// The pasteboard's content is asked for in `paste()` (K5), arrives from the
/// Paste control through `pasteControlLoaded` (C1b) and, in a run that started
/// with the switch on, is read once for each new copy (A1): nothing else reads
/// it. The pasteboard is written only in phase Live (H11a), one write or clear
/// at a time, and none of the calls waits for the pasteboard's service. The
/// debug trace carries row ids, kinds, ids and counts, never content.
///
/// Every public event first runs the deadlines that are due, then its row,
/// then the deadlines and the pasteboard coalescer again, so a timer that
/// would have fired before the event does. The three events that end what due
/// work uses (the app resigning, the guest stopping, the link lost) run their
/// row first: the pasteboard is not written on what they ended.
@MainActor
public final class ClipboardHost {
    // MARK: Types

    public enum Link: Equatable, Sendable { case off, backoff, awaitHelloG, open }
    public enum Phase: Equatable, Sendable { case live, away, syncing(UInt64) }
    public enum AndroidState: Equatable, Sendable { case unknown, empty, text, other }
    public enum GuestEligibility: Equatable, Sendable { case unknown, eligible, locked, setup, switching, ineligible }

    enum BaseCount: Equatable {
        case none
        case unknown
        case count(Int)
        var count: Int? { if case .count(let value) = self { return value } else { return nil } }
    }

    enum CommandState: Equatable { case up, down, heldBack }

    /// A report is a CLIP or NOTICE with its seq (the frame's id), clip, reason, sensitive flag and content.
    struct Report: Equatable {
        enum Kind: Equatable { case clip, notice }
        var kind: Kind
        var seq: UInt64
        var clip: ClipboardFrame.ClipState
        var reason: ClipboardFrame.Reason?
        var sensitive: Bool
        var deferredFlag: Bool
        var release: Bool
        var body: ClipboardFrame.Body?

        init?(_ frame: ClipboardFrame) {
            switch frame.kind {
            case .clip: kind = .clip
            case .notice: kind = .notice
            default: return nil
            }
            seq = frame.id
            clip = frame.clip
            reason = frame.reason
            sensitive = frame.flags.contains(.sensitive)
            deferredFlag = frame.flags.contains(.deferred)
            release = frame.flags.contains(.release)
            body = frame.body
        }
    }

    /// {text, readCount}: what a Cmd-V press read.
    struct Snapshot: Equatable {
        enum Text: Equatable {
            case none
            case tooLarge
            case text(ClipboardFrame.Body)
        }
        var text: Text
        /// A count, or unknown.
        var readCount: Int?
    }

    /// The identity a queued entry or a gesture was made under (I6(a)).
    struct Tag: Equatable {
        var epoch: UInt64
        var session: UInt64
        var focusGen: UInt64
    }

    struct Gesture: Equatable {
        var deadline: Int64
        var tag: Tag
    }

    enum Origin: Equatable {
        case key
        case control(tapNo: Int)
        /// A copy that goes by itself; `base` is `androidSeq` when its read began.
        case automatic(base: UInt64)
        var isControl: Bool { if case .control = self { return true } else { return false } }
        var isAutomatic: Bool { if case .automatic = self { return true } else { return false } }
    }

    struct SetState: Equatable {
        var id: UInt64
        var readCount: Int?
        var recDeadline: Int64
        var gesture: Gesture?
        var origin: Origin
    }

    /// pendingWrite: a report, the count that the pasteboard must still have when it is written, or nil where none was
    /// known, and its arrival time (`continuousNow`).
    struct Staged: Equatable {
        var report: Report
        var count: Int?
        var time: Int64
    }

    /// The write or the clear of the pasteboard that is under way. One at a time.
    enum Operation: Equatable {
        case write(Staged)
        case clear
    }

    /// The second look at a copy that a read gave nothing of.
    struct SecondLook: Equatable {
        var count: Int
        var due: Int64
        /// The first read took long enough for iOS to have asked.
        var afterSlow: Bool
    }

    /// pending: a report and its arrival time (`continuousNow`).
    struct Pending: Equatable {
        var report: Report
        var time: Int64
    }

    struct KeyEvent: Equatable {
        var usage: UInt32
        var pressed: Bool
    }

    enum QueueEntry: Equatable {
        case key(KeyEvent, Tag)
        /// A Cmd-V whose read of the pasteboard is under way.
        case reading(Int, pressTime: Int64, Tag)
        case gesture(Snapshot, pressTime: Int64, Tag)

        var pressTime: Int64? {
            switch self {
            case .key: nil
            case .reading(_, let pressTime, _), .gesture(_, let pressTime, _): pressTime
            }
        }
    }

    struct WaitingTap: Equatable {
        var tapNo: Int
        var body: ClipboardFrame.Body
        var epoch: UInt64
        var session: UInt64
    }

    struct Loading: Equatable {
        var tapNo: Int
        var epoch: UInt64
        var session: UInt64
    }

    // MARK: The constants of 3.3

    enum Limits {
        /// D-helloG, D-state and D-mark.
        static let frameWait: Int64 = 2_000
        /// D-gesture.
        static let gesture: Int64 = 1_000
        /// D-rec.
        static let reconcile: Int64 = 10_000
        /// D-sens, and the life of a sensitive pasteboard item.
        static let sensitive: Int64 = 120_000
        /// The pasteboard's coalescer: one write per this long.
        static let writeSpacing: Int64 = 500
        static let queue = 64
        static let firstBackoff: Int64 = 1_000
        static let lastBackoff: Int64 = 30_000
    }

    // MARK: State

    let env: any ClipboardHostEnvironment

    /// S: the run's capability, fixed when the run starts.
    public let capability: Bool

    /// Whether Android's copies reach this device, fixed when the run starts. While false a report keeps only its
    /// place in the order: its text is dropped on arrival and nothing is staged, written or cleared. The device's own
    /// text still goes to Android.
    public let receivesAndroidCopies: Bool

    /// Whether a copy made on this device is read and sent by itself, fixed when the run starts.
    public let automatic: Bool

    // Copies that go by themselves (A0 to A5).
    /// Why this run reads no more, or nil while it does.
    public internal(set) var readStop: ReadStop?
    var latestLook: Look?
    var automaticRead: AutomaticRead?
    var automaticText: AutomaticText?
    /// The one read outstanding, whatever became of what asked for it.
    var readerBusy = false
    var readNumber = 0
    /// The count last read by itself, and the one whose text Android last took.
    var lastRead: Int?
    var lastDelivered: Int?
    /// A SET that a lost connection left without an answer.
    var unanswered: (count: Int, session: UInt64?)?
    var secondLook: SecondLook?
    /// A copy iOS asked about, whose answer came while the application was still away for the question: refused,
    /// unless the application now goes into the background.
    var heldRefusal: Int?
    /// The copy that the control offers although copies go by themselves.
    var cardFor: Int?
    var seenCount = Int.min
    var seenTime: Int64 = 0
    var changedAfter: Int64 = 0
    var cameBack = false
    var madeElsewhere: Int?

    // Link.
    var link = Link.off
    var backoffDelay = Limits.firstBackoff
    var nextAttempt: Int64?
    /// A connection attempt is in flight (H2).
    var connecting = false
    var helloDeadline: Int64?
    var stateDeadline: Int64?
    var guestPaused = false
    /// The number of the MARK that was out when the pause began, if one was.
    var pausedMark: UInt64?
    /// The attempt in flight when the pause began, if there was one: its failure is not the guest's to give.
    var attemptSpansPause = false

    // Connection.
    var epoch: UInt64 = 0
    var lastIssued: UInt64 = 0
    var markN: UInt64 = 0
    var lastEligGen: UInt64 = 0

    // Session.
    var session: UInt64?
    var androidSeq: UInt64 = 0
    var androidState = AndroidState.unknown
    var guestElig = GuestEligibility.unknown
    var deferred: UInt64?

    // App.
    var phase = Phase.away
    var markDeadline: Int64?
    var focusGen: UInt64 = 0
    var responder = false

    // Pasteboard.
    var baseCount = BaseCount.unknown
    /// The run's start found no count, as no look had been told yet: the first look that lands gives it.
    var startCountOwed = false
    var iosMark: Int?
    var ownWriteCount: Int?
    var lastWriteSensitive = false
    var lastWriteTime: Int64?
    /// The count that the run's first look at the pasteboard found: the copy a run began with is not offered.
    var offerBaseline: Int?
    /// That look is over, with a baseline or without one.
    var firstLookOver = false
    /// The count of the copy last offered to the Paste control: a copy is offered once.
    var lastOffered: Int?

    // Reports.
    var held: Report?
    var pending: Pending?
    var changedAway = false
    var pendingWrite: Staged?
    var operation: Operation?
    /// Android emptied its clipboard: the sensitive text that the host wrote goes (P-clear).
    var clearDue = false
    /// The Cmd-V whose read was asked for last.
    var chordNumber = 0

    // Requests.
    var set: SetState?
    var injecting: Gesture?

    // Keys.
    var cmd = CommandState.up
    var metaDown = false
    var chordFired = false
    var keyUnder = false
    var vArmed = false
    var androidDown: Set<UInt32> = []
    var queue: [QueueEntry] = []
    /// The Command keys the person holds, and the one whose Meta Android sees.
    var commandsDown: Set<UInt32> = []
    var metaUsage = ClipboardKeys.leftCommand
    /// The modifiers other than Command that the person holds.
    var modifiersDown: Set<UInt32> = []
    /// A V down took K5p and its release has not come yet.
    var vTaken = false

    // Controls.
    var tapCounter = 0
    var loading: Loading?
    var waitingTap: WaitingTap?

    /// Queued key events that were delivered under another E, session or
    /// focusGen than their tags (I6(a)); stays 0.
    var staleDeliveries = 0

    public init(
        capability: Bool, receivesAndroidCopies: Bool, automatic: Bool = false,
        environment: any ClipboardHostEnvironment
    ) {
        self.capability = capability
        self.receivesAndroidCopies = receivesAndroidCopies
        self.automatic = automatic && capability
        env = environment
    }

    // MARK: Read-only views for the application

    public var currentLink: Link { link }
    public var currentPhase: Phase { phase }
    public var currentGuestEligibility: GuestEligibility { guestElig }
    /// Whether Cmd-V is the bridge's: K5p's guard, and `canPerformAction` for `paste(_:)`.
    public var claimsPaste: Bool { claimed }

    /// claimed := link = Open ∧ S = On ∧ guestElig = eligible ∧ phase ≠ Away ∧ responder.
    var claimed: Bool {
        link == .open && capability && guestElig == .eligible && phase != .away && responder
    }

    /// queueActive := injecting ≠ none ∨ (set ≠ none ∧ set.gesture ≠ none) ∨ queue ≠ [].
    var queueActive: Bool { injecting != nil || set?.gesture != nil || !queue.isEmpty }

    var tag: Tag { Tag(epoch: epoch, session: session ?? 0, focusGen: focusGen) }

    var isLive: Bool { phase == .live }

    func count() -> Int? { env.pasteboardCount }

    /// The count the next echo compares with, from what the application saw last. Only a run that writes Android's
    /// copies needs one.
    func takeBaseCount() {
        if receivesAndroidCopies, let count = count() { baseCount = .count(count) }
    }

    func trace(_ row: String, _ values: Int64...) {
        var line = row
        for value in values { line += " \(value)" }
        env.trace(line)
    }

    /// A wire identifier, which is any 64-bit pattern the guest sends: formatted as the unsigned number it is.
    func trace(_ row: String, id: UInt64) {
        env.trace("\(row) \(id)")
    }

    // MARK: Time

    /// The earliest moment a deadline or the coalescer is due, for the
    /// application's timer, or nil when none is. A moment in the past means
    /// now.
    public var nextWake: Int64? {
        var times: [Int64] = []
        if link == .backoff, !connecting, !guestPaused, let nextAttempt { times.append(nextAttempt) }
        if link == .awaitHelloG, !guestPaused, let helloDeadline { times.append(helloDeadline) }
        if link == .open, guestElig == .unknown, !guestPaused, let stateDeadline { times.append(stateDeadline) }
        if case .syncing = phase, !guestPaused, let markDeadline { times.append(markDeadline) }
        if let set {
            if !guestPaused { times.append(set.recDeadline) }
            if let gesture = set.gesture { times.append(gesture.deadline) }
        }
        for entry in queue {
            if let pressTime = entry.pressTime { times.append(pressTime + Limits.gesture) }
        }
        if let pending, pending.report.sensitive {
            times.append(env.now + max(0, pending.time + Limits.sensitive - env.continuousNow))
        }
        if pendingWrite != nil, operation == nil {
            times.append((lastWriteTime ?? Int64.min / 2) + Limits.writeSpacing)
        }
        if let secondLook, latestLook != nil, phase == .live, link == .open, guestElig == .eligible, !guestPaused,
            !automaticBusy, set == nil, readStop == nil, operation == nil
        {
            times.append(secondLook.due)
        }
        return times.min()
    }

    /// Runs what is due; the application calls it when its timer fires.
    public func advance() {
        runDue()
    }

    /// Wraps a public event: due deadlines first, the row, then what the row made due.
    @discardableResult
    func turn<T>(_ body: () -> T) -> T {
        runDue()
        defer { runDue() }
        return body()
    }

    /// Wraps a public event that takes away what due work would use: the app resigns, the guest stops, the link is
    /// lost. The event runs first, so no deadline and no pasteboard write runs on what it ended; what it made due
    /// runs after it.
    @discardableResult
    func settling<T>(_ body: () -> T) -> T {
        defer { runDue() }
        return body()
    }

    func runDue() {
        // A row may make the next deadline due (a K8, a flush), so go on until nothing is.
        var passes = 0
        while passes < 64, dueOnce() { passes += 1 }
    }

    /// One due deadline, or the coalescer. Returns whether it did anything.
    private func dueOnce() -> Bool {
        let now = env.now
        // H2: the backoff timer, with the guest not paused.
        if link == .backoff, !connecting, !guestPaused, let nextAttempt, now >= nextAttempt {
            connecting = true
            attemptSpansPause = false
            trace("H2")
            env.openLink()
            return true
        }
        // H4: D-helloG passes.
        if link == .awaitHelloG, !guestPaused, let helloDeadline, now >= helloDeadline {
            trace("H4")
            reset()
            return true
        }
        // H15e: D-state passes.
        if link == .open, guestElig == .unknown, !guestPaused, let stateDeadline, now >= stateDeadline {
            trace("H15e")
            reset()
            return true
        }
        // H15m: D-mark passes.
        if case .syncing = phase, !guestPaused, let markDeadline, now >= markDeadline {
            trace("H15m")
            reset()
            return true
        }
        // H15r: D-rec passes.
        if let set, !guestPaused, now >= set.recDeadline {
            trace("H15r")
            reset()
            return true
        }
        // H15g: D-gesture of the live gesture. The SET stays open.
        if let gesture = set?.gesture, now >= gesture.deadline {
            trace("H15g")
            failed()
            set?.gesture = nil
            flush()
            return true
        }
        // H15q: D-gesture of a queued gesture entry, its read under way or not.
        if let index = queue.firstIndex(where: { $0.pressTime.map { now >= $0 + Limits.gesture } ?? false }) {
            trace("H15q")
            queue.remove(at: index)
            failed()
            flush()
            return true
        }
        // H15s: D-sens passes. changedAway stays true.
        if let pending, pending.report.sensitive, env.continuousNow - pending.time >= Limits.sensitive {
            trace("H15s")
            self.pending = nil
            return true
        }
        if clearTick() { return true }
        if coalescerTick() { return true }
        return automaticTick()
    }

    /// The guest is paused or resumed. A paused guest keeps its connection: the
    /// vsock device holds the stream's data for the resume, so no link
    /// deadline may end the connection for a silence the guest could not
    /// break. The link's deadlines and its retry timer therefore run only
    /// while the guest runs. At the resume each pending deadline starts again
    /// with its whole time (the guest needs a moment to answer, and one armed
    /// during the pause counts from the resume too), a retry that was waiting
    /// is made at once, and a MARK that was out when the pause began and whose
    /// time ran out during it is sent once more. Gesture and sensitive
    /// deadlines count wall time.
    public func setGuestPaused(_ paused: Bool) {
        guard paused != guestPaused else { return }
        if paused {
            // What ran out before the pause ran out on a guest that could answer.
            runDue()
            if case .syncing(let outstanding) = phase { pausedMark = outstanding } else { pausedMark = nil }
            // After runDue: a retry that was due at once began its attempt now.
            attemptSpansPause = connecting
        } else {
            let now = env.now
            // H15m, resumed: the MARK that was out at the pause is still the one in flight and its wall-clock time
            // passed. A MARK sent during the pause counts from the resume instead.
            let markRanOut: Bool
            if case .syncing(let outstanding) = phase, outstanding == pausedMark, let deadline = markDeadline {
                markRanOut = now >= deadline
            } else {
                markRanOut = false
            }
            // H2, resumed: a retry that was waiting for its time is made at once.
            if link == .backoff, !connecting { nextAttempt = now }
            if helloDeadline != nil { helloDeadline = now + Limits.frameWait }
            if stateDeadline != nil { stateDeadline = now + Limits.frameWait }
            if markDeadline != nil { markDeadline = now + Limits.frameWait }
            if set != nil { set?.recDeadline = now + Limits.reconcile }
            pausedMark = nil
            if markRanOut {
                trace("H15m retry")
                mark()
            }
        }
        guestPaused = paused
        turn {}
    }

    // MARK: Session

    /// H0a: the guest starts, before Android boots: at the run's start, or at
    /// a restart inside the run.
    public func guestWillStart() {
        turn {
            // The run's first count, which no read of its own takes: the copy from before the run is not sent.
            if automatic, !firstLookOver, !Self.offersACopyFromBeforeTheRun, let count = count() {
                firstLookOver = true
                offerBaseline = count
                note(count)
            }
            // S = On and baseCount is not a count.
            guard capability, baseCount.count == nil else { return }
            takeBaseCount()
            startCountOwed = receivesAndroidCopies && baseCount.count == nil
            trace("H0a", Int64(baseCount.count ?? 0))
        }
    }

    /// H1: the guest finishes booting.
    public func guestDidBoot() {
        turn {
            guard capability, link == .off else { return }
            trace("H1")
            backoffDelay = Limits.firstBackoff
            nextAttempt = env.now + backoffDelay
            link = .backoff
        }
    }

    /// H5: the guest stops, at the run's end or at a restart inside the run.
    public func guestDidStop() {
        settling {
            trace("H5")
            if link != .off || connecting { env.closeLink() }
            invalidate()  // P-invalidate; K9 has nothing more here
            dropAutomatic()
            unanswered = nil
            if let text = automaticText { undelivered(text.count) }
            automaticText = nil
            automaticRead = nil
            latestLook = nil
            secondLook = nil
            if set?.origin.isControl == true { failed() }
            if waitingTap != nil { failed() }
            if loading != nil {
                failed()
                env.cancelLoad()
            }
            set = nil
            injecting = nil
            waitingTap = nil
            loading = nil
            held = nil
            pending = nil
            pendingWrite = nil
            clearDue = false
            changedAway = false
            session = nil
            guestElig = .unknown
            iosMark = nil
            baseCount = .unknown
            deferred = nil
            if case .syncing = phase { phase = .live }
            link = .off
            connecting = false
            nextAttempt = nil
            helloDeadline = nil
            stateDeadline = nil
            markDeadline = nil
            pausedMark = nil
            guestPaused = false
        }
    }

    /// H2, the result: the connection to port 5562 is made.
    public func linkOpened() {
        turn {
            guard link == .backoff, connecting else {
                // A connection that completes after a reset or a stop is not ours.
                env.closeLink()
                return
            }
            connecting = false
            link = .awaitHelloG
            helloDeadline = env.now + Limits.frameWait
            nextAttempt = nil
        }
    }

    /// H2, the result: the attempt failed. The delay doubles, up to 30 s, and
    /// there is no give-up while the capability is On.
    public func linkAttemptFailed() {
        turn {
            guard link == .backoff, connecting else { return }
            connecting = false
            // A failure says nothing of the guest when it came during a pause, or ends an attempt that was in flight
            // when one began: the delay stays. The first is retried at the resume; the second, which comes after it,
            // at once.
            let spanned = attemptSpansPause
            attemptSpansPause = false
            if !guestPaused, !spanned { backoffDelay = min(backoffDelay * 2, Limits.lastBackoff) }
            nextAttempt = env.now + (spanned && !guestPaused ? 0 : backoffDelay)
            trace("H2 failed", backoffDelay)
        }
    }

    /// H6: an EOF, a read or write error, or D-frame or D-write passing.
    public func linkLost() {
        settling {
            guard link == .awaitHelloG || link == .open else { return }
            trace("H6 lost")
            reset()
        }
    }

    /// H6: the codec refused a frame (3.3).
    public func protocolError() {
        settling {
            guard link == .awaitHelloG || link == .open else { return }
            trace("H6 protocol")
            reset()
        }
    }

    /// H6: the reset. Close, invalidate, and drop what a connection that is
    /// gone held; the ordering state and `baseCount` stay.
    func reset() {
        env.closeLink()
        invalidate()  // P-invalidate; K9 has nothing more here
        if set?.origin.isControl == true { failed() }
        dropAutomatic()
        set = nil
        injecting = nil
        if waitingTap != nil {
            failed()
            waitingTap = nil
        }
        if loading != nil {
            failed()
            env.cancelLoad()
            loading = nil
        }
        if phase != .away, baseCount == .none { takeBaseCount() }
        settleStagedWrite()
        if let held, held.seq > androidSeq { apply(held, live: false) }
        held = nil
        guestElig = .unknown
        if case .syncing = phase { phase = .live }
        link = .backoff
        connecting = false
        backoffDelay = Limits.firstBackoff
        nextAttempt = env.now + backoffDelay
        helloDeadline = nil
        stateDeadline = nil
        markDeadline = nil
    }

    /// The part of H6 and H16 that settles a staged write: it is never made
    /// away or unconnected, and stays for the echo unless the pasteboard is
    /// known to have changed since it was staged. A write under way, which the
    /// application drops if it has not begun, stays for the echo too.
    func settleStagedWrite() {
        if case .write(let written)? = operation, written.report.seq == androidSeq {
            pending = Pending(report: written.report, time: written.time)
            changedAway = true
        }
        guard let staged = pendingWrite else { return }
        if let then = staged.count, let now = count(), now != then {
            // Another copy: the newer one stays.
        } else {
            pending = Pending(report: staged.report, time: staged.time)
            changedAway = true
        }
        pendingWrite = nil
    }

    // MARK: Receive

    /// A frame that passed the codec's checks (3.3), in the current connection.
    public func received(_ frame: ClipboardFrame) {
        turn {
            switch link {
            case .awaitHelloG:
                // H4: any other frame.
                guard frame.kind == .helloG else {
                    trace("H4 frame")
                    reset()
                    return
                }
                hello(frame)
            case .open:
                // The identity of the connection and of the session (3.3).
                guard frame.epoch == epoch, frame.session == session else {
                    trace("H6 identity")
                    reset()
                    return
                }
                switch frame.kind {
                case .state: state(frame)
                case .clip, .notice: if let report = Report(frame) { receive(report) }
                case .ack: ack(frame)
                case .markEcho: markEcho(frame)
                case .helloG, .helloH, .set, .mark:
                    trace("H6 kind")
                    reset()
                }
            case .off, .backoff:
                return
            }
        }
    }

    /// H3a and H3b: HELLO_G.
    func hello(_ frame: ClipboardFrame) {
        let sameSession = frame.session == session
        epoch = frame.epoch
        lastIssued = 0
        markN = 0
        lastEligGen = 0
        guestElig = .unknown
        stateDeadline = env.now + Limits.frameWait
        helloDeadline = nil
        if sameSession {
            // H3a: the ordering state (androidSeq, androidState, iosMark, baseCount, pending, changedAway, deferred) stays.
            trace("H3a")
        } else {
            // H3b: a new session. baseCount stays (H0a, H6, H16).
            trace("H3b")
            session = frame.session
            androidSeq = 0
            androidState = Self.androidState(of: frame.clip)
            iosMark = nil
            deferred = nil
            held = nil
            pending = nil
            pendingWrite = nil
            changedAway = false
        }
        link = .open
        env.send(.helloH(epoch: epoch, session: frame.session))
        if phase != .away { mark() }
    }

    static func androidState(of clip: ClipboardFrame.ClipState) -> AndroidState {
        switch clip {
        case .empty: .empty
        case .text: .text
        case .other: .other
        }
    }

    static func eligibility(of elig: ClipboardFrame.Eligibility) -> GuestEligibility {
        switch elig {
        case .eligible: .eligible
        case .locked: .locked
        case .setup: .setup
        case .switching: .switching
        case .ineligible: .ineligible
        }
    }

    /// H8 and H8x: STATE.
    func state(_ frame: ClipboardFrame) {
        // H8x: a STATE with eligGen <= lastEligGen is ignored.
        guard frame.ref > lastEligGen else {
            trace("H8x")
            return
        }
        // H8.
        trace("H8")
        lastEligGen = frame.ref
        guestElig = Self.eligibility(of: frame.elig)
        if guestElig != .eligible {
            invalidate()  // P-invalidate
            // K9: nothing more; a key Android holds stays down until its physical release, and cmd is kept.
            if waitingTap != nil {
                failed()
                waitingTap = nil
            }
            if loading != nil {
                failed()
                env.cancelLoad()
                loading = nil
            }
        }
    }

    /// H9a, H9r, H9b and H9c: CLIP and NOTICE.
    func receive(_ report: Report) {
        var report = report
        if !receivesAndroidCopies { report.body = nil }
        // H9r: the one release of a deferred NOTICE.
        if report.kind == .clip, report.release, report.seq == androidSeq, deferred == report.seq {
            trace("H9r", id: report.seq)
            release(report, live: isLive)
            return
        }
        // H9a: not newer than what the host holds.
        guard report.seq > androidSeq else {
            trace("H9a", id: report.seq)
            return
        }
        if set != nil {
            // H9b: held until the SET is answered.
            trace("H9b", id: report.seq)
            if held == nil || report.seq > held!.seq || releases(held, with: report) { held = report }
        } else {
            // H9c.
            trace("H9c", id: report.seq)
            apply(report, live: isLive)
        }
    }

    /// Whether `report` is the release CLIP of the deferred NOTICE that is held: the one report of the same
    /// sequence that replaces a held one, because it carries what the notice only announced.
    func releases(_ held: Report?, with report: Report) -> Bool {
        guard let held, held.kind == .notice, held.deferredFlag else { return false }
        return report.kind == .clip && report.release && report.seq == held.seq
    }

    /// H12a, H12x, H13 and H13n: ACK.
    func ack(_ frame: ClipboardFrame) {
        // 3.3: an ACK whose ref is 0 or above the last SET id sent is a protocol error.
        guard frame.ref != 0, frame.ref <= lastIssued else {
            trace("H6 ack")
            reset()
            return
        }
        // H12x: no SET is open, or it answers another.
        guard let current = set, frame.ref == current.id else {
            trace("H12x")
            return
        }
        let gesture = current.gesture
        let origin = current.origin
        if frame.flags.contains(.applied) {
            // H12a.
            trace("H12a", id: frame.ref)
            if frame.id > androidSeq {
                androidSeq = frame.id
                androidState = .text
                iosMark = current.readCount
                pending = nil
                pendingWrite = nil
                changedAway = false
            }
            if origin.isAutomatic { lastDelivered = current.readCount }
            applyHeld()
            set = nil
            if origin.isControl { confirmed() }  // C3 (applied)
            if let gesture {
                injecting = gesture
                inject()  // H12b
            } else {
                flush()
                startTap()
            }
        } else if frame.reason == .newer, gesture != nil {
            // H13n: Android holds something newer; its report is held (H9b) or follows.
            trace("H13n", id: frame.ref)
            applyHeld()
            set = nil
            injecting = gesture
            inject()  // H12b
        } else {
            // H13.
            trace("H13", id: frame.ref)
            if gesture != nil { failed() }
            if origin.isControl { failed() }  // C3 (refused)
            if origin.isAutomatic, let count = current.readCount { refused(count, frame.reason) }
            applyHeld()
            set = nil
            flush()
            startTap()
        }
    }

    /// Android refused the SET of an automatic copy.
    private func refused(_ count: Int, _ reason: ClipboardFrame.Reason?) {
        switch reason {
        case .newer: break  // Android's own copy wins.
        case .locked, .setup, .switching: undelivered(count)  // Read again once Android can take it.
        default: cardFor = count  // Reading it again would get the same answer.
        }
    }

    /// "If held ≠ none and held.seq > androidSeq: P-apply(held, phase = Live). held := none."
    func applyHeld() {
        if let report = held, report.seq > androidSeq { apply(report, live: isLive) }
        held = nil
    }

    /// H14 and H14x: MARK_ECHO.
    func markEcho(_ frame: ClipboardFrame) {
        // 3.3: a MARK_ECHO whose ref is 0 or above the last MARK sent is a protocol error.
        guard frame.ref != 0, frame.ref <= markN else {
            trace("H6 echo")
            reset()
            return
        }
        // H14x.
        guard phase == .syncing(frame.ref) else {
            trace("H14x")
            return
        }
        // H14.
        trace("H14", id: frame.ref)
        if receivesAndroidCopies { reconcile() }
        pending = nil
        changedAway = false
        baseCount = .none
        startCountOwed = false
        phase = .live
        flush()
        startTap()
    }

    /// H14 for the pasteboard: Android's copy from the time away is staged where the device has no copy of its own.
    private func reconcile() {
        // The write finds out whether the device's pasteboard is still the one of the count it left with.
        if let base = baseCount.count {
            if let staged = pending, staged.report.seq == androidSeq,
                !(staged.report.sensitive && env.continuousNow - staged.time >= Limits.sensitive)
            {
                pendingWrite = Staged(report: staged.report, count: base, time: staged.time)
                iosMark = base
            } else if changedAway {
                iosMark = base
            }
        }
        if androidState == .empty { clearDue = true }  // P-clear
    }

    // MARK: App lifecycle and focus

    /// H16: the app is about to resign active.
    public func willResignActive() {
        settling {
            guard phase != .away else { return }
            trace("H16")
            // A count from after the absence would take what was copied in it for older than Android's copy.
            startCountOwed = false
            automaticRead?.resigned = true
            // iOS may ask again about a copy it asked about before the application left, so a slow one is not read
            // again: the card has it.
            if let look = secondLook, look.afterSlow {
                secondLook = nil
                lastRead = look.count
                cardFor = look.count
            }
            if automatic {
                if let count = count() { note(count) }
                latestLook = nil
            }
            if baseCount == .none { takeBaseCount() }
            focusGen += 1
            invalidate()  // P-invalidate
            liftKeys()  // K9
            settleStagedWrite()
            if waitingTap != nil {
                failed()
                waitingTap = nil
            }
            if loading != nil {
                failed()
                env.cancelLoad()
                loading = nil
            }
            phase = .away
            markDeadline = nil
        }
    }

    /// H17 and H17': the app became active.
    public func didBecomeActive() {
        turn {
            guard phase == .away else { return }
            cameBack = true
            latestLook = nil
            if let count = heldRefusal {
                heldRefusal = nil
                refuse(count)
            }
            if link == .open {
                // H17.
                trace("H17")
                mark()
            } else {
                // H17': baseCount is kept for the next connection.
                trace("H17'")
                phase = .live
            }
        }
    }

    /// H18: GuestDisplay gains or loses first responder without a resign.
    public func responderChanged(_ now: Bool) {
        turn {
            guard now != responder else { return }
            trace("H18", now ? 1 : 0)
            responder = now
            focusGen += 1
            if !now {
                invalidate()  // P-invalidate
                liftKeys()  // K9
                flush()
                startTap()
            }
        }
    }

    // MARK: The person's outcomes

    /// K8: the failure outcome. The wording is not set here; this is the slot.
    func failed() {
        trace("K8")
        env.pasteFailed()
    }

    /// C3: the control's text is on Android's clipboard.
    func confirmed() {
        trace("C3")
        env.pasteConfirmed()
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// A pasteboard, a clock, a link and a keyboard for `ClipboardHost` to act
/// on, which record what it did. The pasteboard counts its changes as
/// `UIPasteboard.changeCount` does: every copy, write, clear and expiry.
@MainActor
public final class FakeClipboardEnvironment: ClipboardHostEnvironment {
    public enum Item: Equatable {
        case none
        case text(ClipboardFrame.Body)
        /// An item with no text (an image, say).
        case other
    }

    public struct Write: Equatable {
        public var body: ClipboardFrame.Body
        public var options: ClipboardWriteOptions
        public init(body: ClipboardFrame.Body, options: ClipboardWriteOptions) {
            self.body = body
            self.options = options
        }
    }

    public struct Key: Equatable {
        public var usage: UInt32
        public var pressed: Bool
        public init(usage: UInt32, pressed: Bool) {
            self.usage = usage
            self.pressed = pressed
        }
    }

    public var now: Int64 = 1_000_000
    /// Time the device slept: `now` does not count it, `continuousNow` does.
    public private(set) var slept: Int64 = 0
    public var continuousNow: Int64 { now + slept }

    // The link.
    public private(set) var openLinkCalls = 0
    public private(set) var closeLinkCalls = 0
    public private(set) var sent: [ClipboardFrame] = []

    // The pasteboard.
    public private(set) var changeCount = 100
    public private(set) var item = Item.none
    /// When the item expires, in `continuousNow` time (the pasteboard's expiry runs while the device sleeps).
    public private(set) var expiry: Int64?
    /// While set, the application knows no count: none has answered since it came back to the front.
    public var noCount = false
    /// A count that the application saw before the pasteboard moved on, in place of the pasteboard's.
    public var staleCount: Int?
    /// While set, what is asked of the pasteboard waits for `answer()`, as for a service that does not answer.
    public var holds = false
    /// Reads, writes and clears not yet made, and what tells the host of the ones that were.
    private var waiting: [(make: () -> Void, drop: (() -> Void)?)] = []
    private var answers: [() -> Void] = []
    /// When the last automatic read began.
    public private(set) var readStarted: Int64?
    /// Content reads: those of the chord and of the automatic reads.
    public private(set) var contentReads = 0
    public private(set) var writes: [Write] = []
    public private(set) var clears = 0
    /// The most writes and clears that waited at once.
    public private(set) var mostChangesWaiting = 0
    /// Runs inside every write, for a test that checks what the write is made in.
    public var onWrite: ((ClipboardFrame.Body, ClipboardWriteOptions) -> Void)?
    /// Runs inside every content read.
    public var onContentRead: (() -> Void)?
    /// Runs as the host asks for a write, which `onWrite` tells of when it is made.
    public var onWriteAsked: (() -> Void)?
    /// Runs as the host asks for the Cmd-V chord's read.
    public var onChordRead: (() -> Void)?
    /// Runs as every automatic read starts.
    public var onAutomaticRead: (() -> Void)?
    /// Runs inside every frame the host sends.
    public var onSend: ((ClipboardFrame) -> Void)?

    // The person.
    public private(set) var keys: [Key] = []
    public private(set) var failures = 0
    public private(set) var confirmations = 0
    public private(set) var cancelledLoads = 0
    public private(set) var traces: [String] = []
    /// The automatic reads started, each with the count it was to read, the reasons the reads stopped for and how
    /// often iOS let a copy made elsewhere through without asking.
    public private(set) var automaticReads: [(number: Int, count: Int)] = []
    public private(set) var stops: [ClipboardHost.ReadStop] = []
    public private(set) var allowedReports = 0
    public private(set) var askedReports = 0
    public private(set) var refusedReports = 0

    public init() {}

    // MARK: Test controls

    /// Another app copies text.
    public func copyElsewhere(_ text: String, html: String? = nil) {
        item = .text(ClipboardFrame.Body(plain: text, html: html))
        expiry = nil
        changeCount += 1
    }

    /// Another app copies something that is not text.
    public func copyNonText() {
        item = .other
        expiry = nil
        changeCount += 1
    }

    /// Another app clears the pasteboard.
    public func clearElsewhere() {
        item = .none
        expiry = nil
        changeCount += 1
    }

    /// The text on the pasteboard, if any.
    public var text: String? {
        expireIfDue()
        if case .text(let body) = item { return body.plain }
        return nil
    }

    public func tick(_ milliseconds: Int64) { now += milliseconds }

    /// The device sleeps: the continuous clock moves on and `now` stays.
    public func sleep(_ milliseconds: Int64) { slept += milliseconds }

    public func drainSent() -> [ClipboardFrame] {
        defer { sent.removeAll() }
        return sent
    }

    public func resetRecords() {
        sent.removeAll()
        keys.removeAll()
        failures = 0
        confirmations = 0
        cancelledLoads = 0
        writes.removeAll()
        clears = 0
        traces.removeAll()
        openLinkCalls = 0
        closeLinkCalls = 0
    }

    private func expireIfDue() {
        if let expiry, continuousNow >= expiry {
            item = .none
            self.expiry = nil
            changeCount += 1
        }
    }

    // MARK: ClipboardHostEnvironment

    public func openLink() { openLinkCalls += 1 }
    public func closeLink() { closeLinkCalls += 1 }
    public func send(_ frame: ClipboardFrame) {
        onSend?(frame)
        sent.append(frame)
    }

    public var pasteboardCount: Int? {
        expireIfDue()
        return noCount ? nil : staleCount ?? changeCount
    }

    /// Makes `make` now, or at `answer()` while the pasteboard is held, and tells the host at `deliver()`. `dropped`
    /// is the answer of one that the application drops before it is made, and nil where it makes it anyway.
    private func later<Answer>(
        _ make: @escaping () -> Answer, _ done: @escaping @MainActor (Answer) -> Void, dropped: Answer? = nil
    ) {
        let work: () -> Void = { [weak self] in
            let answer = make()
            self?.answers.append { done(answer) }
        }
        if holds {
            var drop: (() -> Void)?
            if let dropped { drop = { [weak self] in self?.answers.append { done(dropped) } } }
            waiting.append((work, drop))
            mostChangesWaiting = max(mostChangesWaiting, waiting.count { $0.drop != nil })
        } else {
            work()
        }
    }

    /// The application leaves or the run ends: the writes and clears not yet begun are not made.
    public func dropWaiting() {
        waiting = waiting.filter { entry in
            guard let drop = entry.drop else { return true }
            drop()
            return false
        }
    }

    /// Tells the host what has ended, as the main queue does. Returns whether there was anything.
    @discardableResult
    public func deliver() -> Bool {
        guard !answers.isEmpty else { return false }
        let due = answers
        answers.removeAll()
        for answer in due { answer() }
        return true
    }

    /// The pasteboard answers: what waited is made, in the order it was asked, and the host is told.
    public func answer() {
        repeat {
            while !waiting.isEmpty { waiting.removeFirst().make() }
        } while deliver() || !waiting.isEmpty
    }

    public func readChord(done: @escaping @MainActor (ClipboardChordRead) -> Void) {
        onChordRead?()
        later(
            { [weak self] in
                guard let self else { return ClipboardChordRead(body: nil, count: nil) }
                expireIfDue()
                let before = changeCount
                var body: ClipboardFrame.Body?
                if case .text(let text) = item {
                    contentReads += 1
                    onContentRead?()
                    body = text
                }
                return ClipboardChordRead(body: body, count: before == changeCount ? before : nil)
            }, done)
    }

    public func writePasteboard(
        _ body: ClipboardFrame.Body, options: ClipboardWriteOptions, expecting: Int?,
        done: @escaping @MainActor (ClipboardChange?) -> Void
    ) {
        onWriteAsked?()
        later(
            { [weak self] () -> ClipboardChange? in
                guard let self else { return nil }
                expireIfDue()
                guard expecting == nil || expecting == changeCount || item == .none else { return nil }
                let before = changeCount
                onWrite?(body, options)
                writes.append(Write(body: body, options: options))
                item = .text(body)
                expiry = options.expiresAfterMilliseconds.map { continuousNow + $0 }
                changeCount += 1
                return ClipboardChange(before: before, after: changeCount)
            }, done, dropped: .some(nil))
    }

    public func clearPasteboard(expecting: Int, done: @escaping @MainActor (ClipboardChange?) -> Void) {
        later(
            { [weak self] () -> ClipboardChange? in
                guard let self else { return nil }
                expireIfDue()
                guard expecting == changeCount else { return nil }
                clears += 1
                item = .none
                expiry = nil
                changeCount += 1
                return ClipboardChange(before: expecting, after: changeCount)
            }, done, dropped: .some(nil))
    }

    public func startAutomaticRead(_ number: Int, count: Int) {
        readStarted = now
        onAutomaticRead?()
        automaticReads.append((number, count))
    }
    public func automaticReadsStopped(_ why: ClipboardHost.ReadStop) { stops.append(why) }
    public func automaticReadAllowed() { allowedReports += 1 }
    public var iOSHasAsked = false
    public func automaticReadAsked(refused: Bool) {
        askedReports += 1
        if refused { refusedReports += 1 }
        iOSHasAsked = true
    }

    /// What the application's look finds now: the count and whether there is text.
    public func look() -> (count: Int, hasStrings: Bool) {
        expireIfDue()
        if case .text = item { return (changeCount, true) }
        return (changeCount, false)
    }

    /// What a read of `count` finds now, as the application's reader reports it: the pasteboard is not read where
    /// its count is another one, `gives` says whether iOS gives the text, and `took` how long iOS took, which is the
    /// time since the read began unless the test says.
    public func read(count: Int, gives: Bool = true, took: Int64? = nil) -> ClipboardRead {
        let now = look()
        let took = took ?? readStarted.map { self.now - $0 } ?? 0
        guard now.count == count else {
            return ClipboardRead(count: now.count, hasStrings: now.hasStrings, body: nil, took: took)
        }
        var body: ClipboardFrame.Body?
        if gives, case .text(let text) = item { body = text }
        contentReads += 1
        return ClipboardRead(count: now.count, hasStrings: now.hasStrings, body: body, took: took)
    }

    public func deliverKey(usage: UInt32, pressed: Bool) { keys.append(Key(usage: usage, pressed: pressed)) }
    public func pasteFailed() { failures += 1 }
    public func pasteConfirmed() { confirmations += 1 }
    public func cancelLoad() { cancelledLoads += 1 }
    public func trace(_ line: String) { traces.append(line) }
}

/// The guest's end of the clipboard wire: the monitor and the relay of the
/// Android image as far as the host can tell, rows G1 to G15 of the design,
/// speaking frames. It has Android's clipboard, its lock state and its user.
@MainActor
public final class FakeClipboardGuest {
    public struct Clip: Equatable, Sendable {
        public var state: ClipboardFrame.ClipState
        public var body: ClipboardFrame.Body?
        public var sensitive: Bool
        public static let empty = Clip(state: .empty, body: nil, sensitive: false)
    }

    private struct Queued {
        var frame: ClipboardFrame
        var pinned: Bool
        var isChangeReport: Bool
    }

    public private(set) var epoch: UInt64 = 0
    public private(set) var session: UInt64
    public private(set) var seq: UInt64 = 0
    public private(set) var eligGen: UInt64 = 1
    public private(set) var elig = ClipboardFrame.Eligibility.eligible
    public private(set) var clip = Clip.empty
    /// What Android pasted from the bridge: every applied SET's text.
    public private(set) var appliedSets: [ClipboardFrame.Body] = []
    /// A reason to refuse every SET with, for a test of what the host does with it.
    public var refuseSets: ClipboardFrame.Reason?
    public private(set) var refusals: [ClipboardFrame.Reason] = []
    public private(set) var receivedKinds: [ClipboardFrame.Kind] = []
    public private(set) var connected = false
    /// Whether the clip now held was made while Android was eligible.
    public var clipMadeEligible: Bool { eligLast == .eligible }
    /// The ids and bases the host sent in its SETs, in order.
    public private(set) var setIDs: [UInt64] = []
    public private(set) var setBases: [UInt64?] = []
    public private(set) var markNs: [UInt64] = []

    /// Hold back every MARK_ECHO, to test the host's D-mark.
    public var holdEchoes = false
    private var heldEchoes: [ClipboardFrame] = []

    private var deferred: UInt64?
    private var bridgeLast = false
    private var eligLast: ClipboardFrame.Eligibility?
    private var slot: (seq: UInt64, eligAt: ClipboardFrame.Eligibility?)?
    private var lastSetID: UInt64 = 0
    private var lastMarkN: UInt64 = 0
    private var open = false
    private var out: [Queued] = []
    private var nextEpoch: UInt64 = 0x1000
    private var nextSession: UInt64

    public init(session: UInt64 = 0xA001) {
        self.session = session
        nextSession = session + 1
    }

    // MARK: Android

    /// Android's foreground app copies text (G4, and G6 when the link is open).
    public func copy(_ text: String, html: String? = nil, sensitive: Bool = false) {
        mutate(Clip(state: .text, body: ClipboardFrame.Body(plain: text, html: html), sensitive: sensitive))
    }

    /// Something that is not literal text.
    public func copyOther() { mutate(Clip(state: .other, body: nil, sensitive: false)) }

    /// A clear, or the auto-clear.
    public func clearClip() { mutate(.empty) }

    private func mutate(_ new: Clip) {
        seq += 1
        eligLast = elig
        bridgeLast = false
        clip = new
        slot = (seq, elig)
        if open { reportSlot() }
    }

    /// Lock, setup or ineligible: eligibility changes with the user unchanged (G14).
    public func setEligibility(_ new: ClipboardFrame.Eligibility) {
        guard new != elig else { return }
        elig = new
        eligGen += 1
        guard open else { return }
        if elig != .eligible {
            for index in out.indices where out[index].frame.kind == .clip {
                let old = out[index].frame
                var flags = old.flags.intersection([.reconcile])
                flags.insert(.deferred)
                out[index].frame = .notice(
                    epoch: epoch, session: session, seq: old.id, reason: Self.reason(of: elig), clip: .text,
                    flags: flags)
                if old.id == seq { deferred = seq }
            }
        }
        queue(stateFrame(), pinned: false, change: false)
        if elig == .eligible, deferred == seq {
            queue(report(of: clip, seq: seq, eligAt: eligLast, release: true), pinned: false, change: true)
        }
    }

    /// A foreground user switch starts (G15): STATE(switching), then the link closes.
    public func startUserSwitch() {
        eligGen += 1
        if open {
            out.removeAll()
            let state = ClipboardFrame.state(
                epoch: epoch, session: session, seq: seq, eligGen: eligGen, elig: .switching, clip: clip.state)
            out.append(Queued(frame: state, pinned: false, isChangeReport: false))
        }
        elig = .switching
        session = nextSession
        nextSession += 1
        seq = 0
        bridgeLast = false
        eligLast = .switching
        deferred = nil
        slot = nil
        clip = .empty
    }

    /// The switch is done: Android is eligible again, in the new session.
    public func finishUserSwitch() {
        elig = .eligible
        eligGen += 1
    }

    /// The monitor's process restarts: a new session, no state.
    public func restartMonitor() {
        session = nextSession
        nextSession += 1
        seq = 0
        bridgeLast = false
        eligLast = nil
        deferred = nil
        slot = nil
        eligGen = 1
        open = false
        connected = false
        out.removeAll()
    }

    // MARK: The wire

    /// The relay connects the monitor to the host (G2): HELLO_G leads.
    public func connect() {
        epoch = nextEpoch
        nextEpoch += 1
        lastSetID = 0
        lastMarkN = 0
        out.removeAll()
        heldEchoes.removeAll()
        connected = true
        open = false
        out.append(
            Queued(
                frame: .helloG(
                    epoch: epoch, session: session, seq: seq, eligGen: eligGen, elig: elig, clip: clip.state),
                pinned: false, isChangeReport: false))
    }

    /// The link is gone (G16): the slot is kept.
    public func disconnect() {
        open = false
        connected = false
        out.removeAll()
        heldEchoes.removeAll()
    }

    /// The frames the guest has queued for the host, in order.
    public func drain() -> [ClipboardFrame] {
        defer { out.removeAll() }
        return out.map(\.frame)
    }

    /// Releases the MARK_ECHOs that `holdEchoes` held back.
    public func releaseEchoes() -> [ClipboardFrame] {
        defer { heldEchoes.removeAll() }
        return heldEchoes
    }

    /// A frame of the host's.
    public func receive(_ frame: ClipboardFrame) {
        receivedKinds.append(frame.kind)
        switch frame.kind {
        case .helloH: hello()
        case .set: setRequest(frame)
        case .mark: markRequest(frame)
        default: break
        }
    }

    // MARK: Rows

    private func stateFrame() -> ClipboardFrame {
        .state(epoch: epoch, session: session, seq: seq, eligGen: eligGen, elig: elig, clip: clip.state)
    }

    private func queue(_ frame: ClipboardFrame, pinned: Bool, change: Bool) {
        if change { out.removeAll { $0.isChangeReport && !$0.pinned } }
        out.append(Queued(frame: frame, pinned: pinned, isChangeReport: change))
    }

    /// G3.
    private func hello() {
        open = true
        queue(stateFrame(), pinned: false, change: false)
        var frame: ClipboardFrame
        if bridgeLast {
            frame = .notice(epoch: epoch, session: session, seq: seq, reason: .bridge, clip: .text, flags: [.reconcile])
        } else {
            frame = report(of: clip, seq: seq, eligAt: eligLast, release: false)
            frame.flags.insert(.reconcile)
            if frame.kind == .clip, deferred == seq { frame.flags.insert(.release) }
        }
        slot = nil
        queue(frame, pinned: false, change: true)
    }

    /// G6.
    private func reportSlot() {
        guard let pending = slot else { return }
        slot = nil
        queue(report(of: clip, seq: pending.seq, eligAt: pending.eligAt, release: false), pinned: false, change: true)
    }

    private static func reason(of elig: ClipboardFrame.Eligibility) -> ClipboardFrame.Reason {
        switch elig {
        case .eligible: .ineligible
        case .locked: .locked
        case .setup: .setup
        case .switching: .switching
        case .ineligible: .ineligible
        }
    }

    /// Rules R.
    private func report(
        of content: Clip, seq s: UInt64, eligAt: ClipboardFrame.Eligibility?, release: Bool
    ) -> ClipboardFrame {
        let within = content.body?.withinCap ?? true
        if elig != .eligible || eligAt != .eligible {
            let cause = elig != .eligible ? elig : (eligAt ?? .ineligible)
            let defers = eligAt == .eligible && content.state == .text && within
            if defers { deferred = s }
            return .notice(
                epoch: epoch, session: session, seq: s, reason: Self.reason(of: cause), clip: content.state,
                flags: defers ? [.deferred] : [])
        }
        switch content.state {
        case .empty:
            return .notice(epoch: epoch, session: session, seq: s, reason: .cleared, clip: .empty)
        case .other:
            return .notice(epoch: epoch, session: session, seq: s, reason: .notText, clip: .other)
        case .text:
            guard let body = content.body, within else {
                return .notice(epoch: epoch, session: session, seq: s, reason: .tooLarge, clip: .text)
            }
            var flags: ClipboardFrame.Flags = []
            if content.sensitive { flags.insert(.sensitive) }
            if release { flags.insert(.release) }
            return .clip(epoch: epoch, session: session, seq: s, body: body, flags: flags)
        }
    }

    /// G8, G9 and G9n.
    private func setRequest(_ frame: ClipboardFrame) {
        guard open, let body = frame.body else { return }
        lastSetID = frame.id
        setIDs.append(frame.id)
        setBases.append(frame.flags.contains(.based) ? frame.ref : nil)
        func refuse(_ reason: ClipboardFrame.Reason) {
            refusals.append(reason)
            queue(
                .ack(epoch: epoch, session: session, seq: seq, answering: frame.id, reason: reason, clip: clip.state),
                pinned: false, change: false)
        }
        if let refuseSets { return refuse(refuseSets) }
        if elig != .eligible { return refuse(Self.reason(of: elig)) }
        if !body.withinCap { return refuse(.tooLarge) }
        if frame.flags.contains(.based), frame.ref != seq, clip.state != .empty { return refuse(.newer) }
        // G8: a bridge set. It produces no report.
        seq += 1
        eligLast = elig
        bridgeLast = true
        slot = nil
        clip = Clip(state: .text, body: body, sensitive: false)
        appliedSets.append(body)
        queue(
            .ack(epoch: epoch, session: session, seq: seq, answering: frame.id, reason: nil, clip: .text),
            pinned: false, change: false)
    }

    /// G13.
    private func markRequest(_ frame: ClipboardFrame) {
        guard open else { return }
        lastMarkN = frame.id
        markNs.append(frame.id)
        reportSlot()
        for index in out.indices where out[index].isChangeReport { out[index].pinned = true }
        let echo = ClipboardFrame.markEcho(epoch: epoch, session: session, seq: seq, n: frame.id)
        if holdEchoes {
            heldEchoes.append(echo)
        } else {
            out.append(Queued(frame: echo, pinned: false, isChangeReport: false))
        }
    }
}

/// A host, its environment and a guest, joined by the codec: frames cross as
/// the bytes of the golden fixture's format.
@MainActor
public final class ClipboardRig {
    public let env: FakeClipboardEnvironment
    public let host: ClipboardHost
    public let guest: FakeClipboardGuest
    /// Frames that failed the codec, either way.
    public private(set) var codecFailures: [ClipboardProtocol.Failure] = []

    public init(
        capability: Bool = true, receivesAndroidCopies: Bool = true, automatic: Bool = false,
        guest: FakeClipboardGuest = FakeClipboardGuest()
    ) {
        let env = FakeClipboardEnvironment()
        self.env = env
        self.guest = guest
        host = ClipboardHost(
            capability: capability, receivesAndroidCopies: receivesAndroidCopies, automatic: automatic,
            environment: env)
    }

    /// The application's once-a-second look, and what the host sends because of it.
    public func look() {
        let found = env.look()
        host.pasteboardLooked(count: found.count, hasStrings: found.hasStrings)
        pump()
    }

    /// The application came back to the front and looked.
    public func comeBack() {
        host.didBecomeActive()
        pump()
        look()
    }

    /// H0a with the run's first look at the pasteboard, and H1.
    public func boot() {
        host.guestWillStart()
        host.lookedAtPasteboard(count: env.pasteboardCount)
        host.guestDidBoot()
    }

    /// The app is in front with Android's display focused.
    public func activate() {
        host.didBecomeActive()
        host.responderChanged(true)
    }

    /// Lets the backoff elapse, connects, and runs the handshake to quiescence.
    public func connect() {
        if let wake = host.nextWake, wake > env.now { env.now = wake }
        host.advance()
        host.linkOpened()
        guest.connect()
        pump()
    }

    /// Boots, connects and activates, and runs to quiescence: a host that is Live, connected and eligible.
    public func bringUp() {
        boot()
        activate()
        connect()
    }

    /// Moves frames both ways until neither end has any, and tells the host of the pasteboard's answers.
    public func pump() {
        var rounds = 0
        while rounds < 200 {
            rounds += 1
            var moved = env.deliver()
            for frame in env.drainSent() {
                moved = true
                if let decoded = roundTrip(frame, direction: .toGuest) { guest.receive(decoded) }
            }
            for frame in guest.drain() {
                moved = true
                if let decoded = roundTrip(frame, direction: .toHost) { host.received(decoded) }
            }
            if !moved { break }
        }
    }

    /// Delivers frames the guest held back, then runs to quiescence.
    public func releaseEchoes() {
        for frame in guest.releaseEchoes() {
            if let decoded = roundTrip(frame, direction: .toHost) { host.received(decoded) }
        }
        pump()
    }

    private func roundTrip(_ frame: ClipboardFrame, direction: ClipboardProtocol.Direction) -> ClipboardFrame? {
        do {
            return try ClipboardProtocol.decode(try frame.encoded(), direction: direction)
        } catch {
            codecFailures.append(error)
            return nil
        }
    }

    /// Time passes: the deadlines that fall due run, in order.
    public func wait(_ milliseconds: Int64) {
        let end = env.now + milliseconds
        var passes = 0
        while passes < 10_000 {
            passes += 1
            guard let wake = host.nextWake, wake <= end else { break }
            if wake > env.now { env.now = wake }
            host.advance()
            pump()
        }
        env.now = max(env.now, end)
        host.advance()
        pump()
    }
}

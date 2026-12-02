// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// What the host tells Android of the screen's edges in one guest boot, and what it knows of what Android holds.
// The state is this one value type; the application only runs the exchanges it hands out, one at a time, and tells
// it what came back (`EdgesRuntime`). The rectangle the guest takes and the notice follow from it by pure rules
// (`EdgesAreaRule`). The helper in the image answers an apply of the shape it already holds by verifying it only,
// with no commit and no rate-limit cost, so one exchange is both the check and the repair.

/// The host's state for telling Android the screen's edges, per guest boot.
///
/// - **Strict boot.** The guest starts in the safe area. Nothing is sent before Android is up (`androidIsUp`), and
///   the guest takes more than the safe area only on an answer to a request of this boot, or where the boot itself
///   was told the shape (`startTold`): the guest then has the area from its first frame, and Android is taken to
///   hold the shape until its first exchange ends.
/// - **Triggers.** Android finishing its boot, a return to the foreground, and a settled change of the shape the
///   scene needs or of the window's size each state the whole desired shape: one apply with a fresh id.
/// - **One exchange at a time.** A trigger during one asks for exactly one follow-up, which is sent when the
///   exchange ends, with the shape the scene needs then.
/// - **An answer counts** only with the id of the request in flight in this boot (`finished(_:_:)`). A reply of
///   another boot, an earlier request or another id changes nothing.
/// - **Android going down** (`androidGoingDown()`): once Android has begun to power off or restart, its adb goes
///   first, so a failure then is no screen-shape failure. Nothing more is sent in the boot, a reply to an exchange
///   in flight changes nothing, and what the boot came to and what Android holds stand: the area, the notice and
///   the shape a restart in place tells its boot are those of the boot as it ran. A failure recorded before keeps
///   its notice. The next boot starts clean, and so does one that Android completes again (`androidIsUp`).
/// - **What Android holds** (`held`) is what its last answer confirmed, and is forgotten by a failure, by a
///   trigger whose need it or the exchange in flight does not cover, by a change of the scene that it does not cover
///   (`sceneNeeds`, once Android is up), and by a start, unless the start tells Android the shape at its boot
///   (`startTold`), which holds it from then. A success that a trigger overtook moves it to
///   the shape confirmed while something is held, and never raises what the guest takes.
public struct EdgesLink: Equatable, Sendable {
    /// What the boot's exchanges have come to.
    public enum Outcome: Equatable, Sendable {
        /// No exchange of this boot has ended, and the boot was told nothing.
        case none
        /// No exchange of this boot has ended, and the boot was told the shape (`startTold`): Android holds `held`
        /// until an exchange says otherwise, and a scene that no longer needs it makes the link forget it even
        /// before Android is up.
        case boot
        /// The last exchange was answered: Android holds `held`.
        case told
        /// The last exchange failed, and the failure is announced.
        case failed
    }

    /// Why an exchange failed.
    public enum Failure: Equatable, Sendable {
        /// No final answer within the limit.
        case timedOut(pendingSeen: Bool)
        /// The user check found another user or profile.
        case ineligible
        /// The key could not be written.
        case notWritten
        /// Any other output or status.
        case unexpected
        /// adb could not be reached, or the connection ended with no result.
        case unreachable
        /// An answer for another request, or for a shape that is not the request's.
        case mismatch
        case refused(EdgesAnswer.Refusal)
        case error(EdgesAnswer.Failure)

        /// A scene change during the verification can bring this one, and nothing else: the verification found
        /// the shape out of range for a display that changed under it.
        var isSceneChange: Bool { self == .refused(.range) }

        public var logText: String {
            switch self {
            case .timedOut(let pendingSeen): pendingSeen ? "no final answer" : "no answer"
            case .ineligible: "ineligible"
            case .notWritten: "not written"
            case .unexpected: "unexpected result"
            case .unreachable: "adb unreachable"
            case .mismatch: "answer does not match the request"
            case .refused(let reason): "refused:\(reason.rawValue)"
            case .error(let failure): "error:\(failure.rawValue)"
            }
        }
    }

    /// One request of one boot: what the runtime runs, and what it brings back.
    public struct Ticket: Equatable, Sendable {
        public var boot: Int
        public var request: EdgesRequest
    }

    /// What the shell returned: its exit status (nil for a stream that ended without one) and the bytes it
    /// printed, or no result.
    public enum Reply: Equatable, Sendable {
        case shell(status: Int?, stdout: Data)
        case unreachable
    }

    /// What `finished(_:_:)` came to, for the log and for the runtime.
    public struct Finish: Equatable, Sendable {
        /// The one follow-up exchange to run now: a trigger arrived during this one.
        public var next: Ticket?
        /// The failure the exchange ended with, overtaken or not; nil for an answer and for a reply that is not
        /// the one in flight.
        public var failure: Failure?
    }

    /// The guest boots since the process started, which a ticket carries.
    public private(set) var boot = 0
    /// Android has finished booting.
    public private(set) var up = false
    public private(set) var outcome = Outcome.none
    /// What Android last confirmed it holds; nil is unknown.
    public private(set) var held: EdgesPayload?
    /// The exchange in flight.
    public private(set) var sending: Ticket?
    /// A trigger arrived during the exchange in flight.
    public private(set) var again = false
    /// The requests of this boot so far.
    private var count = 0
    /// Android has begun to power off or restart (`androidGoingDown()`): nothing more is asked of this boot.
    public private(set) var goingDown = false
    /// The shape of the exchange `androidGoingDown()` let go, which Android may hold: it bounds `covered` as the
    /// exchange did, so that letting it go raises nothing.
    public private(set) var letGo: EdgesPayload?

    public init() {}

    // MARK: Events

    /// A guest starts: at a launch, a restart in the process, and the end of a run. Nothing of an earlier boot
    /// survives, and a reply that comes later carries the old boot and is ignored. The runtime ends the exchange
    /// that runs.
    public mutating func guestStarted() {
        boot &+= 1
        count = 0
        up = false
        outcome = .none
        held = nil
        sending = nil
        again = false
        goingDown = false
        letGo = nil
    }

    /// Android has begun to power off or restart. An exchange that runs into it fails for that alone: the exchange in
    /// flight is let go, so that its reply is not the one in flight and changes nothing, and nothing more is sent in
    /// this boot. What the boot came to and what Android is taken to hold stand, so the area, the notice and the
    /// shape a restart in place tells its boot are those of the boot as it ran; the exchange let go still bounds
    /// what covers the need, as it did in flight (`letGo`).
    public mutating func androidGoingDown() {
        guard !goingDown else { return }
        goingDown = true
        letGo = sending?.request.payload
        sending = nil
        again = false
    }

    /// A guest starts, and the start tells Android `payload` at its boot (the kernel argument, `EdgesBootValue`): as
    /// `guestStarted()`, and Android is taken to hold `payload` until an exchange of this boot ends. A payload that
    /// tells nothing (`off`) is no start of this kind.
    public mutating func startTold(_ payload: EdgesPayload) {
        guestStarted()
        guard payload.body != nil else { return }
        outcome = .boot
        held = payload
    }

    /// Android has finished booting; `need` is what the scene needs told now.
    @discardableResult
    public mutating func androidIsUp(_ need: EdgesPayload?, makeID: () -> String = EdgesRequest.randomID) -> Ticket? {
        guard !up || goingDown else { return nil }
        // Android completes again after it began to go down, which only a restart of its userspace that the guest
        // survives does: it is a new boot, which nothing of the one before survives (`guestStarted`), and what
        // Android held is unknown.
        if goingDown { guestStarted() }
        up = true
        return request(need, makeID: makeID)
    }

    /// A return to the foreground, or a settled change of the shape the scene needs or of the window's size;
    /// `need` is nil while the readings disagree.
    @discardableResult
    public mutating func trigger(_ need: EdgesPayload?, makeID: () -> String = EdgesRequest.randomID) -> Ticket? {
        request(need, makeID: makeID)
    }

    /// The scene changed, and `need` is what it needs for the area (`EdgesRuntime`): the shape it needs now, or while the
    /// readings disagree the one it needed at the last settle for the same display, nil for another display. Where what
    /// Android is taken to hold does not cover it, the held shape is forgotten, and the answer says whether it was. A
    /// trigger does the same at the settle, a moment after the change, for the need it states; this is for the change
    /// itself, with nothing in flight too, and for a display the settle has not stated yet. Android may have lost what
    /// it held, which the host cannot see, so a scene that needed more for a moment, or another display, must not leave
    /// the area to rise again over it before an exchange has checked.
    ///
    /// Only once Android is up: before that nothing has been asked of it, and a boot that was told its shape forgets it
    /// at the trigger that states a need it does not cover (`request`).
    @discardableResult
    public mutating func sceneNeeds(_ need: EdgesPayload?) -> Bool {
        guard up, held != nil, !covered(need) else { return false }
        held = nil
        return true
    }

    private mutating func request(_ need: EdgesPayload?, makeID: () -> String) -> Ticket? {
        // 1. The shape the boot was told is forgotten at once by a need it does not cover, before Android is up too:
        // the guest then takes the area of a shape that is told but not covered, and the exchange after boot states
        // the new need.
        if outcome == .boot, let need, !covered(need) { held = nil }
        // 2. Nothing before Android is up, nor once it is going down.
        guard up, !goingDown else { return nil }
        // 3. A trigger for a need that what Android holds does not cover, or that the exchange in flight does not
        // cover (`covered`), forgets it: Android is about to be told another shape, and the old answer says nothing
        // of that one. So Whole screen, once dropped, is not raised again by coverage before an answer to a check
        // that came after the trigger: Android may have lost what was held, and the link can know no sooner.
        if let need, !covered(need) { held = nil }
        // 4. One exchange at a time; a trigger during one asks for exactly one follow-up, even with no need yet.
        if sending != nil {
            again = true
            return nil
        }
        // 5. With no need, the settle that follows is a trigger.
        guard let need else { return nil }
        // 6. State the whole desired shape.
        count += 1
        guard let request = EdgesRequest(id: makeID(), generation: (count - 1) % 99999 + 1, mode: .apply, payload: need)
        else { return nil }
        let ticket = Ticket(boot: boot, request: request)
        sending = ticket
        return ticket
    }

    /// What `ticket` came to. Nothing happens unless it is the exchange in flight: this boot, this id.
    @discardableResult
    public mutating func finished(
        _ ticket: Ticket, _ reply: Reply, need: EdgesPayload?, makeID: () -> String = EdgesRequest.randomID
    ) -> Finish {
        guard let flight = sending, flight == ticket else { return Finish(next: nil, failure: nil) }
        let sent = flight.request.payload
        sending = nil
        let overtaken = again
        again = false
        let failure = Self.failure(of: reply, for: flight.request)
        if overtaken {
            // An overtaken result never raises. A success moves what is held to the shape it confirmed while
            // something is held, so that a grant the new shape still covers stands (Android holds the shape just
            // applied, and what covers the need is what counts), and creates none; a failure forgets it, and is
            // announced unless a scene change can have caused it.
            if failure == nil {
                if held != nil { held = sent }
            } else {
                held = nil
                if failure?.isSceneChange != true { outcome = .failed }
            }
        } else if failure == nil {
            held = sent
            outcome = .told
        } else {
            held = nil
            outcome = .failed
        }
        let follow = overtaken ? request(need, makeID: makeID) : nil
        return Finish(next: follow, failure: failure)
    }

    // MARK: Questions

    /// Whether what Android holds covers `need`, and so does the shape in flight, if any: the one answer the
    /// guest may take the option's whole area for. While an apply runs, Android holds either the old shape or the
    /// new one.
    public func covered(_ need: EdgesPayload?) -> Bool {
        guard let need else { return false }
        return Self.covers(held, need) && ((sending?.request.payload ?? letGo)?.covers(need) ?? true)
    }

    /// Whether `held` tells Android at least what `need` does. An unknown shape covers nothing, and nothing
    /// is needed of `off`.
    public static func covers(_ held: EdgesPayload?, _ need: EdgesPayload) -> Bool {
        need.body == nil || held?.covers(need) == true
    }

    // MARK: Parts

    /// The failure of a reply to `request`, nil where it is its success: an `applied` answer for a shape or an
    /// `off` answer for `off`, with the request's id, generation and digest.
    static func failure(of reply: Reply, for request: EdgesRequest) -> Failure? {
        guard case .shell(let status, let stdout) = reply else { return .unreachable }
        switch EdgesShell.outcome(status: status, stdout: stdout) {
        case .answer(let answer):
            guard answer.subject == .request(request.id), answer.generation == request.generation else { return .mismatch }
            let digest: EdgesAnswer.Digest = request.payload == .off ? .off : .value(request.payload.digest)
            switch answer.state {
            case .applied:
                return request.payload.body != nil && answer.digest == digest ? nil : .mismatch
            case .off:
                return request.payload == .off && answer.digest == digest ? nil : .mismatch
            case .lost, .pending:
                return .unexpected
            case .refused(let reason):
                // A genuine range refusal carries the digest of the shape it refused; one that does not is not that
                // answer, and so is not taken for the scene changing under the exchange (`Failure.isSceneChange`).
                if reason == .range, answer.digest != digest { return .mismatch }
                return .refused(reason)
            case .error(let failure):
                return .error(failure)
            }
        case .timedOut(let pendingSeen, _):
            return .timedOut(pendingSeen: pendingSeen)
        case .ineligible:
            return .ineligible
        case .notWritten:
            return .notWritten
        case .unexpected:
            return .unexpected
        }
    }
}

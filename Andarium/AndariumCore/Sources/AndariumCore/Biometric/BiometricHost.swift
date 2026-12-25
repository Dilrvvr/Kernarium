// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What this device's own check (Face ID or Touch ID) answered.
public enum BiometricDeviceResult: Equatable, Sendable {
    case matched, notRecognized, cancelled, lockedOut, denied, notReady
}

/// How a check that was begun ended, for the control that asked for it.
public enum BiometricCheckEnd: Equatable, Sendable {
    case matched, notRecognized, cancelled, lockedOut, denied, notReady
    /// The faces or fingers differ from the ones the setup was made with, or the pairing is not this
    /// device's: Android is told "unavailable", and the person to add the fingerprint again.
    case facesChanged
    /// The pairing could not be read now (the Keychain, the generation's file): nothing was answered and the request
    /// is still there for the person's next try. Never a change of faces, never a notice.
    case retry
    /// The request ended before the check did (Android withdrew it, the minute ended, the link or the
    /// run ended, the application left the front): the control is already gone.
    case withdrawn
}

/// The first step of a check: whether iOS may be asked now.
public enum BiometricCheckStart: Equatable, Sendable {
    /// Ask iOS, and then say what it answered (`finishCheck`) for this check.
    case proceed(serial: Int)
    /// iOS is not asked; the check ended like this, and Android has its answer.
    case refused(BiometricCheckEnd)
}

/// One visible presentation of Android's screen: the window, the scene and the guest's view a person sees it
/// in. The environment gives one value for as long as those are the same, and another once any of them
/// changed or went; the machine compares by identity.
public final class BiometricPresentation: Sendable {
    public init() {}
}

/// What the machine needs of its surroundings: a clock, the connection, the device's
/// own readings and the screens. Every call comes from the one thread the machine runs on.
@MainActor
public protocol BiometricHostEnvironment: AnyObject {
    /// Milliseconds on a clock that never goes back.
    var now: Int64 { get }
    func openLink()
    func closeLink()
    func send(_ frame: BiometricFrame)
    /// A person can see and act on a control now: the application is in front and active, its
    /// scene and window show Android, and Android runs.
    var presentationHolds: Bool { get }
    /// Android does not run, or something the person opened is over its picture. Where neither is so and the
    /// presentation still does not hold, only iOS keeps the person from acting: the application or its scene is not
    /// active, or the window is not the key one.
    var presentationCovered: Bool { get }
    /// The parts of `presentationHolds` as they are now, in words for the trace.
    var placeInWords: String { get }
    /// Where a person sees Android's screen: nil where there is no window, scene or view to see it in.
    var presentation: BiometricPresentation? { get }
    /// The device's faces or fingers, read on a fresh context.
    func readDomain() -> BiometricDomain
    /// Android asks, and a control is up. `continuing` is the next try of a scan that missed. `shown` names this
    /// showing (the request, the boot and the try): every act of a person carries it.
    func requestShown(kind: BiometricFrame.Kind, continuing: Bool, shown: Int)
    /// The control goes: Android stopped asking or the request was withdrawn.
    func requestEnded()
    /// A check that was begun is over, once per `proceed`.
    func checkResolved(serial: Int, _ end: BiometricCheckEnd)
    /// The system's sheet of a check that is no longer wanted is to be closed.
    func abandonCheck()
    /// The sensor cannot be used in this boot: its link never came, or it ended. Once per boot.
    func linkLost()
    /// A line for the log: event names and numbers only, never what a person or a secret is.
    func trace(_ line: String)
}

/// The host's half of the fingerprint sensor in one run: the link to the sensor's
/// stream, the one request in flight and every rule of when Android is answered.
///
/// - The sensor accepts the host once per boot, so the link is opened once Android has
///   booted, and when it ends it stays ended until the next boot.
/// - Nothing asks iOS before a person acts: a request is only shown (`requestShown`),
///   and `beginCheck`, which only the control's tap, key or button calls, starts the check.
/// - A match is sent for a request only when that request is the one the check began
///   for, is still open, iOS said yes, the device's faces or fingers are those of the
///   check's start (and, for a scan, of the setup that made the guest's tag), the minute
///   is not over and the application is still where the person acted.
/// - iOS's own sheet takes the application, its scene or the window's keys away, in an order that is
///   iOS's, and says yes before it has gone. How long it then takes to leave is iOS's too: the yes
///   waits until a person can act again, and only the request's own end (its minute, Android, the
///   application's leaving, something opened over Android's picture) ends that wait.
/// - The sheet of a check that missed, or that the person closed, may still be leaving when the
///   sensor asks again: that request is kept, and the next try of a scan is shown once a person can
///   act again.
/// - Any other request that cannot be shown (the application is not in front) is answered
///   "unavailable" at once; one nobody acts on is left to the sensor's own minute, which
///   ends it; one the person closes, or that the application's leaving withdraws, is
///   answered "cancel".
/// - Android's lock screen asks again about half a second after a scan the person closed.
///   For `quietMilliseconds` after a close, a new scan is kept and not shown, until the
///   person asks for it (`personAsksAgain`) or the sensor's minute ends it.
@MainActor
public final class BiometricHost {
    public enum LinkState: Equatable, Sendable {
        /// No run, or the run's guest stopped.
        case idle
        /// The guest has not finished booting: nothing connects yet.
        case waitingForBoot
        case connecting
        case awaitingHello
        case ready
        /// Ended for this boot.
        case over
    }

    /// The sensor ends a scan after a minute whatever the host does.
    public static let requestMilliseconds: Int64 = 60_000
    /// How long the host tries to reach a sensor that does not answer, once Android has booted: the host's
    /// connect is bound to five seconds.
    public static let connectMilliseconds: Int64 = 5_000
    public static let retryMilliseconds: Int64 = 500
    /// The sensor closes a connection that does not send READY within five seconds, and the host
    /// gives its HELLO as long.
    public static let helloMilliseconds: Int64 = 5_000
    /// After a miss the sensor asks again at once: a request that does not come ends the control.
    public static let missMilliseconds: Int64 = 2_000
    /// How often a place that a yes or a next try waits for is looked at, beside every edge: no order of them is relied on.
    static let lookMilliseconds: Int64 = 250
    /// After a scan the person closed, a new one that comes this soon is Android asking again by itself.
    public static let quietMilliseconds: Int64 = 2_000

    public private(set) var linkState = LinkState.idle

    private unowned let environment: any BiometricHostEnvironment
    private let secrets: any PairingSecretStore
    private let generations: PairingGenerations
    private let machine: String

    private var bootNonce: [UInt8] = []
    private var lastNumber: UInt64 = 0
    private var request: Request?
    private var nextSerial = 0
    private var nextShown = 0
    private var paused = false
    private var pausedAt: Int64 = 0
    private var pausedTotal: Int64 = 0
    private var connectUntil: Int64 = 0
    private var retryAt: Int64?
    private var helloBy: Int64?
    /// This boot's loss of the sensor has been told.
    private var lossTold = false
    /// Android is stopping, powering off or restarting: the sensor goes with it, and that is no news to the person.
    private var goingDown = false
    /// Until when a new scan is kept and not shown, on the run's clock.
    private var quietUntil: Int64?
    /// The person has done something in Android since the scan now held was kept.
    private var actedWhileHeld = false

    private struct Request {
        var number: UInt64
        var kind: BiometricFrame.Kind
        var subject: BiometricFrame.Subject
        var arrived: Int64
        var phase: Phase
        /// The showing a person's act must name: fresh for each request and each try of a scan.
        var shown: Int
        /// Where it was shown: the person's act and iOS's yes count only there.
        var presentation: BiometricPresentation
    }

    private enum Phase {
        case shown
        /// Kept and not shown: the person just closed a scan (`quietUntil`).
        case held
        /// The next try of a scan that missed, asked while iOS's own sheet still keeps the person from acting: it is
        /// shown once they can.
        case waiting
        case checking(Check)
        case afterMiss(until: Int64)
    }

    private struct Check {
        var serial: Int
        var domain: [UInt8]
        /// When iOS said yes, on the run's clock: the match waits for a person to be able to act here again.
        var yesAt: Int64?
    }

    public init(
        machine: String, secrets: any PairingSecretStore, generations: PairingGenerations,
        environment: any BiometricHostEnvironment
    ) {
        self.machine = machine
        self.secrets = secrets
        self.generations = generations
        self.environment = environment
    }

    // MARK: Time

    /// The clock the run's limits count on: it does not run while the guest is paused.
    private var runNow: Int64 {
        let now = environment.now
        return now - pausedTotal - (paused ? now - pausedAt : 0)
    }

    /// When `advance()` is next due on the environment's clock, nil when nothing waits.
    public var nextWake: Int64? {
        guard !paused else { return nil }
        var due: [Int64] = []
        if linkState == .connecting { due.append(connectUntil) }
        if let retryAt { due.append(retryAt) }
        if let helloBy { due.append(helloBy) }
        if let request {
            switch request.phase {
            case .shown, .held: due.append(request.arrived + Self.requestMilliseconds)
            case .checking(let check):
                due.append(request.arrived + Self.requestMilliseconds)
                if check.yesAt != nil { due.append(runNow + Self.lookMilliseconds) }
            case .waiting:
                due.append(request.arrived + Self.requestMilliseconds)
                due.append(runNow + Self.lookMilliseconds)
            case .afterMiss(let until): due.append(until)
            }
        }
        return due.min().map { $0 + pausedTotal }
    }

    /// The deadlines that have come, in the order they fall.
    public func advance() {
        let now = runNow
        if linkState == .connecting, now >= connectUntil {
            // The five seconds are over: an attempt under way is stopped and none is made after them.
            giveUpConnecting()
        }
        if let retryAt, now >= retryAt, linkState == .connecting {
            self.retryAt = nil
            environment.openLink()
        }
        if let helloBy, now >= helloBy {
            trace("no HELLO in time")
            lose()
        }
        guard let current = request else { return }
        if now >= current.arrived + Self.requestMilliseconds {
            // A kept scan nobody asked for, and nothing done in Android since: what it asks next is kept as well.
            if case .held = current.phase, !actedWhileHeld { quietUntil = runNow + Self.quietMilliseconds }
            withdraw(answer: .timeout, why: "the minute is over")
            return
        }
        lookAtThePlace()
        if case .afterMiss(let until) = current.phase, now >= until {
            end(notify: true)
        }
    }

    /// The guest is paused or running again: no limit counts the time it is paused.
    public func setPaused(_ value: Bool) {
        guard value != paused else { return }
        if value {
            // What a person was looking at is gone with the pause (the application left the front).
            if request != nil { withdraw(answer: .cancel, why: "paused") }
            quietUntil = nil
            paused = true
            pausedAt = environment.now
        } else {
            pausedTotal += environment.now - pausedAt
            paused = false
        }
    }

    // MARK: The run

    /// Android is about to boot (or boots again): nothing of an earlier boot's link is kept.
    public func guestWillStart() {
        end(notify: true)
        closeLink()
        bootNonce = []
        lastNumber = 0
        retryAt = nil
        helloBy = nil
        lossTold = false
        goingDown = false
        quietUntil = nil
        linkState = .waitingForBoot
    }

    /// Android is stopping, powering off or restarting, whoever asked for it: a loss of the sensor from here on is
    /// not told, until another boot begins or Android says it is up after all (`guestDidBoot`).
    public func guestIsGoingDown() { goingDown = true }

    /// Android has booted and the boot is recorded: the host connects, once, for this boot.
    public func guestDidBoot() {
        if goingDown {
            goingDown = false
            // Android stayed up without its sensor: that is news now.
            if linkState == .over { tellLoss() }
        }
        guard linkState == .waitingForBoot else { return }
        linkState = .connecting
        connectUntil = runNow + Self.connectMilliseconds
        environment.openLink()
    }

    /// Android booted and the record of it could not be written (an update that is not recorded as applied is
    /// still tentative): the sensor is not connected to for this boot, and the person is told once.
    public func bootNotRecorded() {
        guard linkState == .waitingForBoot else { return }
        linkState = .over
        tellLoss()
    }

    /// The guest stopped: the run ends, or it restarts.
    public func guestDidStop() {
        end(notify: true)
        closeLink()
        quietUntil = nil
        linkState = .idle
    }

    // MARK: The link

    public func linkOpened() {
        guard linkState == .connecting else {
            environment.closeLink()
            return
        }
        // An open that reports after the five seconds is as late as one that was made after them.
        guard runNow < connectUntil else { return giveUpConnecting() }
        linkState = .awaitingHello
        helloBy = runNow + Self.helloMilliseconds
    }

    public func linkAttemptFailed() {
        guard linkState == .connecting else { return }
        guard runNow < connectUntil else { return giveUpConnecting() }
        retryAt = runNow + Self.retryMilliseconds
    }

    /// The host's connect is bound to five seconds from the boot: at their end the attempt under way is stopped, no
    /// other is made, and the person is told once that this boot has no sensor.
    private func giveUpConnecting() {
        trace("the sensor did not answer")
        closeLink()
        linkState = .over
        tellLoss()
    }

    /// The stream ended: an end of stream, an error, a frame or a write that was not whole in time.
    public func linkEnded() {
        lose()
    }

    /// The sensor sent bytes the wire does not allow.
    public func protocolError() {
        trace("the sensor broke the wire")
        lose()
    }

    public func received(_ frame: BiometricFrame) {
        switch linkState {
        case .awaitingHello, .ready: break
        default: return
        }
        if linkState == .awaitingHello {
            guard frame.kind == .hello else { return protocolError() }
            bootNonce = frame.nonce
            helloBy = nil
            linkState = .ready
            trace("the sensor is ready")
            environment.send(.ready(nonce: bootNonce))
            return
        }
        guard frame.nonce == bootNonce else { return protocolError() }
        switch frame.kind {
        case .enrol, .auth: arrived(frame)
        case .cancel: cancelled(frame.number)
        case .hello, .ready, .result: protocolError()
        }
    }

    private func arrived(_ frame: BiometricFrame) {
        guard let subject = frame.subject, frame.number > lastNumber else { return protocolError() }
        var continuing = false
        if let current = request {
            // A scan that missed is asked again at once; nothing else may overlap.
            guard case .afterMiss = current.phase, frame.kind == .auth, current.kind == .auth else {
                return protocolError()
            }
            continuing = true
            request = nil
        }
        lastNumber = frame.number
        // A setup is always shown, and so is the next try of a scan that missed.
        let quiet = frame.kind == .auth && !continuing && quietUntil.map { runNow < $0 } ?? false
        // Right after a check it is iOS's own sheet that keeps the person from acting, and it is leaving.
        let holds = environment.presentationHolds
        guard holds || (continuing || quiet) && !environment.presentationCovered, !paused,
            let presentation = environment.presentation
        else {
            trace("request \(frame.number): nobody can act, answered unavailable")
            answer(number: frame.number, .unavailable)
            if continuing { environment.requestEnded() }
            return
        }
        nextShown += 1
        request = Request(
            number: frame.number, kind: frame.kind, subject: subject, arrived: runNow, phase: .shown,
            shown: nextShown, presentation: presentation)
        if quiet {
            request?.phase = .held
            actedWhileHeld = false
            trace("request \(frame.number): a scan is kept, one was just closed")
            return
        }
        guard holds else {
            request?.phase = .waiting
            trace("request \(frame.number): the next try waits; \(environment.placeInWords)")
            return
        }
        trace("request \(frame.number): \(frame.kind == .enrol ? "setup" : "scan") shown")
        environment.requestShown(kind: frame.kind, continuing: continuing, shown: nextShown)
    }

    private func cancelled(_ number: UInt64) {
        guard number <= lastNumber else { return protocolError() }
        // The sensor withdrew the request: an answer already sent for it crossed this frame.
        guard let current = request, current.number == number else { return }
        trace("request \(number): withdrawn by the sensor")
        // Android gave up a kept scan itself: what it asks next is a new occasion.
        if case .held = current.phase { quietUntil = nil }
        withdraw(answer: nil, why: "withdrawn by the sensor")
    }

    // MARK: The person's check

    /// The person acted on the control showing `shown`: the first step of asking iOS. The act names what was on
    /// screen when it was made; an act for anything else (a request that ended, an earlier boot or try) begins
    /// nothing and touches the request that is there.
    public func beginCheck(shown: Int) -> BiometricCheckStart {
        guard let current = request, current.shown == shown, case .shown = current.phase, linkState == .ready else {
            if let current = request, current.shown != shown { trace("an act for an earlier showing: ignored") }
            return .refused(.withdrawn)
        }
        guard !isExpired(current) else {
            withdraw(answer: .timeout, why: "the minute is over")
            return .refused(.withdrawn)
        }
        guard holds(current) else {
            withdraw(answer: .cancel, why: "nobody can act")
            return .refused(.withdrawn)
        }
        guard case .hash(let domain) = environment.readDomain(), !domain.isEmpty else {
            return refuse(.notReady, why: "no faces or fingers to read")
        }
        switch pairing(of: current, domain: domain) {
        case .ready: break
        case .refused(.retry):
            // Nothing the person did is wrong and nothing is answered: the request stays for the next try.
            trace("request \(current.number): the pairing cannot be read now, a retry is offered")
            return .refused(.retry)
        case .refused(let end): return refuse(end, why: "the pairing does not hold")
        }
        nextSerial += 1
        request?.phase = .checking(Check(serial: nextSerial, domain: domain))
        trace("request \(current.number): the person acted, iOS is asked")
        return .proceed(serial: nextSerial)
    }

    /// The minute of the request is over, on the machine's own clock read now.
    private func isExpired(_ current: Request) -> Bool {
        runNow >= current.arrived + Self.requestMilliseconds
    }

    /// A person can see and act on the request where it was shown: the application is in front and active, and
    /// the window, the scene and the guest's view are the same.
    private func holds(_ current: Request) -> Bool {
        environment.presentationHolds && !paused && environment.presentation === current.presentation
    }

    /// What iOS answered for the check `serial`. The environment hears the end of the check, now or
    /// when the application is in front again.
    public func finishCheck(serial: Int, result: BiometricDeviceResult) {
        guard let current = request, case .checking(let check) = current.phase, check.serial == serial else {
            return
        }
        if isExpired(current) {
            withdraw(answer: .timeout, why: "the minute is over")
            return
        }
        trace("request \(current.number): iOS answered \(result); \(environment.placeInWords)")
        switch result {
        case .matched:
            var yes = check
            yes.yesAt = runNow
            request?.phase = .checking(yes)
            deliverMatch(current, check: yes)
        case .notRecognized:
            if current.kind == .auth {
                // The sensor counts the miss and asks again.
                answer(number: current.number, .miss)
                request?.phase = .afterMiss(until: runNow + Self.missMilliseconds)
            } else {
                // A setup that misses fails (unavailable, once) and its control goes: only a scan gets a new number.
                answer(number: current.number, .unavailable)
                request = nil
                environment.checkResolved(serial: serial, .cancelled)
                return
            }
            environment.checkResolved(serial: serial, .notRecognized)
        case .cancelled:
            answer(number: current.number, .cancel)
            keepTheNextScan(after: current)
            request = nil
            environment.checkResolved(serial: serial, .cancelled)
        case .lockedOut, .denied, .notReady:
            answer(number: current.number, .unavailable)
            request = nil
            environment.checkResolved(
                serial: serial, result == .lockedOut ? .lockedOut : result == .denied ? .denied : .notReady)
        }
    }

    private func deliverMatch(_ current: Request, check: Check) {
        // The same faces or fingers as when the check began, read on another context.
        guard case .hash(let after) = environment.readDomain(), after == check.domain else {
            _ = refuse(.facesChanged, why: "the faces changed during the check")
            return
        }
        // The sensor's tag must stand for the state now too, and a setup's tag is made from it: a setup is never
        // answered a match without the whole tag.
        var tag: [UInt8]?
        switch pairing(of: current, domain: after) {
        case .refused(.retry):
            offerRetry(current, check: check)
            return
        case .refused(let end):
            _ = refuse(end, why: "the pairing no longer holds")
            return
        case .ready:
            if current.kind == .enrol {
                switch makeTag(current, domain: after) {
                case .made(let made): tag = made
                case .unreadable:
                    offerRetry(current, check: check)
                    return
                case .missing:
                    _ = refuse(.notReady, why: "no tag can be made for the setup")
                    return
                }
            }
        }
        // Where the person acted, and where they still are: the same window, scene and view.
        guard environment.presentation === current.presentation else {
            withdraw(answer: .cancel, why: "the presentation changed")
            return
        }
        // The minute is met here, on a clock read now: the reads above can be slow, and a timer that has not run
        // says nothing of whether it is over.
        if isExpired(current) {
            withdraw(answer: .timeout, why: "the minute is over")
            return
        }
        guard !environment.presentationCovered, !paused else {
            withdraw(answer: .cancel, why: "Android's picture is covered")
            return
        }
        // Nothing but iOS keeps the person from acting here, as its sheet does until it has gone: the yes waits.
        guard environment.presentationHolds else { return }
        answer(number: current.number, .match, tag: tag)
        request = nil
        trace("request \(current.number): matched, \(runNow - (check.yesAt ?? runNow)) ms after iOS's yes")
        environment.checkResolved(serial: check.serial, .matched)
    }

    /// What waits for iOS's sheet to go (a yes, or the next try of a scan that missed) goes on where a person can act
    /// once more, and ends where its place has gone.
    private func lookAtThePlace() {
        guard let current = request,
            holds(current) || environment.presentationCovered || environment.presentation !== current.presentation
        else { return }
        switch current.phase {
        case .checking(let check) where check.yesAt != nil:
            deliverMatch(current, check: check)
        case .waiting:
            guard holds(current) else { return withdraw(answer: .cancel, why: "nobody can act any more") }
            request?.phase = .shown
            trace("request \(current.number): scan shown")
            environment.requestShown(kind: current.kind, continuing: true, shown: current.shown)
        default: break
        }
    }

    /// iOS said yes and the pairing could not be read to answer it: nothing is answered, and the request waits for
    /// the person's next try.
    private func offerRetry(_ current: Request, check: Check) {
        trace("request \(current.number): the pairing cannot be read now, a retry is offered")
        request?.phase = .shown
        environment.checkResolved(serial: check.serial, .retry)
    }

    private func refuse(_ end: BiometricCheckEnd, why: String) -> BiometricCheckStart {
        trace("refused: \(why)")
        if let current = request {
            answer(number: current.number, .unavailable)
            let serial: Int? = if case .checking(let check) = current.phase { check.serial } else { nil }
            request = nil
            if let serial { environment.checkResolved(serial: serial, end) }
        }
        return .refused(end)
    }

    private enum PairingJudgement {
        case ready
        case refused(BiometricCheckEnd)
    }

    /// Whether the request can be answered under the app's own secret and this machine's generation: a setup makes
    /// both where there are none, a scan must reproduce the tag it carries. A secret or a generation that is
    /// missing, or a tag that differs, is a pairing that is not this device's; one that cannot be read now is a
    /// retry, never a change of faces.
    private func pairing(of request: Request, domain: [UInt8]) -> PairingJudgement {
        if request.kind == .enrol {
            guard generations.ensure(machine) != nil else { return .refused(.retry) }
            switch secrets.createIfAbsent() {
            case .present: return .ready
            case .unreadable: return .refused(.retry)
            case .absent: return .refused(.notReady)
            }
        }
        switch makeTag(request, domain: domain) {
        case .unreadable: return .refused(.retry)
        case .missing: return .refused(.facesChanged)
        case .made(let expected):
            guard let carried = request.subject.tag, PairingTag.equal(expected, carried) else {
                return .refused(.facesChanged)
            }
            return .ready
        }
    }

    private enum TagMaking {
        case made([UInt8])
        /// The generation or the secret is not there.
        case missing
        /// One of them is there and cannot be read now.
        case unreadable
    }

    private func makeTag(_ request: Request, domain: [UInt8]) -> TagMaking {
        let generation: [UInt8]
        switch generations.read(machine) {
        case .present(let found): generation = found
        case .absent: return .missing
        case .unreadable: return .unreadable
        }
        let secret: [UInt8]
        switch secrets.read() {
        case .present(let found): secret = found
        case .absent: return .missing
        case .unreadable: return .unreadable
        }
        let binding = PairingBinding(
            machine: machine, generation: generation, user: request.subject.user,
            template: request.subject.template, enrolmentNonce: request.subject.enrolmentNonce)
        return .made(PairingTag.make(secret: secret, binding: binding, domain: domain))
    }

    /// The control's × (or iOS's own cancel): Android is told the scan was cancelled. `shown` is the showing of
    /// the control the person pressed; a close of one that has gone (Android withdrew its request and asked
    /// another meanwhile) is nobody's.
    public func personCancelled(shown: Int) {
        guard let current = request, current.shown == shown else { return }
        if case .afterMiss = current.phase {} else { keepTheNextScan(after: current) }
        withdraw(answer: .cancel, why: "the person closed it")
    }

    /// The person did something in Android: what it asks from here on is shown.
    public func personActed() {
        quietUntil = nil
        actedWhileHeld = true
    }

    /// The person asked Android again on purpose (the Power key): a kept scan is shown now.
    public func personAsksAgain() {
        quietUntil = nil
        guard let current = request, case .held = current.phase else { return }
        guard holds(current) else { return withdraw(answer: .cancel, why: "nobody can act") }
        nextShown += 1
        request?.shown = nextShown
        request?.phase = .shown
        trace("request \(current.number): shown, the person asked again")
        environment.requestShown(kind: current.kind, continuing: false, shown: nextShown)
    }

    /// The person closed a scan: Android may ask again by itself at once.
    private func keepTheNextScan(after closed: Request) {
        if closed.kind == .auth { quietUntil = runNow + Self.quietMilliseconds }
    }

    // MARK: The application's edges

    /// The application will stop being active. iOS's own sheet does that too, so while a check runs, or the next try
    /// waits for the sheet to go, it is only provisional; anything else a person had before them is cancelled.
    public func applicationWillResignActive() {
        guard let current = request else { return }
        switch current.phase {
        case .checking, .waiting:
            trace("request \(current.number): iOS takes the front; \(environment.placeInWords)")
        case .shown, .held, .afterMiss: withdraw(answer: .cancel, why: "the application resigned")
        }
    }

    /// The application or its scene is active again: what waited for it goes on.
    public func applicationDidBecomeActive() {
        guard let current = request else { return }
        trace("request \(current.number): iOS gives the front back; \(environment.placeInWords)")
        lookAtThePlace()
    }

    /// The application, its scene or the guest's view left the front for good: the request is over.
    public func presentationLost() {
        guard request != nil else { return }
        withdraw(answer: .cancel, why: "the view was lost")
    }

    /// Where a person sees Android's screen may have changed (a layout, a scene or window event): the request ends
    /// where it is no longer the one it was shown in, or no longer one a person can act on (the predicate that
    /// refuses an act and a delivery). A check that is under way is left to its answer, which judges it:
    /// iOS's own sheet makes the application and its scene inactive meanwhile, and may still be leaving after a miss or
    /// a close. What waits goes on where the person can act again, as the window may be the key one only after both are
    /// active.
    public func presentationMayHaveChanged() {
        guard let current = request else { return }
        if environment.presentation !== current.presentation {
            withdraw(answer: .cancel, why: "the presentation changed")
            return
        }
        switch current.phase {
        case .checking, .waiting:
            trace("request \(current.number): the window or the layout; \(environment.placeInWords)")
            lookAtThePlace()
        case .shown:
            if !holds(current) { withdraw(answer: .cancel, why: "nobody can act any more") }
        case .held, .afterMiss:
            if environment.presentationCovered { withdraw(answer: .cancel, why: "nobody can act any more") }
        }
    }

    // MARK: Ending

    private func answer(number: UInt64, _ outcome: BiometricFrame.Outcome, tag: [UInt8]? = nil) {
        guard linkState == .ready else { return }
        environment.send(.result(nonce: bootNonce, number: number, outcome: outcome, tag: tag))
    }

    /// Ends the request and tells the sensor `answer` (nothing where the sensor ended it, and
    /// nothing for a scan that was answered with its miss: the sensor's next request is another).
    private func withdraw(answer outcome: BiometricFrame.Outcome?, why: String) {
        guard let current = request else { return }
        trace("request \(current.number): ended, \(why)")
        if case .afterMiss = current.phase {} else if let outcome { answer(number: current.number, outcome) }
        end(notify: true)
    }

    private func end(notify: Bool) {
        guard let current = request else { return }
        request = nil
        if case .checking(let check) = current.phase {
            environment.abandonCheck()
            environment.checkResolved(serial: check.serial, .withdrawn)
        }
        // A kept scan has no control to take down.
        if case .held = current.phase { return }
        if notify { environment.requestEnded() }
    }

    /// The link ended, or never came, in a boot: it stays over until the next one, and the person is told.
    private func lose() {
        guard linkState == .connecting || linkState == .awaitingHello || linkState == .ready else { return }
        trace(goingDown ? "the link ended with Android" : "the link ended")
        end(notify: true)
        closeLink()
        quietUntil = nil
        linkState = .over
        tellLoss()
    }

    /// The person is told once for a boot that the sensor cannot be used in it, however it came about: a sensor
    /// that never answered, that sent no HELLO, that broke the wire or that went away. A sensor that goes with an
    /// Android that is going down is no loss.
    private func tellLoss() {
        guard !lossTold, !goingDown else { return }
        lossTold = true
        environment.linkLost()
    }

    private func closeLink() {
        retryAt = nil
        helloBy = nil
        environment.closeLink()
    }

    private func trace(_ line: String) { environment.trace(line) }
}

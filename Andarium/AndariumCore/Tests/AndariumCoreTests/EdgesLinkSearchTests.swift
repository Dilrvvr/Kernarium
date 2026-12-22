// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import os
import Testing
@testable import AndariumCore

// The exhaustive search of the rules of "Screen area": the real `EdgesLink` and `EdgesAreaRule`, driven through every
// order of the events that matter (a start, Android being up, a fold, a window, the readings settling, a return, an
// answer of the helper, its delivery late, twice or for another request, an outside loss of what Android holds, Android
// beginning to power off or restart) over abstract shapes, scenes and options, and checked against the invariants (I1
// to I12 of the design, and I16 of Android going down) in every state reached. The world keeps what the helper may
// actually hold apart from the replies: an answer is made, and can stay in transit while events happen. It keeps its
// own record of triggers, of the quarantine, of stale or wrong replies and of Android going down, so that what it
// checks is not read from the link.
//
// A change of the scene is live at once, and the trigger that states it is the settle's, a moment later
// (`EdgesRuntime`): an answer can arrive in between. The runtime looks at an exchange in flight when the scene
// changes, and overtakes it when it states another shape than the scene needs (`Overtake`): at the change, where the
// model has not the change yet, in the next main-actor turn, which an answer can come before, and just before an
// answer is judged. It passes no need to an answer that arrives while the scene settles. The deferred look is a step
// of its own (`.overtake`), and a change can be undone before it; the search checks that no answer after a change
// counts as current (I13), and that each of the three looks is needed.
//
// A start can tell Android the shape at its boot (`EdgesLink.startTold`): the guest then has the option's area from its
// first frame, and Android holds the shape until its first exchange ends, or has not applied it (a value the framework
// refused, a boot loop it guarded against): the area stands until the first exchange of the boot is answered, the one
// exchange of exposure that an outside loss has too. The ordinary search starts the run's first boot told and applied;
// the full search also has it not applied, and restarts into a boot of each kind from any state.
//
// The ordinary suite runs a reduced search (no outside loss, one quarantine variant, and every order of the first events
// after one state of an outside loss); the two paths to a shape that the host holds and Android has lost, with nothing in
// flight (an overtaken answer after the loss, and a fold that is undone while the readings disagree), are rows of their
// own, which a runtime that looks only at an exchange in flight fails. The full size takes minutes, and is opt-in:
// `ANDARIUM_EDGES_SEARCH=full swift test -c release -Xswiftc -enable-testing --filter EdgesLinkSearch`.

/// The needs, as shapes that cover only themselves, but for `Cs`, which `C` covers. `O` is nothing told, and needed of
/// nothing.
private enum NeedShape: Int, CaseIterable {
    /// A housing display's whole screen, its bottom extension, a housing-less display's area, a window's corners, and
    /// a housing display's whole screen with a smaller top piece (the strip of the scene getting shorter).
    case C, Cb, I, W, O, Cs

    var payload: EdgesPayload { Self.payloads[rawValue] }

    private static let payloads = allCases.map(\.stated)

    private var stated: EdgesPayload {
        func body(top: EdgesBody.Top? = nil, band: EdgesBody.Band? = nil, rt: Int, rb: Int) -> EdgesPayload {
            .shape(EdgesBody(top: top, band: band, topRadius: rt, bottomRadius: rb, padding: 1))
        }
        switch self {
        case .C: return body(top: .init(x: 0, y: 28, width: 189, height: 73), rt: 1, rb: 0)
        case .Cs: return body(top: .init(x: 10, y: 30, width: 100, height: 40), rt: 1, rb: 0)
        case .Cb: return body(band: .init(width: 322, height: 68), rt: 0, rb: 1)
        case .I: return body(rt: 2, rb: 0)
        case .W: return body(rt: 0, rb: 3)
        case .O: return .off
        }
    }

    static func of(_ payload: EdgesPayload?) -> NeedShape? {
        payload.flatMap { payload in allCases.first { $0.payload == payload } }
    }

    /// Whether what a helper holds covers `need`: the production rule, over the abstract shapes.
    static func covers(_ have: NeedShape?, _ need: NeedShape) -> Bool {
        EdgesLink.covers(have?.payload, need.payload)
    }
}

private enum HelperAnswer: CaseIterable {
    case success, range, rangeNoDigest, busy, fail, verifyFailed, quarantined

    /// What the helper's answer property and the shell make of it.
    func reply(to ticket: EdgesLink.Ticket) -> EdgesLink.Reply {
        switch self {
        case .success: LinkRig.answer(ticket)
        case .range: LinkRig.answer(ticket, .refused(.range))
        case .rangeNoDigest:
            .shell(status: 0, stdout: Data((LinkRig.line(ticket, .refused(.range), digest: EdgesAnswer.Digest.none) + "\n").utf8))
        case .busy: LinkRig.answer(ticket, .refused(.busy))
        case .fail: LinkRig.timeout(ticket, pending: true)
        case .verifyFailed: LinkRig.answer(ticket, .error(.verify))
        case .quarantined: LinkRig.answer(ticket, .refused(.quarantined))
        }
    }

    /// The failure the link classifies it as (nil for a success).
    var failure: EdgesLink.Failure? {
        switch self {
        case .success: nil
        case .range: .refused(.range)
        case .rangeNoDigest: .mismatch
        case .busy: .refused(.busy)
        case .fail: .timedOut(pendingSeen: true)
        case .verifyFailed: .error(.verify)
        case .quarantined: .refused(.quarantined)
        }
    }
}

private enum LinkEvent: Hashable {
    case restart(keepQuarantine: Bool), restartTold(applied: Bool), up, fold, window, unsettle, settle, elapse, foreground
    case resize, overtake, goingDown
    case answer(Int), deliver, redeliver, wrongId, staleDeliver, lose, dismiss
}

/// What the runtime does about an exchange in flight when the scene changes (`EdgesRuntime.sceneChanged`,
/// `overtakeExchange`, `run`): nothing, as it did before; the look in the next turn alone; with it the look just
/// before an answer is judged; and with both the look at the change itself, which sees the scene as it was before it.
private enum Overtake: CaseIterable {
    case never, nextTurn, nextTurnAndBeforeTheAnswer, all

    var nextTurn: Bool { self != .never }
    var beforeTheAnswer: Bool { self == .nextTurnAndBeforeTheAnswer || self == .all }
    var atTheChange: Bool { self == .all }
    /// An answer that arrives while the scene settles is passed no need: the settle states the shape.
    var passesNoNeedWhileSettling: Bool { self != .never }
}

private struct LinkWorld {
    var link = EdgesLink()
    var helperPresent = true
    /// The runtime looks at a shape held, and not only at an exchange in flight (`EdgesLink.sceneNeeds`). Constant for a
    /// search, and no part of a state.
    var forgetsHeld = true
    var stored = ScreenArea.bottom
    var housing = true, windowed = false, settled = true
    /// The scene changed with the readings agreeing, and the settle that states its shape has not ended.
    var pending = false
    /// The scene needed another shape than the exchange in flight states at some moment after it was sent.
    var changedInFlight = false
    /// The look in the next turn has been queued and has not run.
    var overtakePending = false
    /// The scene needs the smaller whole-screen shape (`Cs`) where it needs the whole-screen one.
    var smaller = false
    var dismissed = false
    /// What the helper may actually hold.
    var helper = Set(NeedShape.allCases)
    /// At most one refused body, enough to exercise the rule.
    var quarantined: NeedShape?
    /// The helper's answer to the request in flight, in transit.
    var answer: HelperAnswer?
    /// A request of an earlier boot whose reply may still come.
    var stale: EdgesLink.Ticket?
    /// Whether the last id used was the first of the two (`ids`): the next request takes the other.
    var lastID = 1
    // What the search counts apart from the link: a trigger that no exchange sent after it has served, and a
    // trigger during the exchange.
    var owed = false
    var triggeredInFlight = false
    // An outside loss: whether a trigger followed it, whether Whole screen stood then, whether an exchange sent
    // after that trigger has been answered, and whether the exchange in flight was sent after it.
    var lossActive = false, triggerSinceLoss = false, standingAtTrigger = false, freshDelivered = false
    var inflightFresh = false
    /// An exchange of this boot has been judged while the boot's outcome is still the one it started with (a boot
    /// that was told, whose first exchange an overtaking trigger kept from ending it): the one exposure that the boot's
    /// first exchange ends is over, whether or not that exchange was sent after the latest loss. Only kept while the
    /// outcome is `.boot`.
    var bootDelivered = false
    /// While the readings disagree the area uses the last settled need, if it was for the same display.
    var lastNeed: NeedShape?, lastHousing = true, lastWindowed = false
    /// Android has begun to power off or restart, as the search records it apart from the link: nothing may be sent
    /// for the rest of the boot, and no reply changes what stands.
    var wentDown = false
    /// The requests sent by the step being checked; not state.
    var sends: [EdgesLink.Ticket] = []

    static let ids = ["0000000a", "0000000b"]

    var option: ScreenArea { stored.inForce(on: housing ? .withHousing : .withoutHousing, releaseHasHelper: helperPresent) }
    /// The need the scene has now.
    var settledNeed: NeedShape {
        switch option {
        case .safeArea: .O
        case .bottom: housing ? .Cb : (windowed ? .W : .I)
        case .whole: smaller ? .Cs : .C
        }
    }
    var need: NeedShape? { settled ? settledNeed : nil }
    var areaNeed: NeedShape? { settled ? need : (lastHousing == housing && lastWindowed == windowed ? lastNeed : nil) }

    var outcome: EdgesLink.Outcome { link.outcome }
    var area: EdgesAreaRule.Area {
        EdgesAreaRule.area(
            option: option, helper: helperPresent, bottomIsSafe: windowed, outcome: outcome,
            covered: link.covered(areaNeed?.payload))
    }
    var notice: EdgesNotice.Kind? {
        EdgesAreaRule.notice(option: option, helper: helperPresent, outcome: outcome, area: area, dismissed: dismissed)
    }

    /// The link's own state, projected to what its future depends on in this search: a boot or a request count
    /// would make the state space endless, and neither is read but through the ticket comparison, which the events
    /// make relative to the exchange in flight.
    var key: UInt64 {
        var bits: UInt64 = 0
        func put(_ value: Int, _ width: Int) { bits = bits << UInt64(width) | UInt64(value) }
        put(link.up ? 1 : 0, 1)
        // Every outcome has its own value: `.boot` must not alias `.failed`.
        switch link.outcome {
        case .none: put(0, 3)
        case .told: put(1, 3)
        case .failed: put(2, 3)
        case .boot: put(3, 3)
        }
        put(NeedShape.of(link.held).map { $0.rawValue + 1 } ?? 0, 3)
        put(NeedShape.of(link.sending?.request.payload).map { $0.rawValue + 1 } ?? 0, 3)
        put(link.again ? 1 : 0, 1)
        put(helperPresent ? 1 : 0, 1)
        put(stored == .safeArea ? 0 : (stored == .bottom ? 1 : 2), 2)
        put((housing ? 1 : 0) | (windowed ? 2 : 0) | (settled ? 4 : 0) | (dismissed ? 8 : 0) | (smaller ? 16 : 0), 5)
        put(helper.reduce(0) { $0 | 1 << $1.rawValue }, 6)
        put(quarantined.map { $0.rawValue + 1 } ?? 0, 3)
        put(answer.map { HelperAnswer.allCases.firstIndex(of: $0)! + 1 } ?? 0, 3)
        put(stale == nil ? 0 : 1, 1)
        put(lastID, 1)
        put(
            (owed ? 1 : 0) | (triggeredInFlight ? 2 : 0) | (lossActive ? 4 : 0) | (triggerSinceLoss ? 8 : 0)
                | (standingAtTrigger ? 16 : 0) | (freshDelivered ? 32 : 0) | (inflightFresh ? 64 : 0), 7)
        put(lastNeed.map { $0.rawValue + 1 } ?? 0, 3)
        put((pending ? 1 : 0) | (changedInFlight ? 2 : 0) | (overtakePending ? 4 : 0) | (bootDelivered ? 8 : 0), 4)
        put((lastHousing ? 1 : 0) | (lastWindowed ? 2 : 0), 2)
        put((wentDown ? 1 : 0) | (link.goingDown ? 2 : 0), 2)
        put(NeedShape.of(link.letGo).map { $0.rawValue + 1 } ?? 0, 3)
        return bits
    }

    mutating func sent(_ ticket: EdgesLink.Ticket?) {
        guard let ticket else { return }
        helper.insert(NeedShape.of(ticket.request.payload)!)
        owed = false
        triggeredInFlight = false
        changedInFlight = false
        inflightFresh = triggerSinceLoss
        sends.append(ticket)
    }

    /// The look at the scene (`EdgesRuntime.overtakeExchange`): a shape held that the scene no longer needs, where it
    /// is another display's or the area's need is not covered by it, is forgotten (`EdgesLink.sceneNeeds`); and an
    /// exchange in flight that states another shape than the scene needs now (none at all, while the readings
    /// disagree) is overtaken by a trigger.
    mutating func overtakeExchange() {
        guard helperPresent else { return }
        if forgetsHeld { link.sceneNeeds(areaNeed?.payload) }
        guard let flight = link.sending, NeedShape.of(flight.request.payload) != need else { return }
        trigger()
    }

    /// The scene changes (`EdgesRuntime.sceneChanged`). The observation reports it before the model has it, so a look
    /// at the change itself sees the scene as it was before; the look queued for the next turn sees the change.
    mutating func sceneChanges(_ rules: Overtake, _ change: (inout LinkWorld) -> Void) {
        if rules.atTheChange { overtakeExchange() }
        change(&self)
        guard helperPresent, link.sending != nil || (forgetsHeld && link.held != nil) else { return }
        if let flight = link.sending, NeedShape.of(flight.request.payload) != need { changedInFlight = true }
        if rules.nextTurn { overtakePending = true }
    }

    mutating func up() {
        var last = lastID
        let ticket = link.androidIsUp(need?.payload, makeID: { last = 1 - last; return Self.ids[last] })
        lastID = last
        if need != nil { owed = true }
        sent(ticket)
    }

    mutating func trigger() {
        let first = lossActive && !triggerSinceLoss
        if first { triggerSinceLoss = true; freshDelivered = false }
        if link.sending != nil && link.up && helperPresent { triggeredInFlight = true }
        if helperPresent {
            var last = lastID
            let ticket = link.trigger(need?.payload, makeID: { last = 1 - last; return Self.ids[last] })
            lastID = last
            if link.up && need != nil && !wentDown { owed = true }
            sent(ticket)
        }
        if first { standingAtTrigger = area == .whole }
    }

    mutating func restartBoot(keepQuarantine: Bool, told: NeedShape? = nil) {
        if let sending = link.sending { stale = sending }
        if let told { link.startTold(told.payload) } else { link.guestStarted() }
        answer = nil; owed = false; triggeredInFlight = false; changedInFlight = false; pending = false
        bootDelivered = false
        wentDown = false
        dismissed = false
        if !keepQuarantine { quarantined = nil }
        if lossActive { triggerSinceLoss = true; freshDelivered = false; standingAtTrigger = false }
    }
}

/// The states a search has seen, in parts that several threads fill at once.
private final class SeenStates: Sendable {
    private let parts: [OSAllocatedUnfairLock<Set<UInt64>>]

    init(_ seen: Set<UInt64>) {
        parts = (0..<256).map { _ in OSAllocatedUnfairLock(initialState: []) }
        for key in seen { _ = insert(key) }
    }

    /// Whether the state was not seen before.
    func insert(_ key: UInt64) -> Bool {
        parts[Int(truncatingIfNeeded: (key &* 0x9e37_79b9_7f4a_7c15) >> 56)].withLock { $0.insert(key).inserted }
    }

    var count: Int { parts.reduce(0) { $0 + $1.withLock(\.count) } }
}

private struct LinkSearch {
    /// How many states are followed at once. More threads end the search sooner, but the search on every core took 2.6 times the
    /// processor time of four threads, which the other tests then lack.
    static let threads = 4
    /// How many of the states still to follow the threads are given at a time, the newest first: what waits then stays
    /// near what one thread's search holds. A search level by level holds several times as much.
    static let batch = 4096
    var failures: [String: Int] = [:]
    var examples: [String: String] = [:]
    var only: String?
    var transitions = 0
    /// The size: outside loss and the second quarantine variant.
    let full: Bool
    /// What the runtime does about an exchange in flight when the scene changes; a search with less than all of it is
    /// a runtime that lacks a look, which the check I13 must find.
    let overtake: Overtake
    /// The search ends once this many failures are recorded.
    var stopAfter: Int?
    /// The runtime forgets a shape held that the scene no longer needs, at the change; a search without it is the
    /// runtime before that look, which the traces after a loss and the full search must find.
    let forgetsHeld: Bool
    /// The link hears that Android is going down (`EdgesRuntime.androidGoingDown`); a search without it is the
    /// application before that rule, which the invariants of Android going down must find.
    let hearsGoingDown: Bool

    init(full: Bool, overtake: Overtake = .all, forgetsHeld: Bool = true, hearsGoingDown: Bool = true) {
        self.full = full
        self.overtake = overtake
        self.forgetsHeld = forgetsHeld
        self.hearsGoingDown = hearsGoingDown
    }

    var events: [LinkEvent] {
        var events: [LinkEvent] = [.restart(keepQuarantine: false)]
        if full { events += [.restart(keepQuarantine: true), .restartTold(applied: true), .restartTold(applied: false)] }
        events += [.up, .fold, .window, .unsettle, .settle, .elapse, .foreground, .resize, .overtake, .goingDown]
        events += (0..<HelperAnswer.allCases.count).map { .answer($0) }
        events += [.deliver, .redeliver, .wrongId, .staleDeliver, .dismiss]
        if full { events.append(.lose) }
        return events
    }

    mutating func check(_ ok: Bool, _ name: String, _ detail: @autoclosure () -> String) {
        guard !ok else { return }
        if let only, !name.hasPrefix(only) { return }
        failures[name, default: 0] += 1
        if examples[name] == nil { examples[name] = detail() }
    }

    func make(_ ticket: EdgesLink.Ticket, id: String? = nil, boot: Int? = nil, payload: NeedShape? = nil)
        -> EdgesLink.Ticket
    {
        let request = ticket.request
        let other = EdgesRequest(
            id: id ?? request.id, generation: request.generation, mode: .apply, payload: (payload.map { $0.payload }) ?? request.payload)!
        return EdgesLink.Ticket(boot: boot ?? ticket.boot, request: other)
    }

    mutating func step(_ w0: LinkWorld, _ e: LinkEvent) -> LinkWorld? {
        var w = w0
        w.sends = []
        switch e {
        case .restart(let keep):
            // A launch, a restart in the process, the end of a run: the person's dismissal was for the boot before.
            w.restartBoot(keepQuarantine: keep)
        case .restartTold(let applied):
            // A start that tells Android the shape at its boot: the helper's release takes the boot option, the scene
            // needs a shape and says so before the guest's first frame. Android has applied it, or has not (the
            // framework's own check refused it): then nothing covers it, which is an outside loss that ends with the
            // answer to the first exchange.
            guard w.helperPresent, w.option != .safeArea, let need = w.need, need != .O else { return nil }
            w.restartBoot(keepQuarantine: false, told: need)
            w.lossActive = false; w.triggerSinceLoss = false; w.standingAtTrigger = false; w.freshDelivered = false
            w.inflightFresh = false
            if applied {
                w.helper = [need]
            } else {
                w.helper = [.O]
                w.lossActive = true
            }
        case .up:
            // Without the helper the runtime never asks the link.
            guard !w.link.up, w.helperPresent else { return nil }
            let first = w.lossActive && !w.triggerSinceLoss
            if first { w.triggerSinceLoss = true; w.freshDelivered = false }
            w.up()
            if first { w.standingAtTrigger = w.area == .whole }
        case .fold, .window, .unsettle:
            // A fold or a window change makes the readings disagree until they settle on the new display; the settle
            // that follows is the trigger that owes the exchange. The full search also folds while the readings
            // disagree (a phone that opens and closes inside the settle): the last settled need then stays what it was.
            guard w.settled || (e == .fold && full) else { return nil }
            if e == .fold { guard !w.windowed else { return nil } }
            if e == .window { guard !w.housing else { return nil } }
            if w.settled { w.lastNeed = w.need; w.lastHousing = w.housing; w.lastWindowed = w.windowed }
            w.sceneChanges(overtake) {
                if e == .fold { $0.housing.toggle() }
                if e == .window { $0.windowed.toggle() }
                $0.settled = false
                $0.owed = false
            }
        case .settle:
            guard !w.settled else { return nil }
            w.settled = true
            w.pending = false
            w.trigger()
        case .elapse:
            // The settle after a change with the readings agreeing ends: the trigger that states the new shape.
            guard w.pending, w.settled else { return nil }
            w.pending = false
            w.trigger()
        case .foreground:
            w.trigger()
        case .resize:
            // The scene's need changes between two shapes one of which covers the other, with the readings agreeing:
            // live at once, stated by the settle that follows.
            guard w.settled, w.option == .whole else { return nil }
            w.sceneChanges(overtake) {
                $0.smaller.toggle()
                $0.pending = true
            }
        case .overtake:
            // The look queued by a change runs, in a turn of its own.
            guard w.overtakePending else { return nil }
            w.overtakePending = false
            w.overtakeExchange()
        case .goingDown:
            // Android's init received a power-off or restart: its adb goes next, and an exchange in flight runs into
            // it. The exchange is let go, so that a reply of it, which may still come, says nothing, and nothing is
            // sent for the rest of the boot. A boot that began to go down before it was up asks nothing anyway.
            guard w.helperPresent, w.link.up, !w.wentDown else { return nil }
            w.wentDown = true
            guard hearsGoingDown else { return w }
            if let sending = w.link.sending { w.stale = sending }
            w.link.androidGoingDown()
            w.answer = nil; w.owed = false; w.triggeredInFlight = false
            w.changedInFlight = false; w.inflightFresh = false
        case .answer(let index):
            let a = HelperAnswer.allCases[index]
            guard let sending = w.link.sending, w.answer == nil, let shape = NeedShape.of(sending.request.payload) else { return nil }
            if w.quarantined == shape {
                guard a == .quarantined || a == .fail else { return nil }
            } else {
                guard a != .quarantined else { return nil }
                if a == .verifyFailed { guard w.quarantined == nil else { return nil }; w.quarantined = shape }
            }
            if a == .success { w.helper = [shape]; w.lossActive = false; w.triggerSinceLoss = false; w.standingAtTrigger = false }
            w.answer = a
        case .deliver:
            guard let sending = w.link.sending, let a = w.answer else { return nil }
            // The look just before the answer is judged.
            if overtake.beforeTheAnswer { w.overtakeExchange() }
            let overtaken = w.triggeredInFlight
            let before = w.area, noticeBefore = w.notice, outcomeBefore = w.outcome
            if w.inflightFresh { w.freshDelivered = true }
            w.answer = nil
            w.triggeredInFlight = false
            // I13 an answer after a change of the scene that left the exchange stating another shape is overtaken:
            // it raises nothing and is no failure of the scene that replaced it.
            if w.changedInFlight { check(overtaken, "I13 answer after a scene change counted as current", "\(a)") }
            w.changedInFlight = false
            // While the scene settles nothing is needed yet: the settle states the shape.
            let needNow = w.pending && overtake.passesNoNeedWhileSettling ? nil : w.need?.payload
            var last = w.lastID
            let done = w.link.finished(
                sending, a.reply(to: sending), need: needNow, makeID: { last = 1 - last; return LinkWorld.ids[last] })
            w.lastID = last
            w.bootDelivered = w.outcome == .boot
            w.sent(done.next)
            // I16 an answer after Android began to go down changes nothing that stands.
            if w0.wentDown {
                check(
                    w.outcome == outcomeBefore && w.link.held == w0.link.held && w.area == before && w.notice == noticeBefore,
                    "I16 an answer after Android began to go down changed what stands", "\(a)")
            }
            // The link classified the reply as the answer was.
            check(done.failure == a.failure, "I0 reply classified", "\(a): \(String(describing: done.failure))")
            // I6: no exchange from a result alone.
            if !overtaken { check(w.link.sending == nil, "I6 result started an exchange", "\(a)") }
            // I8b: a completed failure is announced unless it is an overtaken range refusal.
            if a != .success && !(overtaken && a == .range) {
                check(w.outcome == .failed, "I8b failure not announced", "\(a) overtaken \(overtaken)")
            }
            // I11: an overtaken result never raises; an overtaken range refusal changes no notice or outcome.
            if overtaken && a == .success {
                check(w.area <= before, "I11 overtaken success raised the area", "\(before)->\(w.area)")
            }
            if overtaken && w.area == .whole { check(before == .whole, "I11 overtaken result raised Whole screen", "\(a)") }
            // I9: an overtaken success does not drop a Whole screen that the shape it confirmed still covers.
            if overtaken && a == .success && before == .whole, let d = w.areaNeed, NeedShape.covers(NeedShape.of(sending.request.payload), d) {
                check(w.area == .whole, "I9 overtaken success dropped a covered Whole screen", "")
            }
            if overtaken && a == .range {
                check(w.notice == noticeBefore && w.outcome == outcomeBefore, "I11 overtaken range refusal changed the notice", "")
            }
        case .redeliver:
            // An earlier request of this boot (the one before the request in flight) answers again.
            guard let sending = w.link.sending else { return nil }
            let before = w.link
            let earlier = make(sending, id: LinkWorld.ids[1 - LinkWorld.ids.firstIndex(of: sending.request.id)!])
            w.link.finished(earlier, HelperAnswer.success.reply(to: earlier), need: w.need?.payload)
            check(w.link == before, "I7 earlier reply of this boot counted", "")
            w.link = before
        case .wrongId:
            guard let sending = w.link.sending else { return nil }
            let before = w.link
            // A reply with another id of this boot for another shape (a forged or misread line).
            let shape = NeedShape.of(sending.request.payload)!
            let other = make(
                sending, id: LinkWorld.ids[1 - LinkWorld.ids.firstIndex(of: sending.request.id)!], payload: shape == .C ? .Cb : .C)
            w.link.finished(other, HelperAnswer.success.reply(to: other), need: w.need?.payload)
            check(w.link == before, "I7 reply with another id counted", "")
            w.link = before
        case .staleDeliver:
            guard let stale = w.stale else { return nil }
            let before = w.link
            w.link.finished(stale, HelperAnswer.success.reply(to: stale), need: w.need?.payload)
            check(w.link == before, "I7 reply of another boot counted", "")
            w.link = before
            w.stale = nil
        case .lose:
            guard !w.lossActive else { return nil }
            w.helper = [.O]
            w.lossActive = true; w.triggerSinceLoss = false; w.standingAtTrigger = false; w.freshDelivered = false
            w.inflightFresh = false
        case .dismiss:
            guard w.notice != nil else { return nil }
            w.dismissed = true
        }
        if w.area != .whole { w.standingAtTrigger = false }
        return w
    }

    mutating func invariants(_ w0: LinkWorld, _ e: LinkEvent, _ w: LinkWorld) {
        let a = w.area, o = w.option
        // I1 housing, with the residual of an outside loss stated exactly: the Whole screen that stood at the first
        // trigger since the loss may stand until the exchange sent after it is answered (one exchange of exposure);
        // it is not raised again by coverage once dropped, nor by an answer older than that trigger.
        // A boot that was told the shape has its area from the first frame, and if Android did not apply the value (the
        // framework's own check can refuse it) the helper holds nothing until the boot's first exchange has delivered:
        // the one exposure of a told boot, which that exchange ends, and which I14 and I15 hold to the told shape. The
        // exposure is over at the first exchange of the boot that is judged, answered for the latest loss or not
        // (`bootDelivered`): a trigger that overtook it leaves the outcome as the boot began, and a raise after it is
        // none of the boot's.
        if a == .whole, !(w.outcome == .boot && w.lossActive && !w.bootDelivered), let d = w.areaNeed, !w.helper.allSatisfy({ NeedShape.covers($0, d) }) {
            let residual = w.lossActive && (!w.triggerSinceLoss || (w.standingAtTrigger && !w.freshDelivered))
            check(residual, "I1 whole over a helper that does not cover it", "after \(e) from \(w0) to \(w)")
            if w0.area != .whole { check(w.lossActive && !w.triggerSinceLoss, "I1 whole raised after a trigger that followed a loss", "after \(e)") }
        }
        if a == .whole { check(w.areaNeed != nil, "I1 whole with no settled need", "") }
        // I2 strict boot.
        if w.helperPresent && w.outcome == .none { check(a == .safe, "I2 extension before the first outcome", "after \(e)") }
        // I3 the area never exceeds the option.
        switch o {
        case .safeArea: check(a == .safe, "I3 safe area exceeded", "")
        case .bottom: check(a != .whole, "I3 bottom gave whole", "")
        case .whole: check(w.housing && w.helperPresent, "I3 whole in force without housing or helper", "")
        }
        // I4 stability under Extend to bottom: after the first outcome the area changes only with the scene or a start.
        if w0.option == .bottom, o == .bottom, w0.housing == w.housing, w0.windowed == w.windowed,
           w0.outcome != .none || !w.helperPresent, w.outcome != .none || !w.helperPresent
        {
            check(w0.area == a, "I4 bottom area changed", "by \(e)")
        }
        // I5 every trigger while up with a settled need is served by an exchange sent after it.
        if w.link.sending == nil && w.need != nil && w.link.up && w.helperPresent && !w.pending && !w.wentDown {
            check(!w.owed, "I5 trigger left unserved", "after \(e)")
        }
        // I7 nothing is sent before Android is up, without the helper, or for anything but the settled need.
        for ticket in w.sends {
            check(w.link.up, "I7 sent while not up", "")
            check(!w.wentDown, "I7 sent while Android is going down", "after \(e)")
            check(w.helperPresent, "I7 sent without the helper", "")
            check(w.need != nil && NeedShape.of(ticket.request.payload) == w.need, "I7 sent something other than the settled need", "")
        }
        // I8 the notice table.
        switch w.notice {
        case .keptToSafeArea?: check(o == .whole && a == .safe, "I8 kept notice over a larger area", "\(a)")
        case .partlyCovered?: check(o == .bottom && a == .bottom, "I8 partly-covered notice over the safe area", "\(a)")
        case nil: break
        }
        if w.helperPresent, w.outcome == .failed, o != .safeArea, !w.dismissed, o == .whole || a == .bottom {
            check(w.notice != nil, "I8 announced failure without notice", "")
        }
        if w.outcome == .told { check(w.notice == nil, "I8 notice after an answer", "") }
        if !w.helperPresent { check(w.notice == nil && w.link.sending == nil, "I8 notice or exchange without the helper", "") }
        // I9 a re-check never shrinks a standing Whole screen while it runs.
        if e == .foreground, w0.area == .whole { check(a == .whole, "I9 re-check shrank the whole screen", "") }
        // I14 a boot that was told holds the shape it was told only while the scene still needs no more: a need it does
        // not cover makes the link forget it before Android is up, once the settle has stated it.
        if w.outcome == .boot, !w.link.up, w.settled, !w.pending, let need = w.need, let held = w.link.held {
            check(NeedShape.covers(NeedShape.of(held), need), "I14 a told shape is held for a need it does not cover", "\(need)")
        }
        // I15 a boot that was told, with the helper, takes the option's area from its first frame, whatever Android does
        // with the value, until an exchange of the boot says otherwise.
        if e == .restartTold(applied: true) || e == .restartTold(applied: false) {
            check(a == (o == .whole ? .whole : (w.windowed ? .safe : .bottom)), "I15 a boot that was told lacks its area", "\(a) \(o)")
        }
        // I16 Android going down changes neither what the boot came to, nor what is held, the area (the exchange let go
        // still bounds what covers the need) or the notice, and nothing is in flight for the rest of the boot.
        if e == .goingDown {
            check(
                w.outcome == w0.outcome && w.link.held == w0.link.held && a == w0.area && w.notice == w0.notice,
                "I16 Android going down changed what stands", "\(w0.area)->\(a) \(w0.outcome)->\(w.outcome)")
        }
        if w.wentDown && hearsGoingDown {
            check(
                w.link.sending == nil && w.link.goingDown, "I16 an exchange in flight after Android began to go down",
                "after \(e)")
        }
        // I12 while an exchange is in flight the held shape is nil or covers the shape sent.
        if let sending = w.link.sending, let held = w.link.held {
            check(
                NeedShape.covers(NeedShape.of(held), NeedShape.of(sending.request.payload)!),
                "I12 held does not cover the shape in flight", "")
        }
    }

    /// From any state, a settle, a boot and one trigger with the helper's best answers reach one of two ends.
    mutating func converges(_ start: LinkWorld) -> String? {
        var w = start
        func run(_ search: inout LinkSearch, _ e: LinkEvent) { w = search.step(w, e)! }
        // The boot that goes down asks nothing more: the next one starts clean.
        if w.wentDown { run(&self, .restart(keepQuarantine: false)) }
        if !w.settled { run(&self, .settle) }
        if w.overtakePending { run(&self, .overtake) }
        if w.pending { run(&self, .elapse) }
        if !w.link.up && w.helperPresent { run(&self, .up) }
        if w.answer != nil { run(&self, .deliver) }
        run(&self, .foreground)
        for _ in 0..<4 {
            guard let sending = w.link.sending else { break }
            if w.answer == nil {
                let quarantined = w.quarantined == NeedShape.of(sending.request.payload)
                let index = HelperAnswer.allCases.firstIndex(of: quarantined ? .quarantined : .success)!
                run(&self, .answer(index))
            }
            run(&self, .deliver)
        }
        let full: EdgesAreaRule.Area = switch w.option {
        case .safeArea: .safe
        case .bottom: w.windowed ? .safe : .bottom
        case .whole: .whole
        }
        guard w.link.sending == nil else { return "still sending" }
        guard w.helperPresent else { return w.area == full && w.notice == nil ? nil : "no-helper area" }
        if let q = w.quarantined, q == w.need {
            // A refused body keeps the option's fallback and the notice until a restart clears it.
            let fallback: EdgesAreaRule.Area = w.option == .whole ? .safe : full
            let wantNotice: EdgesNotice.Kind? = w.dismissed ? nil : (w.option == .whole ? .keptToSafeArea : (full == .bottom ? .partlyCovered : nil))
            return w.outcome == .failed && w.area == fallback && w.notice == wantNotice ? nil : "quarantined: \(w.outcome) \(w.area)"
        }
        return w.outcome == .told && NeedShape.of(w.link.held) == w.need && w.area == full && w.notice == nil ? nil : "told: \(w.outcome) \(w.area)"
    }

    /// The state after the shortest trace to a return that states the shape again after an outside loss, which the reduced
    /// search has no way to reach; the trace below starts from it. Whole screen stands on the bigger shape, the strip gets
    /// shorter, a return states the smaller one and a second one overtakes it, Android loses what it was told while the
    /// answer is in transit, and a third return states the smaller shape again (the first trigger since the loss, with
    /// Whole screen standing). The answer is still in transit: arriving overtaken while the scene settles, it leaves the
    /// shape it confirmed held with nothing in flight.
    mutating func stateAfterTheLoss(from start: LinkWorld) -> LinkWorld? {
        var w = start
        let success = HelperAnswer.allCases.firstIndex(of: .success)!
        for e in [LinkEvent.up, .answer(success), .deliver, .resize, .foreground, .answer(success), .lose, .foreground] {
            guard let next = step(w, e) else { return nil }
            transitions += 1
            invariants(w, e, next)
            w = next
        }
        return w
    }

    /// How many events after the state after the loss the reduced search follows.
    static let afterTheLossDepth = 10

    /// Every order of the events from the state after the loss, up to `depth` of them: the part of an outside loss that
    /// the reduced search keeps, whose whole is the full search's (the states after a loss are twice the reduced
    /// search's, without a bound). Returns the states reached.
    mutating func afterTheLoss(depth: Int) -> Int {
        var start = LinkWorld()
        start.stored = .whole
        start.forgetsHeld = forgetsHeld
        guard let seed = stateAfterTheLoss(from: start) else { return 0 }
        var seen: Set<UInt64> = [seed.key]
        var frontier = [seed]
        for _ in 0..<depth {
            var next: [LinkWorld] = []
            for w0 in frontier {
                for e in events {
                    guard let w = step(w0, e) else { continue }
                    transitions += 1
                    invariants(w0, e, w)
                    if seen.insert(w.key).inserted { next.append(w) }
                }
            }
            frontier = next
        }
        return seen.count
    }

    /// Follows every event from one state; returns 1 if the state does not converge.
    private mutating func expand(_ w0: LinkWorld, isNew: (UInt64) -> Bool, into next: inout [LinkWorld]) -> Int {
        var stuck = 0
        if only == nil || only == "I10 ", let why = converges(w0) {
            stuck = 1
            check(false, "I10 does not converge", why)
        }
        for e in events {
            guard let w = step(w0, e) else { continue }
            transitions += 1
            invariants(w0, e, w)
            if let stopAfter, failures.count >= stopAfter { break }
            if isNew(w.key) { next.append(w) }
        }
        return stuck
    }

    /// Follows every event from every state of `from`, on several threads, and appends the states first seen there to
    /// `found`. The states and the transitions of a search do not depend on the order in which its states are taken.
    private mutating func expandBatch(_ from: [LinkWorld], _ states: SeenStates, into found: inout [LinkWorld]) -> Int {
        let parts = min(max(from.count / 256, 1), 4 * Self.threads)
        var worker = self
        worker.failures = [:]
        worker.examples = [:]
        worker.transitions = 0
        let start = worker
        let done = OSAllocatedUnfairLock(initialState: [(search: LinkSearch, next: [LinkWorld], stuck: Int)]())
        let nextPart = OSAllocatedUnfairLock(initialState: 0)
        DispatchQueue.concurrentPerform(iterations: min(parts, Self.threads)) { _ in
            var search = start
            var next: [LinkWorld] = []
            var stuck = 0
            while case let part = nextPart.withLock({ part in defer { part += 1 }; return part }), part < parts {
                for i in (from.count * part / parts)..<(from.count * (part + 1) / parts) {
                    stuck += search.expand(from[i], isNew: states.insert, into: &next)
                }
            }
            let result = (search: search, next: next, stuck: stuck)
            done.withLock { $0.append(result) }
        }
        var stuck = 0
        for part in done.withLock({ $0 }) {
            transitions += part.search.transitions
            failures.merge(part.search.failures, uniquingKeysWith: +)
            examples.merge(part.search.examples) { first, _ in first }
            found += part.next
            stuck += part.stuck
        }
        return stuck
    }

    /// Runs the search; returns the numbers and the failures.
    mutating func run() -> (states: Int, transitions: Int, stuck: Int) {
        var totalStates = 0, totalStuck = 0
        let configs: [(Bool, ScreenArea)] = [
            (true, .whole), (true, .bottom), (true, .safeArea), (false, .whole), (false, .bottom), (false, .safeArea),
        ]
        for (helper, option) in configs {
            var seen: Set<UInt64> = []
            var stack: [LinkWorld] = []
            for housing in [true, false] {
                var w = LinkWorld()
                w.helperPresent = helper; w.stored = option; w.housing = housing; w.forgetsHeld = forgetsHeld
                if seen.insert(w.key).inserted { stack.append(w) }
                // The run's first boot is told the shape and Android applied it: the start of the guest with the helper
                // and an option that takes more than the safe area. The full search also has the value not applied (an
                // outside loss from the first frame, which multiplies the states) and restarts into either from any state.
                for applied in full ? [true, false] : [true] {
                    guard let told = step(w, .restartTold(applied: applied)) else { continue }
                    transitions += 1
                    invariants(w, .restartTold(applied: applied), told)
                    if seen.insert(told.key).inserted { stack.append(told) }
                }
            }
            guard stopAfter == nil else {
                while let w0 = stack.popLast() {
                    totalStuck += expand(w0, isNew: { seen.insert($0).inserted }, into: &stack)
                    if failures.count >= stopAfter! { return (totalStates + seen.count, transitions, totalStuck) }
                }
                totalStates += seen.count
                continue
            }
            let states = SeenStates(seen)
            while !stack.isEmpty {
                let from = Array(stack.suffix(Self.batch))
                stack.removeLast(from.count)
                totalStuck += expandBatch(from, states, into: &stack)
            }
            totalStates += states.count
        }
        if !full { totalStates += afterTheLoss(depth: Self.afterTheLossDepth) }
        return (totalStates, transitions, totalStuck)
    }
}

struct EdgesLinkSearchTests {
    @Test func theSixShapesCoverOnlyThemselvesAndTheOneCStillCoversAndNothingNeedsOff() {
        for have in NeedShape.allCases {
            for need in NeedShape.allCases {
                let expected = have == need || need == .O || (have == .C && need == .Cs)
                #expect(NeedShape.covers(have, need) == expected, "\(have) covers \(need)")
            }
            #expect(NeedShape.covers(nil, .O) && !NeedShape.covers(nil, .C))
        }
    }

    @Test func theReducedSearchFindsNoViolation() {
        var search = LinkSearch(full: false)
        search.only = ProcessInfo.processInfo.environment["ONLY_INV"]
        let result = search.run()
        print("EDGES SEARCH reduced: states \(result.states), transitions \(result.transitions), failures \(search.failures.values.reduce(0, +)), not converging \(result.stuck)")
        #expect(search.failures.isEmpty, "\(search.failures.sorted { $0.key < $1.key }) e.g. \(search.examples)")
        #expect(result.stuck == 0, "every state converges")
        #expect(result.states > 1000)
    }

    /// A runtime that lacks one of the three looks at an exchange in flight lets an answer count as current after
    /// the scene changed under it, and is found at once: with no look at all, with the look in the next turn alone
    /// (an answer can come before it), and without the look at the change itself (a change can be undone before it).
    @Test func aRuntimeThatLacksALookAtAnExchangeInFlightIsCaught() {
        for rules in [Overtake.never, .nextTurn, .nextTurnAndBeforeTheAnswer] {
            var search = LinkSearch(full: false, overtake: rules)
            search.only = "I13"
            search.stopAfter = 1
            _ = search.run()
            #expect(search.failures.keys.contains { $0.hasPrefix("I13") }, "\(rules)")
        }
    }

    /// A link that does not hear Android going down lets an exchange that runs into it fail for that alone, and sends
    /// again in the boot that goes down: found by the invariants of Android going down, which the search that hears it
    /// does not violate (`theReducedSearchFindsNoViolation`).
    @Test func aLinkThatDoesNotHearAndroidGoingDownIsCaught() {
        for name in ["I16 an answer after", "I7 sent while Android is going down"] {
            var search = LinkSearch(full: false, hearsGoingDown: false)
            search.only = name
            search.stopAfter = 1
            _ = search.run()
            #expect(search.failures.keys.contains { $0.hasPrefix(name) }, "\(name): \(search.failures)")
        }
    }

    /// A runtime that looks only at an exchange in flight leaves a shape held when an overtaken answer leaves nothing in
    /// flight, and raises Whole screen over it again after a scene that the shape does not cover: the trace from the
    /// state after the loss (`stateAfterTheLoss`) ends in the housing violation without the look at a shape held, and
    /// in none with it.
    @Test func aRuntimeThatDoesNotForgetAHeldShapeIsCaughtOnTheTraceFromTheStateAfterTheLoss() {
        for forgetsHeld in [false, true] {
            var search = LinkSearch(full: false, forgetsHeld: forgetsHeld)
            var start = LinkWorld()
            start.stored = .whole
            start.forgetsHeld = forgetsHeld
            guard var w = search.stateAfterTheLoss(from: start) else {
                Issue.record("the events up to the loss are all possible")
                return
            }
            #expect(w.lossActive && w.triggerSinceLoss && w.link.sending != nil && w.answer != nil)
            // The answer arrives overtaken while the scene settles, and the scene needs the bigger shape and again the
            // one the answer held.
            for e in [LinkEvent.deliver, .resize, .overtake, .resize] {
                guard let next = search.step(w, e) else {
                    #expect(e == .overtake && !forgetsHeld, "\(e) is possible")
                    continue
                }
                search.invariants(w, e, next)
                w = next
            }
            #expect(search.failures.isEmpty == forgetsHeld, "forgets \(forgetsHeld): \(search.failures)")
            #expect(forgetsHeld ? w.link.held == nil && w.area == .bottom : w.area == .whole)
        }
    }

    /// The reduced search follows every order of the first events after the state after the loss, and finds the same
    /// violation without the look within six of them.
    @Test func aRuntimeThatDoesNotForgetAHeldShapeIsCaughtWithinSixEventsOfTheStateAfterTheLoss() {
        var without = LinkSearch(full: false, forgetsHeld: false)
        _ = without.afterTheLoss(depth: 6)
        #expect(without.failures.keys.contains { $0.hasPrefix("I1 whole") }, "\(without.failures)")
        var with = LinkSearch(full: false)
        _ = with.afterTheLoss(depth: 6)
        #expect(with.failures.isEmpty, "\(with.failures)")
    }

    /// The same on a folding cover: a return rechecks the shape, Android loses what it held with the answer in transit,
    /// the phone opens to an inner display whose readings have not settled, the answer arrives overtaken, and the phone
    /// closes inside the settle. The full search folds while the readings disagree, which is the second event of it.
    @Test func aRuntimeThatDoesNotForgetAHeldShapeIsCaughtOnTheTraceOfAnUnfoldAndARefoldInsideTheSettle() {
        for forgetsHeld in [false, true] {
            var search = LinkSearch(full: true, forgetsHeld: forgetsHeld)
            var w = LinkWorld()
            w.stored = .whole
            w.forgetsHeld = forgetsHeld
            let success = HelperAnswer.allCases.firstIndex(of: .success)!
            let events: [LinkEvent] = [
                .up, .answer(success), .deliver, .foreground, .answer(success), .lose, .fold, .overtake, .deliver, .fold,
            ]
            for e in events {
                guard let next = search.step(w, e) else {
                    #expect(e == .overtake && !forgetsHeld, "\(e) is possible")
                    continue
                }
                search.invariants(w, e, next)
                w = next
            }
            #expect(w.lossActive && !w.settled && w.housing && w.link.sending == nil)
            #expect(search.failures.isEmpty == forgetsHeld, "forgets \(forgetsHeld): \(search.failures)")
            #expect(forgetsHeld ? w.link.held == nil && w.area != .whole : w.area == .whole)
        }
    }

    /// The full size, which takes minutes.
    @Test(.enabled(if: ProcessInfo.processInfo.environment["ANDARIUM_EDGES_SEARCH"] == "full"))
    func theFullSearchFindsNoViolation() {
        var search = LinkSearch(full: true)
        search.only = ProcessInfo.processInfo.environment["ONLY_INV"]
        let result = search.run()
        print("EDGES SEARCH full: states \(result.states), transitions \(result.transitions), failures \(search.failures.values.reduce(0, +)), not converging \(result.stuck)")
        #expect(search.failures.isEmpty, "\(search.failures.sorted { $0.key < $1.key }) e.g. \(search.examples)")
        #expect(result.stuck == 0)
    }
}

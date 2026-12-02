// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// `EdgesLink`: each event in each state, the classification of a reply, the forgetting rules and who may answer.
// The search (`EdgesLinkSearchTests`) is the proof that they hold together; these are the plain tables.

/// A link, with the ids a test can name (`00000001` and on), and the replies a helper gives.
final class LinkRig {
    var link = EdgesLink()
    private var serial = 0

    static let housing = EdgesPayload.shape(EdgesBody(
        top: .init(x: 0, y: 28, width: 189, height: 73), band: .init(width: 322, height: 68), topRadius: 124,
        bottomRadius: 124, padding: 37))
    static let bottom = EdgesPayload.shape(EdgesBody(
        top: nil, band: .init(width: 322, height: 68), topRadius: 0, bottomRadius: 124, padding: 37))
    static let corners = EdgesPayload.shape(EdgesBody(top: nil, band: nil, topRadius: 62, bottomRadius: 62, padding: 19))
    /// A band wider than the housing body's: the housing body does not cover it.
    static let wideBand = EdgesPayload.shape(EdgesBody(
        top: nil, band: .init(width: 400, height: 68), topRadius: 0, bottomRadius: 124, padding: 37))

    init() {}

    @discardableResult
    func up(_ need: EdgesPayload? = housing) -> EdgesLink.Ticket? {
        var next = serial
        defer { serial = next }
        return link.androidIsUp(need, makeID: { next += 1; return String(format: "%08x", next) })
    }

    @discardableResult
    func trigger(_ need: EdgesPayload?) -> EdgesLink.Ticket? {
        var next = serial
        defer { serial = next }
        return link.trigger(need, makeID: { next += 1; return String(format: "%08x", next) })
    }

    @discardableResult
    func finish(_ ticket: EdgesLink.Ticket, _ reply: EdgesLink.Reply, need: EdgesPayload? = housing)
        -> EdgesLink.Finish
    {
        var next = serial
        defer { serial = next }
        return link.finished(ticket, reply, need: need, makeID: { next += 1; return String(format: "%08x", next) })
    }

    @discardableResult
    func sceneNeeds(_ need: EdgesPayload?) -> Bool {
        link.sceneNeeds(need)
    }

    // MARK: Replies

    static func line(_ ticket: EdgesLink.Ticket, _ state: EdgesAnswer.State, digest: EdgesAnswer.Digest? = nil) -> String {
        let payload = ticket.request.payload
        let own: EdgesAnswer.Digest = payload == .off ? .off : .value(payload.digest)
        return EdgesAnswer(
            subject: .request(ticket.request.id), generation: ticket.request.generation, digest: digest ?? own, state: state).line
    }

    static func answer(_ ticket: EdgesLink.Ticket, _ state: EdgesAnswer.State? = nil) -> EdgesLink.Reply {
        let done: EdgesAnswer.State = ticket.request.payload == .off ? .off : .applied
        return .shell(status: 0, stdout: Data((line(ticket, state ?? done) + "\n").utf8))
    }

    static func timeout(_ ticket: EdgesLink.Ticket, pending: Bool) -> EdgesLink.Reply {
        .shell(status: 4, stdout: Data("timeout \(pending ? 1 : 0) \(line(ticket, .pending))\n".utf8))
    }
}

struct EdgesLinkTests {
    // MARK: Android going down

    @Test func anExchangeThatRunsIntoAndroidGoingDownRaisesNothingAndKeepsWhatIsHeld() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, LinkRig.answer(first))
        // A return during the power-off: its exchange is in flight when Android begins to go down.
        let second = try #require(rig.trigger(LinkRig.housing))
        rig.link.androidGoingDown()
        #expect(rig.link.sending == nil)
        let done = rig.finish(second, .unreachable)
        #expect(done.failure == nil && done.next == nil)
        #expect(rig.link.outcome == .told && rig.link.held == LinkRig.housing)
        #expect(EdgesAreaRule.notice(
            option: .whole, helper: true, outcome: rig.link.outcome, area: .whole, dismissed: false) == nil)
        // Nothing more is asked of the boot that goes down.
        #expect(rig.trigger(LinkRig.housing) == nil && rig.link.sending == nil)
    }

    @Test func aFailureBeforeAndroidGoesDownStillShowsAndTheNextBootAsksAgain() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, .unreachable)
        rig.link.androidGoingDown()
        #expect(rig.link.outcome == .failed, "a fallback of the running boot stays announced")
        rig.link.guestStarted()
        #expect(!rig.link.goingDown && rig.up() != nil)
    }

    @Test func aRestartInPlaceThatAnExchangeRanIntoIsToldTheShapeHeld() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, LinkRig.answer(first))
        let second = try #require(rig.trigger(LinkRig.housing))
        rig.link.androidGoingDown()
        rig.finish(second, .unreachable)
        // The restart's boot begins with what the application hands on (`EdgesRuntime.heldChanged`): the shape held.
        let held = try #require(rig.link.held)
        rig.link.startTold(held)
        #expect(rig.link.outcome == .boot && rig.link.held == LinkRig.housing)
        #expect(!rig.link.goingDown && rig.link.letGo == nil && rig.link.sending == nil)
        #expect(rig.up() != nil, "the restart's boot is asked once Android is up")
    }

    @Test func nothingIsSentOnceAndroidIsGoingDownWhateverTheTrigger() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, LinkRig.answer(first))
        rig.link.androidGoingDown()
        let before = rig.link
        #expect(rig.trigger(LinkRig.housing) == nil && rig.trigger(LinkRig.corners) == nil && rig.trigger(nil) == nil)
        #expect(rig.link == before, "a trigger that sends nothing changes nothing, a held shape the need covers included")
        rig.link.androidGoingDown()
        #expect(rig.link == before, "Android going down is heard once")
    }

    @Test func anExchangeLetGoStillBoundsWhatCoversTheNeedSoLettingItGoRaisesNothing() throws {
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.housing))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.housing)
        // A return checks the smaller corners while the scene already needs the housing's shape again, which the
        // check in flight does not cover: Whole screen is not up, though the shape held covers it.
        let check = try #require(rig.trigger(LinkRig.corners))
        #expect(rig.link.held == LinkRig.housing && !rig.link.covered(LinkRig.housing))
        rig.link.androidGoingDown()
        #expect(rig.link.sending == nil && rig.link.letGo == LinkRig.corners)
        #expect(!rig.link.covered(LinkRig.housing), "Android may hold either shape: the guest is not given more")
        #expect(rig.link.covered(LinkRig.corners))
        // Its reply changes nothing, and the next boot knows nothing of it.
        let before = rig.link
        rig.finish(check, LinkRig.answer(check), need: LinkRig.housing)
        #expect(rig.link == before)
        rig.link.guestStarted()
        #expect(rig.link.letGo == nil && rig.link.covered(LinkRig.housing) == false)
    }

    @Test func aBootAndroidCompletesAgainAfterItBeganToGoDownIsAskedAgain() throws {
        // Only a restart of Android's userspace that the guest survives completes a boot twice: what Android held
        // is unknown, and nothing stays held back from the boot that goes on.
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, LinkRig.answer(first))
        rig.link.androidGoingDown()
        #expect(rig.trigger(LinkRig.housing) == nil)
        let again = try #require(rig.up())
        #expect(!rig.link.goingDown && rig.link.letGo == nil && rig.link.held == nil && rig.link.sending == again)
        let done = rig.finish(again, LinkRig.answer(again))
        #expect(done.failure == nil && rig.link.outcome == .told && rig.link.held == LinkRig.housing)
    }

    @Test func aBootAndroidCompletesAgainStartsCleanAsANewBootDoes() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, .unreachable)
        let letGo = try #require(rig.trigger(LinkRig.housing))
        rig.link.androidGoingDown()
        #expect(rig.link.outcome == .failed, "the boot that went down announced its failure")
        let boot = rig.link.boot
        // The readings disagree when it completes again: nothing can be stated yet.
        #expect(rig.up(nil) == nil)
        #expect(rig.link.boot == boot &+ 1, "another boot: what the old one sent is not this one's")
        #expect(rig.link.up && !rig.link.goingDown && rig.link.outcome == .none && rig.link.held == nil)
        #expect(rig.link.sending == nil && !rig.link.again && rig.link.letGo == nil)
        #expect(EdgesAreaRule.notice(
            option: .whole, helper: true, outcome: rig.link.outcome, area: .whole, dismissed: false) == nil)
        // Its first request is the boot's first: the count starts again.
        let next = try #require(rig.trigger(LinkRig.housing))
        #expect(next.boot == rig.link.boot && next.request.generation == 1 && next.request.id != first.request.id)
        // What the exchange let go brings back is another boot's.
        let before = rig.link
        rig.finish(letGo, LinkRig.answer(letGo))
        #expect(rig.link == before)
        let done = rig.finish(next, .unreachable)
        #expect(done.failure == .unreachable && rig.link.outcome == .failed, "a new failure is the new boot's")
    }

    // MARK: Events

    @Test func nothingIsSentBeforeAndroidIsUp() {
        let rig = LinkRig()
        #expect(rig.trigger(LinkRig.housing) == nil)
        #expect(rig.link.sending == nil && !rig.link.again && rig.link.outcome == .none)
    }

    @Test func androidBeingUpStatesTheWholeDesiredShapeOnce() throws {
        let rig = LinkRig()
        let ticket = try #require(rig.up())
        #expect(ticket.request.mode == .apply)
        #expect(ticket.request.payload == LinkRig.housing)
        #expect(ticket.request.generation == 1)
        #expect(ticket.boot == rig.link.boot && rig.link.sending == ticket)
        #expect(rig.link.up && rig.link.outcome == .none && rig.link.held == nil)
        // A second report of the boot changes nothing.
        #expect(rig.up() == nil)
        #expect(rig.link.sending == ticket && !rig.link.again)
    }

    @Test func androidBeingUpWithNoNeedSendsNothingButWaitsForTheSettle() throws {
        let rig = LinkRig()
        #expect(rig.up(nil) == nil)
        #expect(rig.link.up && rig.link.sending == nil)
        // The settle that follows is a trigger.
        let ticket = try #require(rig.trigger(LinkRig.housing))
        #expect(ticket.request.payload == LinkRig.housing)
    }

    @Test func aTriggerWithNoNeedSendsNothing() {
        let rig = LinkRig()
        _ = rig.up(nil)
        #expect(rig.trigger(nil) == nil)
        #expect(rig.link.sending == nil && !rig.link.again)
    }

    @Test func aTriggerDuringAnExchangeAsksForExactlyOneFollowUpEvenWithNoNeed() throws {
        for need in [LinkRig.housing, LinkRig.bottom, nil] as [EdgesPayload?] {
            let rig = LinkRig()
            let first = try #require(rig.up())
            for _ in 0..<3 { #expect(rig.trigger(need) == nil) }
            #expect(rig.link.again, "the need \(String(describing: need))")
            #expect(rig.link.sending == first, "nothing else is in flight")
            let done = rig.finish(first, LinkRig.answer(first), need: LinkRig.housing)
            let next = try #require(done.next, "one follow-up")
            #expect(next.request.payload == LinkRig.housing && next.request.id != first.request.id)
            #expect(rig.link.sending == next && !rig.link.again)
        }
    }

    @Test func aFollowUpWaitsForTheSettleWhenTheNeedIsStillUnsettledAtTheEnd() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        _ = rig.trigger(LinkRig.bottom)
        let done = rig.finish(first, LinkRig.answer(first), need: nil)
        #expect(done.next == nil && rig.link.sending == nil && !rig.link.again)
        // The settle that follows is a trigger.
        #expect(rig.trigger(LinkRig.bottom) != nil)
    }

    @Test func aResultAloneStartsNoExchange() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        #expect(rig.finish(first, LinkRig.answer(first, .refused(.range))).next == nil)
        #expect(rig.link.sending == nil)
        let second = try #require(rig.trigger(LinkRig.housing))
        #expect(rig.finish(second, LinkRig.timeout(second, pending: true)).next == nil)
        #expect(rig.link.sending == nil)
    }

    @Test func aReturnToTheForegroundAppliesAgainWhatIsHeld() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, LinkRig.answer(first))
        #expect(rig.link.held == LinkRig.housing)
        let second = try #require(rig.trigger(LinkRig.housing))
        #expect(second.request.payload == LinkRig.housing && second.request.id != first.request.id)
        // What is held stands, and so does the area it covers, while the check runs (D5, variant a).
        #expect(rig.link.held == LinkRig.housing && rig.link.covered(LinkRig.housing))
        #expect(rig.link.outcome == .told)
    }

    @Test func aGuestStartForgetsEverythingAndItsLateReplyIsIgnored() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        _ = rig.trigger(LinkRig.housing)
        let boot = rig.link.boot
        rig.link.guestStarted()
        #expect(rig.link.boot == boot + 1)
        #expect(!rig.link.up && rig.link.outcome == .none && rig.link.held == nil && rig.link.sending == nil && !rig.link.again)
        let before = rig.link
        let result = rig.finish(first, LinkRig.answer(first))
        #expect(result == EdgesLink.Finish(next: nil, failure: nil) && rig.link == before)
        // The new boot sends nothing before Android is up, and numbers its requests from 1.
        #expect(rig.trigger(LinkRig.housing) == nil)
        let again = try #require(rig.up())
        #expect(again.request.generation == 1 && again.boot == boot + 1)
    }

    // MARK: A boot that was told the shape

    @Test func aStartThatTellsTheShapeHoldsItFromTheFirstFrameAndAskedNothing() {
        let rig = LinkRig()
        let boot = rig.link.boot
        rig.link.startTold(LinkRig.housing)
        #expect(rig.link.boot == boot + 1, "it is a start")
        #expect(rig.link.outcome == .boot && rig.link.held == LinkRig.housing)
        #expect(!rig.link.up && rig.link.sending == nil && !rig.link.again)
        #expect(rig.link.covered(LinkRig.housing) && rig.link.covered(.off) && !rig.link.covered(LinkRig.wideBand))
        // A shape that tells nothing is no start of this kind.
        rig.link.startTold(.off)
        #expect(rig.link.outcome == .none && rig.link.held == nil)
        // A start that tells nothing forgets what an earlier one held.
        rig.link.startTold(LinkRig.housing)
        rig.link.guestStarted()
        #expect(rig.link.outcome == .none && rig.link.held == nil)
    }

    @Test func nothingIsSentBeforeAndroidIsUpEvenWhenTheBootWasTold() {
        let rig = LinkRig()
        rig.link.startTold(LinkRig.housing)
        #expect(rig.trigger(LinkRig.housing) == nil && rig.trigger(LinkRig.corners) == nil && rig.trigger(nil) == nil)
        #expect(rig.link.sending == nil && !rig.link.again)
    }

    @Test func aNeedTheToldShapeDoesNotCoverMakesTheLinkForgetItBeforeAndroidIsUp() {
        let rig = LinkRig()
        rig.link.startTold(LinkRig.housing)
        // What is held covers what it covers: a trigger for it, for nothing yet or for an off need keeps it.
        _ = rig.trigger(LinkRig.housing)
        _ = rig.trigger(nil)
        _ = rig.trigger(.off)
        #expect(rig.link.held == LinkRig.housing && rig.link.outcome == .boot)
        // Another shape (a fold, a wider band): Android is about to be told that one, and the told one says
        // nothing of it. The outcome stays: nothing failed.
        _ = rig.trigger(LinkRig.wideBand)
        #expect(rig.link.held == nil && rig.link.outcome == .boot && !rig.link.covered(LinkRig.wideBand))
        #expect(!rig.link.up && rig.link.sending == nil)
    }

    @Test func aStartThatToldNothingKeepsStrictBootBeforeAndroidIsUp() {
        // The forgetting before Android is up is for a boot that was told: a boot that was not holds nothing.
        let rig = LinkRig()
        rig.link.guestStarted()
        _ = rig.trigger(LinkRig.housing)
        #expect(rig.link.outcome == .none && rig.link.held == nil)
    }

    @Test func theFirstExchangeOfABootThatWasToldIsAnAnswerLikeAnyOtherAndItsSuccessIsTold() throws {
        let rig = LinkRig()
        rig.link.startTold(LinkRig.housing)
        let ticket = try #require(rig.up(LinkRig.housing))
        #expect(rig.link.outcome == .boot && rig.link.held == LinkRig.housing, "the exchange in flight changes nothing")
        #expect(rig.link.covered(LinkRig.housing), "told, and in flight with the same shape")
        let done = rig.finish(ticket, LinkRig.answer(ticket))
        #expect(done == EdgesLink.Finish(next: nil, failure: nil))
        #expect(rig.link.outcome == .told && rig.link.held == LinkRig.housing)
    }

    @Test func theFirstExchangeOfABootThatWasToldStatesTheNeedAndAnAnswerForADifferentShapeHoldsThatOne() throws {
        let rig = LinkRig()
        rig.link.startTold(LinkRig.housing)
        // The need after boot is another shape (the scene changed under the boot): the told one is forgotten at
        // once, the exchange states the need, and its answer is the shape held.
        let ticket = try #require(rig.up(LinkRig.wideBand))
        #expect(rig.link.held == nil && rig.link.outcome == .boot && ticket.request.payload == LinkRig.wideBand)
        rig.finish(ticket, LinkRig.answer(ticket), need: LinkRig.wideBand)
        #expect(rig.link.outcome == .told && rig.link.held == LinkRig.wideBand)
        // A need that the told shape covers is stated as it is, and the told shape stays held until it is answered.
        let covered = LinkRig()
        covered.link.startTold(LinkRig.housing)
        let second = try #require(covered.up(LinkRig.corners))
        #expect(covered.link.held == LinkRig.housing && second.request.payload == LinkRig.corners)
    }

    @Test func aFailedFirstExchangeOfABootThatWasToldIsAnnouncedAndForgetsWhatWasTold() throws {
        for reply in 0..<3 {
            let rig = LinkRig()
            rig.link.startTold(LinkRig.housing)
            let ticket = try #require(rig.up(LinkRig.housing))
            switch reply {
            case 0: rig.finish(ticket, .unreachable)
            case 1: rig.finish(ticket, LinkRig.timeout(ticket, pending: true))
            default: rig.finish(ticket, LinkRig.answer(ticket, .refused(.busy)))
            }
            #expect(rig.link.outcome == .failed && rig.link.held == nil, "reply \(reply)")
        }
    }

    @Test func aTriggerOvertakingTheFirstExchangeOfABootThatWasToldRaisesNothingAndKeepsTheBootOutcome() throws {
        let rig = LinkRig()
        rig.link.startTold(LinkRig.housing)
        let ticket = try #require(rig.up(LinkRig.housing))
        // A change that the told shape still covers keeps it; a trigger during the exchange asks for one follow-up.
        #expect(rig.trigger(LinkRig.housing) == nil && rig.link.again)
        let done = rig.finish(ticket, LinkRig.answer(ticket))
        #expect(done.next != nil)
        #expect(rig.link.outcome == .boot, "an overtaken success never raises")
    }

    @Test func aLateReplyOfTheBootBeforeAToldStartIsIgnored() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.link.startTold(LinkRig.housing)
        let before = rig.link
        let result = rig.finish(first, LinkRig.answer(first))
        #expect(result == EdgesLink.Finish(next: nil, failure: nil) && rig.link == before)
    }

    @Test func theGenerationWrapsAfterNinetyNineThousandNineHundredNinetyNineRequests() throws {
        let rig = LinkRig()
        var ticket = try #require(rig.up())
        #expect(ticket.request.generation == 1)
        for expected in 2...100_000 {
            rig.finish(ticket, LinkRig.answer(ticket))
            ticket = try #require(rig.trigger(LinkRig.housing))
            let generation = expected == 100_000 ? 1 : expected
            #expect(ticket.request.generation == generation, "request \(expected)")
            if expected == 99_999 { #expect(ticket.request.generation == 99_999) }
        }
    }

    // MARK: Replies

    @Test func anAppliedAnswerOfTheRequestIsToldAndHeld() throws {
        let rig = LinkRig()
        let ticket = try #require(rig.up())
        let done = rig.finish(ticket, LinkRig.answer(ticket))
        #expect(done == EdgesLink.Finish(next: nil, failure: nil))
        #expect(rig.link.outcome == .told && rig.link.held == LinkRig.housing && rig.link.sending == nil)
    }

    @Test func anOffAnswerOfAnOffRequestIsTold() throws {
        let rig = LinkRig()
        let ticket = try #require(rig.up(.off))
        #expect(ticket.request.payload == .off)
        rig.finish(ticket, LinkRig.answer(ticket), need: .off)
        #expect(rig.link.outcome == .told && rig.link.held == .off)
    }

    @Test func everyOtherReplyIsAFailureThatForgetsWhatWasHeld() throws {
        let cases: [(String, (EdgesLink.Ticket) -> EdgesLink.Reply, EdgesLink.Failure)] = [
            ("range", { LinkRig.answer($0, .refused(.range)) }, .refused(.range)),
            ("busy", { LinkRig.answer($0, .refused(.busy)) }, .refused(.busy)),
            ("quarantined", { LinkRig.answer($0, .refused(.quarantined)) }, .refused(.quarantined)),
            ("syntax", { LinkRig.answer($0, .refused(.syntax)) }, .refused(.syntax)),
            ("version", { LinkRig.answer($0, .refused(.version)) }, .refused(.version)),
            ("commit error", { LinkRig.answer($0, .error(.commit)) }, .error(.commit)),
            ("verify error", { LinkRig.answer($0, .error(.verify)) }, .error(.verify)),
            ("lost", { LinkRig.answer($0, .lost) }, .unexpected),
            ("pending as the final line", { LinkRig.answer($0, .pending) }, .unexpected),
            ("off for a shape", { LinkRig.answer($0, .off) }, .mismatch),
            ("another digest", { .shell(status: 0, stdout: Data((LinkRig.line($0, .applied, digest: .value("deadbeef")) + "\n").utf8)) }, .mismatch),
            ("another id", { _ in .shell(status: 0, stdout: Data("v=1 n=ffffffff g=1 d=0a829a34 s=applied\n".utf8)) }, .mismatch),
            ("another generation", { _ in .shell(status: 0, stdout: Data("v=1 n=00000002 g=3 d=0a829a34 s=applied\n".utf8)) }, .mismatch),
            ("timeout, no start", { LinkRig.timeout($0, pending: false) }, .timedOut(pendingSeen: false)),
            ("timeout, pending", { LinkRig.timeout($0, pending: true) }, .timedOut(pendingSeen: true)),
            ("another user", { _ in .shell(status: 5, stdout: Data("ineligible 10 1\n".utf8)) }, .ineligible),
            ("not written", { _ in .shell(status: 6, stdout: Data("noput\n".utf8)) }, .notWritten),
            ("no output", { _ in .shell(status: 0, stdout: Data()) }, .unexpected),
            ("no status", { _ in .shell(status: nil, stdout: Data("hello\n".utf8)) }, .unexpected),
            ("unreachable", { _ in .unreachable }, .unreachable),
        ]
        for (name, reply, failure) in cases {
            let rig = LinkRig()
            let first = try #require(rig.up())
            rig.finish(first, LinkRig.answer(first))
            #expect(rig.link.held == LinkRig.housing, "\(name)")
            let ticket = try #require(rig.trigger(LinkRig.housing), "\(name)")
            let done = rig.finish(ticket, reply(ticket))
            #expect(done == EdgesLink.Finish(next: nil, failure: failure), "\(name)")
            #expect(rig.link.outcome == .failed && rig.link.held == nil && rig.link.sending == nil, "\(name)")
        }
    }

    @Test func aFailedBootIsToldAgainByTheNextAnswer() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, LinkRig.timeout(first, pending: true))
        #expect(rig.link.outcome == .failed)
        let second = try #require(rig.trigger(LinkRig.housing))
        rig.finish(second, LinkRig.answer(second))
        #expect(rig.link.outcome == .told && rig.link.held == LinkRig.housing)
    }

    @Test func failureTextsNameTheirCause() {
        #expect(EdgesLink.Failure.timedOut(pendingSeen: false).logText == "no answer")
        #expect(EdgesLink.Failure.timedOut(pendingSeen: true).logText == "no final answer")
        #expect(EdgesLink.Failure.refused(.quarantined).logText == "refused:quarantined")
        #expect(EdgesLink.Failure.error(.verify).logText == "error:verify")
        #expect(EdgesLink.Failure.unreachable.logText == "adb unreachable")
    }

    // MARK: Who may answer

    @Test func aReplyOfAnotherBootOfAnEarlierRequestOrOfAnotherIdChangesNothing() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        rig.finish(first, LinkRig.answer(first))
        let second = try #require(rig.trigger(LinkRig.housing))
        let before = rig.link
        // An earlier request of this boot.
        #expect(rig.finish(first, LinkRig.answer(first)) == EdgesLink.Finish(next: nil, failure: nil))
        // The request in flight, under another id.
        var other = second
        other.request = try #require(EdgesRequest(id: "ffffffff", generation: second.request.generation, mode: .apply, payload: LinkRig.housing))
        #expect(rig.finish(other, LinkRig.answer(other)) == EdgesLink.Finish(next: nil, failure: nil))
        // The request in flight, of another boot.
        var old = second
        old.boot -= 1
        #expect(rig.finish(old, LinkRig.answer(old)) == EdgesLink.Finish(next: nil, failure: nil))
        // A failure of the same kinds changes nothing either.
        #expect(rig.finish(first, LinkRig.timeout(first, pending: true)) == EdgesLink.Finish(next: nil, failure: nil))
        #expect(rig.link == before)
        // And the real one still counts.
        rig.finish(second, LinkRig.answer(second))
        #expect(rig.link.outcome == .told && rig.link.sending == nil)
    }

    // MARK: What is held

    @Test func aTriggerForANeedThatWhatIsHeldDoesNotCoverForgetsIt() throws {
        // F2: Android is about to be told another shape; the old answer says nothing of that one.
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.corners))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.corners)
        #expect(rig.link.held == LinkRig.corners)
        // A trigger for what is held keeps it; a trigger with no need keeps it too.
        _ = rig.trigger(nil)
        #expect(rig.link.held == LinkRig.corners)
        let again = try #require(rig.trigger(LinkRig.corners))
        #expect(rig.link.held == LinkRig.corners)
        rig.finish(again, LinkRig.answer(again), need: LinkRig.corners)
        // A trigger for another shape forgets it, whether or not an exchange runs.
        let other = try #require(rig.trigger(LinkRig.housing))
        #expect(rig.link.held == nil && rig.link.sending == other)
        rig.finish(other, LinkRig.answer(other), need: LinkRig.housing)
        _ = rig.trigger(LinkRig.housing)
        #expect(rig.link.held == LinkRig.housing)
        _ = rig.trigger(LinkRig.wideBand)
        #expect(rig.link.held == nil, "even with an exchange running")
        // An off need is covered by anything, and by nothing known.
        let none = LinkRig()
        _ = none.up(nil)
        _ = none.trigger(.off)
        #expect(none.link.held == nil)
    }

    @Test func anOvertakenSuccessNeverRaisesAndKeepsWhatIsHeldOnlyIfItConfirmedIt() throws {
        // From nothing held: the outcome stays and nothing is held.
        let rig = LinkRig()
        let first = try #require(rig.up())
        _ = rig.trigger(LinkRig.housing)
        rig.finish(first, LinkRig.answer(first), need: nil)
        #expect(rig.link.outcome == .none && rig.link.held == nil)
        // Held is the shape sent: an overtaken success confirms it.
        let held = LinkRig()
        let one = try #require(held.up())
        held.finish(one, LinkRig.answer(one))
        let two = try #require(held.trigger(LinkRig.housing))
        _ = held.trigger(LinkRig.housing)
        held.finish(two, LinkRig.answer(two), need: nil)
        #expect(held.link.outcome == .told && held.link.held == LinkRig.housing)
        // Held is another shape: it is forgotten (F3), and the outcome is unchanged.
        let other = LinkRig()
        let alpha = try #require(other.up(LinkRig.corners))
        other.finish(alpha, LinkRig.answer(alpha), need: LinkRig.corners)
        let beta = try #require(other.trigger(LinkRig.housing))
        #expect(other.link.held == nil, "F2 already forgot it")
        _ = other.trigger(LinkRig.housing)
        other.finish(beta, LinkRig.answer(beta), need: nil)
        #expect(other.link.outcome == .told && other.link.held == nil)
    }

    @Test func anOvertakenSuccessKeepsAGrantByCoverageNotByEquality() throws {
        // What is held tells more than the need now (the housing's body covers the corners'), a return re-checks
        // while the apply for the smaller shape runs, and that apply succeeds: Android now holds the smaller shape,
        // which still covers the need, so Whole screen stands through the follow-up.
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.housing))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.housing)
        let smaller = try #require(rig.trigger(LinkRig.corners))
        #expect(rig.link.held == LinkRig.housing && rig.link.covered(LinkRig.corners), "F2 keeps what covers the need")
        _ = rig.trigger(LinkRig.corners)
        let done = rig.finish(smaller, LinkRig.answer(smaller), need: LinkRig.corners)
        let follow = try #require(done.next)
        #expect(rig.link.held == LinkRig.corners, "Android holds what the answer confirmed")
        #expect(rig.link.covered(LinkRig.corners), "the grant stands while the follow-up runs")
        rig.finish(follow, LinkRig.answer(follow), need: LinkRig.corners)
        #expect(rig.link.outcome == .told && rig.link.covered(LinkRig.corners))
        // What the answer confirmed is what counts: the housing's top piece is no longer held.
        #expect(!rig.link.covered(LinkRig.housing))
    }

    @Test func aWholeScreenThatDroppedWhileACheckRunsIsNotRaisedAgainByCoverage() throws {
        // The housing's shape is held and the check of the smaller corners runs: both cover the corners. The need
        // goes back to the housing's shape, which the check does not cover, and Whole screen drops with what was
        // held. The need coming back to the corners does not raise it again before an answer to a check after
        // those triggers: Android may have lost what was held, and the link can know no sooner.
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.housing))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.housing)
        let check = try #require(rig.trigger(LinkRig.corners))
        #expect(rig.link.covered(LinkRig.corners), "up while the check runs")
        _ = rig.trigger(LinkRig.housing)
        #expect(!rig.link.covered(LinkRig.housing) && rig.link.held == nil, "dropped, and what was held is forgotten")
        for _ in 0..<2 {
            _ = rig.trigger(LinkRig.corners)
            #expect(!rig.link.covered(LinkRig.corners), "not raised again by coverage")
            _ = rig.trigger(LinkRig.housing)
        }
        // The answer of the check is older than those triggers: it raises nothing, and the follow-up states the need.
        _ = rig.trigger(LinkRig.corners)
        let done = rig.finish(check, LinkRig.answer(check), need: LinkRig.corners)
        #expect(rig.link.held == nil && !rig.link.covered(LinkRig.corners), "an older answer raises nothing")
        let follow = try #require(done.next)
        #expect(follow.request.payload == LinkRig.corners)
        rig.finish(follow, LinkRig.answer(follow), need: LinkRig.corners)
        #expect(rig.link.covered(LinkRig.corners) && rig.link.outcome == .told)
    }

    @Test func anAnswerInTransitAtTheFirstTriggerLeavesWholeScreenWhereItWasAndItDropsForGood() throws {
        // A check of the housing's shape runs when the need becomes the corners (the first trigger after a return):
        // Whole screen stands, as it did. The check's answer, older than the trigger, keeps it up while the
        // follow-up runs; the need then alternating between the shapes drops it once and it stays down.
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.housing))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.housing)
        let old = try #require(rig.trigger(LinkRig.housing))
        _ = rig.trigger(LinkRig.corners)
        #expect(rig.link.covered(LinkRig.corners), "it stood")
        let done = rig.finish(old, LinkRig.answer(old), need: LinkRig.corners)
        let fresh = try #require(done.next)
        #expect(rig.link.covered(LinkRig.corners), "the older answer neither raises it nor drops it")
        for _ in 0..<2 {
            _ = rig.trigger(LinkRig.housing)
            #expect(!rig.link.covered(LinkRig.housing))
            _ = rig.trigger(LinkRig.corners)
            #expect(!rig.link.covered(LinkRig.corners), "down until the fresh answer")
        }
        let end = rig.finish(fresh, .unreachable, need: LinkRig.corners)
        #expect(end.failure != nil && !rig.link.covered(LinkRig.corners))
    }

    @Test func aSceneNeedThatWhatIsHeldDoesNotCoverMakesTheLinkForgetItWithNothingInFlight() throws {
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.housing))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.housing)
        #expect(rig.link.held == LinkRig.housing && rig.link.sending == nil)
        // What is held covers the need, and an off need: nothing changes.
        #expect(!rig.sceneNeeds(LinkRig.housing) && !rig.sceneNeeds(LinkRig.corners) && !rig.sceneNeeds(.off))
        #expect(rig.link.held == LinkRig.housing)
        // A shape it does not cover is forgotten, with no exchange sent, and the outcome stays.
        #expect(rig.sceneNeeds(LinkRig.wideBand))
        #expect(rig.link.held == nil && rig.link.outcome == .told && rig.link.sending == nil && !rig.link.again)
        #expect(!rig.sceneNeeds(LinkRig.wideBand), "nothing held, nothing to forget")
        // The need of another display, which says nothing of what was held, forgets it as well.
        let second = try #require(rig.trigger(LinkRig.housing))
        rig.finish(second, LinkRig.answer(second), need: LinkRig.housing)
        #expect(rig.link.held == LinkRig.housing)
        #expect(rig.sceneNeeds(nil) && rig.link.held == nil)
        // A trigger with no need, as the settle of another display is, keeps what is held: it is the scene change that
        // forgets it.
        let third = try #require(rig.trigger(LinkRig.housing))
        rig.finish(third, LinkRig.answer(third), need: LinkRig.housing)
        _ = rig.trigger(nil)
        #expect(rig.link.held == LinkRig.housing)
    }

    @Test func aSceneNeedTheExchangeInFlightDoesNotCoverForgetsWhatIsHeldAsATriggerDoes() throws {
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.housing))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.housing)
        let check = try #require(rig.trigger(LinkRig.corners))
        #expect(rig.link.held == LinkRig.housing && rig.link.sending == check)
        // The check states the corners, which the housing's shape covers and the corners' do not cover the other way.
        #expect(!rig.sceneNeeds(LinkRig.corners))
        #expect(rig.sceneNeeds(LinkRig.housing) && rig.link.held == nil, "the check does not cover the housing's shape")
        // The exchange stays in flight, and a look at it is a trigger's to make.
        #expect(rig.link.sending == check && !rig.link.again)
        // Its success, overtaken, creates no held shape.
        _ = rig.trigger(LinkRig.housing)
        rig.finish(check, LinkRig.answer(check), need: nil)
        #expect(rig.link.held == nil)
    }

    @Test func aSceneNeedBeforeAndroidIsUpLeavesWhatTheBootWasToldToTheTrigger() {
        // Nothing can have been lost before Android is up, and the told shape is forgotten by the trigger that states a
        // need it does not cover (`aNeedTheToldShapeDoesNotCoverMakesTheLinkForgetItBeforeAndroidIsUp`).
        let rig = LinkRig()
        rig.link.startTold(LinkRig.housing)
        #expect(!rig.sceneNeeds(LinkRig.wideBand) && !rig.sceneNeeds(nil))
        #expect(rig.link.held == LinkRig.housing && rig.link.outcome == .boot)
    }

    @Test func aSceneNeedAfterAToldBootIsUpForgetsWhatWasToldLikeAnyHeldShape() throws {
        let rig = LinkRig()
        rig.link.startTold(LinkRig.housing)
        let first = try #require(rig.up(LinkRig.housing))
        #expect(rig.link.held == LinkRig.housing && rig.link.outcome == .boot)
        #expect(rig.sceneNeeds(LinkRig.wideBand) && rig.link.held == nil && rig.link.outcome == .boot)
        // The first exchange, overtaken, creates no held shape.
        _ = rig.trigger(LinkRig.wideBand)
        rig.finish(first, LinkRig.answer(first), need: nil)
        #expect(rig.link.held == nil && rig.link.outcome == .boot)
    }

    @Test func anOvertakenFailureForgetsWhatIsHeldAndIsAnnouncedUnlessItIsARangeRefusal() throws {
        let failures: [(String, (EdgesLink.Ticket) -> EdgesLink.Reply, Bool)] = [
            ("range", { LinkRig.answer($0, .refused(.range)) }, false),
            ("busy", { LinkRig.answer($0, .refused(.busy)) }, true),
            ("quarantined", { LinkRig.answer($0, .refused(.quarantined)) }, true),
            ("verify", { LinkRig.answer($0, .error(.verify)) }, true),
            ("timeout", { LinkRig.timeout($0, pending: true) }, true),
            ("unreachable", { _ in .unreachable }, true),
        ]
        for (name, reply, announced) in failures {
            let rig = LinkRig()
            let first = try #require(rig.up())
            rig.finish(first, LinkRig.answer(first))
            let second = try #require(rig.trigger(LinkRig.housing))
            _ = rig.trigger(LinkRig.housing)
            let done = rig.finish(second, reply(second), need: nil)
            #expect(done.failure != nil, "\(name)")
            #expect(rig.link.held == nil, "\(name)")
            #expect(rig.link.outcome == (announced ? .failed : .told), "\(name): the outcome of the answer before stays")
        }
    }

    @Test func aBootsFirstOvertakenRangeRefusalLeavesTheOutcomeNone() throws {
        let rig = LinkRig()
        let first = try #require(rig.up())
        _ = rig.trigger(LinkRig.housing)
        let done = rig.finish(first, LinkRig.answer(first, .refused(.range)), need: LinkRig.housing)
        #expect(rig.link.outcome == .none, "silent: the scene changing during every verification")
        #expect(done.next != nil, "and the follow-up goes out")
    }

    @Test func aRangeRefusalWithoutTheShapesDigestIsAFailureLikeAnyOtherAndAnnounced() throws {
        // A genuine range refusal carries the digest of the shape it refused. One that does not is not that answer,
        // so it is not the scene changing under the exchange: it is announced even when a trigger overtook it.
        for digest in [EdgesAnswer.Digest.none, .off, .value("deadbeef")] {
            let rig = LinkRig()
            let first = try #require(rig.up())
            _ = rig.trigger(LinkRig.housing)
            let reply = EdgesLink.Reply.shell(
                status: 0, stdout: Data((LinkRig.line(first, .refused(.range), digest: digest) + "\n").utf8))
            let done = rig.finish(first, reply, need: LinkRig.housing)
            #expect(done.failure == .mismatch, "\(digest)")
            #expect(rig.link.outcome == .failed, "\(digest): announced although overtaken")
            #expect(done.next != nil, "\(digest): and the follow-up goes out")
        }
    }

    // MARK: Covered

    @Test func coveredNeedsWhatIsHeldToCoverTheNeed() throws {
        let rig = LinkRig()
        #expect(!rig.link.covered(LinkRig.housing) && !rig.link.covered(nil))
        let first = try #require(rig.up())
        #expect(!rig.link.covered(LinkRig.housing), "nothing is held yet")
        rig.finish(first, LinkRig.answer(first))
        #expect(rig.link.covered(LinkRig.housing))
        #expect(rig.link.covered(LinkRig.corners), "a body that tells more covers a smaller one")
        #expect(!rig.link.covered(LinkRig.wideBand))
        #expect(!rig.link.covered(nil), "no need, nothing to cover")
        #expect(rig.link.covered(.off), "nothing is needed of off")
        // The same shape in flight keeps it covered: the re-check of a return.
        _ = rig.trigger(LinkRig.housing)
        #expect(rig.link.covered(LinkRig.housing))
    }

    @Test func whileAnApplyRunsHeldIsNilOrTheShapeSentSoTheInFlightHalfIsOnlyADefence() throws {
        let rig = LinkRig()
        let first = try #require(rig.up(LinkRig.corners))
        rig.finish(first, LinkRig.answer(first), need: LinkRig.corners)
        #expect(rig.link.covered(LinkRig.corners))
        // The housing is not covered by what is held: the trigger forgets it and sends the housing.
        let second = try #require(rig.trigger(LinkRig.housing))
        #expect(rig.link.held == nil && rig.link.sending == second)
        #expect(!rig.link.covered(LinkRig.housing), "nothing is held until the answer")
        #expect(!rig.link.covered(LinkRig.corners))
        rig.finish(second, LinkRig.answer(second))
        #expect(rig.link.covered(LinkRig.housing) && rig.link.covered(LinkRig.corners))
    }

    @Test func theCoversRuleOfAnUnknownAndAnOffShape() {
        #expect(EdgesLink.covers(nil, .off) && EdgesLink.covers(.off, .off) && EdgesLink.covers(LinkRig.housing, .off))
        #expect(!EdgesLink.covers(nil, LinkRig.housing) && !EdgesLink.covers(.off, LinkRig.housing))
        #expect(EdgesLink.covers(LinkRig.housing, LinkRig.housing))
        #expect(EdgesLink.covers(LinkRig.housing, LinkRig.corners), "a body that tells more covers it")
        #expect(!EdgesLink.covers(LinkRig.corners, LinkRig.housing))
    }
}

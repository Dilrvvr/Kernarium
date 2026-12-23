// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// What iOS's "Paste from Other Apps" setting does with a read.
enum PasteSetting: Sendable { case allow, ask, deny }

/// The application's and iOS's side of the automatic reads: it looks while in front, and answers a read when the test
/// says, from what the pasteboard holds then. Under Ask the question takes the front soon after the read begins, on a
/// phone and not on a tablet.
@MainActor
final class AutomaticPhone {
    let rig: ClipboardRig
    var setting: PasteSetting
    var takesFront = true
    private(set) var inFront = true
    private(set) var questionUp = false
    private(set) var open: (number: Int, count: Int)?
    private var answered = 0
    private var allowed: Set<Int> = []
    /// What a tablet's person refused, and when. iOS answers a read of it that is made soon and without leaving at
    /// once and with nothing; a later one, and every one on a phone, asks again.
    private var silent: (count: Int, since: Int64)?

    private func answersSilently(_ count: Int) -> Bool {
        guard let silent, silent.count == count, let began = env.readStarted else { return false }
        return began - silent.since <= 800
    }

    /// On a device where iOS has asked before, unless the test says otherwise.
    init(_ setting: PasteSetting = .allow, up: Bool = true) {
        rig = ClipboardRig(automatic: true)
        rig.env.iOSHasAsked = true
        self.setting = setting
        if up {
            rig.bringUp()
            rig.wait(100)
            rig.look()
        }
    }

    var env: FakeClipboardEnvironment { rig.env }
    var host: ClipboardHost { rig.host }
    var guest: FakeClipboardGuest { rig.guest }
    var sent: [String] { rig.guest.appliedSets.map(\.plain) }

    func leave() {
        inFront = false
        silent = nil
        host.willResignActive()
        rig.pump()
    }

    func returnToFront() {
        inFront = true
        host.didBecomeActive()
        rig.pump()
        look()
    }

    /// The once-a-second look, while in front. A question iOS asks about a read it starts comes up at once.
    func look() {
        guard inFront else { return }
        rig.look()
        if setting == .ask { poll() }
    }

    /// Takes up a read that has started.
    func poll() {
        guard open == nil, let last = env.automaticReads.last, last.number > answered else { return }
        open = last
        if setting == .ask, !allowed.contains(last.count), !answersSilently(last.count), inFront {
            questionUp = true
            // The pasteboard is asked one thing at a time: a write waits behind the question's read.
            env.holds = true
            rig.wait(50)
            if takesFront { leave() }
        }
    }

    /// Answers the read that is open. With a question up, `allow` is the person's answer.
    func finish(allow: Bool = true, activeFirst: Bool = false, after: Int64 = 2_000) {
        guard let read = open else { return }
        let asked = questionUp
        if asked {
            rig.wait(after)
            if allow {
                allowed.insert(read.count)
            } else if !takesFront {
                silent = (read.count, env.now)
            }
        }
        questionUp = false
        open = nil
        answered = read.number
        let result = env.read(
            count: read.count, gives: asked ? allow : setting != .deny && !answersSilently(read.count))
        if asked, activeFirst { returnToFront() }
        host.automaticReadFinished(number: read.number, read: result)
        env.holds = false
        env.answer()
        rig.pump()
        if asked, !activeFirst { returnToFront() }
        look()
    }

    /// Gives the open read up to a test that answers it itself.
    func take() -> (number: Int, count: Int)? {
        let read = open
        answered = read?.number ?? answered
        open = nil
        questionUp = false
        return read
    }

    /// Looks and answers reads at once until nothing more happens.
    func settle(_ milliseconds: Int64 = 6_000) {
        for _ in 0..<12 {
            rig.wait(milliseconds / 12)
            look()
            poll()
            finish()
        }
    }

    /// Copies on this device and looks once.
    func copyHere(_ text: String) {
        env.copyElsewhere(text)
        rig.wait(10)
        look()
    }
}

@MainActor
struct ClipboardHostAutomaticTests {
    @Test func aCopyIsReadOnceAndReachesAndroid() {
        let p = AutomaticPhone()
        p.env.copyElsewhere("p1")
        p.settle()
        #expect(p.sent == ["p1"])
        p.settle(60_000)
        #expect(p.env.automaticReads.count == 1)
        #expect(p.env.contentReads == 1)
        #expect(p.env.writes.isEmpty)
        #expect(p.env.stops.isEmpty)
        #expect(p.env.allowedReports == 0)
    }

    @Test func aSilentReadOfACopyFoundOnReturnShowsThatIosAllowsIt() {
        for setting in [PasteSetting.allow, .ask] {
            let p = AutomaticPhone(setting)
            p.leave()
            p.env.copyElsewhere("p1")
            p.returnToFront()
            p.settle()
            #expect(p.sent == ["p1"])
            #expect(p.env.allowedReports == (setting == .allow ? 1 : 0))
        }
    }

    @Test func aRunThatStartsOffReadsNothing() {
        let rig = ClipboardRig(automatic: false)
        rig.bringUp()
        rig.env.copyElsewhere("p1")
        rig.look()
        rig.wait(5_000)
        #expect(rig.env.automaticReads.isEmpty)
        #expect(rig.guest.appliedSets.isEmpty)
        let without = ClipboardRig(capability: false, automatic: true)
        #expect(!without.host.automatic)
    }

    @Test func theCopyFromBeforeTheRunStaysAndOneMadeWhileAndroidBootsGoes() {
        let p = AutomaticPhone(up: false)
        p.env.copyElsewhere("before")
        p.rig.boot()
        p.rig.activate()
        p.rig.connect()
        p.settle()
        #expect(p.sent.isEmpty)
        #expect(p.env.automaticReads.isEmpty)

        let q = AutomaticPhone(up: false)
        q.rig.boot()
        q.guest.setEligibility(.locked)
        q.env.copyElsewhere("while booting")
        q.rig.activate()
        q.rig.connect()
        q.settle()
        #expect(q.env.automaticReads.isEmpty)
        q.guest.setEligibility(.eligible)
        q.rig.pump()
        q.settle()
        #expect(q.sent == ["while booting"])
    }

    @Test func theCopyFromBeforeTheRunStaysWhenTheFirstLookIsLost() {
        let p = AutomaticPhone(up: false)
        p.env.copyElsewhere("before")
        // The application's first look, which is off the main thread, never comes.
        p.host.guestWillStart()
        p.host.guestDidBoot()
        p.rig.activate()
        p.rig.connect()
        p.settle()
        #expect(p.sent.isEmpty)
        #expect(p.env.automaticReads.isEmpty)
    }

    @Test func nothingIsReadWhileAwayUnlinkedPausedOrWithoutText() {
        let p = AutomaticPhone()
        p.leave()
        p.env.copyElsewhere("away")
        p.host.pasteboardLooked(count: p.env.changeCount, hasStrings: true)
        p.rig.wait(3_000)
        #expect(p.env.automaticReads.isEmpty)
        p.returnToFront()
        p.settle()
        #expect(p.sent == ["away"])

        p.host.linkLost()
        p.guest.disconnect()
        p.copyHere("unlinked")
        #expect(p.env.automaticReads.count == 1)
        p.rig.connect()
        p.settle()
        #expect(p.sent == ["away", "unlinked"])

        p.host.setGuestPaused(true)
        p.copyHere("paused")
        #expect(p.env.automaticReads.count == 2)
        p.host.setGuestPaused(false)
        p.settle()
        #expect(p.sent.last == "paused")

        p.env.copyNonText()
        p.settle()
        #expect(p.env.automaticReads.count == 3)
    }

    @Test func androidsCopyIsNeverReadBack() {
        let p = AutomaticPhone()
        p.guest.copy("a1")
        p.rig.pump()
        p.settle()
        #expect(p.env.text == "a1")
        #expect(p.env.automaticReads.isEmpty)
    }

    @Test func aWriteThatAnotherChangeFellIntoIsNotReadBack() {
        let p = AutomaticPhone()
        p.env.onWrite = { [env = p.env] _, _ in
            env.onWrite = nil
            env.copyElsewhere("intruder")
        }
        p.guest.copy("a1")
        p.rig.pump()
        p.settle()
        #expect(p.env.automaticReads.isEmpty)
        #expect(p.sent.isEmpty)
    }

    @Test func androidsNewerCopyWinsOverAReadThatBeganBeforeIt() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        // Android copies while the read is out; the report is applied before the text is sent.
        p.guest.copy("a1")
        p.rig.pump()
        p.finish()
        p.settle()
        #expect(p.guest.clip.body?.plain == "a1")
        #expect(p.env.text == "a1")
        #expect(p.sent.isEmpty)
    }

    @Test func aSecondCopyDuringTheReadDropsTheFirst() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        p.env.copyElsewhere("p2")
        p.finish()
        p.settle()
        #expect(p.sent == ["p2"])
    }

    @Test func textWaitingForTheLinkIsNotSentOnceItsCopyIsGone() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        p.host.linkLost()
        p.guest.disconnect()
        p.finish()
        p.env.copyElsewhere("p2")
        p.rig.connect()
        p.settle()
        #expect(p.sent == ["p2"])
    }

    @Test func androidCopiesWhileTheQuestionIsUpAndWins() {
        for (first, takesFront) in [(false, true), (true, true), (false, false)] {
            let p = AutomaticPhone(.ask)
            p.takesFront = takesFront
            p.copyHere("p1")
            p.poll()
            #expect(p.questionUp)
            p.guest.copy("a1")
            p.rig.pump()
            p.finish(allow: true, activeFirst: first)
            p.settle()
            #expect(p.guest.clip.body?.plain == "a1")
            #expect(p.env.text == "a1")
            #expect(p.sent.isEmpty)
            #expect(p.env.stops.isEmpty)
            #expect(p.env.askedReports == 1)
        }
    }

    @Test func theQuestionAnsweredYesSendsThatCopyAndTheRunReadsOn() {
        for (first, takesFront) in [(false, true), (true, true), (false, false)] {
            let p = AutomaticPhone(.ask)
            p.takesFront = takesFront
            p.copyHere("p1")
            p.poll()
            p.finish(allow: true, activeFirst: first)
            p.settle()
            #expect(p.sent == ["p1"])
            #expect(p.env.stops.isEmpty)
            #expect(p.env.askedReports == 1 && p.env.refusedReports == 0)
            #expect(p.env.allowedReports == 0)
            // The next copy is read too, with another question; Android's copies arrive.
            p.env.copyElsewhere("p2")
            p.settle()
            #expect(p.sent == ["p1", "p2"])
            #expect(p.env.automaticReads.count == 2)
            #expect(p.env.askedReports == 2)
            #expect(!p.host.pasteOfferDue())
            p.guest.copy("a1")
            p.rig.pump()
            p.settle()
            #expect(p.env.text == "a1")
        }
    }

    @Test func aRefusalEndsTheReadsAndOffersNothingForThatCopy() {
        for (takesFront, activeFirst) in [(true, false), (true, true), (false, false)] {
            let p = AutomaticPhone(.ask)
            p.takesFront = takesFront
            p.copyHere("p1")
            p.poll()
            p.finish(allow: false, activeFirst: activeFirst)
            p.settle()
            #expect(!p.questionUp, "iOS is not made to ask a second time")
            #expect(p.env.stops == [.refused])
            #expect(p.env.askedReports == 1 && p.env.refusedReports == 1)
            #expect(p.sent.isEmpty)
            #expect(!p.host.pasteOfferDue())
            p.guest.copy("a1")
            p.rig.pump()
            p.settle()
            #expect(p.env.text == "a1")
            // The run's next copy is the Paste control's.
            p.env.copyElsewhere("p2")
            p.settle()
            #expect(p.env.automaticReads.count == (takesFront ? 1 : 2), "no read after the refusal")
            #expect(p.host.pasteOfferDue())
        }
    }

    /// Where the question takes the front, coming back is enough to know the answer was the person's.
    @Test func aPhoneRefusalEndsTheReadsAtOnce() {
        for activeFirst in [false, true] {
            let p = AutomaticPhone(.ask)
            p.copyHere("p1")
            p.poll()
            p.finish(allow: false, activeFirst: activeFirst)
            #expect(p.env.stops == [.refused] && p.env.refusedReports == 1, "\(activeFirst)")
            #expect(p.env.automaticReads.count == 1, "\(activeFirst)")
            p.leave()
            p.returnToFront()
            #expect(p.env.refusedReports == 1, "told once")
        }
    }

    /// A tablet answers the next read soon enough with nothing, and one after it was away asks again.
    @Test func aTabletLooksAgainSoonAndNotAfterALeave() {
        let soon = AutomaticPhone(.ask)
        soon.takesFront = false
        soon.copyHere("p1")
        soon.poll()
        soon.finish(allow: false)
        #expect(soon.env.stops.isEmpty)
        soon.rig.wait(700)
        soon.look()
        #expect(soon.env.automaticReads.count == 2 && !soon.questionUp)
        soon.finish()
        #expect(soon.env.stops == [.refused])

        let left = AutomaticPhone(.ask)
        left.takesFront = false
        left.copyHere("p1")
        left.poll()
        left.finish(allow: false)
        left.leave()
        left.returnToFront()
        left.settle()
        #expect(left.env.automaticReads.count == 1 && !left.questionUp)
        #expect(left.env.stops.isEmpty && left.env.refusedReports == 0)
        #expect(left.host.pasteOfferDue(), "the card has the copy that was not read again")
        #expect((left.host.nextWake ?? .max) > left.env.now, "no wake is left that does nothing")
    }

    /// Deny is told by two looks, whatever the application did between them.
    @Test func aLeaveBetweenTheTwoLooksOfDenyChangesNothing() {
        let p = AutomaticPhone(.deny)
        p.copyHere("p1")
        p.poll()
        p.finish()
        p.leave()
        p.returnToFront()
        p.settle()
        #expect(p.env.stops == [.denied])
    }

    /// The application's look asks for the kind only of a count that is not settled, and one it started on return,
    /// while the read was out, ends after that read.
    @Test func aLookStartedWhileTheReadWasOutFindsItsText() throws {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        let open = try #require(p.take())
        p.leave()
        p.guest.holdEchoes = true
        p.host.didBecomeActive()
        p.rig.pump()
        let asked = p.host.settledCounts?.contains(open.count) == false
        p.host.automaticReadFinished(number: open.number, read: p.env.read(count: open.count))
        p.host.pasteboardLooked(count: open.count, hasStrings: asked)
        p.guest.holdEchoes = false
        p.rig.releaseEchoes()
        p.rig.pump()
        #expect(p.sent == ["p1"])
    }

    /// The text waits for a look that finds one at its count: iOS stops giving a copy out after a while, and says no
    /// longer that there is one.
    @Test func aHeldTextGoesOnlyWhileALookFindsOne() throws {
        for stillThere in [true, false] {
            let p = AutomaticPhone()
            p.copyHere("p1")
            p.poll()
            let open = try #require(p.take())
            p.leave()
            p.host.automaticReadFinished(number: open.number, read: p.env.read(count: open.count))
            p.rig.wait(2_000)
            p.host.didBecomeActive()
            p.rig.pump()
            #expect(p.sent.isEmpty, "no look yet")
            // As the application's look does, which asks for no kind where the count is settled.
            let asked = p.host.settledCounts?.contains(open.count) == false
            p.host.pasteboardLooked(count: open.count, hasStrings: asked && stillThere)
            p.rig.pump()
            #expect(p.sent == (stillThere ? ["p1"] : []), "\(stillThere)")
            #expect(p.env.automaticReads.count == 1, "\(stillThere)")
        }
    }

    @Test func onlyTheReadsTimeTellsAnAskedOne() {
        #expect(!ClipboardHost.iOSAsked(took: 500, background: false))
        #expect(ClipboardHost.iOSAsked(took: 501, background: false))
        #expect(!ClipboardHost.iOSAsked(took: 5_000, background: true))
    }

    /// Universal Clipboard can take a silent read this long: its text goes, and it is taken for a question, which at
    /// worst brings one needless hint.
    @Test func aSlowReadIsTakenForAnAskedOne() {
        for milliseconds: Int64 in [500, 600] {
            let p = AutomaticPhone()
            p.copyHere("p1")
            p.poll()
            p.rig.wait(milliseconds)
            p.finish()
            p.settle()
            #expect(p.sent == ["p1"])
            #expect(p.env.stops.isEmpty)
            #expect(p.env.askedReports == (milliseconds > 500 ? 1 : 0))
            #expect(p.env.allowedReports == 0)
        }
    }

    @Test func aReadThatLostTheFrontOrRanIntoTheBackgroundStopsNothing() {
        for background in [false, true] {
            let p = AutomaticPhone()
            p.copyHere("p1")
            p.poll()
            p.rig.wait(100)
            p.leave()
            if background {
                p.host.didEnterBackground()
                p.rig.wait(2_000)
            }
            p.finish()
            p.returnToFront()
            p.settle()
            #expect(p.env.stops.isEmpty)
            #expect(p.sent == ["p1"])
        }
    }

    @Test func aReadThatEndsEmptyAfterALossOfFrontIsReadAgain() {
        for background in [false, true] {
            let p = AutomaticPhone(.deny)
            p.copyHere("p1")
            p.poll()
            p.rig.wait(100)
            p.leave()
            if background {
                p.host.didEnterBackground()
                p.rig.wait(2_000)
            }
            p.finish()
            p.setting = .allow
            p.returnToFront()
            p.settle()
            #expect(p.sent == ["p1"])
            #expect(p.env.stops.isEmpty)
        }
    }

    @Test func anEmptyReadThatLostTheFrontDoesNotCountTowardsDeny() {
        let p = AutomaticPhone(.deny)
        p.copyHere("p1")
        p.poll()
        p.rig.wait(100)
        p.leave()
        p.finish()
        p.returnToFront()
        p.settle()
        #expect(p.env.stops == [.denied])
        #expect(p.env.automaticReads.count == 3, "the read again, then the two looks Deny needs")
    }

    @Test func nothingIsReadBeforeTheApplicationIsActive() {
        let rig = ClipboardRig(automatic: true)
        rig.boot()
        rig.connect()
        rig.env.copyElsewhere("p1")
        rig.look()
        rig.wait(5_000)
        #expect(rig.env.automaticReads.isEmpty)
        rig.activate()
        rig.look()
        rig.wait(5_000)
        #expect(rig.env.automaticReads.count == 1)
    }

    @Test func denyNeedsTwoLooksAtAFreshCopy() {
        let p = AutomaticPhone(.deny)
        p.copyHere("p1")
        p.poll()
        p.finish()
        #expect(p.env.stops.isEmpty)
        #expect(p.env.automaticReads.count == 1)
        p.settle()
        #expect(p.env.stops == [.denied])
        #expect(p.env.automaticReads.count == 2)
        #expect(p.host.pasteOfferDue())
        #expect(p.sent.isEmpty)
    }

    @Test func comingBackFromSettingsReadsTheCopyAgain() {
        let p = AutomaticPhone(.deny)
        p.copyHere("p1")
        p.settle()
        #expect(p.env.stops == [.denied])
        p.leave()
        p.setting = .allow
        p.returnToFront()
        #expect(p.env.automaticReads.count == 2)
        p.host.resumeAutomaticReads()
        p.settle()
        #expect(p.sent == ["p1"])
        #expect(p.host.readStop == nil)
    }

    @Test func aCopyThatWentIsNotReadAgainAfterSettings() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.settle()
        p.setting = .deny
        p.copyHere("p2")
        p.settle()
        #expect(p.env.stops == [.denied])
        p.env.copyElsewhere("p3")
        p.rig.wait(10)
        p.look()
        let reads = p.env.automaticReads.count
        p.host.resumeAutomaticReads()
        p.setting = .allow
        p.settle()
        #expect(p.env.automaticReads.count == reads + 1)
        #expect(p.sent == ["p1", "p3"])
    }

    @Test func theCopyAllowedOnceIsNotSentAgain() {
        let p = AutomaticPhone(.ask)
        p.copyHere("p1")
        p.poll()
        p.finish()
        #expect(p.env.stops.isEmpty)
        p.leave()
        p.returnToFront()
        p.setting = .allow
        p.settle()
        #expect(p.sent == ["p1"])
        #expect(p.env.automaticReads.count == 1)
    }

    @Test func beforeIosHasAskedAnEmptyAnswerSaysNothingOfTheSetting() {
        let p = AutomaticPhone(.deny)
        p.env.iOSHasAsked = false
        p.copyHere("p1")
        p.settle()
        #expect(p.env.stops.isEmpty)
        #expect(p.env.automaticReads.count == 1)
        #expect(p.host.pasteOfferDue())
        #expect(p.env.askedReports == 0)
        // Once iOS has asked, the same answer counts.
        p.env.iOSHasAsked = true
        p.copyHere("p2")
        p.settle()
        #expect(p.env.stops == [.denied])
    }

    @Test func anOldCopyThatReadsNilSaysNothingOfTheSetting() {
        // A slow answer of it is looked at once more, and says nothing either.
        for slow in [false, true] {
            let p = AutomaticPhone(.deny)
            p.leave()
            p.env.tick(700_000)
            p.env.copyElsewhere("p1")
            p.returnToFront()
            if slow {
                p.poll()
                p.rig.wait(1_000)
                p.finish()
            }
            p.settle()
            #expect(p.env.stops.isEmpty, "\(slow)")
            #expect(p.env.automaticReads.count == (slow ? 2 : 1), "\(slow)")
            #expect(p.host.pasteOfferDue(), "\(slow)")
        }
    }

    @Test func aSecondLookAtATextThatWentSaysNothing() throws {
        let p = AutomaticPhone(.deny)
        p.copyHere("p1")
        p.poll()
        p.rig.wait(1_000)
        p.finish()
        p.rig.wait(ClipboardHost.AutomaticLimits.secondLookAfterSlow)
        p.look()
        p.poll()
        let again = try #require(p.take())
        p.host.automaticReadFinished(
            number: again.number, read: ClipboardRead(count: again.count, hasStrings: false, body: nil, took: 10))
        #expect(p.env.stops.isEmpty && p.env.refusedReports == 0)
    }

    /// While the pasteboard is being written no text read before is sent: the write may take its copy's place.
    @Test func aTextReadWaitsForTheWriteUnderWay() throws {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        let open = try #require(p.take())
        p.env.holds = true
        p.guest.copy("a1")
        p.rig.pump()
        p.rig.wait(600)
        p.host.automaticReadFinished(number: open.number, read: p.env.read(count: open.count))
        p.rig.pump()
        #expect(p.guest.setIDs.isEmpty, "the text waits")
        p.env.holds = false
        p.env.answer()
        p.settle()
        #expect(p.guest.setIDs.isEmpty && p.env.text == "a1")
    }

    @Test func noCopyIsReadWhileAWriteIsUnderWay() {
        let p = AutomaticPhone()
        p.env.holds = true
        p.guest.copy("a1")
        p.rig.pump()
        p.rig.wait(600)
        p.env.copyElsewhere("p1")
        p.rig.look()
        p.rig.wait(10)
        #expect(p.env.automaticReads.isEmpty)
        p.env.holds = false
        p.env.answer()
        p.settle()
        #expect(p.sent == ["p1"])
    }

    /// The time of one answer does not tell a refused question from a fetch that failed late: the second look does.
    @Test func anEmptyAnswerThatTookLongIsLookedAtAgain() {
        for then in ["at once", "late", "text"] {
            let p = AutomaticPhone(.deny)
            p.copyHere("p1")
            p.poll()
            p.rig.wait(1_000)
            p.finish()
            #expect(p.env.stops.isEmpty && p.env.askedReports == 0, "\(then)")
            #expect(!p.host.pasteOfferDue(), "\(then)")
            if then == "text" { p.setting = .allow }
            p.rig.wait(ClipboardHost.AutomaticLimits.secondLookAfterSlow)
            p.look()
            p.poll()
            if then == "late" { p.rig.wait(1_000) }
            p.finish()
            p.settle()
            #expect(p.env.automaticReads.count == 2, "\(then)")
            switch then {
            case "at once":
                #expect(p.env.stops == [.refused] && p.env.refusedReports == 1)
                #expect(!p.host.pasteOfferDue())
            case "late":
                #expect(p.env.stops.isEmpty && p.env.askedReports == 0)
                #expect(p.host.pasteOfferDue())
            default:
                #expect(p.env.stops.isEmpty && p.env.askedReports == 0 && p.sent == ["p1"])
                #expect(p.env.allowedReports == 0 && !p.host.pasteOfferDue())
            }
        }
    }

    /// Home during iOS's question ends it with no answer of the person's: that copy is read afresh on return.
    @Test func anEmptyAnswerAroundLeavingIsNoRefusal() throws {
        for answerFirst in [true, false] {
            let p = AutomaticPhone(.ask)
            p.copyHere("p1")
            p.poll()
            p.rig.wait(2_000)
            let open = try #require(p.take())
            let read = p.env.read(count: open.count, gives: false)
            if answerFirst {
                p.host.automaticReadFinished(number: open.number, read: read)
                p.host.didEnterBackground()
            } else {
                p.host.didEnterBackground()
                p.host.automaticReadFinished(number: open.number, read: read)
            }
            p.env.holds = false
            p.env.answer()
            p.rig.wait(10_000)
            p.returnToFront()
            p.poll()
            #expect(p.env.automaticReads.count == 2 && p.questionUp, "\(answerFirst)")
            #expect(p.env.stops.isEmpty && p.env.askedReports == 0, "\(answerFirst)")
        }
    }

    /// The copy is read afresh after such a leave: a quick empty answer of that read is no refusal yet.
    @Test func anEmptyAnswerAroundLeavingLeavesNoSecondLook() throws {
        let p = AutomaticPhone(.ask)
        p.copyHere("p1")
        p.poll()
        p.rig.wait(2_000)
        let open = try #require(p.take())
        p.host.automaticReadFinished(number: open.number, read: p.env.read(count: open.count, gives: false))
        p.host.didEnterBackground()
        p.env.holds = false
        p.env.answer()
        p.setting = .deny
        p.rig.wait(10_000)
        p.returnToFront()
        p.poll()
        p.finish()
        #expect(p.env.automaticReads.count == 2)
        #expect(p.env.stops.isEmpty && p.env.askedReports == 0)
    }

    @Test func aCopyOverTheLimitSaysItFailedAndIsNotSent() {
        let p = AutomaticPhone()
        p.copyHere(String(repeating: "x", count: ClipboardProtocol.maximumUTF16 + 1))
        p.settle()
        #expect(p.sent.isEmpty)
        #expect(p.env.failures == 1)
        #expect(p.env.automaticReads.count == 1)
        #expect(!p.host.pasteOfferDue())
    }

    @Test func theCardOffersOnlyACopyThatCouldNotGo() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        #expect(!p.host.pasteOfferDue())
        p.settle()
        #expect(!p.host.pasteOfferDue())
        // Nor is one that waits to go.
        p.host.setGuestPaused(true)
        p.copyHere("waits")
        #expect(!p.host.pasteOfferDue())
        p.host.setGuestPaused(false)
        p.settle()

        // Android refuses it for good, so the card has it once.
        p.guest.refuseSets = .ineligible
        p.copyHere("p2")
        p.settle()
        #expect(p.env.automaticReads.count == 3)
        #expect(p.host.pasteOfferDue())
        #expect(!p.host.pasteOfferDue())
        #expect(p.sent == ["p1", "waits"])
    }

    @Test func aRefusalForALockedAndroidReadsTheCopyAgainOnce() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        p.guest.refuseSets = .locked
        p.finish()
        #expect(p.sent.isEmpty)
        #expect(p.env.automaticReads.count == 2)
        p.guest.refuseSets = nil
        p.settle()
        #expect(p.sent == ["p1"])
    }

    @Test func aLostAnswerDoesNotRepeatTheCopy() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        guard let open = p.open else {
            Issue.record("no read")
            return
        }
        p.host.automaticReadFinished(number: open.number, read: p.env.read(count: open.count))
        // Android applies it; the answer is lost with the link.
        for frame in p.env.drainSent() { p.guest.receive(frame) }
        p.host.linkLost()
        p.guest.disconnect()
        p.rig.connect()
        p.settle()
        #expect(p.sent == ["p1"])
        #expect(p.env.automaticReads.count == 1)
    }

    @Test func aTextLostWithTheLinkBeforeAndroidHadItIsSentAgain() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        guard let open = p.open else {
            Issue.record("no read")
            return
        }
        p.host.automaticReadFinished(number: open.number, read: p.env.read(count: open.count))
        _ = p.env.drainSent()
        p.host.linkLost()
        p.guest.disconnect()
        p.rig.connect()
        p.settle()
        #expect(p.sent == ["p1"])
        #expect(p.env.automaticReads.count == 2)
    }

    @Test func aReadOutlivesALostConnectionInTheSameSession() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        p.host.linkLost()
        p.guest.disconnect()
        p.finish()
        #expect(p.sent.isEmpty)
        p.rig.connect()
        p.settle()
        #expect(p.sent == ["p1"])
        #expect(p.env.automaticReads.count == 1)
    }

    @Test func aReadFromAnOlderSessionIsNotSentIntoTheNewOne() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        p.host.linkLost()
        p.guest.disconnect()
        p.guest.restartMonitor()
        p.finish()
        p.rig.connect()
        p.settle()
        // The copy is read again, against what the new session has.
        #expect(p.sent == ["p1"])
        #expect(p.env.automaticReads.count == 2)
    }

    @Test func aRestartOfAndroidDropsWhatWasRead() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        p.host.guestDidStop()
        p.guest.restartMonitor()
        p.finish()
        // The answer to a read of the old Android is not kept.
        #expect(p.host.automaticText == nil)
        #expect(p.sent.isEmpty)
        #expect(p.env.automaticReads.count == 1)

        let held = AutomaticPhone()
        held.copyHere("p1")
        held.poll()
        held.host.linkLost()
        held.guest.disconnect()
        held.finish()
        #expect(held.host.automaticText != nil)
        held.host.guestDidStop()
        #expect(held.host.automaticText == nil)
    }

    @Test func anOutstandingReadIsNeverDoubled() {
        let p = AutomaticPhone()
        p.copyHere("p1")
        p.poll()
        p.host.guestDidStop()
        p.guest.restartMonitor()
        p.rig.boot()
        p.rig.connect()
        p.copyHere("p2")
        // The first read's answer is still to come.
        #expect(p.env.automaticReads.count == 1)
        p.finish()
        p.settle()
        #expect(p.env.automaticReads.count == 2)
        #expect(p.sent == ["p2"])
    }

    // MARK: Random runs

    private struct Random {
        var state: UInt64
        mutating func below(_ n: Int) -> Int {
            state &+= 0x9E37_79B9_7F4A_7C15
            var v = state
            v = (v ^ (v >> 30)) &* 0xBF58_476D_1CE4_E5B9
            v = (v ^ (v >> 27)) &* 0x94D0_49BB_1331_11EB
            return Int((v ^ (v >> 31)) % UInt64(n))
        }
    }

    /// Copies one after another with everything up: whatever is in flight, the last copy is on both sides at rest,
    /// nothing is sent twice and Android never gets its own text back.
    private func calm(seed: UInt64) -> String? {
        var g = Random(state: seed)
        let p = AutomaticPhone()
        var n = 0
        var last = ""
        for _ in 0..<30 {
            switch g.below(12) {
            case 0, 1, 2:
                n += 1
                last = "p\(n)"
                p.env.copyElsewhere(last)
            case 3, 4, 5:
                n += 1
                last = "a\(n)"
                p.guest.copy(last)
                p.rig.pump()
            case 6, 7:
                p.finish()
            case 8:
                p.rig.wait(Int64(g.below(900)))
            case 9:
                // The person looks away and back, or iOS does while a read is out.
                p.leave()
                if g.below(2) == 0 {
                    n += 1
                    last = "a\(n)"
                    p.guest.copy(last)
                    p.rig.pump()
                }
                if g.below(3) == 0 { p.finish() }
                p.rig.wait(Int64(g.below(900)))
                p.returnToFront()
            case 10:
                if g.below(2) == 0 {
                    p.host.linkLost()
                    p.guest.disconnect()
                    if g.below(3) == 0 { p.finish() }
                    p.rig.connect()
                }
            default:
                p.rig.pump()
            }
            p.env.tick(40)
            p.host.advance()
            p.rig.pump()
            p.look()
            p.poll()
        }
        p.settle()
        p.settle()
        if p.host.readStop != nil { return nil }
        let applied = p.sent
        if applied.contains(where: { $0.hasPrefix("a") }) { return "Android got its own text back: \(applied)" }
        if Set(applied).count != applied.count { return "sent twice: \(applied)" }
        if !last.isEmpty, p.env.text != last || p.guest.clip.body?.plain != last {
            return "last \(last), here \(p.env.text ?? "-"), Android \(p.guest.clip.body?.plain ?? "-")"
        }
        return nil
    }

    /// Boot, lock, restart, lost links, overlapping copies and held answers, under each setting.
    private func random(seed: UInt64, setting: PasteSetting) -> String? {
        var g = Random(state: seed)
        let p = AutomaticPhone(setting)
        let env = p.env
        let host = p.host
        let guest = p.guest
        var broken: String?
        env.onWriteAsked = { [weak host] in
            if let host, host.phase != .live { broken = "a write while \(host.phase)" }
        }
        env.onAutomaticRead = { [weak host, weak p] in
            guard let host, let p else { return }
            if host.phase != .live || host.guestElig != .eligible || host.link != .open {
                broken = "a read while \(host.phase) \(host.guestElig)"
            }
            if p.open != nil { broken = "two reads outstanding" }
            if host.readStop != nil { broken = "a read after the stop" }
        }
        var n = 0
        var last = ""
        var lastAtRest = false
        func atRest() -> Bool {
            host.phase == .live && host.link == .open && host.guestElig == .eligible && guest.elig == .eligible
                && !host.automaticBusy && host.set == nil && host.pendingWrite == nil && host.held == nil
                && !host.guestPaused && host.readStop == nil
        }
        for _ in 0..<120 {
            switch g.below(24) {
            case 0, 1, 2:
                n += 1
                lastAtRest = atRest()
                last = "p\(n)"
                env.copyElsewhere(last)
            case 3, 4, 5:
                n += 1
                if guest.elig == .eligible { lastAtRest = atRest() }
                guest.copy("a\(n)", sensitive: g.below(4) == 0)
                if guest.elig == .eligible { last = "a\(n)" }
                if g.below(2) == 0 { p.rig.pump() }
            case 6:
                if g.below(2) == 0 {
                    env.copyNonText()
                } else {
                    env.clearElsewhere()
                }
            case 7:
                if g.below(2) == 0 {
                    guest.copyOther()
                } else {
                    guest.clearClip()
                }
                p.rig.pump()
            case 8, 9:
                guest.setEligibility([.locked, .setup, .eligible, .eligible][g.below(4)])
                p.rig.pump()
            case 10:
                guest.startUserSwitch()
                p.rig.pump()
                host.linkLost()
                guest.disconnect()
            case 11:
                guest.restartMonitor()
                host.linkLost()
            case 12:
                host.linkLost()
                guest.disconnect()
            case 13, 14:
                if host.link == .backoff {
                    if guest.elig == .switching { guest.finishUserSwitch() }
                    p.rig.connect()
                }
            case 15:
                if !p.questionUp {
                    p.leave()
                    if g.below(2) == 0 { host.didEnterBackground() }
                }
            case 16, 17:
                if !p.questionUp { p.returnToFront() }
            case 18:
                guest.holdEchoes.toggle()
                if !guest.holdEchoes { p.rig.releaseEchoes() }
            case 19, 20:
                p.finish(allow: g.below(2) == 0, activeFirst: g.below(2) == 0)
            case 21:
                p.rig.wait(Int64(g.below(2_500)))
            case 22:
                if !p.questionUp { host.setGuestPaused(g.below(2) == 0) }
            default:
                p.rig.pump()
            }
            env.tick(40)
            host.advance()
            p.look()
            p.poll()
        }
        // Rest.
        host.setGuestPaused(false)
        guest.holdEchoes = false
        p.rig.releaseEchoes()
        p.finish()
        if guest.elig == .switching { guest.finishUserSwitch() }
        guest.setEligibility(.eligible)
        p.rig.pump()
        if host.link != .open { p.rig.wait(40_000) }
        if host.link == .backoff { p.rig.connect() }
        p.returnToFront()
        p.settle(20_000)
        p.settle(20_000)
        if let broken { return broken }
        if host.set != nil || host.automaticRead != nil || host.automaticText != nil || host.held != nil {
            return "something is open at rest"
        }
        if host.link != .open || host.phase != .live { return "not up at rest" }
        let applied = p.sent
        if applied.contains(where: { $0.hasPrefix("a") }) { return "Android got its own text back: \(applied)" }
        if Set(applied).count != applied.count { return "sent twice: \(applied)" }
        if setting != .allow, env.stops.count > 1 { return "\(env.stops.count) notices" }
        if setting == .allow, !env.stops.isEmpty { return "the reads ended under Allow: \(env.stops)" }
        // The two sides agree when both hold text that may cross.
        if setting == .allow, case .text(let body) = env.item, guest.clip.state == .text, guest.clipMadeEligible,
            !guest.clip.sensitive
        {
            if body.plain != guest.clip.body?.plain, host.seenCount != host.offerBaseline {
                return "at rest: here \(body.plain), Android \(guest.clip.body?.plain ?? "-"), last \(last)"
            }
            if body.plain != last, lastAtRest { return "the last copy, made at rest, lost: \(body.plain), \(last)" }
        }
        return nil
    }

    @Test func calmRunsEndWithTheLastCopyOnBothSides() {
        var failures: [String] = []
        for seed in UInt64(1)...600 {
            if let bad = calm(seed: seed) { failures.append("\(seed): \(bad)") }
        }
        #expect(failures.isEmpty, "\(failures.count) runs, first \(failures.prefix(3))")
    }

    @Test(arguments: [PasteSetting.allow, .ask, .deny])
    func randomRunsKeepTheRules(setting: PasteSetting) {
        var failures: [String] = []
        for seed in UInt64(1)...400 {
            if let bad = random(seed: seed, setting: setting) { failures.append("\(seed): \(bad)") }
        }
        #expect(failures.isEmpty, "\(failures.count) runs, first \(failures.prefix(3))")
    }
}

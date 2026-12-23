// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Testing
@testable import Andarium

/// The glue of the copies that go to Android by themselves: the looks feed the machine, a new copy is read once on the
/// read runner, what iOS shows reaches the slots, and the run's end drops a read under way. Each read ends when the
/// test says so.
@MainActor
struct ClipboardAutomaticSyncTests {
    private func rig(automatic: Bool = true) -> SyncRig {
        let rig = SyncRig(automatic: automatic)
        rig.bringUp()
        return rig
    }

    /// The person copies on the device, and the next poll looks.
    private func copy(_ text: String, on rig: SyncRig) {
        rig.pasteboard.copyOnDevice(text)
        rig.sync.checkOffer()
    }

    private func end(_ rig: SyncRig) {
        rig.reads.finish()
        rig.pasteboard.readTakes = 0
        rig.pump()
    }

    private func body(_ text: String) -> ClipboardFrame.Body { ClipboardFrame.Body(plain: text) }

    /// iOS's question takes the front and gives it back when the person answers, `after` milliseconds later, and
    /// the read under way takes that long.
    private func iosAsks(_ rig: SyncRig, after milliseconds: Int64) {
        rig.sync.willResignActive()
        rig.pasteboard.readTakes = milliseconds
        rig.sync.didBecomeActive()
        // The connection answers at once, long before the read is told: its time passes while the question is up.
        rig.pump()
    }

    @Test func aCopyOnTheDeviceIsReadOnceAndGoesToAndroidWithNoCard() {
        let rig = rig()
        copy("hello", on: rig)
        #expect(rig.reads.count == 1)
        end(rig)
        #expect(rig.guest.appliedSets == [body("hello")])
        rig.sync.checkOffer()
        #expect(rig.reads.started == 1, "one read for one copy")
        #expect(rig.pasteboard.contentReads == 1)
        #expect(rig.offers == 0 && rig.stops.isEmpty && rig.allowedReports == 0 && rig.askedReports == 0)
    }

    @Test func aCopyThatComesWhileAReadIsUnderWayIsReadAfterIt() {
        let rig = rig()
        copy("first", on: rig)
        copy("second", on: rig)
        #expect(rig.reads.count == 1, "one read at a time")
        end(rig)
        #expect(rig.guest.appliedSets.isEmpty, "the pasteboard moved: the first read gives nothing")
        #expect(rig.reads.count == 1)
        end(rig)
        #expect(rig.guest.appliedSets == [body("second")])
    }

    @Test func theEndOfTheRunDropsAReadUnderWay() {
        let rig = rig()
        copy("late", on: rig)
        rig.sync.guestDidStop()
        rig.sync.stop()
        end(rig)
        #expect(rig.guest.appliedSets.isEmpty)
        #expect(rig.stops.isEmpty)
    }

    @Test func aRunWithTheSwitchOffReadsNothingAndOffersTheCard() {
        let rig = rig(automatic: false)
        copy("plain", on: rig)
        #expect(rig.reads.isEmpty && rig.pasteboard.contentReads == 0)
        #expect(rig.offers == 1)
    }

    @Test func theLooksGoOnWhileNoCardCanBeShown() {
        let rig = rig()
        rig.canOffer = false
        copy("hidden", on: rig)
        #expect(rig.reads.count == 1)
    }

    @Test func beforeIosHasAskedAnEmptyAnswerEndsNothing() {
        let rig = rig()
        rig.iOSHasAsked = false
        rig.pasteboard.withholds = true
        copy("old", on: rig)
        end(rig)
        rig.wait(2_000)
        #expect(rig.reads.isEmpty && rig.stops.isEmpty)
        #expect(rig.offers == 1, "the card offers the copy that could not go")
    }

    @Test func aSettingThatDeniesEndsTheReadsAfterTwoLooksAndTheCardOffersTheCopy() {
        let rig = rig()
        rig.pasteboard.withholds = true
        copy("secret", on: rig)
        end(rig)
        #expect(rig.stops.isEmpty, "one empty answer is not enough")
        rig.wait(2_000)
        #expect(rig.reads.count == 1)
        end(rig)
        #expect(rig.stops == [true] && rig.stopReasons == [.denied])
        #expect(rig.offers == 1, "the card offers the copy that could not go")
        #expect(rig.guest.appliedSets.isEmpty)
        copy("after", on: rig)
        #expect(rig.reads.started == 2, "the run reads no more by itself")
        #expect(rig.offers == 2)
    }

    @Test func aQuestionAnsweredAllowSendsThatCopyAndTheRunReadsOn() {
        let rig = rig()
        copy("asked", on: rig)
        iosAsks(rig, after: 2_000)
        end(rig)
        #expect(rig.guest.appliedSets == [body("asked")])
        #expect(rig.stops.isEmpty && rig.askedReports == 1)
        copy("next", on: rig)
        #expect(rig.reads.started == 2)
    }

    @Test func aQuestionAnsweredDontAllowEndsTheReadsWithNoCardForThatCopy() {
        let rig = rig()
        rig.pasteboard.withholds = true
        copy("refused", on: rig)
        iosAsks(rig, after: 2_000)
        end(rig)
        #expect(rig.stops == [true] && rig.stopReasons == [.refused] && rig.askedReports == 1)
        rig.wait(2_000)
        #expect(rig.reads.started == 1, "iOS is not made to ask a second time")
        #expect(rig.offers == 0)
        #expect(rig.guest.appliedSets.isEmpty)
    }

    /// A tablet's question takes no front: the copy is read once more, soon.
    @Test func aSlowEmptyReadWithTheFrontKeptIsReadOnceMore() {
        let rig = rig()
        rig.pasteboard.withholds = true
        copy("refused", on: rig)
        rig.pasteboard.readTakes = 2_000
        end(rig)
        #expect(rig.stops.isEmpty && rig.askedReports == 0 && rig.offers == 0, "one slow empty answer is no refusal")
        rig.wait(700)
        #expect(rig.reads.count == 1)
        end(rig)
        #expect(rig.stops == [true] && rig.stopReasons == [.refused] && rig.askedReports == 1)
        #expect(rig.offers == 0 && rig.guest.appliedSets.isEmpty)
    }

    /// A call or Control Center during a read is no question: nothing is said of the setting and the copy is read
    /// again.
    @Test func aReadThatEndsInTheBackgroundSaysNothingOfTheSetting() {
        let rig = rig()
        copy("interrupted", on: rig)
        rig.pasteboard.withholds = true
        rig.sync.willResignActive()
        rig.sync.didEnterBackground()
        end(rig)
        #expect(rig.stops.isEmpty)
        rig.pasteboard.withholds = false
        rig.sync.didBecomeActive()
        rig.sync.checkOffer()
        rig.pump()  // the mark that the return waits for
        #expect(rig.reads.count == 1)
        end(rig)
        #expect(rig.guest.appliedSets == [body("interrupted")])
    }

    @Test func theReadsGoOnAfterSettingsAndASecondEndIsNotTheFirst() {
        let rig = rig()
        rig.pasteboard.withholds = true
        copy("secret", on: rig)
        end(rig)
        rig.wait(2_000)
        end(rig)
        #expect(rig.stops == [true])

        rig.sync.resumeReadsOnReturn()
        rig.pasteboard.withholds = false
        rig.sync.willResignActive()
        rig.sync.didEnterBackground()
        rig.sync.didBecomeActive()
        rig.pump()
        #expect(rig.reads.count == 1, "the copy that could not go is read again")
        end(rig)
        #expect(rig.guest.appliedSets == [body("secret")])

        rig.pasteboard.withholds = true
        copy("again", on: rig)
        end(rig)
        rig.wait(2_000)
        end(rig)
        #expect(rig.stops == [true, false])
    }

    @Test func aSilentReadOfACopyFoundOnReturnShowsThatIosAllowsTheReads() {
        let rig = rig()
        rig.sync.willResignActive()
        rig.pasteboard.copyOnDevice("from elsewhere")
        rig.sync.didBecomeActive()
        rig.pump()
        #expect(rig.reads.count == 1)
        end(rig)
        #expect(rig.allowedReports == 1)
        #expect(rig.guest.appliedSets == [body("from elsewhere")])
    }

    /// The read is timed where it is made: what keeps the main thread from hearing of it says nothing of iOS.
    @Test func aBusyMainThreadDoesNotTurnAReadIntoAnAskedOne() {
        let rig = rig()
        copy("quick", on: rig)
        rig.clock.now += 5_000
        end(rig)
        #expect(rig.askedReports == 0 && rig.guest.appliedSets == [body("quick")])
    }

    /// A read that is slow under a setting that allows it, and gives nothing: nothing is said of the setting, and the
    /// copy is read again.
    @Test func aSlowReadThatGivesNothingEndsNothing() {
        let rig = rig()
        rig.pasteboard.withholds = true
        copy("slow", on: rig)
        rig.pasteboard.readTakes = 1_000
        end(rig)
        #expect(rig.stops.isEmpty && rig.askedReports == 0 && rig.offers == 0)
        rig.pasteboard.withholds = false
        rig.wait(2_000)
        end(rig)
        #expect(rig.stops.isEmpty && rig.askedReports == 0)
        #expect(rig.guest.appliedSets == [body("slow")])
    }

    // MARK: The writes

    /// A write is made only over what the application saw there, or over nothing, and keeps a sensitive text no
    /// longer for having waited.
    @Test func aWriteKeepsWhatCameSinceAndALateOneKeepsItsDeadline() {
        let pasteboard = FakeDevicePasteboard()
        pasteboard.copyOnDevice("seen")
        let seen = pasteboard.count
        pasteboard.copyOnDevice("newer")
        let now = ContinuousClock.now
        func write(
            _ options: ClipboardWriteOptions, expecting: Int?, asked: ContinuousClock.Instant = .now,
            wanted: Bool = true
        ) -> ClipboardChange? {
            PasteboardCall.write(
                body("android"), options: options, expecting: expecting, asked: asked, at: pasteboard,
                wanted: { wanted })
        }
        #expect(write(.none, expecting: seen) == nil, "another copy is there")
        #expect(write(.none, expecting: pasteboard.count, wanted: false) == nil, "the application left")
        #expect(write(.sensitive, expecting: nil, asked: now - .seconds(121)) == nil, "its time is over")
        #expect(pasteboard.text == "newer" && pasteboard.writes.isEmpty)
        let count = pasteboard.count
        #expect(
            write(.sensitive, expecting: count, asked: now - .seconds(20)) == .init(before: count, after: count + 1))
        let lifetime = pasteboard.writes.last?.options.expiresAfterMilliseconds ?? 0
        #expect(lifetime > 90_000 && lifetime <= 100_000)
        pasteboard.clear()
        #expect(write(.none, expecting: seen) != nil, "nothing is there to keep")
        let cleared = pasteboard.clears
        #expect(PasteboardCall.clear(expecting: seen, at: pasteboard, wanted: { true }) == nil)
        #expect(PasteboardCall.clear(expecting: pasteboard.count, at: pasteboard, wanted: { false }) == nil)
        #expect(pasteboard.clears == cleared)
        #expect(PasteboardCall.clear(expecting: pasteboard.count, at: pasteboard, wanted: { true }) != nil)
    }

    // MARK: The read

    /// The read gives the text of the copy that was counted, or what stood in its place.
    @Test func theReadTakesTheCountedCopyOnly() {
        let pasteboard = FakeDevicePasteboard()
        pasteboard.copyOnDevice("one")
        let taken = PasteboardRead.take(at: pasteboard, count: pasteboard.count, clock: { 0 })
        #expect(taken == ClipboardRead(count: pasteboard.count, hasStrings: true, body: body("one")))
        let stale = PasteboardRead.take(at: pasteboard, count: pasteboard.count - 1, clock: { 0 })
        #expect(stale == ClipboardRead(count: pasteboard.count, hasStrings: true, body: nil))
        #expect(pasteboard.contentReads == 1, "a stale count is not read")
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

// Where VoiceOver's focus goes as Settings closes over the key bar (`KeyBarFocusReturn`): asked for once the
// sheet is gone, asked once, ended by any landing and by its time, and holding the display out meanwhile.
struct KeyBarFocusReturnTests {
    private func asked() -> KeyBarFocusReturn {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        _ = focus.closed(canAsk: true)
        focus.named()
        return focus
    }

    @Test func theSheetsGoingHoldsTheDisplayAndItsEndAsksForTheKey() {
        var focus = KeyBarFocusReturn()
        #expect(!focus.keeps)
        #expect(!focus.asking)
        focus.closing(canAsk: true)
        #expect(focus.keeps)
        #expect(!focus.asking, "nothing is asked while the sheet goes")
        #expect(focus.state == .closing)
        #expect(focus.closed(canAsk: true) == .ask)
        #expect(focus.state == .asking)
        #expect(focus.asking)
        #expect(focus.keeps)
    }

    @Test func aCloseWhereSomethingElseHasTheFocusAsksNothingAndHoldsNothing() {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: false)
        #expect(!focus.keeps)
        #expect(focus.closed(canAsk: true) == nil, "nothing is asked for a close that did not start as one")
        #expect(!focus.keeps)
        // An earlier request does not outlive a close that has none.
        var earlier = asked()
        earlier.closing(canAsk: false)
        #expect(!earlier.keeps)
        #expect(!earlier.asking)
    }

    @Test func somethingThatTookTheSheetsPlaceMeanwhileMeansNoRequest() {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        #expect(focus.closed(canAsk: false) == nil)
        #expect(!focus.keeps)
        #expect(!focus.asking)
    }

    @Test func theLandingTheSystemMakesAsTheSheetGoesIsWaitedOut() {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        focus.landed(.display)
        #expect(focus.keeps)
        #expect(focus.state == .closing)
        #expect(focus.closed(canAsk: true) == .ask)
    }

    @Test func aLandingElsewhereWhileTheSheetGoesIsThePersonsAndEndsIt() {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        focus.landed(.elsewhere)
        #expect(!focus.keeps)
        #expect(focus.closed(canAsk: true) == nil)
    }

    /// The system's landing can come before the bar's focus state names the key: it is waited out, whatever it
    /// landed on, and the request still has its time.
    @Test func aLandingBeforeTheBarHasNamedTheKeyIsWaitedOut() {
        for landing in [KeyBarFocusReturn.Landing.elsewhere, .display] {
            var focus = KeyBarFocusReturn()
            focus.closing(canAsk: true)
            _ = focus.closed(canAsk: true)
            focus.landed(landing)
            #expect(focus.state == .asking, "\(landing)")
            #expect(focus.asking && focus.keeps, "\(landing)")
            var expired = focus
            expired.expired()
            #expect(expired.state == .idle, "\(landing)")
            focus.named()
            #expect(focus.state == .named && focus.asking && focus.keeps, "\(landing)")
            focus.landed(landing)
            #expect(focus.state == .idle, "\(landing)")
        }
    }

    @Test func aNameOfARequestThatIsOverOrNotYetAskedChangesNothing() {
        var focus = KeyBarFocusReturn()
        focus.named()
        #expect(focus.state == .idle)
        focus.closing(canAsk: true)
        focus.named()
        #expect(focus.state == .closing, "nothing is asked while the sheet goes")
    }

    @Test func anyLandingAfterTheAskEndsTheRequestAndTheHoldAndIsNotAnswered() {
        for landing in [KeyBarFocusReturn.Landing.elsewhere, .display] {
            var focus = asked()
            focus.landed(landing)
            #expect(!focus.keeps, "\(landing)")
            #expect(!focus.asking, "\(landing)")
            // And nothing is asked for what lands after.
            focus.landed(.display)
            focus.landed(.elsewhere)
            #expect(focus.state == .idle)
        }
    }

    @Test func theTimeEndsARequestNoLandingAnswered() {
        var focus = asked()
        focus.expired()
        #expect(focus.state == .idle)
        #expect(!focus.keeps, "the display is back in reach")
        #expect(!focus.asking, "the bar's focus state is released")
        // A late landing is the person's.
        focus.landed(.display)
        #expect(focus.state == .idle)
    }

    @Test func theTimeEndsOnlyARequestThatWasAsked() {
        var idle = KeyBarFocusReturn()
        idle.expired()
        #expect(idle.state == .idle)
        var closing = KeyBarFocusReturn()
        closing.closing(canAsk: true)
        closing.expired()
        #expect(closing.state == .closing, "the sheet is still going; nothing was asked")
    }

    @Test func theBoundIsTwoSeconds() {
        #expect(KeyBarFocusReturn.bound == .seconds(2))
    }

    @Test func landingsBeforeAnyRequestAreNotAnswered() {
        var focus = KeyBarFocusReturn()
        for landing in [KeyBarFocusReturn.Landing.display, .elsewhere] {
            focus.landed(landing)
            #expect(focus.state == .idle)
            #expect(!focus.keeps)
        }
    }

    @Test func coveringTheDisplayOrEndingTheRunEndsItAtAnyStep() {
        var closing = KeyBarFocusReturn()
        closing.closing(canAsk: true)
        closing.ended()
        #expect(!closing.keeps)
        #expect(closing.closed(canAsk: true) == nil)
        var asking = asked()
        asking.ended()
        #expect(!asking.keeps)
        #expect(!asking.asking)
    }

    /// Settings' row for Android's accessibility page dismisses the sheet and opens the page in one action:
    /// the sheet's going may come before or after the page's opening, and neither asks for the key.
    @Test func aPageOpeningOnTheDisplayAsksForNoKeyWhicheverComesFirst() {
        // The sheet starts to go, and then the page opens.
        var sheetFirst = KeyBarFocusReturn()
        sheetFirst.closing(canAsk: true)
        #expect(sheetFirst.keeps)
        sheetFirst.openingOnDisplay()
        #expect(!sheetFirst.keeps, "the display takes the focus as the page opens")
        #expect(sheetFirst.closed(canAsk: true) == nil)
        #expect(!sheetFirst.asking)
        // The page opens, and then the sheet starts to go.
        var pageFirst = KeyBarFocusReturn()
        pageFirst.openingOnDisplay()
        pageFirst.closing(canAsk: true)
        #expect(!pageFirst.keeps)
        #expect(pageFirst.closed(canAsk: true) == nil)
        #expect(!pageFirst.asking)
        // An ask that was made ends with it.
        var asking = asked()
        asking.openingOnDisplay()
        #expect(!asking.keeps && !asking.asking)
    }

    @Test func aPageOpeningEndsWithItsCloseAndTheNextCloseAsksAsBefore() {
        for pageFirst in [true, false] {
            var focus = KeyBarFocusReturn()
            if pageFirst {
                focus.openingOnDisplay()
                focus.closing(canAsk: true)
            } else {
                focus.closing(canAsk: true)
                focus.openingOnDisplay()
            }
            #expect(focus.closed(canAsk: true) == nil)
            focus.closing(canAsk: true)
            #expect(focus.closed(canAsk: true) == .ask, "page first: \(pageFirst)")
            #expect(focus.asking)
        }
        // Covering the display forgets a page that no close followed.
        var covered = KeyBarFocusReturn()
        covered.openingOnDisplay()
        covered.ended()
        covered.closing(canAsk: true)
        #expect(covered.closed(canAsk: true) == .ask)
    }

    @Test func eachCloseStartsAnewWithItsAsk() {
        var focus = asked()
        focus.landed(.elsewhere)
        #expect(!focus.keeps)
        focus.closing(canAsk: true)
        #expect(focus.closed(canAsk: true) == .ask)
        #expect(focus.state == .asking)
        var timedOut = asked()
        timedOut.expired()
        timedOut.closing(canAsk: true)
        #expect(timedOut.closed(canAsk: true) == .ask)
    }
}

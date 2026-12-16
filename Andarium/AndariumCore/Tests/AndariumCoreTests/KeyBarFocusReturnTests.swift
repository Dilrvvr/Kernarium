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

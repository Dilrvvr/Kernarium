// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

// Where VoiceOver's focus goes as Settings closes over the key bar (`KeyBarFocusReturn`): asked for once the
// sheet is gone, asked for again only where VoiceOver landed on the display, ended by any other landing, and
// never by a time.
struct KeyBarFocusReturnTests {
    private func asked(_ asks: Int = 1) -> KeyBarFocusReturn {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        _ = focus.closed(canAsk: true)
        for _ in 1..<asks { _ = focus.landed(.display) }
        return focus
    }

    @Test func theSheetsGoingHoldsTheDisplayAndItsEndAsksForTheKey() {
        var focus = KeyBarFocusReturn()
        #expect(!focus.keeps)
        focus.closing(canAsk: true)
        #expect(focus.keeps)
        #expect(focus.state == .closing)
        #expect(focus.closed(canAsk: true) == .ask)
        #expect(focus.state == .asking(1))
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
    }

    @Test func somethingThatTookTheSheetsPlaceMeanwhileMeansNoRequest() {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        #expect(focus.closed(canAsk: false) == nil)
        #expect(!focus.keeps)
    }

    @Test func theLandingTheSystemMakesAsTheSheetGoesIsWaitedOut() {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        #expect(focus.landed(.display) == nil)
        #expect(focus.keeps)
        #expect(focus.closed(canAsk: true) == .ask)
    }

    @Test func aLandingElsewhereWhileTheSheetGoesIsThePersonsAndEndsIt() {
        var focus = KeyBarFocusReturn()
        focus.closing(canAsk: true)
        #expect(focus.landed(.elsewhere) == nil)
        #expect(!focus.keeps)
        #expect(focus.closed(canAsk: true) == nil)
    }

    @Test func aLandingOnTheKeyOrAnywhereElseEndsTheRequestAndTheHold() {
        var focus = asked()
        #expect(focus.landed(.elsewhere) == nil)
        #expect(!focus.keeps)
        // And nothing is asked for what lands after.
        #expect(focus.landed(.display) == nil)
        #expect(focus.landed(.elsewhere) == nil)
        #expect(!focus.keeps)
    }

    @Test func aLandingOnTheDisplayAsksAgainUpToTheBoundAndThenLeavesTheFocusAlone() {
        var focus = asked()
        for ask in 2...KeyBarFocusReturn.asks {
            #expect(focus.landed(.display) == .ask, "ask \(ask)")
            #expect(focus.state == .asking(ask))
        }
        #expect(focus.landed(.display) == nil)
        #expect(!focus.keeps)
        #expect(focus.landed(.display) == nil)
    }

    @Test func aLandingElsewhereAfterTheDisplayEndsTheAsking() {
        var focus = asked()
        #expect(focus.landed(.display) == .ask)
        #expect(focus.landed(.elsewhere) == nil)
        #expect(!focus.keeps)
        #expect(focus.landed(.display) == nil, "no further ask once the key or the person has the focus")
    }

    @Test func landingsBeforeAnyRequestAreNotAnswered() {
        var focus = KeyBarFocusReturn()
        for landing in [KeyBarFocusReturn.Landing.display, .elsewhere] {
            #expect(focus.landed(landing) == nil)
            #expect(!focus.keeps)
        }
    }

    @Test func coveringTheDisplayOrEndingTheRunEndsItAtAnyStep() {
        var closing = KeyBarFocusReturn()
        closing.closing(canAsk: true)
        closing.ended()
        #expect(!closing.keeps)
        #expect(closing.closed(canAsk: true) == nil)
        var asking = asked(2)
        asking.ended()
        #expect(!asking.keeps)
        #expect(asking.landed(.display) == nil)
    }

    @Test func eachCloseStartsAnewWithAllItsAsks() {
        var focus = asked(KeyBarFocusReturn.asks)
        #expect(focus.landed(.display) == nil)
        #expect(!focus.keeps)
        focus.closing(canAsk: true)
        #expect(focus.closed(canAsk: true) == .ask)
        #expect(focus.state == .asking(1))
        #expect(focus.landed(.display) == .ask)
    }
}

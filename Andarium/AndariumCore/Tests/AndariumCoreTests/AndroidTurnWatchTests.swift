// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

/// The watch's rules (`AndroidTurnWatch`): the one stream a run keeps, the one read per event, the bound on its
/// reopening, and what the turn is while the guest is held, gone or ended. Each test names the rule it keeps.
struct AndroidTurnWatchTests {
    typealias Effect = AndroidTurnWatch.Effect

    /// A watch and what it asked for, in order.
    struct Rig {
        var watch = AndroidTurnWatch()
        var asked: [Effect] = []

        @discardableResult
        mutating func give(_ input: AndroidTurnWatch.Input) -> [Effect] {
            let effects = watch.handle(input)
            asked += effects
            return effects
        }

        /// Wanted, the stream open, and the first read answered with `turns`.
        mutating func running(turns: Int = 0) {
            give(.wish(.on))
            give(.streamOpened)
            give(.readFinished(quarterTurns: turns))
            asked = []
        }
    }

    // MARK: The stream's life

    // MARK: What a run wants

    private func wish(
        normalRun: Bool = true, androidIsUp: Bool = true, androidIsGoingDown: Bool = false,
        hostTurnsGuest: Bool = false, inBackground: Bool = false, guestCanBeAsked: Bool = true
    ) -> AndroidTurnWatch.Wish {
        AndroidTurnWatch.wanted(
            normalRun: normalRun, androidIsUp: androidIsUp, androidIsGoingDown: androidIsGoingDown,
            hostTurnsGuest: hostTurnsGuest, inBackground: inBackground, guestCanBeAsked: guestCanBeAsked)
    }

    @Test func aRunThatIsUpAndCanBeAskedWantsTheStream() {
        #expect(wish() == .on)
    }

    @Test func aRunWantsNothingOutsideANormalRunBeforeAndroidIsUpWhileItGoesDownAndWhereTheHostTurnsTheGuest() {
        #expect(wish(normalRun: false) == .off)
        #expect(wish(androidIsUp: false) == .off)
        #expect(wish(androidIsGoingDown: true) == .off)
        #expect(wish(hostTurnsGuest: true) == .off)
        // Whatever else is so, an absent run is not a held one.
        #expect(wish(normalRun: false, inBackground: true, guestCanBeAsked: false) == .off)
    }

    @Test func aRunInTheBackgroundKeepsNoStreamEvenWhereTheGuestCanBeAskedAndNeitherDoesAGuestThatCannotBe() {
        #expect(wish(inBackground: true, guestCanBeAsked: true) == .paused)
        #expect(wish(inBackground: false, guestCanBeAsked: false) == .paused)
        #expect(wish(inBackground: true, guestCanBeAsked: false) == .paused)
    }

    @Test func aWatchNobodyWantsAsksForNothing() {
        var rig = Rig()
        #expect(rig.give(.streamOpened).isEmpty)
        #expect(rig.give(.line).isEmpty)
        #expect(rig.give(.readFinished(quarterTurns: 1)).isEmpty)
        #expect(rig.give(.streamEnded(lived: .zero)).isEmpty)
        #expect(rig.give(.timerFired).isEmpty)
        #expect(rig.watch.turn == .upright)
    }

    @Test func wantingItOpensTheStreamAndTheStreamsStartReadsOnce() {
        var rig = Rig()
        #expect(rig.give(.wish(.on)) == [.openStream])
        #expect(rig.give(.streamOpened) == [.read])
    }

    @Test func theTurnIsTheReadsAnswer() {
        var rig = Rig()
        rig.give(.wish(.on))
        rig.give(.streamOpened)
        #expect(rig.give(.readFinished(quarterTurns: 1)).isEmpty)
        #expect(rig.watch.turn == .left)
    }

    @Test func oneEventIsOneRead() {
        var rig = Rig()
        rig.running()
        #expect(rig.give(.line) == [.read])
        #expect(rig.give(.readFinished(quarterTurns: 1)).isEmpty)
        #expect(rig.give(.line) == [.read])
        #expect(rig.give(.readFinished(quarterTurns: 0)).isEmpty)
        #expect(rig.watch.turn == .upright)
    }

    @Test func aBurstDuringAReadIsOneMoreRead() {
        var rig = Rig()
        rig.running()
        #expect(rig.give(.line) == [.read])
        #expect(rig.give(.line).isEmpty)
        #expect(rig.give(.line).isEmpty)
        #expect(rig.give(.line).isEmpty)
        // The first answer may predate what the later lines said: one more read, and no more than one.
        #expect(rig.give(.readFinished(quarterTurns: 1)) == [.read])
        #expect(rig.give(.readFinished(quarterTurns: 3)).isEmpty)
        #expect(rig.watch.turn == .right)
    }

    @Test func theStartsReadAndAnEventThatFollowsItAreTwoReadsAtMost() {
        var rig = Rig()
        rig.give(.wish(.on))
        #expect(rig.give(.streamOpened) == [.read])
        #expect(rig.give(.line).isEmpty)
        #expect(rig.give(.readFinished(quarterTurns: 1)) == [.read])
        #expect(rig.give(.readFinished(quarterTurns: 1)).isEmpty)
    }

    @Test func twoQuickTurnsEndOnTheLastOne() {
        var rig = Rig()
        rig.running()
        rig.give(.line)
        rig.give(.readFinished(quarterTurns: 1))
        rig.give(.line)
        rig.give(.readFinished(quarterTurns: 2))
        #expect(rig.watch.turn == .upsideDown)
    }

    @Test func nothingFlowsWhileTheStreamIsIdle() {
        var rig = Rig()
        rig.running()
        #expect(rig.asked.isEmpty)
        #expect(rig.watch.turn == .upright)
    }

    @Test func aLineBeforeTheStreamIsOpenAsksForNothing() {
        var rig = Rig()
        rig.give(.wish(.on))
        #expect(rig.give(.line).isEmpty)
    }

    // MARK: A read that fails

    @Test func aFailedReadKeepsTheTurn() {
        var rig = Rig()
        rig.running(turns: 1)
        rig.give(.line)
        rig.give(.readFinished(quarterTurns: nil))
        #expect(rig.watch.turn == .left)
    }

    @Test func anAnswerThatIsNoRotationIsAFailedRead() {
        var rig = Rig()
        rig.running(turns: 3)
        rig.give(.line)
        rig.give(.readFinished(quarterTurns: 4))
        #expect(rig.watch.turn == .right)
    }

    @Test func aFailedReadIsAskedAgainAfterTheBackoffAndOnlyThatManyTimes() {
        var rig = Rig()
        rig.give(.wish(.on))
        rig.give(.streamOpened)
        var delays: [Duration] = []
        var effects = rig.give(.readFinished(quarterTurns: nil))
        for _ in 0..<8 {
            guard case let .startTimer(delay)? = effects.first else { break }
            delays.append(delay)
            #expect(rig.give(.timerFired) == [.read])
            effects = rig.give(.readFinished(quarterTurns: nil))
        }
        #expect(delays == [.seconds(1), .seconds(2), .seconds(4), .seconds(8)])
        #expect(effects.isEmpty)
    }

    @Test func anAnswerEndsTheRetries() {
        var rig = Rig()
        rig.give(.wish(.on))
        rig.give(.streamOpened)
        rig.give(.readFinished(quarterTurns: nil))
        rig.give(.timerFired)
        rig.give(.readFinished(quarterTurns: nil))
        rig.give(.timerFired)
        rig.give(.readFinished(quarterTurns: 1))
        rig.give(.line)
        // The count began again: the next failure waits the first backoff.
        #expect(rig.give(.readFinished(quarterTurns: nil)) == [.startTimer(.seconds(1))])
    }

    @Test func anEventWhileAReadWaitsToBeRetriedReadsAtOnce() {
        var rig = Rig()
        rig.give(.wish(.on))
        rig.give(.streamOpened)
        rig.give(.readFinished(quarterTurns: nil))
        #expect(rig.give(.line) == [.cancelTimer, .read])
    }

    @Test func aBurstThatEndsInAFailedReadIsReadAgainAtOnce() {
        var rig = Rig()
        rig.running()
        rig.give(.line)
        rig.give(.line)
        #expect(rig.give(.readFinished(quarterTurns: nil)) == [.read])
    }

    // MARK: A stream that is lost

    @Test func aLostStreamIsReopenedAfterTheBackoffAndReadsAgain() {
        var rig = Rig()
        rig.running(turns: 1)
        #expect(rig.give(.streamEnded(lived: .seconds(5))) == [.startTimer(.seconds(1))])
        #expect(rig.give(.timerFired) == [.openStream])
        #expect(rig.give(.streamOpened) == [.read])
        // A turn that happened while it was lost shows once the read answers.
        rig.give(.readFinished(quarterTurns: 3))
        #expect(rig.watch.turn == .right)
    }

    @Test func theBackoffIsOneTwoFourEightSecondsAndThenTheWatchWaits() {
        var rig = Rig()
        rig.running()
        var delays: [Duration] = []
        var effects = rig.give(.streamEnded(lived: .seconds(5)))
        for _ in 0..<8 {
            guard case let .startTimer(delay)? = effects.first else { break }
            delays.append(delay)
            #expect(rig.give(.timerFired) == [.openStream])
            effects = rig.give(.streamEnded(lived: .zero))
        }
        #expect(delays == [.seconds(1), .seconds(2), .seconds(4), .seconds(8)])
        #expect(effects.isEmpty)
        // Waiting: nothing more is asked until the lifecycle says so.
        #expect(rig.give(.timerFired).isEmpty)
        #expect(rig.give(.streamOpened).isEmpty)
    }

    @Test func aLifecycleEventWakesAWatchThatGaveUp() {
        var rig = Rig()
        rig.running(turns: 1)
        for _ in 0..<5 {
            rig.give(.streamEnded(lived: .zero))
            rig.give(.timerFired)
        }
        #expect(rig.give(.wish(.on)) == [.openStream])
        // The count began again.
        #expect(rig.give(.streamEnded(lived: .zero)) == [.startTimer(.seconds(1))])
        #expect(rig.watch.turn == .upright, "nothing has been read since the watch gave up")
    }

    @Test func aWatchThatGaveUpPutsTheViewsUprightAndTheNextReadTurnsThemAgain() {
        var rig = Rig()
        rig.running(turns: 1)
        #expect(rig.watch.turn == .left)
        for _ in 0..<4 {
            rig.give(.streamEnded(lived: .zero))
            #expect(rig.watch.turn == .left, "a stream that is tried again keeps the turn it has")
            rig.give(.timerFired)
        }
        rig.give(.streamEnded(lived: .zero))
        #expect(
            rig.watch.turn == .upright, "nothing tells the turn now: the views are as for a run that is not watched")
        rig.give(.wish(.on))
        rig.give(.streamOpened)
        rig.give(.readFinished(quarterTurns: 3))
        #expect(rig.watch.turn == .right)
    }

    @Test func aReadStillOutWhenTheWatchGivesUpDoesNotTurnTheViewsAgainNorStartAnother() {
        var rig = Rig()
        rig.running(turns: 1)
        for _ in 0..<4 {
            rig.give(.streamEnded(lived: .zero))
            rig.give(.timerFired)
            rig.give(.streamOpened)
        }
        // The last stream asks for a read, hears a line meanwhile, and dies before the answer.
        rig.give(.line)
        rig.asked = []
        rig.give(.streamEnded(lived: .zero))
        #expect(rig.watch.turn == .upright)
        #expect(rig.give(.readFinished(quarterTurns: 3)).isEmpty, "no read follows the answer of one that is moot")
        #expect(rig.watch.turn == .upright, "the answer of a read that was out does not turn the views")
        #expect(!rig.asked.contains(.read))
    }

    @Test func aStreamThatStayedUpBeginsTheBackoffAgain() {
        var rig = Rig()
        rig.running()
        rig.give(.streamEnded(lived: .zero))
        rig.give(.timerFired)
        rig.give(.streamEnded(lived: .zero))
        rig.give(.timerFired)
        // Two failures in a row would wait four seconds; a stream that was up for long enough forgets them.
        rig.give(.streamOpened)
        #expect(rig.give(.streamEnded(lived: AndroidTurnWatch.stableAfter)) == [.startTimer(.seconds(1))])
    }

    @Test func aStreamThatDiesAtOnceKeepsTheBackoffGrowing() {
        var rig = Rig()
        rig.running()
        rig.give(.streamEnded(lived: .seconds(1)))
        rig.give(.timerFired)
        rig.give(.streamOpened)
        #expect(rig.give(.streamEnded(lived: .seconds(1))) == [.startTimer(.seconds(2))])
    }

    @Test func aStreamThatEndsWhileARetryWaitsIsReopenedNotRead() {
        var rig = Rig()
        rig.give(.wish(.on))
        rig.give(.streamOpened)
        rig.give(.readFinished(quarterTurns: nil))
        #expect(rig.give(.streamEnded(lived: .seconds(2))) == [.startTimer(.seconds(1))])
        #expect(rig.give(.timerFired) == [.openStream])
    }

    @Test func aReadThatIsUnderWayWhenTheStreamIsLostFinishesAndIsKept() {
        var rig = Rig()
        rig.running()
        rig.give(.line)
        rig.give(.streamEnded(lived: .seconds(40)))
        rig.give(.readFinished(quarterTurns: 1))
        #expect(rig.watch.turn == .left)
    }

    @Test func aWatchWhoseStreamIsBackingOffIgnoresAnotherEnd() {
        var rig = Rig()
        rig.running()
        rig.give(.streamEnded(lived: .seconds(40)))
        #expect(rig.give(.streamEnded(lived: .zero)).isEmpty)
        #expect(rig.give(.wish(.on)).isEmpty)
    }

    // MARK: The guest held, gone, or ended

    @Test func aHeldGuestClosesTheStreamAndKeepsTheTurn() {
        var rig = Rig()
        rig.running(turns: 1)
        #expect(rig.give(.wish(.paused)) == [.closeStream])
        #expect(rig.watch.turn == .left)
    }

    @Test func aHeldGuestWhileARetryWaitsCancelsTheRetry() {
        var rig = Rig()
        rig.give(.wish(.on))
        rig.give(.streamOpened)
        rig.give(.readFinished(quarterTurns: nil))
        #expect(rig.give(.wish(.paused)) == [.closeStream, .cancelTimer])
    }

    @Test func aHeldGuestWhileTheStreamBacksOffOnlyCancelsTheTimer() {
        var rig = Rig()
        rig.running()
        rig.give(.streamEnded(lived: .seconds(40)))
        #expect(rig.give(.wish(.paused)) == [.cancelTimer])
    }

    @Test func theGuestComingBackOpensAStreamAndReads() {
        var rig = Rig()
        rig.running(turns: 1)
        rig.give(.wish(.paused))
        #expect(rig.give(.wish(.on)) == [.openStream])
        #expect(rig.give(.streamOpened) == [.read])
        rig.give(.readFinished(quarterTurns: 0))
        #expect(rig.watch.turn == .upright)
    }

    @Test func nothingIsHeardFromAStreamThatWasClosed() {
        var rig = Rig()
        rig.running(turns: 1)
        rig.give(.wish(.paused))
        #expect(rig.give(.line).isEmpty)
        #expect(rig.give(.streamEnded(lived: .seconds(40))).isEmpty)
        #expect(rig.give(.timerFired).isEmpty)
    }

    @Test func aReadThatFinishesAfterTheGuestWasHeldIsDropped() {
        var rig = Rig()
        rig.running(turns: 1)
        rig.give(.line)
        rig.give(.wish(.paused))
        rig.give(.readFinished(quarterTurns: 3))
        #expect(rig.watch.turn == .left)
    }

    @Test func aReadOfTheOldRunThatFinishesAfterTheNextBeganDoesNotCountTwice() {
        var rig = Rig()
        rig.running(turns: 1)
        rig.give(.line)
        rig.give(.wish(.paused))
        rig.give(.wish(.on))
        // The new stream's read is the one that counts; a result without a read under way is dropped.
        #expect(rig.give(.streamOpened) == [.read])
        #expect(rig.give(.readFinished(quarterTurns: 2)).isEmpty)
        #expect(rig.give(.readFinished(quarterTurns: 3)).isEmpty)
        #expect(rig.watch.turn == .upsideDown)
    }

    @Test func theEndOfTheRunIsUprightAndClosesTheStream() {
        var rig = Rig()
        rig.running(turns: 1)
        #expect(rig.give(.wish(.off)) == [.closeStream])
        #expect(rig.watch.turn == .upright)
    }

    @Test func androidRestartingIsUprightUntilItIsUpAgain() {
        var rig = Rig()
        rig.running(turns: 3)
        rig.give(.wish(.off))
        #expect(rig.watch.turn == .upright)
        #expect(rig.give(.wish(.on)) == [.openStream])
        rig.give(.streamOpened)
        rig.give(.readFinished(quarterTurns: 1))
        #expect(rig.watch.turn == .left)
    }

    @Test func aGuestOffTwiceAsksForNothingTheSecondTime() {
        var rig = Rig()
        rig.running(turns: 1)
        rig.give(.wish(.off))
        #expect(rig.give(.wish(.off)).isEmpty)
        #expect(rig.give(.wish(.paused)).isEmpty)
    }

    @Test func aHeldGuestThatIsEndedIsUpright() {
        var rig = Rig()
        rig.running(turns: 1)
        rig.give(.wish(.paused))
        rig.give(.wish(.off))
        #expect(rig.watch.turn == .upright)
    }

    @Test func aStreamStillOpeningWhenTheGuestIsHeldIsClosed() {
        var rig = Rig()
        rig.give(.wish(.on))
        #expect(rig.give(.wish(.paused)) == [.closeStream])
        #expect(rig.give(.streamOpened).isEmpty)
    }
}

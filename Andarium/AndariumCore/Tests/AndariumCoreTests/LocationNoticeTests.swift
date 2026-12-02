// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The notice over the session when Android asks for the location while the
/// host will not answer: its cause, that it comes once in a run, how long it
/// stays, and what the bug report says of it. The moments are the test's own.
struct LocationNoticeTests {
    private let t0 = ContinuousClock.now

    private func at(_ seconds: Double) -> ContinuousClock.Instant {
        t0.advanced(by: .milliseconds(Int((seconds * 1000).rounded())))
    }

    /// A state whose receiver powered up at 0 with Location off, in front.
    private func raised() -> LocationNoticeState {
        var state = LocationNoticeState()
        state.receiver(powered: true, at: at(0))
        state.observe(cause: .off, onScreen: true, at: at(0))
        return state
    }

    // MARK: The cause

    @Test func theCauseIsWhatKeepsTheLocationFromAndroid() {
        typealias Cause = LocationNoticeCause
        #expect(Cause.standing(switchShownOn: false, access: .precise) == .off)
        #expect(Cause.standing(switchShownOn: false, access: .notDetermined) == .off)
        #expect(Cause.standing(switchShownOn: false, access: .denied) == .notAllowed)
        #expect(Cause.standing(switchShownOn: false, access: .servicesOff) == .servicesOff)
        #expect(Cause.standing(switchShownOn: true, access: .precise) == nil)
        #expect(Cause.standing(switchShownOn: true, access: .notDetermined) == nil, "the question is under way")
    }

    @Test func anApproximateLocationIsNoNoticeAndARestrictedOneHasNoWayOut() {
        typealias Cause = LocationNoticeCause
        #expect(Cause.standing(switchShownOn: true, access: .approximate) == nil, "no notice for approximate")
        // With Location off, an approximate access is still a switch to turn on.
        #expect(Cause.standing(switchShownOn: false, access: .approximate) == .off)
        #expect(Cause.standing(switchShownOn: false, access: .restricted) == nil)
        #expect(Cause.standing(switchShownOn: true, access: .restricted) == nil)
    }

    // MARK: Coming

    @Test func theFirstRequestThatGoesUnansweredRaisesTheNotice() {
        let state = raised()
        #expect(state.banner == .off)
        #expect(state.requests == 1)
    }

    @Test func nothingIsRaisedWhileLocationAnswersTheRequest() {
        var state = LocationNoticeState()
        state.receiver(powered: true, at: at(0))
        state.observe(cause: nil, onScreen: true, at: at(0))
        #expect(state.banner == nil)
        #expect(state.requests == 1, "the request is counted all the same")
    }

    @Test func nothingIsRaisedWithoutARequest() {
        var state = LocationNoticeState()
        state.observe(cause: .off, onScreen: true, at: at(0))
        #expect(state.banner == nil)
        #expect(state.requests == 0)
    }

    @Test func eachCauseRaisesItsOwnNotice() {
        for cause in [LocationNoticeCause.off, .notAllowed, .servicesOff] {
            var state = LocationNoticeState()
            state.receiver(powered: true, at: at(0))
            state.observe(cause: cause, onScreen: true, at: at(0))
            #expect(state.banner == cause)
        }
    }

    @Test func aRequestMadeWhileNoSessionIsInFrontWaitsForTheSession() {
        var state = LocationNoticeState()
        state.observe(cause: .off, onScreen: false, at: at(0))
        state.receiver(powered: true, at: at(1))
        state.observe(cause: .off, onScreen: false, at: at(1))
        #expect(state.banner == nil, "nobody can see it, and the run's one notice is not spent")
        state.observe(cause: .off, onScreen: true, at: at(20))
        #expect(state.banner == .off)
    }

    // MARK: Once per run

    @Test func theNoticeComesOnceAndNeverBackInTheRun() {
        var state = raised()
        // Android's app gives up and asks again, over and over.
        state.receiver(powered: false, at: at(1))
        state.observe(cause: .off, onScreen: true, at: at(9))
        #expect(state.banner == nil, "gone")
        for second in stride(from: 20.0, to: 80.0, by: 10.0) {
            state.receiver(powered: true, at: at(second))
            state.observe(cause: .off, onScreen: true, at: at(second))
            #expect(state.banner == nil, "back at \(second) s")
            state.receiver(powered: false, at: at(second + 3))
            state.observe(cause: .off, onScreen: true, at: at(second + 3))
        }
        #expect(state.requests == 7, "every request is counted")
    }

    @Test func aNoticeThatThePersonPutAwayDoesNotComeBack() {
        var state = raised()
        state.dismiss()
        #expect(state.banner == nil)
        state.receiver(powered: false, at: at(1))
        state.receiver(powered: true, at: at(30))
        state.observe(cause: .off, onScreen: true, at: at(30))
        #expect(state.banner == nil)
    }

    @Test func aNoticeThatThePersonActedOnDoesNotComeBack() {
        var state = raised()
        state.openedSettings()
        #expect(state.banner == nil)
        state.observe(cause: .off, onScreen: true, at: at(30))
        #expect(state.banner == nil)
    }

    @Test func aNewRunMayRaiseTheNoticeAgain() {
        var state = raised()
        state.dismiss()
        state = LocationNoticeState()
        #expect(state.requests == 0, "the count is the new run's")
        state.receiver(powered: true, at: at(100))
        state.observe(cause: .off, onScreen: true, at: at(100))
        #expect(state.banner == .off)
    }

    // MARK: Going

    @Test func theNoticeStaysWhileTheReceiverIsPowered() {
        var state = raised()
        for second in [3.0, 8.0, 30.0, 600.0] {
            state.observe(cause: .off, onScreen: true, at: at(second))
            #expect(state.banner == .off, "\(second) s")
        }
        #expect(state.nextChange(at: at(600)) == nil, "nothing waits while the receiver is powered")
    }

    @Test func aNoticeStaysAtLeastEightSecondsEvenIfTheReceiverGoesAtOnce() {
        var state = raised()
        state.receiver(powered: false, at: at(0.5))
        state.observe(cause: .off, onScreen: true, at: at(3))
        #expect(state.banner == .off, "the linger has passed, the minimum has not")
        #expect(state.nextChange(at: at(3)) == at(8))
        state.observe(cause: .off, onScreen: true, at: at(7.9))
        #expect(state.banner == .off)
        state.observe(cause: .off, onScreen: true, at: at(8))
        #expect(state.banner == nil)
    }

    @Test func aNoticeGoesTwoSecondsAfterTheReceiverPoweredDown() {
        var state = raised()
        state.receiver(powered: false, at: at(20))
        state.observe(cause: .off, onScreen: true, at: at(20))
        #expect(state.banner == .off)
        #expect(state.nextChange(at: at(20)) == at(22))
        state.observe(cause: .off, onScreen: true, at: at(21.9))
        #expect(state.banner == .off)
        state.observe(cause: .off, onScreen: true, at: at(22))
        #expect(state.banner == nil)
    }

    @Test func aReceiverThatPowersUpAgainWithinTheLingerKeepsTheNotice() {
        var state = raised()
        state.receiver(powered: false, at: at(20))
        state.observe(cause: .off, onScreen: true, at: at(20))
        state.receiver(powered: true, at: at(21))
        state.observe(cause: .off, onScreen: true, at: at(23))
        #expect(state.banner == .off, "one showing, not one that leaves and comes back")
        state.receiver(powered: false, at: at(30))
        state.observe(cause: .off, onScreen: true, at: at(31.9))
        #expect(state.banner == .off)
        state.observe(cause: .off, onScreen: true, at: at(32))
        #expect(state.banner == nil)
    }

    @Test func aNoticeGoesAtOnceWhenItsCauseEnds() {
        var state = raised()
        state.observe(cause: nil, onScreen: true, at: at(1))
        #expect(state.banner == nil, "Location was turned on, or iOS's access changed, while the receiver is powered")
        state.observe(cause: .off, onScreen: true, at: at(2))
        #expect(state.banner == nil, "and it does not return with the cause")
    }

    @Test func aNoticeForAnotherCauseGoesToo() {
        var state = raised()
        state.observe(cause: .notAllowed, onScreen: true, at: at(1))
        #expect(state.banner == nil)
    }

    @Test func aCauseThatEndsWhileAwayEndsTheNoticeToo() {
        var state = raised()
        state.observe(cause: .off, onScreen: false, at: at(1))
        state.observe(cause: nil, onScreen: false, at: at(5))
        state.observe(cause: nil, onScreen: true, at: at(6))
        #expect(state.banner == nil, "the person allowed the location in Settings")
    }

    // MARK: Time away

    @Test func timeAwayIsNotTimeOnTheScreen() {
        var state = raised()
        state.observe(cause: .off, onScreen: false, at: at(1))
        state.receiver(powered: false, at: at(5))
        state.observe(cause: .off, onScreen: false, at: at(50))
        #expect(state.banner == .off, "nobody has seen it go")
        #expect(state.nextChange(at: at(50)) == nil, "no time passes while it is away")
        state.observe(cause: .off, onScreen: true, at: at(60))
        #expect(state.banner == .off, "back on the screen, with one second of its eight shown")
        // One second shown before it left; the linger counts from the return.
        #expect(state.nextChange(at: at(60)) == at(67))
        state.observe(cause: .off, onScreen: true, at: at(66.9))
        #expect(state.banner == .off)
        state.observe(cause: .off, onScreen: true, at: at(67))
        #expect(state.banner == nil)
    }

    @Test func aReceiverThatPoweredDownJustBeforeTheTripKeepsTheRestOfItsLinger() {
        var state = raised()
        state.receiver(powered: false, at: at(9))
        state.observe(cause: .off, onScreen: false, at: at(9.5))
        state.observe(cause: .off, onScreen: true, at: at(100))
        #expect(state.banner == .off, "half a second of the linger passed before it left")
        #expect(state.nextChange(at: at(100)) == at(101.5))
        state.observe(cause: .off, onScreen: true, at: at(101.5))
        #expect(state.banner == nil)
    }

    // MARK: Turn On

    @Test func turningOnWithAccessAlreadyGivenConfirmsForFourSeconds() {
        var state = raised()
        state.turnedOn(accessAllows: true, at: at(2))
        #expect(state.banner == nil, "the notice has done its work")
        state.observe(cause: nil, onScreen: true, at: at(2))
        #expect(state.confirmationShowing)
        #expect(state.nextChange(at: at(2)) == at(6))
        state.observe(cause: nil, onScreen: true, at: at(5.9))
        #expect(state.confirmationShowing)
        state.observe(cause: nil, onScreen: true, at: at(6))
        #expect(!state.confirmationShowing)
    }

    @Test func turningOnWhereIOSMustAskConfirmsAfterTheAnswer() {
        var state = raised()
        state.turnedOn(accessAllows: false, at: at(2))
        state.observe(cause: nil, onScreen: true, at: at(2))
        #expect(!state.confirmationShowing, "iOS's question is on the screen")
        state.observe(cause: nil, onScreen: true, at: at(40))
        #expect(!state.confirmationShowing, "however long the person takes")
        state.accessAnswered(allows: true, at: at(41))
        #expect(state.confirmationShowing)
        #expect(state.nextChange(at: at(41)) == at(45))
    }

    @Test func aRefusalOfIOSsQuestionConfirmsNothing() {
        var state = raised()
        state.turnedOn(accessAllows: false, at: at(2))
        state.accessAnswered(allows: false, at: at(5))
        state.observe(cause: .notAllowed, onScreen: true, at: at(5))
        #expect(!state.confirmationShowing)
        #expect(state.banner == nil, "the run's one notice has been used")
        // Nor does a later answer that allows it.
        state.accessAnswered(allows: true, at: at(9))
        #expect(!state.confirmationShowing)
    }

    @Test func anAnswerThatNoTurnOnWaitsForConfirmsNothing() {
        var state = raised()
        state.accessAnswered(allows: true, at: at(2))
        #expect(!state.confirmationShowing)
    }

    @Test func aConfirmationGoesWhenALocationCauseStandsAgain() {
        var state = raised()
        state.turnedOn(accessAllows: true, at: at(2))
        state.observe(cause: nil, onScreen: true, at: at(2))
        state.observe(cause: .notAllowed, onScreen: true, at: at(3))
        #expect(!state.confirmationShowing)
    }

    // MARK: The run's end

    @Test func theRunsEndTakesEverythingOffTheScreenAndKeepsTheCount() {
        var state = raised()
        state.turnedOn(accessAllows: true, at: at(2))
        state.endRun()
        #expect(state.banner == nil)
        #expect(!state.confirmationShowing)
        #expect(state.nextChange(at: at(3)) == nil)
        #expect(state.requests == 1, "the run's count stays until the next run begins")
        state.receiver(powered: true, at: at(4))
        #expect(state.requests == 1, "nothing is counted after the run")
    }
}

/// What the bug report says of the location: a switch, an access and a count,
/// and nothing a person's place or apps could be read from.
struct LocationReportTests {
    @Test func theReportSaysTheSwitchTheAccessAndTheCount() {
        let text = LocationReport.text(switchOn: false, access: .notDetermined, requests: 3)
        #expect(text == """
            location switch: off
            iOS location access: not asked
            times Android turned its location receiver on in the run: 3

            """)
    }

    @Test func everyAccessHasItsOwnWords() {
        let all: [LocationAuthorization] = [.notDetermined, .servicesOff, .restricted, .denied, .precise, .approximate]
        let words = all.map { LocationReport.text(switchOn: true, access: $0, requests: 0).split(separator: "\n")[1] }
        #expect(Set(words).count == all.count)
        #expect(LocationReport.text(switchOn: true, access: .precise, requests: 0).contains("location switch: on"))
    }

    @Test func theReportHoldsOnlyFixedWordsAndOneCount() {
        let text = LocationReport.text(switchOn: true, access: .approximate, requests: 12)
        let lines = text.split(separator: "\n")
        #expect(lines.count == 3)
        // The one number in the file is the count.
        let digits = text.filter(\.isNumber)
        #expect(digits == "12")
        for forbidden in ["latitude", "longitude", "accuracy", "altitude", "package", "app "] {
            #expect(!text.lowercased().contains(forbidden), "\(forbidden)")
        }
    }

    @Test func theEntryHasTheNameTheArchiveCarries() {
        let entry = LocationReport.entry(switchOn: true, access: .denied, requests: 1)
        #expect(entry.name == "andarium/location.txt")
        #expect(String(decoding: entry.data, as: UTF8.self).contains("denied"))
    }
}

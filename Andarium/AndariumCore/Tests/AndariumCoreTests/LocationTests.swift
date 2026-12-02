// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore
import AndariumCoreTestSupport

/// The position source and the guest's receiver as a test plays them: every
/// call is kept, in order.
@MainActor
private final class Recorder: LocationUpdates, LocationSink {
    enum Event: Equatable {
        case start, stop, discard, clear
        case report(LocationFix)
    }

    private(set) var events: [Event] = []
    /// Every stream the session had a reading started for, in order.
    private(set) var started: [LocationStream] = []
    /// Whether a manager is reading now.
    private(set) var reading = false

    func start(_ stream: LocationStream) {
        events.append(.start)
        started.append(stream)
        reading = true
    }
    func stop() {
        events.append(.stop)
        reading = false
    }
    func discard() {
        events.append(.discard)
        reading = false
    }
    func report(_ fix: LocationFix) { events.append(.report(fix)) }
    func clear() { events.append(.clear) }

    var starts: Int { events.filter { $0 == .start }.count }
    var stops: Int { events.filter { $0 == .stop }.count }
    var clears: Int { events.filter { $0 == .clear }.count }
    var discards: Int { events.filter { $0 == .discard }.count }
    var reports: [LocationFix] {
        events.compactMap { if case .report(let fix) = $0 { fix } else { nil } }
    }

    func forget() { events.removeAll() }
}

/// A position as the system hands it over: tagged `approximate` or not (the
/// session gives it the class of its reading whatever the tag says), precise
/// ones 8 meters, approximate ones 5 km.
private func fix(approximate: Bool = false, at seconds: Double = 1_800_000_000, accuracy: Double? = nil) -> LocationFix {
    LocationFix(
        utcNanoseconds: Int64(seconds * 1e9), latitude: 37.3349, longitude: -122.009, approximate: approximate,
        horizontalAccuracy: accuracy ?? (approximate ? 5000 : 8))
}

/// The conditions that put the guest's receiver on a real position, and the
/// order in which the held position goes.
@MainActor
struct LocationSessionTests {
    /// The two clocks the session judges positions by, as a test moves them:
    /// time passing moves both, and setting the wall clock moves it alone. The
    /// positions' times (`fix(at:)`) are seconds on the wall clock.
    private final class Clocks {
        var wall: Int64 = 1_800_001_000 * 1_000_000_000
        var monotonic: Int64 = 5_000_000_000_000
        var wallSeconds: Double { Double(wall) / 1e9 }

        func pass(_ seconds: Double) {
            wall += Int64(seconds * 1e9)
            monotonic += Int64(seconds * 1e9)
        }

        /// The wall clock is set `seconds` ahead (negative: back).
        func set(_ seconds: Double) { wall += Int64(seconds * 1e9) }
    }

    private let clocks = Clocks()

    private func rig() -> (LocationSession, Recorder) {
        let recorder = Recorder()
        let clocks = clocks
        let session = LocationSession(
            updates: recorder, sink: recorder,
            clocks: LocationClocks(wall: { clocks.wall }, monotonic: { clocks.monotonic }))
        return (session, recorder)
    }

    /// A session with everything but the receiver's power true.
    private func ready(_ authorization: LocationAuthorization = .precise) -> (LocationSession, Recorder) {
        let (session, recorder) = rig()
        session.update(enabled: true, authorization: authorization, foreground: true, running: true)
        return (session, recorder)
    }

    /// A session reading, with the receiver powered.
    private func reading(_ authorization: LocationAuthorization = .precise) -> (LocationSession, Recorder) {
        let (session, recorder) = ready(authorization)
        session.receiverPower(true)
        return (session, recorder)
    }

    /// The position the system holds, measured `ago` seconds before now.
    private func measured(_ ago: Double, approximate: Bool = false, accuracy: Double? = nil) -> LocationFix {
        fix(approximate: approximate, at: clocks.wallSeconds - ago, accuracy: accuracy)
    }

    /// Time passes, and a position is measured in it: the guest's once a
    /// reading has begun.
    private func fresh(approximate: Bool = false) -> LocationFix {
        clocks.pass(1)
        return measured(0.5, approximate: approximate)
    }

    // MARK: When positions are read

    @Test func nothingIsReadUntilTheGuestPowersItsReceiver() {
        let (session, recorder) = ready()
        #expect(!session.isLocating)
        #expect(recorder.starts == 0)
        session.receiverPower(true)
        #expect(session.isLocating)
        #expect(recorder.starts == 1)
    }

    @Test func positionsAreReadOnlyWhenEveryConditionHolds() {
        let flags = [true, false]
        for enabled in flags {
            for allowed in flags {
                for foreground in flags {
                    for running in flags {
                        for powered in flags {
                            let (session, recorder) = rig()
                            session.update(
                                enabled: enabled, authorization: allowed ? .precise : .denied,
                                foreground: foreground, running: running)
                            session.receiverPower(powered)
                            let expected = enabled && allowed && foreground && running && powered
                            let state = "enabled \(enabled) allowed \(allowed) foreground \(foreground) running \(running) powered \(powered)"
                            #expect(session.isLocating == expected, Comment(rawValue: state))
                            #expect(recorder.starts == (expected ? 1 : 0), Comment(rawValue: state))
                        }
                    }
                }
            }
        }
    }

    @Test(arguments: [
        LocationAuthorization.notDetermined, .servicesOff, .restricted, .denied,
    ])
    func noAuthorizationMeansNoReading(_ authorization: LocationAuthorization) {
        let (session, recorder) = ready(authorization)
        session.receiverPower(true)
        #expect(!session.isLocating)
        #expect(recorder.starts == 0)
        session.stream.deliver(fix())
        #expect(recorder.reports.isEmpty)
    }

    @Test func approximateAccessReadsToo() {
        let (session, recorder) = reading(.approximate)
        #expect(session.isLocating)
        let area = fresh(approximate: true)
        session.stream.deliver(area)
        #expect(recorder.reports == [area])
    }

    /// The ways a reading ends: three of them are changes, which start a new
    /// reading, and three pause it.
    enum Ending: CaseIterable, Sendable {
        case switchOff, accessRefused, background, runEnded, receiverOff, guestRestart

        var isChange: Bool {
            switch self {
            case .switchOff, .accessRefused, .runEnded: true
            case .background, .receiverOff, .guestRestart: false
            }
        }

        @MainActor func apply(to session: LocationSession) {
            switch self {
            case .switchOff:
                session.update(enabled: false, authorization: .precise, foreground: true, running: true)
            case .accessRefused:
                session.update(enabled: true, authorization: .denied, foreground: true, running: true)
            case .background:
                session.update(enabled: true, authorization: .precise, foreground: false, running: true)
            case .runEnded:
                session.update(enabled: true, authorization: .precise, foreground: true, running: false)
            case .receiverOff:
                session.receiverPower(false)
            case .guestRestart:
                session.guestRestarted()
            }
        }
    }

    @Test(arguments: Ending.allCases)
    func eachConditionEndingStopsTheReadingAndDropsTheHeldPosition(_ ending: Ending) {
        let (session, recorder) = reading()
        session.stream.deliver(fix())
        recorder.forget()
        ending.apply(to: session)
        #expect(!session.isLocating && !recorder.reading)
        #expect(recorder.events.contains(.clear))
        // A change discards the manager; a pause only stops it.
        #expect(recorder.events.contains(ending.isChange ? .discard : .stop))
        // What arrives after the stop is not the guest's.
        recorder.forget()
        session.stream.deliver(fix(at: 1_800_000_001))
        #expect(recorder.events.isEmpty)
    }

    @Test func theSwitchAppliesAtOnceInBothDirections() {
        let (session, recorder) = reading()
        session.stream.deliver(fix())
        recorder.forget()
        session.update(enabled: false, authorization: .precise, foreground: true, running: true)
        // The receiver's position goes first, then the manager.
        #expect(recorder.events == [.clear, .discard])
        recorder.forget()
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        // The guest's receiver is still powered, so the reading begins again.
        #expect(session.isLocating)
        #expect(recorder.events == [.start])
    }

    // MARK: The receiver's power is a level

    @Test func repeatedPowerEventsChangeNothing() {
        let (session, recorder) = ready()
        session.receiverPower(true)
        session.receiverPower(true)
        #expect(recorder.starts == 1)
        session.receiverPower(false)
        session.receiverPower(false)
        #expect(recorder.stops == 1)
    }

    @Test func aLateEventAfterTheRunEndsStartsNothing() {
        let (session, recorder) = reading()
        session.update(enabled: true, authorization: .precise, foreground: true, running: false)
        recorder.forget()
        // The runtime's event for the guest that just ended arrives late.
        session.receiverPower(true)
        #expect(!session.isLocating)
        #expect(recorder.events.isEmpty)
        // The next run does not inherit it.
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(!session.isLocating)
        #expect(recorder.starts == 0)
    }

    @Test func aRestartForgetsThePowerUntilTheNewBootPowersItAgain() {
        let (session, recorder) = reading()
        session.guestRestarted()
        #expect(!session.isLocating)
        // The restart's own "off" event is a repeat of what is forgotten.
        session.receiverPower(false)
        #expect(recorder.stops == 1)
        session.receiverPower(true)
        #expect(session.isLocating)
        #expect(recorder.starts == 2)
    }

    @Test func theForegroundComingBackReadsAgainWhileThePowerHolds() {
        let (session, recorder) = reading()
        session.update(enabled: true, authorization: .precise, foreground: false, running: true)
        #expect(!session.isLocating)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(session.isLocating)
        #expect(recorder.starts == 2 && recorder.stops == 1 && recorder.discards == 0)
        // The same reading, so the same manager goes on.
        #expect(recorder.started[0] === recorder.started[1])
    }

    // MARK: A device that stands still

    @Test func nothingIsSeededFromTheSystem() {
        let (session, recorder) = ready()
        recorder.forget()
        session.receiverPower(true)
        // Only a start: the first position of a reading is one its manager
        // delivers.
        #expect(recorder.events == [.start])
        #expect(session.failure == nil)
    }

    @Test func theFirstPreciseAnswerOfALaunchIsNoChangeSoWhatItsManagerDeliversIsTheGuests() {
        // Nothing could have been read before the first answer: the position
        // the manager starts with, whatever its age, is the guest's, and the
        // receiver decides whether it is still worth reporting.
        let (session, recorder) = rig()
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        session.receiverPower(true)
        let held = measured(3600)
        session.stream.deliver(held)
        #expect(recorder.reports == [held])
    }

    @Test func aRegrantAfterTheAnswerWentIsAChangeAndNotAFirstAnswer() {
        // R7, renewed authorization: Precise, then iOS asks again (a one-time
        // grant ended), then Precise once more. Only the first answer of a
        // launch is no change: a position measured between the loss and the
        // regrant is not the new reading's.
        let (session, recorder) = reading()
        clocks.pass(10)
        session.update(enabled: true, authorization: .notDetermined, foreground: true, running: true)
        clocks.pass(5)
        let between = measured(2)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        session.receiverPower(true)
        recorder.forget()
        session.stream.deliver(between)
        #expect(recorder.reports.isEmpty)
        // One measured since is the guest's.
        let position = fresh()
        session.stream.deliver(position)
        #expect(recorder.reports == [position])
    }

    @Test func theFirstAnswerOfALaunchIsNoChangeOnlyWhenNothingWasAnsweredYet() {
        // The person answers iOS's question with Precise: still the first
        // answer, though the state was notDetermined for a while.
        let (session, recorder) = rig()
        session.update(enabled: true, authorization: .notDetermined, foreground: true, running: true)
        clocks.pass(10)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        session.receiverPower(true)
        let held = measured(3)
        session.stream.deliver(held)
        #expect(recorder.reports == [held])
    }

    @Test func aFirstAnswerThatReducesThePositionIsAChange() {
        // M1: the system's cache can hold a position of full accuracy from
        // before the person reduced it (here, a coordinate that says it is
        // 1.2 km uncertain): the reading is the guest's only from now.
        let (session, recorder) = rig()
        session.update(enabled: true, authorization: .approximate, foreground: true, running: true)
        session.receiverPower(true)
        #expect(recorder.events.contains(.discard) && recorder.reports.isEmpty)
        session.stream.deliver(measured(3600, approximate: true, accuracy: 1200))
        #expect(recorder.reports.isEmpty)
        let area = fresh(approximate: true)
        session.stream.deliver(area)
        #expect(recorder.reports == [area])
    }

    @Test func aLiveSessionNeverWithdrawsAPositionByItself() {
        let (session, recorder) = ready()
        recorder.forget()
        session.receiverPower(true)
        session.stream.deliver(fix())
        // The system has nothing new, however long: that is no failure.
        #expect(recorder.events == [.start, .report(fix())])
        #expect(session.isLocating && session.failure == nil)
    }

    @Test func thePositionTheReadingAcceptedIsOfferedAgainWhenItGoesOn() {
        // M3: a still device is not offered anything new while the receiver
        // powers off and on or Andarium goes to the background and back, and
        // the position this same reading accepted is what the receiver gets.
        let (session, recorder) = reading()
        let held = measured(100)
        session.stream.deliver(held)
        recorder.forget()
        session.receiverPower(false)
        session.receiverPower(true)
        #expect(recorder.reports == [held])
        session.update(enabled: true, authorization: .precise, foreground: false, running: true)
        clocks.pass(30)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(recorder.reports == [held, held])
        // No manager was made again for it.
        #expect(recorder.discards == 0 && recorder.started.allSatisfy { $0 === recorder.started[0] })
    }

    @Test func aDeliveryIsTheClassOfTheGrantOfTheReadingThatReceivedIt() {
        // Whatever the source tagged it: the class is the reading's.
        let (precise, preciseRecorder) = reading(.precise)
        let coarse = fix(approximate: true)
        precise.stream.deliver(coarse)
        #expect(preciseRecorder.reports == [fix(approximate: false, accuracy: 5000)])

        let (approximate, approximateRecorder) = reading(.approximate)
        let tagged = fresh(approximate: false)
        approximate.stream.deliver(
            fix(approximate: false, at: Double(tagged.utcNanoseconds) / 1e9, accuracy: 5000))
        #expect(approximateRecorder.reports.map(\.approximate) == [true])
    }

    @Test func anApproximateDeliveryFinerThanAReducedPositionCanBeIsDropped() {
        let area = LocationSession.reducedAccuracyFloor
        for (accuracy, delivered) in [(area - 1, false), (area, true), (5000.0, true), (8.0, false)] {
            let (session, recorder) = reading(.approximate)
            session.stream.deliver(fresh(approximate: true).with(accuracy: accuracy))
            #expect(recorder.reports.count == (delivered ? 1 : 0), Comment(rawValue: "accuracy \(accuracy)"))
        }
        // A reduced delivery with no accuracy at all cannot show it is reduced.
        let (session, recorder) = reading(.approximate)
        var unknown = fresh(approximate: true)
        unknown.horizontalAccuracy = nil
        session.stream.deliver(unknown)
        #expect(recorder.reports.isEmpty)
        // Full accuracy has no such floor.
        let (precise, preciseRecorder) = reading(.precise)
        precise.stream.deliver(fix(accuracy: 3))
        #expect(preciseRecorder.reports.count == 1)
    }

    @Test func aNewReadingOffersNothingAgain() {
        let (session, recorder) = reading()
        let held = measured(100)
        session.stream.deliver(held)
        session.receiverPower(false)
        session.receiverPower(true)
        #expect(recorder.reports == [held, held])
        // The switch going off and on is a change: nothing is offered.
        session.update(enabled: false, authorization: .precise, foreground: true, running: true)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        session.receiverPower(false)
        session.receiverPower(true)
        #expect(recorder.reports == [held, held])
        #expect(recorder.starts == 4)
    }

    // MARK: When iOS cannot read a position

    @Test func aDeviceThatCannotBePlacedKeepsTheHeldPositionAndShowsTheFailure() {
        let (session, recorder) = reading()
        session.stream.deliver(fix())
        recorder.forget()
        // iOS says this when it has nothing new, as a device that stands still
        // does: the receiver keeps what it holds, and the reading goes on.
        session.stream.failed(.unavailable)
        #expect(recorder.events.isEmpty)
        #expect(session.failure == .unavailable)
        #expect(session.isLocating)
        // The same failure again changes nothing.
        session.stream.failed(.unavailable)
        #expect(recorder.events.isEmpty)
        // The next position is the receiver's and ends the failure.
        session.stream.deliver(fix(at: 1_800_000_005))
        #expect(recorder.events == [.report(fix(at: 1_800_000_005))])
        #expect(session.failure == nil)
        // A failure after that is a new one, and drops nothing either.
        session.stream.failed(.unavailable)
        #expect(session.failure == .unavailable && recorder.clears == 0)
    }

    @Test func aRefusalAfterAnUnplacedDeviceStillDropsThePosition() {
        let (session, recorder) = reading()
        session.stream.deliver(fix())
        session.stream.failed(.unavailable)
        recorder.forget()
        session.stream.failed(.denied)
        #expect(recorder.events == [.clear, .discard])
        #expect(session.failure == .denied && !session.isLocating)
    }

    @Test func aRefusalEndsTheReadingAndDropsThePositionOnce() {
        let (session, recorder) = reading()
        session.stream.deliver(fix())
        recorder.forget()
        session.stream.failed(.denied)
        #expect(recorder.events == [.clear, .discard])
        #expect(session.failure == .denied)
        #expect(!session.isLocating)
        // What arrives after it is not the guest's.
        session.stream.deliver(fix(at: 1_800_000_006))
        #expect(recorder.reports.isEmpty)
        // The access arriving with the same state starts nothing again.
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        session.receiverPower(true)
        #expect(!session.isLocating && recorder.starts == 0)
    }

    @Test func readingStartsAgainWhenTheAccessChangesAfterARefusal() {
        let (session, recorder) = reading()
        session.stream.failed(.denied)
        // iOS says so through its own callback, and the person allows it again.
        session.update(enabled: true, authorization: .denied, foreground: true, running: true)
        recorder.forget()
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(session.isLocating && session.failure == nil)
        // The change of access drops what the receiver holds, as it always does.
        #expect(recorder.events == [.clear, .discard, .start])
        // A reading measured since the access changed is the guest's.
        let position = fresh()
        session.stream.deliver(position)
        #expect(recorder.reports == [position])
    }

    @Test func aFailureOutsideAReadingMeansNothing() {
        let (session, recorder) = ready()
        recorder.forget()
        session.stream.failed(.unavailable)
        session.stream.failed(.denied)
        #expect(session.failure == nil && recorder.events.isEmpty)
        // Nor after the reading paused: a late error of the old reading.
        session.receiverPower(true)
        session.receiverPower(false)
        recorder.forget()
        session.stream.failed(.unavailable)
        #expect(session.failure == nil && recorder.events.isEmpty)
    }

    @Test func aFailureEndsWithTheReading() {
        let (session, _) = reading()
        session.stream.failed(.unavailable)
        session.receiverPower(false)
        #expect(session.failure == nil)
        session.receiverPower(true)
        #expect(session.failure == nil)
    }

    @Test func aRefusalThatItselfFindsAStepOfTheWallClockStillEndsTheReading() {
        // P1: the current reading's denial is the event that detects the step.
        // The refusal ends the reading until the access changes, whatever else
        // the event finds.
        let (session, recorder) = reading()
        let reader = session.stream
        reader.deliver(measured(100))
        recorder.forget()
        clocks.set(-3600)
        clocks.pass(1)
        reader.failed(.denied)
        #expect(!session.isLocating && !recorder.reading && session.failure == .denied)
        #expect(recorder.starts == 0)
        // Nothing reads again, and nothing a manager delivers is the guest's.
        clocks.pass(1)
        session.stream.deliver(measured(0.5))
        session.receiverPower(false)
        session.receiverPower(true)
        #expect(recorder.starts == 0 && recorder.reports.isEmpty && !session.isLocating)
        // The access changing is what starts it again.
        session.update(enabled: true, authorization: .denied, foreground: true, running: true)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(session.isLocating && recorder.starts == 1)
    }

    @Test func aFailureOfAnEarlierReadingMeansNothing() {
        let (session, recorder) = reading()
        let old = session.stream
        session.update(enabled: false, authorization: .precise, foreground: true, running: true)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        recorder.forget()
        // The old manager's refusal, late: the new reading is not its to end.
        old.failed(.denied)
        old.failed(.unavailable)
        #expect(session.failure == nil && session.isLocating && recorder.events.isEmpty)
    }

    // MARK: Every change starts a new reading

    /// The changes, each of which ends with the reading going on under a new
    /// stream.
    enum Change: CaseIterable, Sendable {
        case switchOffAndOn, downgrade, refusal, runEndsAndStarts, clockNotification, clockFoundByTheClocks
    }

    private func change(_ change: Change, _ session: LocationSession) {
        switch change {
        case .switchOffAndOn:
            session.update(enabled: false, authorization: .precise, foreground: true, running: true)
            session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        case .downgrade:
            session.update(enabled: true, authorization: .approximate, foreground: true, running: true)
        case .refusal:
            session.stream.failed(.denied)
            session.update(enabled: true, authorization: .denied, foreground: true, running: true)
            session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        case .runEndsAndStarts:
            session.update(enabled: true, authorization: .precise, foreground: true, running: false)
            session.update(enabled: true, authorization: .precise, foreground: true, running: true)
            session.receiverPower(true)
        case .clockNotification:
            clocks.set(-3600)
            session.clockChanged()
        case .clockFoundByTheClocks:
            clocks.set(-3600)
            clocks.pass(1)
            session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        }
    }

    @Test(arguments: Change.allCases)
    func aChangeWithdrawsThePositionAndStartsANewManagerForANewReading(_ kind: Change) {
        let (session, recorder) = reading()
        session.stream.deliver(measured(100))
        let old = session.stream
        recorder.forget()
        change(kind, session)
        // The receiver's position goes before the old manager is discarded,
        // and the reading goes on with a manager of its own.
        let first = recorder.events.firstIndex(of: .clear)
        let discard = recorder.events.firstIndex(of: .discard)
        #expect(first != nil && discard != nil && first! < discard!)
        #expect(session.isLocating && recorder.reading)
        #expect(recorder.started.last === session.stream && session.stream !== old)
        // Nothing is offered again from the old reading.
        #expect(recorder.reports.isEmpty)
    }

    @Test(arguments: Change.allCases)
    func aCallbackOfAnEarlierReadingIsIgnoredWhateverItsTimestampSays(_ kind: Change) {
        let (session, recorder) = reading()
        let old = session.stream
        session.stream.deliver(measured(100))
        recorder.forget()
        change(kind, session)
        clocks.pass(5)
        // Measured after the change, and fresh by every clock: not the new
        // reading's, so not the guest's.
        let late = measured(0.2, accuracy: 5000)
        old.deliver(late)
        old.deliver(measured(0.1, accuracy: 5000))
        #expect(recorder.reports.isEmpty)
        // The same one from the new reading's manager is.
        session.stream.deliver(late)
        #expect(recorder.reports.map(\.measurement) == [late.measurement])
    }

    @Test func aChangeWhileTheReadingIsPausedStillDiscardsItsManager() {
        let (session, recorder) = reading()
        session.update(enabled: true, authorization: .precise, foreground: false, running: true)
        recorder.forget()
        session.update(enabled: true, authorization: .approximate, foreground: false, running: true)
        #expect(recorder.events == [.clear, .discard])
        session.update(enabled: true, authorization: .approximate, foreground: true, running: true)
        #expect(recorder.started.count == 2 && recorder.started[0] !== recorder.started[1])
    }

    @Test func updatesThatChangeNothingStartNoReading() {
        let (session, recorder) = reading()
        let stream = session.stream
        recorder.forget()
        for _ in 0..<3 {
            clocks.pass(1)
            session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        }
        #expect(recorder.events.isEmpty && session.stream === stream)
    }

    // MARK: What was withdrawn stays withdrawn

    /// The position the claim ended with stays withdrawn: a callback of the old
    /// reading is ignored whatever it says, and what the new reading's manager
    /// hands over (the system's cache) is the guest's only if it was measured
    /// after the claim ended.
    private func withdrawn(_ withdraw: (LocationSession) -> Void, again: (LocationSession) -> Void) {
        let (session, recorder) = reading()
        let before = measured(100)
        session.stream.deliver(before)
        #expect(recorder.reports == [before])
        let old = session.stream
        recorder.forget()

        clocks.pass(100)
        withdraw(session)
        again(session)
        let withdrawnAt = clocks.wallSeconds
        clocks.pass(10)
        session.receiverPower(true)
        #expect(session.isLocating)
        #expect(recorder.reports.isEmpty)
        // A callback of the old reading is not the guest's, and neither is one
        // that says it was measured after the claim ended.
        old.deliver(before)
        old.deliver(fix(at: withdrawnAt + 1))
        #expect(recorder.reports.isEmpty)
        // The new reading's manager hands over what the system holds: measured
        // before, or at the instant, it is not.
        session.stream.deliver(before)
        session.stream.deliver(fix(at: withdrawnAt - 5))
        session.stream.deliver(fix(at: withdrawnAt))
        #expect(recorder.reports.isEmpty)
        // A reading measured since is.
        session.stream.deliver(fix(at: withdrawnAt + 1))
        #expect(recorder.reports == [fix(at: withdrawnAt + 1)])
    }

    @Test func aRefusalEndsTheClaimOnWhatWasMeasuredBefore() {
        withdrawn(
            { session in
                session.stream.failed(.denied)
                session.update(enabled: true, authorization: .denied, foreground: true, running: true)
            },
            again: { $0.update(enabled: true, authorization: .precise, foreground: true, running: true) })
    }

    @Test func loseTheAccessAndGetItBackAndWhatWasMeasuredBeforeStaysWithdrawn() {
        withdrawn(
            { session in session.update(enabled: true, authorization: .servicesOff, foreground: true, running: true) },
            again: { $0.update(enabled: true, authorization: .precise, foreground: true, running: true) })
    }

    @Test func turningTheSwitchOffAndOnEndsTheClaimOnWhatWasMeasuredBefore() {
        withdrawn(
            { session in session.update(enabled: false, authorization: .precise, foreground: true, running: true) },
            again: { $0.update(enabled: true, authorization: .precise, foreground: true, running: true) })
    }

    @Test func aRunEndingEndsTheClaimOnWhatTheNextRunMightHold() {
        withdrawn(
            { session in session.update(enabled: true, authorization: .precise, foreground: true, running: false) },
            again: { $0.update(enabled: true, authorization: .precise, foreground: true, running: true) })
    }

    @Test func aChangeOfAccuracyEndsTheClaimOnWhatWasMeasuredBefore() {
        let (session, recorder) = reading(.precise)
        let precise = measured(100)
        session.stream.deliver(precise)
        session.update(enabled: true, authorization: .approximate, foreground: true, running: true)
        // The system's cache may hold a position of the grant that went.
        session.stream.deliver(measured(100, approximate: true))
        #expect(recorder.reports == [precise])
        // One measured since is the approximate position.
        let area = fresh(approximate: true)
        session.stream.deliver(area)
        #expect(recorder.reports == [precise, area])
        #expect(recorder.reports.map(\.approximate) == [false, true])
    }

    @Test func leavingTheFrontOrAPowerCycleWithdrawsNothingOfThePersons() {
        let (session, recorder) = reading()
        let held = measured(100)
        session.stream.deliver(held)
        recorder.forget()
        // The same stationary position is still the guest's when Andarium
        // comes back, and when the guest's receiver starts again.
        clocks.pass(100)
        session.update(enabled: true, authorization: .precise, foreground: false, running: true)
        clocks.pass(100)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(recorder.reports == [held])
        session.receiverPower(false)
        session.receiverPower(true)
        #expect(recorder.reports == [held, held])
    }

    @Test func aDeviceThatCannotBePlacedWithdrawsNothingOfThePersons() {
        let (session, recorder) = reading()
        let held = measured(100)
        session.stream.deliver(held)
        recorder.forget()
        clocks.pass(100)
        session.stream.failed(.unavailable)
        session.receiverPower(false)
        session.receiverPower(true)
        #expect(recorder.reports == [held])
    }

    // MARK: A wall clock that is set

    @Test func aSecondWithdrawalAfterTheWallClockWentBackDoesNotMoveTheFirstBack() {
        let (session, recorder) = reading()
        let held = measured(100)
        session.stream.deliver(held)
        let first = session.stream
        recorder.forget()

        // The switch goes off and on: the held position is withdrawn.
        clocks.pass(100)
        session.update(enabled: false, authorization: .precise, foreground: true, running: true)
        clocks.pass(5)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(recorder.reports.isEmpty)

        // The wall clock is set back an hour, and the person turns the switch
        // off and on again: the same position is still withdrawn.
        clocks.set(-3600)
        session.clockChanged()
        clocks.pass(5)
        session.update(enabled: false, authorization: .precise, foreground: true, running: true)
        clocks.pass(5)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        session.receiverPower(false)
        session.receiverPower(true)
        first.deliver(held)
        session.stream.deliver(held)
        #expect(recorder.reports.isEmpty)
    }

    @Test func aQueuedPositionIsNotTaggedOfAnotherGrantWhenTheWallClockWasSetAndPreciseWasTurnedOff() {
        // R2: a fast wall clock is corrected backward and, in the same visit to
        // Settings, Precise Location is turned off. A callback of the old
        // manager, still queued, is forwarded after the change.
        let (session, recorder) = reading(.precise)
        let origin = clocks.wallSeconds
        let precise = fix(at: origin + 0.7, accuracy: 1200)
        session.stream.deliver(precise)
        #expect(recorder.reports == [precise])
        let queued = session.stream
        clocks.pass(61)
        clocks.set(-62)
        clocks.pass(1.5)
        session.update(enabled: true, authorization: .approximate, foreground: true, running: true)
        clocks.pass(1)
        // By the wall clock the position was measured just now; it is not an
        // approximate position of the person's.
        queued.deliver(precise)
        #expect(recorder.reports == [precise])
        // Nor is it when the new reading's manager hands it over: it is a
        // measurement an earlier reading accepted, whatever class it is tagged.
        session.stream.deliver(fix(approximate: true, at: origin + 0.7, accuracy: 1200))
        #expect(recorder.reports == [precise])
    }

    @Test func aPositionMeasuredJustAfterTheSwitchWentOffIsNotTheGuestsWhenItArrivesAfterItCameOn() {
        // R7, no step: the old manager was still reading a moment after the
        // switch went off, and its callback arrives after the switch is on.
        let (session, recorder) = reading()
        let old = session.stream
        clocks.pass(10)
        session.update(enabled: false, authorization: .precise, foreground: true, running: true)
        let off = clocks.wallSeconds
        clocks.pass(1)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        old.deliver(fix(at: off + 0.2))
        #expect(recorder.reports.isEmpty)
    }

    @Test func aPositionMeasuredBeforeTheSwitchWentOffIsNotTheGuestsAfterABackwardStep() {
        // R7, with a step: the wall clock is set back while the switch is off,
        // so that the position's time describes an instant after the switch
        // came on again.
        let (session, recorder) = reading()
        let old = session.stream
        clocks.pass(10)
        let queued = measured(1)
        session.update(enabled: false, authorization: .precise, foreground: true, running: true)
        clocks.pass(1.5)
        clocks.set(-3)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        clocks.pass(1)
        old.deliver(queued)
        #expect(recorder.reports.isEmpty)
    }

    @Test func aPositionDeliveredAgainAfterTheWallClockWentBackIsNotTheNewReadings() {
        let (session, recorder) = reading()
        let origin = clocks.wallSeconds
        let held = fix(at: origin + 0.7)
        session.stream.deliver(held)
        #expect(recorder.reports == [held])
        let old = session.stream
        recorder.forget()
        clocks.pass(61)
        // The wall clock is set back 62 seconds: by it the position was
        // measured just now. It was measured 61 seconds ago.
        clocks.set(-62)
        clocks.pass(1.5)
        session.clockChanged()
        clocks.pass(1)
        old.deliver(held)
        session.stream.deliver(held)
        #expect(recorder.reports.isEmpty)
    }

    @Test func aPositionAcceptedAfterAClockStepIsOfferedAgainWhenTheForegroundComesBack() {
        // M3: after a fast clock is corrected backward, a still device gets a
        // valid reading and the person switches apps and returns: the position
        // the reading accepted is the guest's again, though its time lies in
        // the stretch the wall clock has now covered twice.
        let (session, recorder) = reading()
        clocks.pass(30)
        clocks.set(-62)
        session.clockChanged()
        let position = fresh()
        session.stream.deliver(position)
        #expect(recorder.reports == [position])
        recorder.forget()
        session.update(enabled: true, authorization: .precise, foreground: false, running: true)
        clocks.pass(5)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(recorder.reports == [position])
        session.update(enabled: true, authorization: .precise, foreground: false, running: true)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(recorder.reports == [position, position])
    }

    @Test func aStepOfTheWallClockClearsTheReceiversPositionAtOnce() {
        // M2: the receiver does not keep a position of before the step until
        // it expires.
        let (session, recorder) = reading()
        session.stream.deliver(measured(100))
        recorder.forget()
        clocks.set(-3600)
        session.clockChanged()
        #expect(recorder.events == [.clear, .discard, .start])
        #expect(session.isLocating)
    }

    @Test func aReceiverPoweredOnAfterAStepOfTheWallClockIsNotGivenThePositionOfBefore() {
        // P2: network time corrects a fast clock while the guest's receiver is
        // off, and the receiver's reopen is processed before the system's
        // notification.
        let (session, recorder) = reading()
        session.stream.deliver(measured(100))
        session.receiverPower(false)
        recorder.forget()
        clocks.set(-10)
        clocks.pass(1)
        session.receiverPower(true)
        #expect(recorder.reports.isEmpty)
        #expect(recorder.events == [.clear, .discard, .start])
        // What its new manager delivers is the new reading's.
        let position = fresh()
        session.stream.deliver(position)
        #expect(recorder.reports == [position])
    }

    @Test func aStepNobodyToldUsOfClearsTheReceiversPositionAtTheNextEvent() {
        let (session, recorder) = reading()
        session.stream.deliver(measured(100))
        let old = session.stream
        clocks.pass(30)
        recorder.forget()
        clocks.set(-62)
        clocks.pass(1)
        // The event that finds it is a callback of the old reading's manager:
        // it is ignored, and the receiver's position is gone.
        old.deliver(measured(100))
        #expect(recorder.events == [.clear, .discard, .start])
        #expect(session.stream !== old)

        recorder.forget()
        clocks.set(3600)
        clocks.pass(1)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(recorder.events == [.clear, .discard, .start])
        clocks.set(-7200)
        clocks.pass(1)
        session.stream.failed(.unavailable)
        #expect(recorder.clears == 2)
    }

    @Test func aSmallStepTheSystemTellsUsOfIsAChangeToo() {
        // The clocks alone would take 1.5 seconds for a slew; the system's
        // notification says the wall clock was set.
        let (session, recorder) = reading()
        session.stream.deliver(measured(100))
        recorder.forget()
        clocks.set(1.5)
        session.clockChanged()
        #expect(recorder.events == [.clear, .discard, .start])
    }

    @Test func aSlewOfTheWallClockIsNoStep() {
        let (session, recorder) = reading()
        session.stream.deliver(measured(100))
        recorder.forget()
        clocks.set(1.5)
        clocks.pass(1)
        session.update(enabled: true, authorization: .precise, foreground: true, running: true)
        #expect(recorder.events.isEmpty)
    }

    @Test func readingsAfterTheWallClockWentBackAreTheGuestsAtOnceUnderReducedAccess() {
        let (session, recorder) = reading(.approximate)
        recorder.forget()
        clocks.pass(30)

        // The wall clock is set back a day. A reading queued from before is
        // ambiguous and dropped; one measured since is the guest's, whatever
        // the wall clock has yet to reach.
        let old = session.stream
        let queued = fix(approximate: true, at: clocks.wallSeconds - 5)
        clocks.set(-86_400)
        session.clockChanged()
        clocks.pass(1)
        old.deliver(queued)
        session.stream.deliver(queued)
        #expect(recorder.reports.isEmpty)
        let position = fix(approximate: true, at: clocks.wallSeconds - 0.2)
        session.stream.deliver(position)
        #expect(recorder.reports == [position])
    }

    @Test func aStepOfTheWallClockNobodyToldUsOfIsFoundByTheClocksDisagreeing() {
        let (session, recorder) = reading()
        clocks.pass(30)
        session.stream.deliver(measured(1))
        #expect(recorder.reports.count == 1)
        recorder.forget()
        let old = session.stream

        // No notification: the wall clock is simply 62 seconds behind at the
        // next event. A reading measured 100 seconds ago looks 39 seconds old
        // by it, as if measured since; the clocks disagree, so the callback
        // that carries it, of the reading before, is ignored, and the next
        // reading, measured after it, is the guest's.
        let queued = measured(100)
        clocks.set(-62)
        clocks.pass(1)
        old.deliver(queued)
        #expect(recorder.reports.isEmpty)
        clocks.pass(1)
        let position = measured(0.2)
        session.stream.deliver(position)
        #expect(recorder.reports == [position])
    }

    @Test func aPositionOfAnotherEpochOfTheWallClockIsNeverTheGuests() {
        let (session, recorder) = reading()
        recorder.forget()
        // Dated far ahead of the wall clock, or far behind it, a position is
        // not a measurement of now: ahead of it cannot be told from a clock
        // that has since been set back.
        session.stream.deliver(fix(at: clocks.wallSeconds + 86_400))
        #expect(recorder.reports.isEmpty)
        // Behind it is only old, which the receiver weighs.
        let old = fix(at: clocks.wallSeconds - 86_400)
        session.stream.deliver(old)
        #expect(recorder.reports == [old])
    }

    // MARK: The class of a position

    @Test func aChangeOfAccuracyDropsTheHeldPositionBeforeTheNextOne() {
        let (session, recorder) = reading(.precise)
        session.stream.deliver(fix())
        let old = session.stream
        recorder.forget()
        session.update(enabled: true, authorization: .approximate, foreground: true, running: true)
        // The change is a new reading: the receiver's position goes, then the
        // old manager, and a new one reads.
        #expect(recorder.events == [.clear, .discard, .start])
        let area = fresh(approximate: true)
        // A position still on its way from before the change is the old
        // reading's: it is not the guest's, whatever it is tagged.
        old.deliver(area)
        #expect(recorder.reports.isEmpty)
        session.stream.deliver(area)
        #expect(recorder.reports == [area])
        #expect(session.isLocating && recorder.stops == 0)
    }

    @Test func aChangeOfAuthorizationThatEndsTheReadingDropsThePositionOnce() {
        let (session, recorder) = reading(.precise)
        session.stream.deliver(fix())
        recorder.forget()
        session.update(enabled: true, authorization: .denied, foreground: true, running: true)
        #expect(recorder.events == [.clear, .discard])
        #expect(recorder.clears == 1)
    }

    @Test func aPositionIsPassedOnWholeAndInOrder() {
        let (session, recorder) = reading()
        let first = LocationFix(
            utcNanoseconds: 1, latitude: 1, longitude: 2, approximate: false, altitude: 3, ellipsoidalAltitude: 4,
            horizontalAccuracy: 5, verticalAccuracy: 6, speed: 7, speedAccuracy: 8, course: 9, courseAccuracy: 10)
        let second = fix(at: 1_800_000_003)
        session.stream.deliver(first)
        session.stream.deliver(second)
        #expect(recorder.reports == [first, second])
    }
}

private extension LocationFix {
    func with(accuracy: Double) -> LocationFix {
        var copy = self
        copy.horizontalAccuracy = accuracy
        return copy
    }
}

/// What a reading from iOS becomes: a field iOS marks invalid is left out,
/// never sent as zero.
struct LocationFixTests {
    private func reading(
        horizontal: Double = 6, vertical: Double = 4, speed: Double = 1.5, speedAccuracy: Double = 0.2,
        course: Double = 90, courseAccuracy: Double = 12, latitude: Double = 37.3349, longitude: Double = -122.009
    ) -> LocationReading {
        LocationReading(
            timestamp: Date(timeIntervalSince1970: 1_800_000_000.25), latitude: latitude, longitude: longitude,
            altitude: 20, ellipsoidalAltitude: 52, horizontalAccuracy: horizontal, verticalAccuracy: vertical,
            speed: speed, speedAccuracy: speedAccuracy, course: course, courseAccuracy: courseAccuracy)
    }

    @Test func aFullReadingKeepsEveryField() throws {
        let fix = try #require(LocationFix(reading(), approximate: false))
        #expect(fix.utcNanoseconds == 1_800_000_000_250_000_000)
        #expect(fix.latitude == 37.3349 && fix.longitude == -122.009)
        #expect(!fix.approximate)
        #expect(fix.altitude == 20 && fix.ellipsoidalAltitude == 52 && fix.verticalAccuracy == 4)
        #expect(fix.horizontalAccuracy == 6)
        #expect(fix.speed == 1.5 && fix.speedAccuracy == 0.2)
        #expect(fix.course == 90 && fix.courseAccuracy == 12)
    }

    @Test func theClassIsWhateverTheCallerSaysIOSGrantedAtDelivery() throws {
        #expect(try #require(LocationFix(reading(), approximate: true)).approximate)
    }

    @Test func aNegativeVerticalAccuracyTakesTheAltitudesWithIt() throws {
        let fix = try #require(LocationFix(reading(vertical: -1), approximate: false))
        #expect(fix.altitude == nil && fix.ellipsoidalAltitude == nil && fix.verticalAccuracy == nil)
        #expect(fix.horizontalAccuracy == 6)
    }

    @Test func aNegativeSpeedOrCourseIsLeftOutWithItsAccuracy() throws {
        let fix = try #require(LocationFix(reading(speed: -1, speedAccuracy: 0.2, course: -1, courseAccuracy: 3), approximate: false))
        #expect(fix.speed == nil && fix.speedAccuracy == nil)
        #expect(fix.course == nil && fix.courseAccuracy == nil)
    }

    @Test func aValidValueWithAnInvalidAccuracyKeepsTheValueOnly() throws {
        let fix = try #require(LocationFix(reading(speedAccuracy: -1, courseAccuracy: -1), approximate: false))
        #expect(fix.speed == 1.5 && fix.speedAccuracy == nil)
        #expect(fix.course == 90 && fix.courseAccuracy == nil)
    }

    @Test func aZeroIsAValueAndStays() throws {
        let fix = try #require(LocationFix(reading(speed: 0, course: 0), approximate: false))
        #expect(fix.speed == 0 && fix.course == 0)
    }

    @Test func aReadingWithoutAValidPositionIsNoFix() {
        #expect(LocationFix(reading(horizontal: -1), approximate: false) == nil)
        #expect(LocationFix(reading(horizontal: .nan), approximate: false) == nil)
        #expect(LocationFix(reading(latitude: 91), approximate: false) == nil)
        #expect(LocationFix(reading(latitude: .nan), approximate: false) == nil)
        #expect(LocationFix(reading(longitude: 181), approximate: false) == nil)
        #expect(LocationFix(reading(longitude: -180.5), approximate: false) == nil)
    }

    @Test func theHemispheresAndTheEdgesAreKept() throws {
        let south = try #require(LocationFix(reading(latitude: -33.8568, longitude: 151.2153), approximate: false))
        #expect(south.latitude == -33.8568 && south.longitude == 151.2153)
        #expect(LocationFix(reading(latitude: 90, longitude: -180), approximate: false) != nil)
    }

    @Test func nonFiniteOptionalValuesAreLeftOut() throws {
        var odd = reading()
        odd.altitude = .nan
        odd.speed = .infinity
        let fix = try #require(LocationFix(odd, approximate: false))
        #expect(fix.altitude == nil)
        #expect(fix.ellipsoidalAltitude == 52)
        #expect(fix.speed == nil && fix.speedAccuracy == nil)
    }
}

struct LocationAuthorizationTests {
    @Test func onlyAllowedAccessReadsAndOnlyReducedAccessIsApproximate() {
        let all: [LocationAuthorization] = [.notDetermined, .servicesOff, .restricted, .denied, .precise, .approximate]
        #expect(all.filter(\.allowsLocating) == [.precise, .approximate])
        #expect(all.filter(\.isApproximate) == [.approximate])
        #expect(all.filter(\.refuses) == [.servicesOff, .restricted, .denied])
    }

    private let host = HostDevice(
        name: "iPad", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000
    )

    @Test func theChoiceIsOffForANewGuestAndForOneStoredBefore() throws {
        #expect(!Guest.fresh(on: host).location)
        let before = Data(#"{"cores":2,"memoryMiB":1024,"capacityGiB":8,"microphone":true,"includeInBackups":false}"#.utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: before).location == false)
    }

    @Test func theChoiceIsKeptAsChosenThroughSaveAndErase() throws {
        var guest = Guest.fresh(on: host)
        guest.location = true
        let saved = try JSONEncoder().encode(guest)
        #expect(try JSONDecoder().decode(Guest.self, from: saved).location)
        #expect(try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest.erased)).location)
        guest.location = false
        #expect(try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest)).location == false)
    }
}

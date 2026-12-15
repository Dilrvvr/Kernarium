// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

/// The key store stream's rules (`GuestKeyStoreRules.swift`): the bounds of
/// the stream, the two readiness clocks, the one 704 connection per boot,
/// the bounded recovery, and the one answer to every re-key record.
struct GuestKeyStoreRulesTests {
    /// A call that changes the value it is made on: `#expect` cannot hold one itself.
    private func call<R>(_ body: () -> R) -> R { body() }

    private let boot: [UInt8] = Array(0x10 ... 0x1f)

    // MARK: The bounds

    @Test func theBoundsAreTheDesignsNumbers() {
        #expect(KeyStoreTiming.halDeadline == 60)
        #expect(KeyStoreTiming.bootstrapAcknowledgement == 600)
        #expect(KeyStoreTiming.keyMintReady == 30)
        #expect(KeyStoreTiming.property == 30)
        #expect(KeyStoreTiming.rekeyAnswerHold == 5)
        #expect(KeyStoreTiming.rekeyRun == 600)
        #expect(KeyStoreTiming.crashLoopWindow == 300)
        #expect(KeyStoreTiming.crashLoopRestarts == 3)
    }

    // MARK: The ready property

    @Test func theReadyPropertyIsTheBootIDAndTheEpoch() throws {
        #expect(KeyStoreReadyProperty.name == "keystore.kernarium.ready")
        let property = KeyStoreReadyProperty(bootID: boot, epoch: 2)
        #expect(property.value == "101112131415161718191a1b1c1d1e1f:2")
        #expect(KeyStoreReadyProperty(value: property.value) == property)
        #expect(KeyStoreReadyProperty(value: "00000000000000000000000000000000:4294967295")?.epoch == .max)
    }

    @Test func aReadyPropertyThatIsNotExactlyThatIsNotRead() {
        let id = "101112131415161718191a1b1c1d1e1f"
        var bad: [String] = [
            "", ":", id, id + ":", id + ":0", id + ":01", id + ":+1", id + ":-1", id + ":1:2", id + ":1 ",
            id + ":4294967296", id + ":12345678901", id + ":x",
        ]
        bad += [
            id.uppercased() + ":1", String(id.dropLast()) + ":1", id + "00:1", "g" + id.dropFirst() + ":1",
            " " + id + ":1", id + "\n:1",
        ]
        // 32 bytes whose last character is multibyte: not stepped over, refused.
        let head30 = String(id.prefix(30)), head28 = String(id.prefix(28)), head31 = String(id.prefix(31))
        bad += [head30 + "\u{e9}:1", head28 + "\u{e9}\u{e9}:1", head31 + "\u{e9}:1", "\u{e9}" + head30 + ":1"]
        for value in bad {
            #expect(KeyStoreReadyProperty(value: value) == nil, "\(value.debugDescription)")
        }
    }

    // MARK: The two readiness clocks

    private func started(deliveredAt time: TimeInterval = 100) -> KeyStoreReadiness {
        var readiness = KeyStoreReadiness(bootID: boot)
        readiness.delivered(at: time)
        return readiness
    }

    @Test func nothingIsDueBeforeTheDeliver() {
        let readiness = KeyStoreReadiness(bootID: boot)
        #expect(readiness.outcome(at: 1_000_000) == .waiting)
        #expect(readiness.keyMintDeadline == nil)
        #expect(readiness.propertyDeadline == nil)
    }

    @Test func keyMintsReadyIsDueThirtySecondsAfterTheDeliver() {
        let readiness = started(deliveredAt: 100)
        #expect(readiness.keyMintDeadline == 130)
        #expect(readiness.outcome(at: 100) == .waiting)
        #expect(readiness.outcome(at: 130) == .waiting)
        #expect(readiness.outcome(at: 130.001) == .failed(.keyMintNotReady))
    }

    @Test func readinessNeedsBothKeyMintsReadyAndThePropertyOfTheSameEpoch() {
        var readiness = started()
        readiness.adbConnected(at: 105)
        readiness.keyMintReady(epoch: 1)
        #expect(readiness.outcome(at: 110) == .waiting)
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 1))
        #expect(readiness.outcome(at: 110) == .ready)
        // Ready is ready: the clocks have nothing more to say.
        #expect(readiness.outcome(at: 1_000_000) == .ready)
    }

    @Test func thePropertyMayComeBeforeKeyMintsReady() {
        var readiness = started()
        readiness.adbConnected(at: 101)
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 1))
        #expect(readiness.outcome(at: 102) == .waiting)
        readiness.keyMintReady(epoch: 1)
        #expect(readiness.outcome(at: 102) == .ready)
    }

    @Test func thePropertysClockRunsFromTheLaterOfTheDeliverAndTheFirstAdbConnection() {
        // adb comes up 400 s after the DELIVER: the property has until 30 s after that.
        var late = started(deliveredAt: 100)
        late.keyMintReady(epoch: 1)
        #expect(late.propertyDeadline == nil)
        late.adbConnected(at: 500)
        #expect(late.propertyDeadline == 530)
        #expect(late.outcome(at: 529) == .waiting)
        #expect(late.outcome(at: 530) == .waiting)
        #expect(late.outcome(at: 530.001) == .failed(.propertyNotSet))
        // adb was up before the DELIVER: 30 s from the DELIVER.
        var early = started(deliveredAt: 100)
        early.adbConnected(at: 50)
        #expect(early.propertyDeadline == 130)
    }

    @Test func aBootWhoseAdbNeverConnectsNeverFailsThePropertyClock() {
        var readiness = started()
        readiness.keyMintReady(epoch: 1)
        #expect(readiness.outcome(at: 100 + 3_600) == .waiting)
        // KeyMint's own clock still runs without adb.
        #expect(started().outcome(at: 131) == .failed(.keyMintNotReady))
    }

    @Test func onlyTheFirstAdbConnectionStartsTheClock() {
        var readiness = started(deliveredAt: 100)
        readiness.adbConnected(at: 200)
        readiness.adbConnected(at: 900)
        #expect(readiness.propertyDeadline == 230)
    }

    @Test func anEpochStartsBothChecksOverForTheNewEpoch() {
        var readiness = started(deliveredAt: 100)
        readiness.adbConnected(at: 101)
        readiness.keyMintReady(epoch: 1)
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 1))
        #expect(readiness.outcome(at: 110) == .ready)
        readiness.epochCounted(2, at: 1_000)
        #expect(readiness.outcome(at: 1_001) == .waiting)
        #expect(readiness.keyMintDeadline == 1_030)
        // The clock of the property is 30 s from the EPOCH: adb has long been up.
        #expect(readiness.propertyDeadline == 1_030)
        #expect(readiness.outcome(at: 1_030.001) == .failed(.keyMintNotReady))
        readiness.keyMintReady(epoch: 2)
        #expect(readiness.outcome(at: 1_020) == .waiting)
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 2))
        #expect(readiness.outcome(at: 1_020) == .ready)
    }

    @Test func aReadyOrPropertyOfAnEarlierEpochDoesNotCount() {
        var readiness = started(deliveredAt: 100)
        readiness.adbConnected(at: 101)
        readiness.epochCounted(2, at: 200)
        // The earlier epoch's property is still set and its READY comes late: neither counts.
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 1))
        readiness.keyMintReady(epoch: 1)
        #expect(readiness.outcome(at: 205) == .waiting)
        readiness.keyMintReady(epoch: 2)
        #expect(readiness.outcome(at: 205) == .waiting)
        #expect(readiness.outcome(at: 230.001) == .failed(.propertyNotSet))
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 2))
        #expect(readiness.outcome(at: 230.001) == .ready)
    }

    @Test func aPropertyOfAnotherBootDoesNotCount() {
        var readiness = started()
        readiness.adbConnected(at: 101)
        readiness.keyMintReady(epoch: 1)
        readiness.propertyRead(KeyStoreReadyProperty(bootID: Array(repeating: 0, count: 16), epoch: 1))
        #expect(readiness.outcome(at: 110) == .waiting)
    }

    @Test func aRedeliveryStartsOverAfterAHalRestart() {
        var readiness = started(deliveredAt: 100)
        readiness.adbConnected(at: 101)
        readiness.keyMintReady(epoch: 1)
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 1))
        readiness.delivered(at: 300)
        #expect(readiness.outcome(at: 301) == .waiting)
        #expect(readiness.keyMintDeadline == 330)
        #expect(readiness.propertyDeadline == 330)
        // Neither the READY nor the property of the run before counts for the new one.
        readiness.keyMintReady(epoch: 1)
        #expect(readiness.outcome(at: 302) == .waiting)
        readiness.propertyRead(KeyStoreReadyProperty(bootID: boot, epoch: 1))
        #expect(readiness.outcome(at: 302) == .ready)
    }

    @Test func aReadyBeforeAnyDeliverIsDropped() {
        var readiness = KeyStoreReadiness(bootID: boot)
        readiness.keyMintReady(epoch: 1)
        readiness.delivered(at: 10)
        #expect(readiness.outcome(at: 11) == .waiting)
    }

    // MARK: One 704 connection per boot

    @Test func theHostMakesOneConnectionToTheBootstrapPerBoot() {
        var rule = KeyStoreBootstrapRule()
        // Attempts that nothing accepts leave the allowance: the host keeps trying.
        #expect(rule.mayConnect)
        #expect(rule.mayConnect)
        rule.connectionAccepted()
        #expect(!rule.mayConnect)
        // Whatever happens to it: acknowledged or not, a second connection is never made.
        rule.acknowledgementReceived()
        #expect(rule.isAcknowledged)
        #expect(!rule.mayConnect)
        rule.connectionAccepted()
        #expect(!rule.mayConnect)
        var failed = KeyStoreBootstrapRule()
        failed.connectionAccepted()
        #expect(!failed.isAcknowledged)
        #expect(!failed.mayConnect)
    }

    @Test func aBootstrapAckWithoutAConnectionIsNothing() {
        var rule = KeyStoreBootstrapRule()
        rule.acknowledgementReceived()
        #expect(!rule.isAcknowledged)
    }

    @Test func theBootstrapsAndTheHalsDeadlinesRunFromTheirOwnStarts() {
        let rule = KeyStoreBootstrapRule()
        #expect(rule.acknowledgementDeadline(bootStartedAt: 50) == 650)
        #expect(rule.halDeadline(acknowledgedAt: 80) == 140)
    }

    // MARK: Bounded recovery

    @Test func theGuestRestartsOnceAndASecondFailureStops() {
        let triggers: [KeyStoreRecovery.Trigger] = [
            .readinessFailed(.keyMintNotReady), .readinessFailed(.propertyNotSet), .endedBeforeAcknowledgement,
            .proofKeptFailing(.weaver), .crashLoop(.keyMint),
        ]
        for first in triggers {
            for second in triggers {
                var recovery = KeyStoreRecovery()
                #expect(call { recovery.failed(first) } == .restartGuest)
                #expect(recovery.restarts == 1)
                #expect(call { recovery.failed(second) } == .stop, "\(first) then \(second)")
                #expect(call { recovery.failed(first) } == .stop)
            }
        }
    }

    @Test func noAcknowledgementInTenMinutesAlwaysStops() {
        var fresh = KeyStoreRecovery()
        #expect(call { fresh.failed(.noAcknowledgement) } == .stop)
        #expect(fresh.restarts == 0)
        var used = KeyStoreRecovery()
        _ = used.failed(.endedBeforeAcknowledgement)
        #expect(call { used.failed(.noAcknowledgement) } == .stop)
    }

    @Test func aRestartedGuestIsANewRunWithItsOwnOneRestart() {
        var recovery = KeyStoreRecovery()
        _ = recovery.failed(.endedBeforeAcknowledgement)
        #expect(call { recovery.failed(.endedBeforeAcknowledgement) } == .stop)
        // A new run starts with a new value.
        var again = KeyStoreRecovery()
        #expect(call { again.failed(.endedBeforeAcknowledgement) } == .restartGuest)
    }

    @Test func theThirdRestartOfOneRoleInFiveMinutesIsACrashLoop() {
        var window = KeyStoreRestartWindow()
        #expect(!call { window.restarted(.keyMint, at: 0) })
        #expect(!call { window.restarted(.keyMint, at: 100) })
        #expect(call { window.restarted(.keyMint, at: 200) })
        #expect(call { window.restarted(.keyMint, at: 210) })
    }

    @Test func restartsOutsideTheWindowOrOfOtherRolesDoNotAddUp() {
        var window = KeyStoreRestartWindow()
        #expect(!call { window.restarted(.weaver, at: 0) })
        #expect(!call { window.restarted(.keyMint, at: 10) })
        #expect(!call { window.restarted(.fingerprint, at: 20) })
        #expect(!call { window.restarted(.weaver, at: 100) })
        // The first weaver restart is 300 s old by now: it is out of the window.
        #expect(!call { window.restarted(.weaver, at: 300) })
        // The ones at 100 and 300 are within it, and so is this third one.
        #expect(call { window.restarted(.weaver, at: 301) })
        // A restart exactly the window ago is out; one a moment short of it is in.
        var out = KeyStoreRestartWindow()
        _ = out.restarted(.keyMint, at: 0)
        _ = out.restarted(.keyMint, at: 150)
        #expect(!call { out.restarted(.keyMint, at: 300) })
        var inside = KeyStoreRestartWindow()
        _ = inside.restarted(.keyMint, at: 0)
        _ = inside.restarted(.keyMint, at: 150)
        #expect(call { inside.restarted(.keyMint, at: 299.999) })
    }

    // MARK: One answer per re-key record

    @Test func everyRecordGetsExactlyOneAnswer() {
        var answers = KeyStoreRekeyAnswers()
        for id: UInt32 in [7, 8, 9] { #expect(call { answers.record(id: id, at: 0) }) }
        #expect(answers.openRecords == [7, 8, 9])
        #expect(call { answers.answer(id: 8, at: 1) } == .accepted)
        #expect(call { answers.answer(id: 8, at: 1) } == .duplicate)
        #expect(call { answers.answer(id: 7, at: 2) } == .accepted)
        #expect(answers.openRecords == [9])
        #expect(call { answers.answer(id: 9, at: 2) } == .accepted)
        #expect(answers.openRecords.isEmpty)
        #expect(call { answers.answer(id: 9, at: 2) } == .duplicate)
    }

    @Test func anAnswerForARecordNobodySentIsDropped() {
        var answers = KeyStoreRekeyAnswers()
        #expect(call { answers.answer(id: 1, at: 0) } == .unknown)
        answers.record(id: 2, at: 0)
        #expect(call { answers.answer(id: 1, at: 0) } == .unknown)
        #expect(answers.openRecords == [2])
    }

    @Test func anAnswerFiveSecondsAfterTheRecordIsLate() {
        var answers = KeyStoreRekeyAnswers()
        answers.record(id: 1, at: 10)
        answers.record(id: 2, at: 10)
        #expect(call { answers.answer(id: 1, at: 14.999) } == .accepted)
        #expect(call { answers.answer(id: 2, at: 15) } == .late)
        // The hold is released for good: a later answer is dropped too, and the record is no longer waiting.
        #expect(call { answers.answer(id: 2, at: 15.5) } == .late)
        #expect(answers.openRecords.isEmpty)
    }

    @Test func holdsThatHaveRunOutAreReleasedByTheClock() {
        var answers = KeyStoreRekeyAnswers()
        answers.record(id: 1, at: 0)
        answers.record(id: 2, at: 3)
        answers.record(id: 3, at: 4)
        _ = answers.answer(id: 3, at: 4)
        #expect(call { answers.expire(at: 4.9) } == [])
        #expect(call { answers.expire(at: 5) } == [1])
        #expect(call { answers.expire(at: 5) } == [])
        #expect(call { answers.expire(at: 100) } == [2])
        // An answered record is not released, and answers again as a duplicate.
        #expect(call { answers.answer(id: 3, at: 100) } == .duplicate)
        #expect(call { answers.answer(id: 1, at: 100) } == .late)
    }

    @Test func theEndOfTheRunOrADroppedConnectionReleasesEveryHold() {
        var answers = KeyStoreRekeyAnswers()
        for id: UInt32 in [1, 2, 3] { answers.record(id: id, at: 0) }
        _ = answers.answer(id: 2, at: 1)
        #expect(call { answers.close() } == [1, 3])
        #expect(answers.openRecords.isEmpty)
        #expect(call { answers.answer(id: 1, at: 2) } == .late)
        #expect(call { answers.answer(id: 3, at: 2) } == .late)
        #expect(call { answers.answer(id: 2, at: 2) } == .duplicate)
        #expect(call { answers.close() } == [])
    }

    @Test func aRequestIDCannotBeUsedForTwoRecords() {
        var answers = KeyStoreRekeyAnswers()
        #expect(call { answers.record(id: 5, at: 0) })
        #expect(!call { answers.record(id: 5, at: 1) })
        _ = answers.answer(id: 5, at: 1)
        #expect(!call { answers.record(id: 5, at: 2) })
        _ = answers.close()
        #expect(!call { answers.record(id: 5, at: 3) })
    }
}

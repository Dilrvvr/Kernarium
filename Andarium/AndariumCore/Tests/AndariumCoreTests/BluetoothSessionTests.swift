// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// The session over a socketpair whose other end plays the guest's HAL, with a scripted radio, a clock and a timer
/// the test moves.
struct BluetoothSessionTests {
    private let second = BluetoothLimits.nanosecondsPerSecond

    // MARK: No bit, no Bluetooth

    @Test func withoutTheBitNothingIsMade() {
        let rig = SessionRig(listening: true)
        rig.update(enabled: false, running: true, booted: true)
        rig.run(seconds: 5, step: 250)
        #expect(rig.attempts.isEmpty)
        #expect(rig.allRadios.isEmpty)
        #expect(rig.guest == nil)
        #expect(rig.timer.deadline == nil)
        // A run that is not a normal one makes nothing either.
        rig.update(enabled: true, running: false, booted: true)
        rig.run(seconds: 5, step: 250)
        #expect(rig.attempts.isEmpty)
        #expect(rig.allRadios.isEmpty)
        #expect(rig.snapshot().boot == 0)
    }

    // MARK: Reaching the HAL

    @Test func attemptsRunEvery250msUntilTheListenerAppears() throws {
        let rig = SessionRig()
        let start = rig.now
        rig.update()
        #expect(rig.attempts == [start])
        rig.advance(milliseconds: 249)
        #expect(rig.attempts.count == 1)
        rig.advance(milliseconds: 1)
        #expect(rig.attempts == [start, start + 250_000_000])
        rig.run(seconds: 0.75, step: 250)
        #expect(rig.attempts.count == 5)
        #expect(zip(rig.attempts, rig.attempts.dropFirst()).allSatisfy { $1 - $0 == 250_000_000 })
        // Radios are made with the boot, but nothing asked for the manager.
        #expect(rig.allRadios.count == 1)
        #expect(rig.allRadios[0].inner.neededCount == 0)

        rig.listening.value = true
        rig.advance(milliseconds: 250)
        rig.settle()
        #expect(rig.pump { rig.guest?.helloReceived == true })
        #expect(rig.snapshot().streamOpen)
        let count = rig.attempts.count
        rig.run(seconds: 2, step: 250)
        #expect(rig.attempts.count == count)
        #expect(rig.snapshot().streamsOpened == 1)
        rig.end()
    }

    @Test func attemptsEndSixtySecondsAfterBootCompletedWithOneLogLine() {
        let rig = SessionRig()
        rig.update()
        // Before the boot completes there is no end.
        rig.run(seconds: 10, step: 250)
        #expect(rig.attempts.count == 41)
        rig.update(booted: true)
        rig.run(seconds: 59.5, step: 250)
        let before = rig.attempts.count
        #expect(before == 41 + 238)
        #expect(!rig.snapshot().gaveUp)
        rig.run(seconds: 1, step: 250)
        let after = rig.attempts.count
        #expect(rig.snapshot().gaveUp)
        rig.run(seconds: 120, step: 250)
        #expect(rig.attempts.count == after)
        #expect(after <= before + 2)
        #expect(rig.lines.filter { $0.contains("not trying again") }.count == 1)
        #expect(rig.timer.deadline == nil)
        // The end is the boot's: a restart of the guest begins the attempts again.
        rig.session.guestRestarted()
        rig.settle()
        rig.run(seconds: 1, step: 250)
        #expect(rig.attempts.count > after)
        rig.end()
    }

    @Test func attemptsEndOnlyWhenTheBootIsKnownToHaveCompleted() {
        // Booted before the run began: the 60 s count from the start.
        let rig = SessionRig()
        rig.update(booted: true)
        rig.run(seconds: 61, step: 250)
        let count = rig.attempts.count
        #expect(count <= 245)
        rig.run(seconds: 10, step: 250)
        #expect(rig.attempts.count == count)
        rig.end()
    }

    // MARK: End to end

    @Test func helloOpenReadyAScanAConnectAndAGattReadWorkThroughTheGateAndTheBridge() throws {
        let rig = SessionRig(listening: true)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.add(box)
        }
        rig.update()
        rig.startGuest()
        let guest = try #require(rig.guest)

        rig.scan(true)
        #expect(rig.pump { rig.advance(milliseconds: 100); return guest.events.contains { $0.subevent == 0x02 } })
        let report = try #require(guest.events.first { $0.subevent == 0x02 })
        #expect(Array(report.parameters[4..<10]) == SessionRig.address(of: box.key).bytes)
        #expect(rig.allRadios[0].inner.neededCount >= 1)

        let handle = try #require(rig.connect(box.key))
        let answer = try #require(rig.request(handle, [0x0a, 0x0c, 0x00]))
        #expect(answer.first == 0x0b)
        #expect(Array(answer.dropFirst().prefix(8)) == (0..<8).map { UInt8($0) })
        #expect(rig.snapshot().controller.totalViolationCloses == 0)
        #expect(rig.snapshot().linkCount == 1)
        rig.end()
    }

    @Test func aRadioThatAnswersInlineBreaksNothing() throws {
        let rig = SessionRig(listening: true)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.deliverInline = true
            radio.add(box)
        }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        let handle = try #require(rig.connect(box.key))
        let answer = try #require(rig.request(handle, [0x0a, 0x0c, 0x00]))
        #expect(answer.first == 0x0b)
        let snapshot = rig.snapshot()
        #expect(snapshot.controller.totalViolationCloses == 0)
        #expect(snapshot.controller.layerReentries == 0)
        #expect(rig.guest?.endOfStream == false)
        rig.end()
    }

    @Test func aRadioThatAnswersLateOrNeverCausesNoViolation() throws {
        let rig = SessionRig(listening: true)
        let late = ScriptedPeripheral.box(key: BridgeRig.key(1))
        let never = ScriptedPeripheral.box(key: BridgeRig.key(2))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.latency = 3 * BluetoothLimits.nanosecondsPerSecond
            radio.add(late)
            radio.add(never)
            radio.silent.insert(never.key)
        }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        let guest = try #require(rig.guest)
        func connectionComplete() -> Bool {
            guest.drain()
            return guest.events.contains { $0.subevent == 0x01 }
        }
        // Every answer of the radio takes three seconds, its power first, then the sighting and the connect: the
        // first connect is complete after its latency, not before.
        guest.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: SessionRig.address(of: late.key))))
        rig.run(seconds: 2.5, step: 100)
        #expect(!connectionComplete())
        rig.run(seconds: 15, step: 100)
        #expect(rig.pump { connectionComplete() })
        _ = guest.takeEvents()
        // The second is never answered: the guest gives up on it, and the radio is told.
        guest.send(.command(opcode: 0x200d, parameters: BluetoothRig.createConnection(peer: SessionRig.address(of: never.key))))
        rig.run(seconds: 30, step: 100)
        #expect(!connectionComplete())
        guest.send(.command(opcode: 0x200e, parameters: []))
        rig.run(seconds: 5, step: 100)
        guest.drain()
        #expect(rig.allRadios[0].inner.calls.contains(.cancelConnect(never.key)))
        #expect(rig.snapshot().controller.totalViolationCloses == 0)
        #expect(!guest.endOfStream)
        rig.end()
    }

    // MARK: Streams that end

    @Test func aStreamThatEndsIsOpenedAgainAfterTheBackoffAndTheThirdViolationCloseStopsIt() throws {
        let rig = SessionRig(listening: true)
        rig.update()
        rig.startGuest()
        // The first stream lasted: it read the hello and stayed up a minute. The delay is 0.5 s.
        rig.run(seconds: 61, step: 1000)
        #expect(rig.attempts.count == 1)
        func lose() { rig.guest?.closeFromTheGuest() }
        func expectReopened(after seconds: Double) throws {
            let lostAt = rig.now
            let attemptsBefore = rig.attempts.count
            let guestBefore = rig.guest
            lose()
            #expect(rig.pump { rig.snapshot().streamOpen == false })
            #expect(rig.attempts.count == attemptsBefore)
            let delay = UInt64(seconds * 1e9)
            let step = 10 * BluetoothLimits.nanosecondsPerMillisecond
            while rig.now < lostAt + delay - step {
                rig.advance(milliseconds: 10)
                #expect(rig.attempts.count == attemptsBefore, "attempted early after \(seconds) s")
            }
            #expect(rig.pump { rig.advance(milliseconds: 10); return rig.snapshot().streamOpen })
            let attemptedAt = try #require(rig.attempts.last)
            #expect(attemptedAt >= lostAt + delay)
            #expect(attemptedAt < lostAt + delay + 2 * step)
            #expect(rig.guest !== guestBefore)
        }
        for delay in [0.5, 0.5, 1, 2, 4, 8, 8] as [Double] {
            try expectReopened(after: delay)
        }
        let snapshot = rig.snapshot()
        #expect(snapshot.streamsOpened == 8)
        #expect(snapshot.controller.otherCloses == 7)
        rig.end()

        // Three violations in a run end the connecting for it.
        let violent = SessionRig(listening: true)
        violent.update()
        for index in 1...3 {
            #expect(violent.pump { violent.guest?.helloReceived == true })
            violent.guest?.write([UInt8](repeating: 0, count: 8))
            #expect(violent.pump { violent.snapshot().streamOpen == false })
            #expect(violent.snapshot().violationCloses[.badHello] == index)
            if index < 3 {
                let count = violent.attempts.count
                violent.run(seconds: Double(index == 1 ? 0.5 : 1) + 0.05, step: 10)
                #expect(violent.pump { violent.attempts.count > count && violent.snapshot().streamOpen })
            }
        }
        let attempts = violent.attempts.count
        violent.run(seconds: 120, step: 1000)
        #expect(violent.attempts.count == attempts)
        #expect(violent.snapshot().reconnectsStopped)
        #expect(violent.lines.filter { $0.contains("no more connections") }.count == 1)
        // A guest that restarts begins a boot of its own, with its radio and its counters; only the reopening of the
        // stream is refused for the rest of the run.
        let radios = violent.allRadios.count
        violent.session.guestRestarted()
        violent.settle()
        violent.run(seconds: 5, step: 250)
        #expect(violent.attempts.count == attempts)
        #expect(violent.allRadios.count == radios + 1)
        let second = violent.snapshot()
        #expect(second.boot == 2)
        #expect(second.controller.streamOpens == 0)
        #expect(second.violationCloses[.badHello] == 3)
        #expect(second.reconnectsStopped && !second.gaveUp && !second.streamOpen)
        #expect(violent.timer.deadline == nil)
        // Another restart, a minute after the boot completed: still no attempt, no give-up, a boot each time.
        violent.update(booted: true)
        violent.run(seconds: 70, step: 1000)
        violent.session.guestRestarted()
        violent.settle()
        #expect(violent.attempts.count == attempts)
        #expect(violent.snapshot().boot == 3)
        violent.end()
        #expect(violent.allRadios.map(\.releases) == Array(repeating: 1, count: violent.allRadios.count))
        #expect(violent.lines.filter { $0.contains("no more connections") }.count == 1)
    }

    @Test func aStreamEndedByTheGuestResetsTheControllerAndTheBridge() throws {
        let rig = SessionRig(listening: true)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.add(box)
        }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        let handle = try #require(rig.connect(box.key))
        #expect(handle != 0)
        #expect(rig.snapshot().linkCount == 1)
        rig.guest?.closeFromTheGuest()
        #expect(rig.pump { rig.snapshot().streamOpen == false })
        let snapshot = rig.snapshot()
        #expect(snapshot.linkCount == 0)
        #expect(snapshot.controller.otherCloses == 1)
        #expect(snapshot.controller.linksEndedByReset >= 1)
        #expect(rig.allRadios[0].releases == 0)
        rig.end()
        #expect(rig.allRadios[0].releases == 1)
    }

    // MARK: Boots and runs

    @Test func aRestartOfTheGuestReleasesTheRadioOnceAndMakesNewOnesWithTheSameAddressAndSalt() throws {
        let rig = SessionRig(listening: true)
        let heart = ScriptedPeripheral.heartRate(key: BridgeRig.key(3))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.add(heart)
        }
        func addressAndPeer() throws -> ([UInt8], [UInt8]) {
            rig.startGuest()
            let events = rig.command(0x1009)
            let own = try #require(events.first { $0.opcode == 0x1009 }).returned
            rig.scan(true)
            let guest = try #require(rig.guest)
            #expect(rig.pump { rig.advance(milliseconds: 100); return guest.events.contains { $0.subevent == 0x02 } })
            let report = try #require(guest.events.first { $0.subevent == 0x02 })
            return (Array(own.dropFirst()), Array(report.parameters[4..<10]))
        }
        rig.update()
        let first = try addressAndPeer()
        #expect(first.0 == SessionRig.identity.address.bytes)
        let firstGuest = rig.guest
        #expect(rig.allRadios.count == 1)

        rig.session.guestRestarted()
        rig.settle()
        #expect(rig.pump { firstGuest?.drain(); return firstGuest?.endOfStream == true })
        #expect(rig.allRadios.count == 2)
        #expect(rig.allRadios[0].releases == 1)
        #expect(rig.allRadios[1].releases == 0)
        // The attempts began again with the new boot, and the new stream is a new controller's.
        let second = try addressAndPeer()
        #expect(second == first)
        #expect(rig.guest !== firstGuest)
        #expect(rig.snapshot().boot == 2)
        #expect(rig.snapshot().controller.streamOpens == 1)
        rig.end()
        #expect(rig.allRadios.map(\.releases) == [1, 1])
    }

    @Test func theEndOfARunReleasesTheRadioClosesTheDescriptorAndLeavesNoTimer() throws {
        let rig = SessionRig(listening: true)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.add(box)
        }
        rig.update(booted: true)
        rig.startGuest()
        rig.scan(true)
        _ = try #require(rig.connect(box.key))
        let guest = try #require(rig.guest)
        rig.update(running: false)
        #expect(rig.pump { guest.endOfStream })
        #expect(rig.allRadios[0].releases == 1)
        rig.run(seconds: 5, step: 250)
        #expect(rig.timer.deadline == nil)
        #expect(rig.latest?.active == false)
        // Again, and a second call ends nothing twice.
        rig.update(running: false)
        rig.update(enabled: false, running: false)
        #expect(rig.allRadios.map(\.releases) == [1])
        // A later run makes its own.
        let attempts = rig.attempts.count
        rig.update()
        #expect(rig.pump { rig.allRadios.count == 2 })
        #expect(rig.attempts.count > attempts)
        rig.end()
        #expect(rig.allRadios.map(\.releases) == [1, 1])
    }

    // MARK: Time

    @Test func theTimerHasNoDeadlineWhenNothingIsDue() throws {
        let rig = SessionRig(listening: true)
        rig.update()
        rig.startGuest()
        rig.run(seconds: 30, step: 1000)
        #expect(rig.timer.deadline == nil)
        #expect(rig.snapshot().streamOpen)
        // A quiet minute publishes nothing more than the changes did.
        let published = rig.snapshots.value.count
        rig.run(seconds: 60, step: 1000)
        #expect(rig.snapshots.value.count == published)
        rig.end()
    }

    @Test func snapshotsAreCoalescedAndSentAtTheEnd() {
        let rig = SessionRig()
        rig.update()
        let first = rig.snapshots.value.count
        #expect(first >= 1)
        for _ in 0..<20 {
            rig.update()
            rig.advance(milliseconds: 20)
        }
        #expect(rig.snapshots.value.count <= first + 1)
        rig.run(seconds: 3, step: 250)
        let counts = rig.snapshots.value.count
        #expect(counts <= first + 5)
        rig.end()
        #expect(rig.latest?.active == false)
    }

    @Test func anOpenThatSucceedsAfterTheTimeToGiveUpIsClosedAndNotUsed() throws {
        let rig = SessionRig(listening: true)
        rig.holding.value = true
        rig.update(booted: true)
        // The first attempt is out and the opener has not answered.
        #expect(rig.attempts.count == 1)
        rig.run(seconds: 59, step: 250)
        #expect(!rig.snapshot().gaveUp)
        rig.run(seconds: 2, step: 250)
        // The time passed with the attempt still out: the boot gave up, and said so once.
        #expect(rig.snapshot().gaveUp)
        #expect(rig.lines.filter { $0.contains("not trying again") }.count == 1)
        rig.holding.value = false
        rig.completeHeldAttempts()
        #expect(rig.snapshot().streamsOpened == 0)
        #expect(!rig.snapshot().streamOpen)
        #expect(rig.snapshot().connectAttempts == 1)
        let guest = try #require(rig.guest)
        guest.drain()
        #expect(guest.endOfStream)
        rig.run(seconds: 30, step: 250)
        #expect(rig.attempts.count == 1)
        #expect(rig.timer.deadline == nil)
        rig.end()
    }

    @Test func anOpenThatArrivesBeforeTheTimerNoticedThePassedTimeIsNotUsedEither() throws {
        let rig = SessionRig(listening: true)
        rig.holding.value = true
        rig.update(booted: true)
        // The time to give up passed with no firing (the queue was busy): the answer is the first to see it.
        rig.now += 61 * second
        rig.holding.value = false
        rig.completeHeldAttempts()
        #expect(rig.snapshot().streamsOpened == 0)
        #expect(rig.snapshot().gaveUp)
        let guest = try #require(rig.guest)
        guest.drain()
        #expect(guest.endOfStream)
        rig.end()
    }

    @Test func anOpenThatSucceedsJustBeforeTheTimeToGiveUpIsUsed() throws {
        let rig = SessionRig(listening: true)
        rig.holding.value = true
        rig.update(booted: true)
        rig.run(seconds: 59, step: 250)
        rig.holding.value = false
        rig.completeHeldAttempts()
        #expect(rig.snapshot().streamsOpened == 1)
        #expect(!rig.snapshot().gaveUp)
        rig.end()
    }

    @Test func aFlushThatLeftOutputBehindArmsTheWriteSourceAndTheRestIsSent() throws {
        // One send of four bytes per flush: the hello alone needs more than one.
        let rig = SessionRig(listening: true, flushRounds: 1, flushChunk: 4)
        rig.update()
        #expect(rig.pump(seconds: 10) { rig.guest?.helloReceived == true })
        #expect(rig.snapshot().streamOpen)
        rig.end()
    }

    // MARK: A guest that stops reading

    /// Four links whose peripherals notify at 100 Hz, a guest that reads no more, and ten minutes.
    private func silentGuest(awayAfter away: Double?) throws -> (rig: SessionRig, handles: [UInt16], peak: Int) {
        let rig = SessionRig(listening: true)
        let keys = (1...4).map { BridgeRig.key(UInt8($0)) }
        rig.configure = { radio in
            radio.powerOnNeed = .on
            for key in keys {
                let peripheral = ScriptedPeripheral.heartRate(key: key, name: "Heart \(key.bytes[0])")
                peripheral.streams[0].interval = 10 * BluetoothLimits.nanosecondsPerMillisecond
                radio.add(peripheral)
            }
        }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        var handles: [UInt16] = []
        for key in keys {
            handles.append(try #require(rig.connect(key)))
            rig.advance(milliseconds: 1100)
        }
        for handle in handles {
            // Heart rate: the measurement's client characteristic configuration is at 0x0d.
            let answer = try #require(rig.request(handle, [0x12, 0x0d, 0x00, 0x01, 0x00]))
            #expect(answer == [0x13])
        }
        rig.scan(false)
        _ = rig.guest?.takeEvents()
        let guest = try #require(rig.guest)
        guest.reading = false
        var peak = 0
        for second in 0..<600 {
            if let away, Double(second) == away { rig.update(foreground: false) }
            rig.advance(milliseconds: 1000)
            peak = max(peak, rig.latest?.memoryUse ?? 0)
        }
        return (rig, handles, max(peak, rig.snapshot().memoryUse))
    }

    @Test func aGuestThatStopsReadingForTenMinutesInFrontIsNotClosedAndItsMemoryIsBounded() throws {
        let (rig, handles, peak) = try silentGuest(awayAfter: nil)
        let snapshot = rig.snapshot()
        #expect(peak <= BluetoothLimits.memoryCeiling)
        #expect(snapshot.controller.totalViolationCloses == 0)
        #expect(snapshot.violationCloses.isEmpty)
        #expect(snapshot.streamOpen)
        #expect(snapshot.linkCount == 4)
        // Notifications the guest could not take were dropped, and counted.
        #expect(snapshot.bridge.notificationsDropped > 0)

        let guest = try #require(rig.guest)
        guest.reading = true
        #expect(rig.pump(seconds: 10) { guest.drain(); return guest.aclFrames > 0 })
        rig.run(seconds: 1, step: 100)
        #expect(!guest.endOfStream)
        #expect(BridgeRig.disconnections(guest.events).isEmpty)
        #expect(rig.snapshot().linkCount == handles.count)
        rig.end()
    }

    @Test func aGuestThatStopsReadingWhileTheApplicationIsAwayGetsTheEndsOfItsLinksWhenItReadsAgain() throws {
        let (rig, handles, peak) = try silentGuest(awayAfter: 60)
        let snapshot = rig.snapshot()
        #expect(peak <= BluetoothLimits.memoryCeiling)
        #expect(snapshot.controller.totalViolationCloses == 0)
        #expect(snapshot.violationCloses.isEmpty)
        #expect(snapshot.gate.linksEndedByAwayRule == 4)
        #expect(snapshot.linkCount == 0)
        #expect(snapshot.streamOpen)

        // The guest reads again: the Disconnection Complete events of the away rule are what it finds.
        let guest = try #require(rig.guest)
        guest.reading = true
        var events: [BluetoothEvent] = []
        rig.pump(seconds: 10) {
            guest.drain()
            events += guest.takeEvents()
            return BridgeRig.disconnections(events).count >= 4
        }
        let ends = BridgeRig.disconnections(events)
        #expect(Set(ends.map(\.0)) == Set(handles))
        #expect(ends.allSatisfy { $0.1 == 0x08 })
        #expect(!guest.endOfStream)
        rig.end()
    }

    // MARK: What the last snapshot of a run says

    @Test func theTerminalSnapshotKeepsTheLastBootsCountersAndTheRunsFacts() throws {
        let rig = SessionRig(listening: true)
        rig.update()
        rig.startGuest()
        rig.command(0x1009)
        #expect(rig.snapshot().controller.streamOpens == 1)
        // A manager was made in this boot, with the authorization that was in force.
        let radio = try #require(rig.allRadios.first)
        radio.statistics.facts.managerCreated = true
        radio.statistics.facts.authorizationAtCreation = .allowedAlways
        radio.statistics.facts.advertisementsMapped = 7
        rig.end()
        let last = try #require(rig.latest)
        #expect(!last.active)
        #expect(last.boot == 1)
        #expect(last.controller.streamOpens == 1)
        #expect(last.radio.facts.managerCreated && last.radio.facts.authorizationAtCreation == .allowedAlways)
        #expect(last.radio.facts.advertisementsMapped == 7)
        #expect(last.streamsOpened == 1)
    }

    @Test func aManagerMadeInAnEarlierBootIsStillTheRunsFactAfterTheNextBootBegan() throws {
        let rig = SessionRig(listening: true)
        rig.update()
        rig.startGuest()
        let first = try #require(rig.allRadios.first)
        first.statistics.facts.managerCreated = true
        first.statistics.facts.authorizationAtCreation = .allowedAlways
        _ = rig.snapshot()
        rig.listening.value = false
        rig.session.guestRestarted()
        rig.settle()
        #expect(rig.allRadios.count == 2)
        // The new boot's radio made none, and its counters are its own: the run's fact stays.
        let second = rig.snapshot()
        #expect(second.boot == 2)
        #expect(second.controller.streamOpens == 0)
        #expect(second.radio.facts.managerCreated && second.radio.facts.authorizationAtCreation == .allowedAlways)
        rig.end()
        #expect(rig.latest?.radio.facts.managerCreated == true)
    }

    // MARK: The application away

    @Test func anApplicationSuspendedRightAfterLeavingEndsItsLinksAtTheReturnWhenTheQueueIsServedLate() throws {
        let rig = SessionRig(listening: true)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.add(box)
        }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        let handle = try #require(rig.connect(box.key))
        rig.scan(false)
        _ = rig.guest?.takeEvents()
        // The application leaves and is suspended: its two calls are made at their own times, and the queue serves
        // both ten minutes later.
        rig.queue.suspend()
        rig.session.update(enabled: true, running: true, booted: false, foreground: false)
        rig.now += 600 * second
        rig.session.update(enabled: true, running: true, booted: false, foreground: true)
        rig.queue.resume()
        rig.settle()
        var events: [BluetoothEvent] = []
        rig.pump(seconds: 10) {
            rig.guest?.drain()
            events += rig.guest?.takeEvents() ?? []
            return !BridgeRig.disconnections(events).isEmpty
        }
        #expect(BridgeRig.disconnections(events).map(\.0) == [handle])
        #expect(rig.snapshot().gate.linksEndedByAwayRule == 1)
        #expect(rig.snapshot().gate.longestAwayMilliseconds == 600_000)
        rig.end()
    }

    @Test func aBootThatBeginsWhileAwayAsksForTheRadioOnlyWhenTheApplicationReturns() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update(foreground: false)
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 5, step: 250)
        let radio = try #require(rig.allRadios.first)
        #expect(radio.inner.neededCount == 0)
        rig.update(foreground: true)
        rig.run(seconds: 1, step: 100)
        #expect(radio.inner.neededCount == 1)
        #expect(rig.snapshot().iosPower == .on)
        rig.end()
    }

    @Test func everyBootThatEndsWithdrawsTheAttemptThatWaitsBehindAnOpen() throws {
        let rig = SessionRig(listening: true)
        rig.update()
        rig.startGuest()
        #expect(rig.attemptsWithdrawn.value == 0)
        // The guest restarts: the first boot ends, and the second begins.
        rig.session.guestRestarted()
        rig.settle()
        #expect(rig.attemptsWithdrawn.value == 1)
        // The run ends: the second boot ends.
        rig.end()
        #expect(rig.attemptsWithdrawn.value == 2)
    }

    // MARK: An update a later one replaced

    private func scanStarts(_ radio: SessionTestRadio) -> Int {
        radio.inner.calls.filter { if case .scanning(true, _) = $0 { true } else { false } }.count
    }

    /// The owner's calls, as the application makes them while the queue is busy: submitted in order, served together.
    private func submitWhileBusy(_ rig: SessionRig, _ states: [Bool], booted: Bool = false) {
        rig.queue.suspend()
        for foreground in states {
            rig.session.update(enabled: true, running: true, booted: booted, foreground: foreground)
        }
        rig.queue.resume()
        rig.settle()
    }

    @Test func aReturnTheNextUpdateAlreadyReplacedStartsNoScan() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        #expect(scanStarts(radio) == 1)
        rig.update(foreground: false)
        #expect(!radio.inner.scanning)
        // Scanning is wanted and paused. The return and the leave that replaced it are served together.
        submitWhileBusy(rig, [true, false])
        rig.run(seconds: 2, step: 100)
        #expect(scanStarts(radio) == 1)
        #expect(!radio.inner.scanning)
        #expect(radio.inner.neededCount == 1)
        // The return that stands starts it, once.
        rig.update(foreground: true)
        rig.run(seconds: 2, step: 100)
        #expect(scanStarts(radio) == 2)
        #expect(radio.inner.scanning)
        rig.end()
    }

    @Test func aReturnTheNextUpdateAlreadyReplacedForwardsNoNeedForTheFirstScan() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update(foreground: false)
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        #expect(radio.inner.neededCount == 0)
        submitWhileBusy(rig, [true, false])
        rig.run(seconds: 2, step: 100)
        // The system's Bluetooth manager is not made, and nothing is scanned.
        #expect(radio.inner.neededCount == 0)
        #expect(scanStarts(radio) == 0)
        #expect(rig.snapshot().gate.returns == 1)
        rig.update(foreground: true)
        rig.run(seconds: 2, step: 100)
        #expect(radio.inner.neededCount == 1)
        #expect(scanStarts(radio) == 1)
        rig.end()
    }

    @Test func aLeaveAndTheReturnAfterItInTheSameBusyQueueRestartTheScanOnce() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        #expect(scanStarts(radio) == 1)
        // The reversed order: the application is in front at the last word, so the radio works as it always did.
        submitWhileBusy(rig, [false, true])
        rig.run(seconds: 2, step: 100)
        #expect(scanStarts(radio) == 2)
        #expect(radio.inner.scanning)
        #expect(radio.inner.neededCount == 1)
        rig.end()
    }

    @Test func aLeaveSubmittedWhileTheGateReadsTheClockForTheScanStartsNoScan() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        #expect(scanStarts(radio) == 1)
        rig.update(foreground: false)
        #expect(!radio.inner.scanning)
        // The return is served; as the gate reads the clock for the scan limit, the owner submits the leave.
        rig.atNextQueueClockRead.value = { [rig] in submitLeave(rig) }
        rig.update(foreground: true)
        #expect(rig.atNextQueueClockRead.value == nil)
        rig.run(seconds: 2, step: 100)
        #expect(scanStarts(radio) == 1)
        #expect(!radio.inner.scanning)
        #expect(rig.snapshot().gate.returns == 1)
        // The return that stands starts it, once.
        rig.update(foreground: true)
        rig.run(seconds: 2, step: 100)
        #expect(scanStarts(radio) == 2)
        #expect(radio.inner.scanning)
        rig.end()
    }

    @Test func aLeaveSubmittedWhileTheGateMakesTheScanStartWaitsForTheCallAndStopsTheScanAfterIt() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        rig.update(foreground: false)
        let order = SessionLocked<[String]>([])
        let landed = DispatchSemaphore(value: 0)
        rig.insideNextStart.value = { [rig] in leaveInsideTheCall(rig, order: order, landed: landed) }
        rig.update(foreground: true)
        // Nothing wakes the session until the leave has landed: a wake that came first could hand the radio's answer
        // to a check that the leave had not reached yet.
        #expect(landed.wait(timeout: .now() + 10) == .success)
        rig.run(seconds: 2, step: 100)
        #expect(order.value == ["call ended", "leave submitted"])
        // The reversed order of the two: the scan started while the latest state was in front, and the leave
        // that came after it stopped it.
        #expect(scanStarts(radio) == 2)
        #expect(!radio.inner.scanning)
        rig.update(foreground: true)
        rig.run(seconds: 2, step: 100)
        #expect(scanStarts(radio) == 3)
        #expect(radio.inner.scanning)
        rig.end()
    }

    @Test func aLeaveSubmittedWhileTheGateMakesTheFirstNeedWaitsForTheCallAndNothingStartsAfterIt() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update(foreground: false)
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        #expect(radio.inner.neededCount == 0)
        let order = SessionLocked<[String]>([])
        let landed = DispatchSemaphore(value: 0)
        rig.insideNextStart.value = { [rig] in leaveInsideTheCall(rig, order: order, landed: landed) }
        rig.update(foreground: true)
        // Nothing wakes the session until the leave has landed: a wake that came first could hand the radio's answer
        // to a check that the leave had not reached yet.
        #expect(landed.wait(timeout: .now() + 10) == .success)
        rig.run(seconds: 2, step: 100)
        #expect(order.value == ["call ended", "leave submitted"])
        // The manager was asked for once, in front by the latest state; iOS's answer comes while the application
        // is away, and the scan waits for the return.
        #expect(radio.inner.neededCount == 1)
        #expect(scanStarts(radio) == 0)
        rig.update(foreground: true)
        rig.run(seconds: 2, step: 100)
        #expect(radio.inner.neededCount == 1)
        #expect(scanStarts(radio) == 1)
        #expect(radio.inner.scanning)
        rig.end()
    }

    @Test func fiveQueuedEdgesEndingInALastingReturnAskForTheRadioOnceAndScan() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update(foreground: false)
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        submitWhileBusy(rig, [true, false, true, false, true])
        rig.run(seconds: 2, step: 100)
        #expect(radio.inner.neededCount == 1)
        #expect(scanStarts(radio) == 1)
        #expect(radio.inner.scanning)
        rig.end()
    }

    @Test func aReturnServedBeforeTheNextUpdateWasSubmittedStartsTheScanAsBefore() throws {
        let rig = SessionRig(listening: true)
        rig.configure = { radio in radio.powerOnNeed = .on }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        rig.run(seconds: 2, step: 100)
        let radio = try #require(rig.allRadios.first)
        rig.update(foreground: false)
        // The return is served, and only then does the application leave again: the scan starts, and stops.
        rig.update(foreground: true)
        rig.run(seconds: 2, step: 100)
        #expect(radio.inner.scanning)
        #expect(scanStarts(radio) == 2)
        rig.update(foreground: false)
        #expect(!radio.inner.scanning)
        rig.end()
    }

    @Test func aReturnTheNextUpdateReplacedStillEndsTheLinksTheLimitEnded() throws {
        let rig = SessionRig(listening: true)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(1))
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.add(box)
        }
        rig.update()
        rig.startGuest()
        rig.scan(true)
        let handle = try #require(rig.connect(box.key))
        rig.scan(false)
        _ = rig.guest?.takeEvents()
        rig.queue.suspend()
        rig.session.update(enabled: true, running: true, booted: false, foreground: false)
        rig.now += 600 * second
        rig.session.update(enabled: true, running: true, booted: false, foreground: true)
        rig.session.update(enabled: true, running: true, booted: false, foreground: false)
        rig.queue.resume()
        rig.settle()
        var events: [BluetoothEvent] = []
        rig.pump(seconds: 10) {
            rig.guest?.drain()
            events += rig.guest?.takeEvents() ?? []
            return !BridgeRig.disconnections(events).isEmpty
        }
        // The submitted times stand: the link ended by the rule, and the bridge was not told the radio is on again.
        #expect(BridgeRig.disconnections(events).map(\.0) == [handle])
        #expect(rig.snapshot().gate.linksEndedByAwayRule == 1)
        #expect(rig.snapshot().gate.longestAwayMilliseconds == 600_000)
        #expect(rig.snapshot().gatePower == .off)
        rig.end()
    }

    // MARK: The window to reach the HAL is the call's

    @Test func aBootCompletedCallServedAfterTheWindowGivesTheOpenNoNewWindow() throws {
        let rig = SessionRig(listening: true)
        rig.holding.value = true
        rig.update(booted: false)
        #expect(rig.snapshot().connectAttempts == 1)
        // Boot completed is said, and the queue serves it 61 s later (the application was suspended).
        rig.queue.suspend()
        rig.session.update(enabled: true, running: true, booted: true, foreground: true)
        rig.now += 61 * second
        rig.queue.resume()
        rig.settle()
        rig.completeHeldAttempts()
        let snapshot = rig.snapshot()
        #expect(snapshot.gaveUp)
        #expect(snapshot.streamsOpened == 0)
        #expect(!snapshot.streamOpen)
        rig.end()
    }

    @Test func aBootCompletedCallServedInsideTheWindowKeepsTheRestOfIt() throws {
        let rig = SessionRig(listening: true)
        rig.holding.value = true
        rig.update(booted: false)
        rig.queue.suspend()
        rig.session.update(enabled: true, running: true, booted: true, foreground: true)
        rig.now += 59 * second
        rig.queue.resume()
        rig.settle()
        #expect(!rig.snapshot().gaveUp)
        // 59.5 s after the call: inside the window.
        rig.now += 500 * BluetoothLimits.nanosecondsPerMillisecond
        rig.completeHeldAttempts()
        #expect(rig.snapshot().streamsOpened == 1)
        rig.end()
    }

    @Test func anOpenThatEndsJustAfterTheWindowOfTheCallIsNotUsed() throws {
        let rig = SessionRig(listening: true)
        rig.holding.value = true
        rig.update(booted: false)
        rig.queue.suspend()
        rig.session.update(enabled: true, running: true, booted: true, foreground: true)
        rig.now += 59 * second
        rig.queue.resume()
        rig.settle()
        // 60.5 s after the call: the window the call opened is over.
        rig.now += 1_500 * BluetoothLimits.nanosecondsPerMillisecond
        rig.completeHeldAttempts()
        #expect(rig.snapshot().streamsOpened == 0)
        #expect(rig.snapshot().gaveUp)
        rig.end()
    }

    // MARK: What the logs say

    @Test func logLinesCarryNoAddressSaltNameOrUuid() throws {
        let rig = SessionRig(listening: true)
        let box = ScriptedPeripheral.box(key: BridgeRig.key(1), name: "Kitchen Scale")
        rig.configure = { radio in
            radio.powerOnNeed = .on
            radio.add(box)
        }
        rig.update(booted: true)
        rig.startGuest()
        rig.scan(true)
        let handle = try #require(rig.connect(box.key))
        _ = rig.request(handle, [0x0a, 0x0c, 0x00])
        // Closes of every kind the session logs.
        rig.guest?.closeFromTheGuest()
        #expect(rig.pump { rig.snapshot().streamOpen == false })
        rig.run(seconds: 1, step: 100)
        rig.guest?.write([UInt8](repeating: 0, count: 8))
        rig.run(seconds: 1, step: 100)
        rig.end()
        let quiet = SessionRig()
        quiet.update(booted: true)
        quiet.run(seconds: 61, step: 250)
        quiet.end()

        let own = SessionRig.identity.address.bytes.reversed().map { $0 }
        let peer = SessionRig.address(of: box.key).bytes.reversed().map { $0 }
        var needles: [String] = ["Kitchen", "Scale", "6b6f78", "6B6F78", "180d"]
        for octets in [own, peer] {
            for separator in [":", "-", " ", ".", ""] {
                let lower = octets.map { String(format: "%02x", $0) }.joined(separator: separator)
                needles += [lower, lower.uppercased(), String(lower.reversed()).isEmpty ? "" : lower]
                needles.append(octets.reversed().map { String(format: "%02x", $0) }.joined(separator: separator))
            }
        }
        needles.append(SessionRig.identity.saltText)
        needles.append(SessionRig.identity.saltText.uppercased())
        needles.append(Data(SessionRig.identity.salt).base64EncodedString())
        needles.append(contentsOf: [String(format: "%02x%02x%02x", own[0], own[1], own[2])])
        let lines = rig.lines + quiet.lines
        #expect(!lines.isEmpty)
        for line in lines {
            for needle in needles where !needle.isEmpty {
                #expect(!line.localizedCaseInsensitiveContains(needle), "\(line) names \(needle)")
            }
        }
    }
}

/// The owner's leave, as the application makes it: a call of its own thread, whatever the session is doing.
private func submitLeave(_ rig: SessionRig) {
    rig.session.update(enabled: true, running: true, booted: false, foreground: false)
}

/// Whether the thread with this Mach port is blocked in the kernel, as a thread is that waits for a lock.
private func isBlocked(_ thread: mach_port_t) -> Bool {
    var info = thread_basic_info()
    var count = mach_msg_type_number_t(MemoryLayout<thread_basic_info>.size / MemoryLayout<integer_t>.size)
    let status = withUnsafeMutablePointer(to: &info) { pointer in
        pointer.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
            thread_info(thread, thread_flavor_t(THREAD_BASIC_INFO), $0, &count)
        }
    }
    return status == KERN_SUCCESS && info.run_state == TH_STATE_WAITING
}

/// From inside a call of the gate: a thread of the owner's makes its leave, and the call goes on only once that
/// thread waits for the lock the call holds. A thread that the host starts late, or stops on its way, would
/// otherwise find the call over, and the scan that the latest state allowed already started. The leave cannot land
/// before the call that the latest state allowed has returned: `order` says whether it did, and `landed` is
/// signalled once it has. The wait ends at once when the leave lands, and after ten seconds when it neither lands
/// nor waits.
private func leaveInsideTheCall(_ rig: SessionRig, order: SessionLocked<[String]>, landed: DispatchSemaphore) {
    let thread = SessionLocked<mach_port_t>(mach_port_t(MACH_PORT_NULL))
    let begun = DispatchSemaphore(value: 0)
    rig.atNextOwnerClockRead.value = {
        thread.value = mach_thread_self()
        begun.signal()
    }
    Thread.detachNewThread {
        submitLeave(rig)
        order.modify { $0.append("leave submitted") }
        landed.signal()
    }
    var outcome = "leave did not wait for the call"
    if begun.wait(timeout: .now() + 10) == .success {
        let limit = ContinuousClock.now.advanced(by: .seconds(10))
        while ContinuousClock.now < limit {
            if order.value.contains("leave submitted") {
                outcome = "leave landed inside the call"
                break
            }
            if isBlocked(thread.value) {
                outcome = "call ended"
                break
            }
            sched_yield()
        }
        mach_port_deallocate(mach_task_self_, thread.value)
    }
    order.modify { $0.append(outcome) }
}

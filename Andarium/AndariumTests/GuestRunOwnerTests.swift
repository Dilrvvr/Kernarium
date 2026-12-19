// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import GuestHostCore
import Testing
@testable import Andarium

/// Work that waits on the runtime's serial queue is for the run that asked: it
/// starts only if that run still stands.
private final class Recorder: @unchecked Sendable {
    private let lock = NSLock()
    private var items: [String] = []
    func add(_ item: String) { lock.withLock { items.append(item) } }
    var values: [String] { lock.withLock { items } }
}

@MainActor
struct GuestRunOwnerTests {
    private func drain(_ queue: DispatchQueue) {
        queue.sync {}
    }

    @Test func aWriteBackQueuedForARunThatEndedIsNotMadeOnTheNextGuest() throws {
        let calls = Recorder()
        let owner = GuestRunOwner()
        let effects = LivePauseEffects(owner: owner, settleCall: { quiesce in
            calls.add(quiesce ? "quiesce" : "sync")
            return GuestSettle(unflushed: 0, storage: .confirmed, suspension: .notAsked)
        })
        // The worker is busy; the minute's write-back waits behind it, and the
        // run ends and another begins before it starts.
        let gate = DispatchSemaphore(value: 0)
        effects.queue.async { gate.wait() }
        effects.syncGuest(reason: "media")
        owner.advance()
        gate.signal()
        drain(effects.queue)
        #expect(calls.values.isEmpty)
        // The next run's own write-back is made.
        effects.syncGuest(reason: "media")
        drain(effects.queue)
        #expect(calls.values == ["sync"])
    }

    @Test func theRaiseOfTheVcpusReachesTheRuntimeUnlessTheLaunchStatesDefault() throws {
        let calls = Recorder()
        let queue = DispatchQueue(label: "test.guest-sync")
        let raising: @Sendable (Bool) -> Int32 = { raised in
            calls.add("raise(\(raised))")
            return 6
        }
        let shipped = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), raising: raising, raisesQoS: true, microphone: { _ in })
        shipped.setBackgroundBoost(true)
        shipped.setBackgroundBoost(false)
        #expect(calls.values == ["raise(true)", "raise(false)"])
        let asOnMain = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), raising: raising, raisesQoS: false, microphone: { _ in })
        asOnMain.setBackgroundBoost(true)
        asOnMain.setBackgroundBoost(false)
        #expect(calls.values == ["raise(true)", "raise(false)"], "a launch that states default asks the runtime for nothing")
        #expect(BackgroundQoSLaunch.raises(in: [:]))
        #expect(BackgroundQoSLaunch.raises(in: ["ANDARIUM_BACKGROUND_QOS": "user-initiated"]))
        #expect(BackgroundQoSLaunch.raises(in: ["ANDARIUM_BACKGROUND_QOS": "bogus"]))
        #expect(!BackgroundQoSLaunch.raises(in: ["ANDARIUM_BACKGROUND_QOS": "default"]))
    }

    @Test func aTrimQueuedForARunThatEndedIsNotMadeOnTheNextGuest() throws {
        let calls = Recorder()
        let owner = GuestRunOwner()
        let queue = DispatchQueue(label: "test.guest-sync")
        let effects = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), owner: owner,
            trimming: { enabled in
                calls.add("trim(\(enabled))")
                return 0
            },
            microphone: { _ in })
        let gate = DispatchSemaphore(value: 0)
        queue.async { gate.wait() }
        effects.setPageCacheTrimming(true)
        owner.advance()
        gate.signal()
        drain(queue)
        #expect(calls.values.isEmpty)
        effects.setPageCacheTrimming(true)
        drain(queue)
        #expect(calls.values == ["trim(true)"])
    }

    @Test func theFinalTrimOffOfARunThatEndedStillReachesTheRuntime() throws {
        let calls = Recorder()
        let owner = GuestRunOwner()
        let queue = DispatchQueue(label: "test.guest-sync")
        let effects = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), owner: owner,
            trimming: { enabled in
                calls.add("trim(\(enabled))")
                return 0
            },
            microphone: { _ in })
        // The run ends while it is kept: its trim-off is queued, and the owner
        // advances before the busy queue gets to it.
        let gate = DispatchSemaphore(value: 0)
        queue.async { gate.wait() }
        effects.setPageCacheTrimming(false)
        owner.advance()
        gate.signal()
        drain(queue)
        #expect(calls.values == ["trim(false)"])
    }

    @Test func aTrimOffOfAnEarlierRunIsReplacedByTheNewRunsOwnRequest() throws {
        let calls = Recorder()
        let owner = GuestRunOwner()
        let queue = DispatchQueue(label: "test.guest-sync")
        let effects = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), owner: owner,
            trimming: { enabled in
                calls.add("trim(\(enabled))")
                return 0
            },
            microphone: { _ in })
        let gate = DispatchSemaphore(value: 0)
        queue.async { gate.wait() }
        effects.setPageCacheTrimming(false)
        owner.advance()
        // The new run keeps its guest before the old trim-off ran: the newest
        // request is the one that stands.
        effects.setPageCacheTrimming(true)
        gate.signal()
        drain(queue)
        #expect(calls.values == ["trim(true)"])
    }

    @Test func aWriteBackForTheRunThatStandsIsMade() throws {
        let calls = Recorder()
        let effects = LivePauseEffects(settleCall: { quiesce in
            calls.add(quiesce ? "quiesce" : "sync")
            return GuestSettle(unflushed: 0, storage: .confirmed, suspension: .notAsked)
        })
        effects.syncGuest(reason: "memory warning")
        drain(effects.queue)
        #expect(calls.values == ["sync"])
    }

    // MARK: A refused trim is asked again

    private func trimmer(
        results: [Int32], owner: GuestRunOwner = GuestRunOwner(), attempts: Int = 5, calls: Recorder
    ) -> (LiveMediaEffects, DispatchQueue) {
        let queue = DispatchQueue(label: "test.trim")
        let counter = Recorder()
        let effects = LiveMediaEffects(
            queue: queue, bound: GuestGPUHoldBound(), owner: owner,
            trimming: { enabled in
                counter.add("x")
                calls.add("trim(\(enabled))")
                return results[min(counter.values.count - 1, results.count - 1)]
            },
            retryDelay: .milliseconds(10), attempts: attempts, microphone: { _ in })
        return (effects, queue)
    }

    private func settle() throws {
        Thread.sleep(forTimeInterval: 0.3)
    }

    @Test func aRefusedTrimOffIsAskedAgainUntilTheGuestApplies() throws {
        let calls = Recorder()
        let (effects, queue) = trimmer(results: [-2, -2, 0], calls: calls)
        effects.setPageCacheTrimming(false)
        try settle()
        drain(queue)
        #expect(calls.values == ["trim(false)", "trim(false)", "trim(false)"])
    }

    @Test func theRetriesAreBounded() throws {
        let calls = Recorder()
        let (effects, queue) = trimmer(results: [-2], attempts: 3, calls: calls)
        effects.setPageCacheTrimming(false)
        try settle()
        drain(queue)
        #expect(calls.values.count == 3)
    }

    @Test func aRetryStopsWhenTheRunEnds() throws {
        let calls = Recorder()
        let owner = GuestRunOwner()
        let (effects, queue) = trimmer(results: [-2], owner: owner, calls: calls)
        effects.setPageCacheTrimming(false)
        drain(queue)
        owner.advance()
        try settle()
        drain(queue)
        #expect(calls.values == ["trim(false)"])
    }

    @Test func aNewerRequestIsNotUndoneByTheRetryOfTheOlder() throws {
        let calls = Recorder()
        let (effects, queue) = trimmer(results: [-2, 0, 0], calls: calls)
        effects.setPageCacheTrimming(false)
        drain(queue)
        effects.setPageCacheTrimming(true)
        try settle()
        drain(queue)
        #expect(calls.values == ["trim(false)", "trim(true)"])
    }

    private static let settled = GuestSettle(unflushed: 0, storage: .confirmed, suspension: .notAsked)

    @Test func theTerminationSettlesTheHostAfterTheGuestIsQuiesced() throws {
        let calls = Recorder()
        let effects = LivePauseEffects(
            settleCall: { quiesce in
                calls.add(quiesce ? "quiesce" : "sync")
                return Self.settled
            },
            hostSettleCall: { deadline in
                calls.add("host(\(deadline != nil))")
                return 1
            })
        effects.quiesceGuest(reason: LivePauseEffects.terminatingReason, until: .now() + 5)
        #expect(calls.values == ["quiesce", "host(true)"])
    }

    @Test func theTerminationOfASuspendedGuestSettlesTheHostAndNothingElse() throws {
        let calls = Recorder()
        let effects = LivePauseEffects(
            settleCall: { quiesce in
                calls.add(quiesce ? "quiesce" : "sync")
                return Self.settled
            },
            hostSettleCall: { deadline in
                calls.add("host(\(deadline != nil))")
                return 1
            })
        effects.settleHostForTermination(until: .now() + 5)
        #expect(calls.values == ["host(true)"])
    }

    @Test func noOtherDepartureSettlesTheHost() throws {
        let calls = Recorder()
        let effects = LivePauseEffects(
            settleCall: { quiesce in
                calls.add(quiesce ? "quiesce" : "sync")
                return Self.settled
            },
            hostSettleCall: { _ in
                calls.add("host")
                return 1
            })
        effects.quiesceGuest(reason: "background", until: .now() + 5)
        effects.flushGuest(until: .now() + 5)
        effects.syncGuest(reason: "media")
        drain(effects.queue)
        #expect(calls.values == ["quiesce", "sync", "sync"])
    }

    @Test func theHostSettleWaitsNoLongerThanTheEdgeAndNeverUnderTheRuntimesShortest() throws {
        let now = DispatchTime(uptimeNanoseconds: 10_000_000_000)
        let longest = GuestSettle.longestHostSettle
        #expect(GuestSettle.hostSettleBound(until: nil, now: now) == longest)
        #expect(GuestSettle.hostSettleBound(until: now + 20, now: now) == longest)
        #expect(GuestSettle.hostSettleBound(until: now + 0.4, now: now) == 400)
        #expect(GuestSettle.hostSettleBound(until: now + 0.01, now: now) == 100)
        #expect(GuestSettle.hostSettleBound(until: now - 1, now: now) == 100)
    }
}

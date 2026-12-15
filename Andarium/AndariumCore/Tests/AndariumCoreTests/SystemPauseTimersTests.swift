// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// A timer counts from the moment it is asked for, not from the moment the
/// main actor gets to it: the edge's write-back waits on the main actor, and a
/// window's three seconds are the three seconds from the leave.
@MainActor
struct SystemPauseTimersTests {
    /// The instants the timers slept until.
    private final class Sleeps: @unchecked Sendable {
        private let lock = NSLock()
        private var instants: [ContinuousClock.Instant] = []
        var all: [ContinuousClock.Instant] { lock.withLock { instants } }
        func add(_ instant: ContinuousClock.Instant) { lock.withLock { instants.append(instant) } }
    }

    @Test func aWaitOnTheMainActorAfterSchedulingDoesNotMoveTheDeadline() async {
        // A timer asked for before a synchronous wait on the main actor (the
        // edge's write-back is one) sleeps until its seconds from where it was
        // asked for, not from where its task starts after the wait. The sleep
        // is the test's own and returns at once: what is judged is the instant
        // the timer sleeps until, which no load moves. When a timer fires
        // depends on what else the process runs, and timers that are all due
        // by then fire in no set order.
        let sleeps = Sleeps()
        let timers = SystemPauseTimers(sleep: { sleeps.add($0) })
        let earliest = ContinuousClock.now + .seconds(0.8)
        var latest = earliest
        await withCheckedContinuation { (fired: CheckedContinuation<Void, Never>) in
            _ = timers.schedule(after: 0.8) { fired.resume() }
            latest = ContinuousClock.now + .seconds(0.8)
            usleep(800_000)
        }
        #expect(sleeps.all.count == 1)
        if let slept = sleeps.all.first {
            #expect(slept >= earliest && slept <= latest, "it slept until \(slept - latest) after its time")
        }
    }

    @Test func aTimerOnTheContinuousClockFiresNoSoonerThanItsTime() async {
        let timers = SystemPauseTimers()
        let asked = ContinuousClock.now
        let firedAt = await withCheckedContinuation { (fired: CheckedContinuation<ContinuousClock.Instant, Never>) in
            _ = timers.schedule(after: 0.2) { fired.resume(returning: ContinuousClock.now) }
        }
        #expect(firedAt - asked >= .seconds(0.2))
    }

    @Test func aCancelledTimerNeverFires() async throws {
        let timers = SystemPauseTimers()
        var fired = false
        let handle = timers.schedule(after: 0.1) { fired = true }
        handle.cancel()
        try await Task.sleep(for: .milliseconds(300))
        #expect(!fired)
    }
}

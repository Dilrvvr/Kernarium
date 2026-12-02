// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// A timer counts from the moment it is asked for, not from the moment the
/// main actor gets to it: the edge's write-back waits on the main actor, and a
/// window's three seconds are the three seconds from the leave.
@MainActor
struct SystemPauseTimersTests {
    @Test func aWaitOnTheMainActorAfterSchedulingDoesNotMoveTheDeadline() async throws {
        // A timer asked for before a synchronous wait on the main actor (the
        // edge's write-back is one) has its deadline in the wait: it fires as
        // soon as the actor is free, before a timer asked for after the wait
        // with a shorter time. Counted from where its task starts, it would
        // fire after that one. The order is what the test judges, so that a
        // loaded host moves both and none.
        let timers = SystemPauseTimers()
        var order: [String] = []
        let before = timers.schedule(after: 0.8) { order.append("asked before the wait") }
        usleep(800_000)
        let after = timers.schedule(after: 0.4) { order.append("asked after the wait") }
        let deadline = ContinuousClock.now + .seconds(30)
        while order.count < 2, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(10)) }
        before.cancel()
        after.cancel()
        #expect(order == ["asked before the wait", "asked after the wait"], "\(order)")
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

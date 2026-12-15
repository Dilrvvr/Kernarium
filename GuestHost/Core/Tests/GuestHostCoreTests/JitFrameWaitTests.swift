// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Testing

@MainActor
private final class DisplayUpdates {
    private let subscription = AsyncStream<Void>.makeStream()
    private(set) var stopped = 0
    private var update: (@MainActor () -> Void)?

    func start(_ update: @escaping @MainActor () -> Void) -> (@MainActor () -> Void)? {
        self.update = update
        subscription.continuation.finish()
        return { self.stopped += 1 }
    }

    func waitForSubscription() async {
        for await _ in subscription.stream {}
    }

    func tick() { update?() }
}

@MainActor
struct JitFrameWaitTests {
    @Test func anUnavailableScreenUsesTheDeadline() async {
        let started = ContinuousClock.now
        await JitFrameWait.wait { _ in nil }
        #expect(started.duration(to: .now) >= .milliseconds(150))
    }

    @Test func missingUpdatesExpireAndLateUpdatesDoNothing() async {
        let updates = DisplayUpdates()
        await JitFrameWait.wait(startUpdates: updates.start)
        #expect(updates.stopped == 1)
        updates.tick()
        updates.tick()
        #expect(updates.stopped == 1)
    }

    @Test func theSecondUpdateEndsTheWaitOnce() async {
        let updates = DisplayUpdates()
        let wait = Task { await JitFrameWait.wait(startUpdates: updates.start) }
        await updates.waitForSubscription()
        updates.tick()
        #expect(updates.stopped == 0)
        updates.tick()
        #expect(updates.stopped == 1)
        await wait.value
        updates.tick()
        #expect(updates.stopped == 1)
    }

    @Test func cancellationUnsubscribesWithoutAnUpdate() async {
        let updates = DisplayUpdates()
        let wait = Task { await JitFrameWait.wait(startUpdates: updates.start) }
        await updates.waitForSubscription()
        wait.cancel()
        for _ in 0..<100 where updates.stopped == 0 { await Task.yield() }
        #expect(updates.stopped == 1)
        await wait.value
        updates.tick()
        updates.tick()
        #expect(updates.stopped == 1)
    }
}

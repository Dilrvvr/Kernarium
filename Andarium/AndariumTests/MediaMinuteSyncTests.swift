// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Testing
@testable import Andarium

private final class Ticks: @unchecked Sendable {
    private let lock = NSLock()
    private var count = 0
    func add() { lock.withLock { count += 1 } }
    var value: Int { lock.withLock { count } }
}

/// The minute's write-back of a guest kept behind its screen belongs to the
/// run that began it, and the next run's begins when it is wanted.
@MainActor
struct MediaMinuteSyncTests {
    private func until(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(5)
        while !condition(), ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(5)) }
        return condition()
    }

    @Test func aGuestThatIsKeptIsWrittenBackEveryInterval() async {
        let owner = GuestRunOwner()
        let ticks = Ticks()
        let sync = MediaMinuteSync(interval: .milliseconds(20))
        sync.update(kept: true, run: owner.current, owns: { owner.owns($0) }, tick: { ticks.add() })
        #expect(await until { ticks.value >= 3 })
        sync.stop()
    }

    @Test func aRestartThatEndedTheRunsMinuteDoesNotBlockTheNextOne() async {
        let owner = GuestRunOwner()
        let ticks = Ticks()
        let sync = MediaMinuteSync(interval: .milliseconds(20))
        sync.update(kept: true, run: owner.current, owns: { owner.owns($0) }, tick: { ticks.add() })
        #expect(await until { ticks.value >= 1 })
        // The restart's notification advances the run; the old minute's task
        // ends at its next wake, and the policy asks for the minute again.
        owner.advance()
        try? await Task.sleep(for: .milliseconds(60))
        sync.update(kept: true, run: owner.current, owns: { owner.owns($0) }, tick: { ticks.add() })
        let before = ticks.value
        #expect(await until { ticks.value >= before + 3 }, "the replacement minute never began")
        sync.stop()
    }

    @Test func theSameRunAskedAgainKeepsOneMinute() async {
        let owner = GuestRunOwner()
        let ticks = Ticks()
        let sync = MediaMinuteSync(interval: .milliseconds(50))
        for _ in 0..<5 {
            sync.update(kept: true, run: owner.current, owns: { owner.owns($0) }, tick: { ticks.add() })
        }
        try? await Task.sleep(for: .milliseconds(420))
        // One task: about eight wakes in 420 ms, not forty.
        #expect(ticks.value <= 10)
        #expect(ticks.value >= 4)
        sync.stop()
    }

    @Test func aGuestThatIsNoLongerKeptEndsTheMinute() async {
        let owner = GuestRunOwner()
        let ticks = Ticks()
        let sync = MediaMinuteSync(interval: .milliseconds(20))
        sync.update(kept: true, run: owner.current, owns: { owner.owns($0) }, tick: { ticks.add() })
        #expect(await until { ticks.value >= 1 })
        sync.update(kept: false, run: owner.current, owns: { owner.owns($0) }, tick: { ticks.add() })
        #expect(!sync.isRunning)
        let after = ticks.value
        try? await Task.sleep(for: .milliseconds(100))
        #expect(ticks.value <= after + 1)
    }
}

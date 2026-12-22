// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing

@testable import AndariumCore

/// The client's timers run on the guest's running time: one clock for the hold of a NOW, a
/// command's answer time and the restart backoff, stopped while the guest is paused.
struct MediaBridgeTimersTests {
    private final class Fired: @unchecked Sendable {
        private let lock = NSLock()
        private var times: [Double] = []
        var count: Int { lock.withLock { times.count } }
        func add(_ at: Double) { lock.withLock { times.append(at) } }
        var first: Double? { lock.withLock { times.first } }
    }

    /// Polls `condition`. The bound counts its own polls, not host time, which the
    /// package's other tests can hold for longer than any bound here.
    private func waitUntil(_ seconds: Double = 5, _ condition: () -> Bool) async -> Bool {
        for _ in 0..<max(1, Int(seconds * 200)) {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(5))
        }
        return condition()
    }

    @Test func aTimerDoesNotFireWhileTheGuestIsPausedAndFiresAfterItsRunningTimeOnResume() async throws {
        let clock = GuestRunClock()
        let timers = SystemMediaBridgeTimers(clock: clock)
        let fired = Fired()
        let started = clock.seconds
        _ = timers.schedule(after: 0.3) { fired.add(clock.seconds) }
        clock.pause()
        try await Task.sleep(for: .milliseconds(800))
        #expect(fired.count == 0, "a timer fired in the time the guest did not run")
        clock.resume()
        #expect(await waitUntil { fired.count == 1 })
        #expect((fired.first ?? 0) - started >= 0.3 - 0.001, "it fired after \((fired.first ?? 0) - started) s of running time")
        // Cancelled, it never fires.
        let never = Fired()
        let cancel = timers.schedule(after: 0.05) { never.add(0) }
        cancel()
        try await Task.sleep(for: .milliseconds(300))
        #expect(never.count == 0)
    }

    /// Counts the timers the client arms.
    private final class CountingTimers: MediaBridgeTimers, @unchecked Sendable {
        let inner: SystemMediaBridgeTimers
        private let lock = NSLock()
        private var armed = 0
        init(_ inner: SystemMediaBridgeTimers) { self.inner = inner }
        var count: Int { lock.withLock { armed } }
        func now() -> Double { inner.now() }
        func schedule(after seconds: Double, _ work: @escaping @Sendable () -> Void) -> @Sendable () -> Void {
            lock.withLock { armed += 1 }
            return inner.schedule(after: seconds, work)
        }
    }

    @Test func aNowHeldForItsTurnWhenTheGuestPausesCostsNoWakeUps() async throws {
        let clock = GuestRunClock()
        let timers = CountingTimers(SystemMediaBridgeTimers(clock: clock))
        let pipe = ScriptedMediaPipe()
        let client = MediaBridgeClient(link: ScriptedMediaLink { _ in .stream(pipe) }, timers: timers)
        defer { client.reset() }
        _ = try await client.read()
        pipe.feed(MediaBridgeGuestFrames.hello())
        var wire = MediaBridgeNowWire()
        pipe.feed(wire.frame())
        #expect(await waitUntil { pipe.readCount >= 3 })
        // The next NOW arrives inside the quarter second and waits for its turn; the guest is paused
        // just before the turn, with a few milliseconds left of it.
        wire.serial = 1
        wire.title = Array("Held".utf8)
        pipe.feed(wire.frame())
        #expect(await waitUntil { pipe.readCount >= 4 })
        try await Task.sleep(for: .milliseconds(200))
        clock.pause()
        let armedBefore = timers.count
        try await Task.sleep(for: .seconds(1))
        let wakeUps = timers.count - armedBefore
        #expect(wakeUps <= 2, "\(wakeUps) timers were armed in a second of a paused guest")
        // The turn comes with the guest's running time: the held NOW is applied after the resume.
        clock.resume()
        var title: String?
        for _ in 0..<400 where title != "Held" {
            if case .session(let session?) = try await client.read().outcome { title = session.title }
            try await Task.sleep(for: .milliseconds(5))
        }
        #expect(title == "Held")
    }

    private struct Refused: Error {}

    @Test func theBackoffOfARestartRunsOnTheGuestsRunningTimeToo() async throws {
        let clock = GuestRunClock()
        let timers = CountingTimers(SystemMediaBridgeTimers(clock: clock))
        let link = ScriptedMediaLink { _ in .fail(Refused()) }
        let client = MediaBridgeClient(link: link, timers: timers)
        defer { client.reset() }
        // The observer reads again, as the scheduler of the app does when the client tells it to.
        client.observe { Task { _ = try? await client.read() } }
        _ = try await client.read()
        #expect(await waitUntil { link.attempts == 1 })
        // The first start failed; the wait before the next one is a second of the guest's running time.
        clock.pause()
        let armedBefore = timers.count
        try await Task.sleep(for: .seconds(1.5))
        #expect(link.attempts == 1, "the tool was started again in time the guest did not run")
        #expect(timers.count - armedBefore <= 2)
        clock.resume()
        #expect(await waitUntil(4) { link.attempts >= 2 }, "the restart never came after the resume")
    }
}

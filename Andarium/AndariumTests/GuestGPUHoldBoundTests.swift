// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The bound on the GPU hold at the background edge: the deadline holds through
/// the camera's wait, and the foreground release is the last word.
private final class Recorder: @unchecked Sendable {
    private let lock = NSLock()
    private var items: [String] = []
    func add(_ item: String) { lock.withLock { items.append(item) } }
    var values: [String] { lock.withLock { items } }
}

/// A clock the test moves.
private final class Moving: @unchecked Sendable {
    private let lock = NSLock()
    private var time: DispatchTime
    init(_ start: DispatchTime) { time = start }
    var now: DispatchTime { lock.withLock { time } }
    func move(to time: DispatchTime) { lock.withLock { self.time = time } }
}

@MainActor
struct GuestGPUHoldBoundTests {
    @Test func theBoundSaysHowLongItHasLeft() throws {
        let bound = GuestGPUHoldBound { }
        let start = DispatchTime.now()
        #expect(bound.remaining(now: start) == 0, "no bound is armed")
        bound.arm(after: 30, now: start)
        #expect(abs(bound.remaining(now: start) - 30) < 0.001)
        #expect(abs(bound.remaining(now: start + 12.5) - 17.5) < 0.001)
        #expect(bound.remaining(now: start + 31) == 0, "a bound that is due has nothing left")
        bound.withdraw()
        #expect(bound.remaining(now: start) == 0, "a withdrawn bound has none")
    }

    @Test func aHoldThatWaitsForQuietIsGivenWhatTheBoundHasLeftAsItsLimit() throws {
        let recorder = Recorder()
        let bound = GuestGPUHoldBound { recorder.add("bound-hold") }
        let start = DispatchTime.now()
        let clock = Moving(start)
        let effects = LiveMediaEffects(
            queue: DispatchQueue(label: "hold-when-idle-test"), bound: bound,
            gpuHoldWhenIdle: { quiet, limit in
                recorder.add("idle(\(quiet),\(limit))")
                return GuestGPUIdleHold(result: 1, outcome: .quiet, waitedMilliseconds: 230)
            },
            now: { clock.now }, microphone: { _ in })
        effects.armGuestGPUHold(after: 1.5)
        // The wait for the screen took 0.47 s of the bound's 1.5 s.
        clock.move(to: start + 0.47)
        effects.holdGuestGPUWhenIdle(quiet: 0.2)
        #expect(recorder.values == ["idle(200,1030)"])
        // The hold withdrew the bound: nothing of it is left to run later, and
        // it has no time left to give.
        #expect(bound.remaining(now: start) == 0)
        Thread.sleep(forTimeInterval: 0.2)
        #expect(recorder.values == ["idle(200,1030)"])
    }

    /// The worst case of the edge. The wait for quiet ends where the bound
    /// would have taken the hold, whatever the wait for the screen took, so the
    /// gate is closed by 1.5 s after the edge at the latest, drained by 2.5 s
    /// (the runtime waits a second for a request that runs) and the write-back
    /// has the rest of the edge's 4 s.
    @Test func theWaitForQuietEndsWhereTheBoundWouldHaveTakenTheHold() throws {
        guard case .seconds(let edge) = PauseController.edgeBudget else {
            Issue.record("the edge's budget is not in whole seconds")
            return
        }
        let drain = 1.0
        for screenWait in [0.0, 0.3, 0.47, 1.0, 1.4, 1.5, 1.7, 2.0, 3.9] {
            let recorder = Recorder()
            let bound = GuestGPUHoldBound { recorder.add("bound-hold") }
            let start = DispatchTime.now()
            let clock = Moving(start)
            let effects = LiveMediaEffects(
                queue: DispatchQueue(label: "worst-case-test"), bound: bound,
                gpuHoldWhenIdle: { _, limit in
                    recorder.add("\(limit)")
                    return GuestGPUIdleHold(result: 1, outcome: .limit, waitedMilliseconds: limit)
                },
                now: { clock.now }, microphone: { _ in })
            effects.armGuestGPUHold(after: 1.5)
            clock.move(to: start + screenWait)
            effects.holdGuestGPUWhenIdle(quiet: 0.2)
            let limit = try #require(recorder.values.first.flatMap { Double($0) }) / 1000
            #expect(abs(limit - max(1.5 - screenWait, 0)) < 0.002, "after a screen wait of \(screenWait) s")
            // The gate closes by the bound's time, or at once when the bound
            // is due already; the drain follows; the write-back keeps the rest.
            let closes = screenWait + limit
            #expect(closes <= max(screenWait, 1.5) + 0.002)
            let drained = closes + drain
            if screenWait <= 1.5 {
                #expect(drained <= 2.5 + 0.002, "the gate is drained by 2.5 s after the edge")
                #expect(Double(edge) - drained >= 1.5 - 0.002, "and the write-back keeps 1.5 s of the edge")
            }
        }
    }

    @Test func aTimerThatWasWithdrawnTakesNothing() throws {
        let recorder = Recorder()
        let bound = GuestGPUHoldBound { recorder.add("hold") }
        bound.arm(after: 0.05)
        bound.withdraw()
        Thread.sleep(forTimeInterval: 0.3)
        #expect(recorder.values.isEmpty)
    }

    @Test func aTimerThatIsNotWithdrawnTakesTheHold() throws {
        let recorder = Recorder()
        let bound = GuestGPUHoldBound { recorder.add("hold") }
        bound.arm(after: 0.05)
        Thread.sleep(forTimeInterval: 0.3)
        #expect(recorder.values == ["hold"])
    }

    @Test func theForegroundReleaseComesAfterAHoldOfTheBoundThatIsUnderWay() throws {
        let order = Recorder()
        let started = DispatchSemaphore(value: 0)
        let proceed = DispatchSemaphore(value: 0)
        let bound = GuestGPUHoldBound {
            order.add("hold-begin")
            started.signal()
            proceed.wait()
            order.add("hold-end")
        }
        let effects = LivePauseEffects(bound: bound, gpuHold: { value in
            order.add(value == 0 ? "release" : "hold(\(value))")
            return 0
        })
        bound.arm(after: 0)
        #expect(started.wait(timeout: .now() + 5) == .success)
        // The timer has passed its check and lost the processor: the release
        // that comes now waits for the hold, and is the last word.
        DispatchQueue.global().asyncAfter(deadline: .now() + 0.2) { proceed.signal() }
        effects.releaseGuestGPU()
        #expect(order.values == ["hold-begin", "hold-end", "release"])
    }

    @Test func theOrdinaryHoldKeepsTheBoundArmedThroughTheCamerasWait() throws {
        let order = Recorder()
        let bound = GuestGPUHoldBound { order.add("bound-hold") }
        let effects = LivePauseEffects(bound: bound, gpuHold: { value in
            // A camera's video that takes its time to end.
            if value == 1 { Thread.sleep(forTimeInterval: 0.5) }
            order.add("hold(\(value))")
            return 1
        })
        bound.arm(after: 0.1)
        effects.holdGuestGPU()
        // The deadline passed in the middle of the wait, and the bound took
        // the gate then.
        #expect(order.values == ["bound-hold", "hold(1)"])
        // Nothing of the bound is left to run later.
        Thread.sleep(forTimeInterval: 0.3)
        #expect(order.values == ["bound-hold", "hold(1)"])
    }

    @Test func aHoldThatReturnsBeforeTheDeadlineWithdrawsTheBound() throws {
        let order = Recorder()
        let bound = GuestGPUHoldBound { order.add("bound-hold") }
        let effects = LivePauseEffects(bound: bound, gpuHold: { value in
            order.add("hold(\(value))")
            return 1
        })
        bound.arm(after: 0.2)
        effects.holdGuestGPU()
        Thread.sleep(forTimeInterval: 0.5)
        #expect(order.values == ["hold(1)"])
    }
}

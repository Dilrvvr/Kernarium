// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import GuestHostCore
import Testing
@testable import Andarium

/// A guest that starts behind the screen waits for the application's return
/// before its first kernel runs: `LaunchHold` is the wait, and the resume of
/// the return and the Stop of the person let it go.
@MainActor
struct LaunchHoldTests {
    /// Runs `wait` on its own thread and tells whether it returned within the
    /// bound.
    private func returns(after hold: LaunchHold, within seconds: Double = 0.4) -> Bool {
        let done = DispatchSemaphore(value: 0)
        let thread = Thread {
            hold.wait()
            done.signal()
        }
        thread.start()
        return done.wait(timeout: .now() + seconds) == .success
    }

    @Test func aHeldBootDoesNotGoUntilItIsOpened() {
        let hold = LaunchHold(held: true)
        #expect(!hold.isOpen)
        let done = DispatchSemaphore(value: 0)
        let thread = Thread {
            hold.wait()
            done.signal()
        }
        thread.start()
        #expect(done.wait(timeout: .now() + 0.3) == .timedOut, "the boot went while it was held")
        hold.open()
        #expect(done.wait(timeout: .now() + 5) == .success, "an open hold did not let the boot go")
        #expect(hold.isOpen)
    }

    @Test func aBootThatIsNotHeldGoesAtOnce() {
        let hold = LaunchHold(held: false)
        #expect(hold.isOpen)
        #expect(returns(after: hold, within: 5))
    }

    @Test func aHoldOpenedBeforeTheBootWaitsLetsItGo() {
        let hold = LaunchHold(held: true)
        hold.open()
        hold.open()
        #expect(returns(after: hold, within: 5))
    }

    @Test func aLeaveBeforeTheBootWentHoldsItAgain() {
        let hold = LaunchHold(held: true)
        hold.open()
        hold.close()
        #expect(!hold.isOpen)
        let done = DispatchSemaphore(value: 0)
        let thread = Thread {
            hold.wait()
            done.signal()
        }
        thread.start()
        #expect(done.wait(timeout: .now() + 0.3) == .timedOut, "the boot went behind the screen")
        hold.open()
        #expect(done.wait(timeout: .now() + 5) == .success)
        #expect(hold.hasPassed)
    }

    @Test func aBootThatHasGoneIsPastHolding() {
        let hold = LaunchHold(held: false)
        #expect(returns(after: hold, within: 5))
        hold.close()
        #expect(hold.isOpen)
        #expect(hold.hasPassed)
    }

    @Test func theEdgesQuiesceHoldsABootThatWaitsForTheReturnAgain() async throws {
        let effects = LivePauseEffects(settleCall: { _ in
            GuestSettle(unflushed: 0, storage: .noGuest, suspension: .notAsked)
        })
        let hold = LaunchHold(held: true)
        effects.launchHold = hold
        // The return resumes the guest that was never started.
        await withCheckedContinuation { continuation in
            effects.resumeGuest { continuation.resume() }
        }
        #expect(hold.isOpen)
        // The application leaves again before the boot's thread went.
        effects.quiesceGuest(reason: "background", until: nil)
        #expect(!hold.isOpen, "the second leave left the boot free to run behind the screen")
        await withCheckedContinuation { continuation in
            effects.resumeGuest { continuation.resume() }
        }
        #expect(hold.isOpen)
    }

    @Test func theResumeOfTheReturnLetsAHeldBootGo() async throws {
        let effects = LivePauseEffects(settleCall: { _ in
            GuestSettle(unflushed: 0, storage: .confirmed, suspension: .notAsked)
        })
        let hold = LaunchHold(held: true)
        effects.launchHold = hold
        #expect(!hold.isOpen)
        await withCheckedContinuation { continuation in
            effects.resumeGuest { continuation.resume() }
        }
        #expect(hold.isOpen, "the return left the first boot behind")
    }
}

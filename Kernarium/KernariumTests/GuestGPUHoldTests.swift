// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Testing
@testable import Kernarium

/// The hold on the guest's GPU requests. These tests drive the hold directly;
/// the policy's use of it is in `BackgroundControllerTests`.
struct GuestGPUHoldTests {
    private struct Rig {
        let log = CallLog()
        let hold: GuestGPUHold

        init() {
            hold = GuestGPUHold(gate: RecordingGate(log))
        }
    }

    @Test
    func aHoldWithADeadlineTellsTheGateWhatItLeaves() {
        let log = CallLog()
        let gate = BudgetGate(log)
        let hold = GuestGPUHold(gate: gate)

        #expect(hold.hold(before: DispatchTime.now() + .milliseconds(2500)))
        #expect(log.entries == ["hold within"])
        let left = gate.left
        #expect(left.count == 1)
        #expect((2.3...2.5).contains(left.first ?? 0))

        #expect(hold.release())
        // A deadline that has passed is told as what is left of it: nothing.
        #expect(hold.hold(before: DispatchTime.now() - .milliseconds(100)))
        #expect((gate.left.last ?? 1) <= 0)
    }

    @Test
    func aHoldWithNoDeadlineWaitsForTheCameraAsItAlwaysDid() {
        let log = CallLog()
        let gate = BudgetGate(log)
        let hold = GuestGPUHold(gate: gate)

        #expect(hold.hold())
        #expect(log.entries == ["hold"])
        #expect(gate.left.isEmpty)
    }

    @Test
    func aHoldTakenIsTakenOnceAndReleasedOnce() {
        let rig = Rig()

        #expect(rig.hold.hold())
        #expect(!rig.hold.hold())
        #expect(rig.hold.isHeld)
        #expect(rig.log.entries == ["hold"])

        #expect(rig.hold.release())
        #expect(!rig.hold.release())
        #expect(!rig.hold.isHeld)
        #expect(rig.log.entries == ["hold", "release"])

        // A released hold can be taken again.
        #expect(rig.hold.hold())
        #expect(rig.log.entries == ["hold", "release", "hold"])
    }
}

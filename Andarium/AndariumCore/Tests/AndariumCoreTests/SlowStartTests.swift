// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// When the boot screen says a start is slow: three minutes of one start (eight
/// for a guest's first start and the first after an update), counted across the
/// guest's restarts while the start is unfinished, on a monotonic clock that
/// leaves out the time the guest is held.
struct SlowStartTests {
    private let t0: TimeInterval = 1_000

    @Test func aFirstStartAndTheFirstAfterAnUpdateGetLongerAndAPlainNotice() {
        for kind in [BootKind.firstStart, .upgrade] {
            var start = SlowStart()
            start.begin(at: t0, kind: kind)
            #expect(start.longByNature && start.patience == SlowStart.firstStartThreshold)
            #expect(SlowStart.firstStartThreshold == 480)
            // Past the ordinary threshold nothing is said.
            let at300 = start.update(at: t0 + 300)
            let at479 = start.update(at: t0 + 479.9)
            #expect(!at300 && !at479)
            let at480 = start.update(at: t0 + 480)
            #expect(at480 && start.showing)
        }
        for kind in [BootKind.normal, .recovery, .restart] {
            var start = SlowStart()
            start.begin(at: t0, kind: kind)
            #expect(!start.longByNature && start.patience == SlowStart.threshold)
        }
    }

    /// A start that boots Magisk and is an update shows the notice with an
    /// ordinary start's patience, and keeps the plain wording of a long start:
    /// the safe start is reached through Stop.
    @Test func anUpdateThatBootsMagiskWaitsAsLongAsAnOrdinaryStartAndStaysLong() {
        var start = SlowStart()
        start.begin(at: t0, kind: .upgrade, rooted: true)
        #expect(start.longByNature && start.rootedUpdate)
        #expect(start.patience == SlowStart.threshold && SlowStart.threshold == 180)
        let at179 = start.update(at: t0 + 179.9)
        #expect(!at179)
        let at180 = start.update(at: t0 + 180)
        #expect(at180 && start.showing && start.longByNature, "the title is still the long start's")
        // A restart of the unfinished start is the same start.
        var restarted = SlowStart()
        restarted.begin(at: t0, kind: .upgrade, rooted: true)
        restarted.guestRestarted(at: t0 + 60, startUnfinished: true)
        #expect(restarted.patience == SlowStart.threshold && restarted.longByNature)
    }

    @Test func onlyAnUpdateThatBootsMagiskIsShortened() {
        // Without root an update keeps its eight minutes.
        var plain = SlowStart()
        plain.begin(at: t0, kind: .upgrade, rooted: false)
        #expect(!plain.rootedUpdate && plain.patience == SlowStart.firstStartThreshold)
        // A first start is no update, with root or without.
        var first = SlowStart()
        first.begin(at: t0, kind: .firstStart, rooted: true)
        #expect(!first.rootedUpdate && first.patience == SlowStart.firstStartThreshold)
        var pending = SlowStart()
        pending.begin(at: t0, kind: .normal, firstBootPending: true, rooted: true)
        #expect(!pending.rootedUpdate && pending.patience == SlowStart.firstStartThreshold)
        // A start that is not long by its nature has the ordinary patience either way.
        for kind in [BootKind.normal, .recovery, .restart] {
            var start = SlowStart()
            start.begin(at: t0, kind: kind, rooted: true)
            #expect(!start.rootedUpdate && !start.longByNature && start.patience == SlowStart.threshold)
        }
        // A new start forgets it, and so does a running session's restart.
        var again = SlowStart()
        again.begin(at: t0, kind: .upgrade, rooted: true)
        again.begin(at: t0 + 10, kind: .upgrade)
        #expect(!again.rootedUpdate)
        again.begin(at: t0, kind: .upgrade, rooted: true)
        again.finish()
        again.guestRestarted(at: t0 + 500, startUnfinished: false)
        #expect(!again.rootedUpdate && !again.longByNature)
    }

    /// The guest's first boot is still the first when an earlier start ended
    /// before Android booted (`InstanceFiles.firstBootPending`): an ordinary
    /// start of it is long by its nature, a Recovery start or a restart of a
    /// running guest is not.
    @Test func anOrdinaryStartOfAGuestWhoseFirstBootDidNotCompleteIsLong() {
        var start = SlowStart()
        start.begin(at: t0, kind: .normal, firstBootPending: true)
        #expect(start.longByNature && start.patience == SlowStart.firstStartThreshold)
        let at200 = start.update(at: t0 + 200)
        #expect(!at200)
        for kind in [BootKind.recovery, .restart] {
            var other = SlowStart()
            other.begin(at: t0, kind: kind, firstBootPending: true)
            #expect(!other.longByNature && other.patience == SlowStart.threshold)
        }
        var booted = SlowStart()
        booted.begin(at: t0, kind: .normal, firstBootPending: false)
        #expect(!booted.longByNature)
    }

    @Test func theKindOfTheStartSurvivesRestartsOfItButNotANewBoot() {
        var start = SlowStart()
        start.begin(at: t0, kind: .firstStart)
        start.guestRestarted(at: t0 + 100, startUnfinished: true)
        #expect(start.longByNature && start.restarts == 1)
        // A running session's restart is an ordinary boot of its own.
        start.guestRestarted(at: t0 + 900, startUnfinished: false)
        #expect(!start.longByNature && start.restarts == 0 && start.began == t0 + 900)
    }

    @Test func theNoticeCountsOnlyTheTimeOfAClockThatTheOwnerHoldsStill() {
        // The owner's clock does not move while the guest is held (a
        // background span, a pause for space): ten running seconds, then five
        // held minutes, are still ten seconds, and a reading that jumped
        // forward by itself is not time.
        var start = SlowStart()
        start.begin(at: 0)
        let first = start.update(at: 10)
        #expect(!first && start.elapsedSeconds(at: 10) == 10)
        let afterTheHold = start.update(at: 10)
        #expect(!afterTheHold && start.elapsedSeconds(at: 10) == 10)
        let running = start.update(at: 10 + 169)
        #expect(!running)
        let reached = start.update(at: 10 + 170)
        #expect(reached)
    }

    @Test func theReportNamesTheStepInEnglish() {
        let names = (0..<BootSteps.count).map { BootSteps.reportName(ofStep: $0, recovery: false) }
        #expect(names == ["System image", "Linux kernel", "Storage", "Startup"])
        #expect(BootSteps.reportName(ofStep: BootSteps.count - 1, recovery: true) == "Recovery")
    }
}

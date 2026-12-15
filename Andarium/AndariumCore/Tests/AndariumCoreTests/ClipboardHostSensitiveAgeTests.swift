// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCoreTestSupport
import Foundation
import Testing
@testable import AndariumCore

/// The age of a sensitive clip is the time that passed, asleep or not: a copy that outlived its two minutes while
/// the device slept is never written, and one that has not is written with the life it has left.
@MainActor
struct ClipboardHostSensitiveAgeTests {
    /// A host that has written one clip and is Live.
    private func writtenOnce() -> ClipboardKit {
        let kit = ClipboardKit()
        kit.androidCopies("first")
        #expect(kit.env.writes.count == 1)
        return kit
    }

    private func returns(_ kit: ClipboardKit) {
        kit.host.didBecomeActive()
        kit.rig.pump()
        kit.settle()
    }

    @Test func aSensitiveCopyThatSleptPastItsTwoMinutesIsNotWrittenOnReturn() {
        let kit = writtenOnce()
        kit.guest.copy("secret", sensitive: true)
        kit.rig.pump()
        kit.host.willResignActive()
        kit.env.sleep(180_000)
        returns(kit)
        #expect(kit.env.writes.count == 1, "the copy was written with another two minutes of life")
        #expect(kit.env.text == "first")
    }

    @Test func aSensitiveCopyThatSleptLessIsWrittenAsSensitive() {
        let kit = writtenOnce()
        kit.guest.copy("secret", sensitive: true)
        kit.rig.pump()
        kit.host.willResignActive()
        kit.env.sleep(30_000)
        returns(kit)
        #expect(kit.env.writes.count == 2)
        #expect(kit.env.writes.last?.options == .sensitive)
        #expect(kit.env.text == "secret")
    }

    @Test func theTwoMinutesCountFromTheArrivalAcrossAnAwayAndASleep() {
        let kit = writtenOnce()
        kit.guest.copy("secret", sensitive: true)
        kit.rig.pump()
        kit.host.willResignActive()
        // 90 s awake-but-away and 40 s asleep make 130 s: the copy is gone.
        kit.env.tick(90_000)
        kit.env.sleep(40_000)
        returns(kit)
        #expect(kit.env.writes.count == 1)
    }

    @Test func theWakeForTheExpiryIsOnTheClockThatRuns() {
        let kit = writtenOnce()
        kit.guest.copy("secret", sensitive: true)
        kit.rig.pump()
        kit.host.willResignActive()
        let before = kit.host.nextWake
        kit.env.sleep(100_000)
        let after = kit.host.nextWake
        #expect(before != nil && after != nil)
        #expect(after! <= kit.env.now + 20_000, "100 s of sleep leave 20 s of the copy's life")
        #expect(after! <= before!, "the wake never moves later")
    }

    @Test func aStagedSensitiveCopyIsNotWrittenAfterItsTwoMinutesEvenWithoutAResignation() {
        let kit = writtenOnce()
        kit.guest.copy("secret", sensitive: true)
        kit.rig.pump()
        #expect(kit.host.pendingWrite != nil)
        kit.env.sleep(130_000)
        kit.env.tick(600)
        kit.host.advance()
        #expect(kit.env.writes.count == 1)
    }

    @Test func anOrdinaryCopyHasNoAge() {
        let kit = writtenOnce()
        kit.guest.copy("ordinary")
        kit.rig.pump()
        kit.host.willResignActive()
        kit.env.sleep(600_000)
        returns(kit)
        #expect(kit.env.text == "ordinary")
        #expect(kit.env.writes.last?.options == ClipboardWriteOptions.none)
    }
}

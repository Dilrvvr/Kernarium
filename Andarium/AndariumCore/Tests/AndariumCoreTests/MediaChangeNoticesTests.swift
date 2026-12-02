// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

struct MediaChangeNoticesTests {
    @Test func aBurstOfChangesIsOneNoticeUntilItIsDelivered() throws {
        let notices = MediaChangeNotices()
        let first = try #require(notices.admit())
        for _ in 0..<100_000 { #expect(notices.admit() == nil) }
        #expect(notices.deliver(first))
        // The next change is a notice again.
        let second = try #require(notices.admit())
        #expect(notices.admit() == nil)
        #expect(notices.deliver(second))
    }

    @Test func aNoticeOfAnEarlierRunIsVoidAndDoesNotHideTheNewRunsNotice() throws {
        let notices = MediaChangeNotices()
        let old = try #require(notices.admit())
        notices.invalidate()
        // The new run's change is admitted although the old notice is still on its way.
        let new = try #require(notices.admit())
        #expect(notices.admit() == nil)
        #expect(!notices.deliver(old), "a notice of an earlier run was delivered")
        // The old notice's delivery left the new one alone.
        #expect(notices.admit() == nil)
        #expect(notices.deliver(new))
        #expect(notices.admit() != nil)
    }

    @Test func manyThreadsAdmitAtMostOneNoticeAtATime() async throws {
        let notices = MediaChangeNotices()
        let admitted = Counter()
        await withTaskGroup(of: Void.self) { group in
            for _ in 0..<8 {
                group.addTask {
                    for _ in 0..<10_000 where notices.admit() != nil { admitted.add() }
                }
            }
        }
        #expect(admitted.value == 1)
    }

    private final class Counter: @unchecked Sendable {
        private let lock = NSLock()
        private var count = 0
        var value: Int { lock.withLock { count } }
        func add() { lock.withLock { count += 1 } }
    }
}

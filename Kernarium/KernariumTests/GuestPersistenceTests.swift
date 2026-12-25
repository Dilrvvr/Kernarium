// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import GuestHostCore
import Testing
import UIKit
@testable import Kernarium

/// What the termination edge asks of the runtime: a guest that runs is
/// quiesced and then the host's GPU and video work settles; a guest that is
/// paused for space has written everything back, and only the host settles.
/// The runtime's calls are doubles that note what they were asked.
@MainActor
struct GuestPersistenceTests {
    private final class Calls: @unchecked Sendable {
        private let lock = NSLock()
        private var entries: [String] = []
        private var deadlines: [DispatchTime?] = []

        func add(_ entry: String, deadline: DispatchTime? = nil) {
            lock.withLock {
                entries.append(entry)
                if entry.hasPrefix("host") { deadlines.append(deadline) }
            }
        }

        var values: [String] { lock.withLock { entries } }
        var hostDeadlines: [DispatchTime?] { lock.withLock { deadlines } }
    }

    private func persistence(_ calls: Calls) -> GuestPersistence {
        let settled = GuestSettle(unflushed: 0, storage: .confirmed, suspension: .notAsked)
        return GuestPersistence(
            guestSettle: { quiesce in
                calls.add(quiesce ? "quiesce" : "sync")
                return settled
            },
            hostSettle: { deadline in
                calls.add("host", deadline: deadline)
                return 1
            }
        )
    }

    /// The edge holds the main thread until the work is done, so the calls
    /// are all made when `terminate` returns.
    @Test
    func theTerminationOfARunningGuestQuiescesItAndThenSettlesTheHost() {
        let calls = Calls()
        persistence(calls).settleForTermination(spaceHeld: false)
        #expect(calls.values == ["quiesce", "host"])
    }

    @Test
    func theTerminationOfAGuestPausedForSpaceSettlesTheHostAndWritesNothing() {
        let calls = Calls()
        let before = DispatchTime.now()
        persistence(calls).settleForTermination(spaceHeld: true)
        #expect(calls.values == ["host"])
        // Within the edge's wait, which is the same for both.
        let deadline = try? #require(calls.hostDeadlines.first ?? nil)
        #expect(deadline != nil)
        if let deadline {
            #expect(deadline > before)
            #expect(deadline.uptimeNanoseconds - before.uptimeNanoseconds < 10_000_000_000)
        }
    }

    @Test
    func noOtherDepartureSettlesTheHost() {
        let calls = Calls()
        let persistence = persistence(calls)
        persistence.flush(reason: "inactive", departure: .flush, waitingUntil: .now() + 5)
        persistence.flush(reason: "background", departure: .quiesce, waitingUntil: .now() + 5)
        #expect(calls.values == ["sync", "quiesce"])
    }
}

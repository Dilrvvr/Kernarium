// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The boot of a guest whose application is behind the screen when the start
/// is ready (the person left during the disk's or the key's preparation): the
/// policy has paused such a guest and asked the runtime to quiesce it, and the
/// runtime, which has no guest yet, answers "no guest". Its first kernel would
/// then run while iOS still schedules the application and the controller
/// reports the guest paused. The run's thread waits here instead, and the
/// return to the foreground, which resumes the guest, or a stop lets it go. A
/// leave before the thread went holds it again.
nonisolated final class LaunchHold: @unchecked Sendable {
    private let condition = NSCondition()
    private var held: Bool
    private var passed = false

    init(held: Bool) {
        self.held = held
    }

    /// Whether the boot may go.
    var isOpen: Bool { condition.withLock { !held } }

    /// Whether the boot has gone: nothing holds it any more.
    var hasPassed: Bool { condition.withLock { passed } }

    /// Lets the boot go.
    func open() {
        condition.withLock {
            held = false
            condition.broadcast()
        }
    }

    /// Holds the boot again: the application left once more before the boot
    /// went. A boot that has gone is past holding (the runtime's own start-up
    /// has no signal the host could hold it at), and this changes nothing.
    func close() {
        condition.withLock {
            if !passed { held = true }
        }
    }

    /// Blocks the run's own thread until the boot may go.
    func wait() {
        condition.withLock {
            while held { condition.wait() }
            passed = true
        }
    }
}

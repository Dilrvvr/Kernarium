// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The changes a `MediaSource` reports from any thread, on their way to the
/// actor that reads the source again.
///
/// A source may report a change for every frame its guest sends, and each
/// report would queue a task on the actor, so a delayed actor would collect
/// as many tasks as the guest sent frames. At most one notice per run waits
/// at a time here, and it stands for every change reported before it is
/// delivered: the read it causes sees them all. A run's notices carry its
/// identity, so a notice admitted before a guest run began or ended is void
/// when it is delivered after.
public final class MediaChangeNotices: @unchecked Sendable {
    private let lock = NSLock()
    private var run = 0
    private var waitingRun: Int?

    public init() {}

    /// A change was reported. The run the notice belongs to is returned when it
    /// is to be delivered, and nil when a notice of this run already waits.
    public func admit() -> Int? {
        lock.withLock {
            if waitingRun == run { return nil }
            waitingRun = run
            return run
        }
    }

    /// The notice of `run` reached the actor: true when the run it belongs to
    /// is the current one and the source is to be read again.
    public func deliver(_ noticeRun: Int) -> Bool {
        lock.withLock {
            if waitingRun == noticeRun { waitingRun = nil }
            return noticeRun == run
        }
    }

    /// A guest run began or ended: the notices admitted until now are void.
    public func invalidate() {
        lock.withLock {
            run += 1
            waitingRun = nil
        }
    }
}

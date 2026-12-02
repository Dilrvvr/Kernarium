// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// How a session's snapshots reach the owner's own queue: one value that the latest snapshot replaces, and one delivery
/// scheduled for any number of snapshots, however long the owner's queue is busy. Each value carries the run it is of
/// (`beginRun`'s tag), so the last snapshot of a run that ended can neither wait behind nor overwrite the next run's: a
/// tag that is no longer the current one posts nothing.
public final class SnapshotMailbox<Value: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var generation: UInt64 = 0
    private var slot: Value?
    private var scheduled = false

    public init() {}

    /// A new run begins: what the run before it left unread is dropped, and its tag posts no more. Returns the new
    /// run's tag.
    public func beginRun() -> UInt64 {
        lock.withLock {
            generation &+= 1
            slot = nil
            return generation
        }
    }

    /// The tag of the current run.
    public var run: UInt64 { lock.withLock { generation } }

    /// Keeps `value` as the latest of run `run`. True when the caller must schedule a delivery (`take`): none is
    /// scheduled yet.
    public func post(_ value: Value, run: UInt64) -> Bool {
        lock.withLock {
            guard run == generation else { return false }
            slot = value
            guard !scheduled else { return false }
            scheduled = true
            return true
        }
    }

    /// The scheduled delivery: the latest value of the current run, if there is one.
    public func take() -> Value? {
        lock.withLock {
            scheduled = false
            defer { slot = nil }
            return slot
        }
    }
}

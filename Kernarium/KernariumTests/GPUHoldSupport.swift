// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
@testable import Kernarium

/// What a test double was asked for, in order. The hold can be taken from a
/// thread that is not the main thread, so the log takes a lock.
nonisolated final class CallLog: @unchecked Sendable {
    private let lock = NSLock()
    private var recorded: [String] = []

    var entries: [String] {
        get { lock.withLock { recorded } }
        set { lock.withLock { recorded = newValue } }
    }

    func add(_ call: String) {
        lock.withLock { recorded.append(call) }
    }
}

/// A gate that logs the hold and the release it is asked for.
nonisolated final class RecordingGate: GuestGPUGate {
    let log: CallLog

    init(_ log: CallLog) {
        self.log = log
    }

    func hold() { log.add("hold") }
    func release() { log.add("release") }
}

/// A gate that tells the two holds apart and keeps what a hold with a
/// deadline was told it leaves.
nonisolated final class BudgetGate: GuestGPUGate, @unchecked Sendable {
    let log: CallLog
    private let lock = NSLock()
    private var told: [TimeInterval] = []

    init(_ log: CallLog) {
        self.log = log
    }

    /// The seconds each `hold(within:)` was told its caller's deadline leaves.
    var left: [TimeInterval] { lock.withLock { told } }

    func hold() { log.add("hold") }
    func hold(within left: TimeInterval) {
        lock.withLock { told.append(left) }
        log.add("hold within")
    }
    func release() { log.add("release") }
}

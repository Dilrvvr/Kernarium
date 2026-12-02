// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The calls at Core Bluetooth of one peripheral's discoveries that have not been answered yet. Core Bluetooth's
/// callbacks carry the object and not the request, so the late answer of a call whose chain was abandoned (a timeout,
/// a disconnection) cannot be told from the answer of the same call made later by a new chain: a new chain that took
/// it would walk on a stale result, or fail on a stale error. The ledger keeps an abandoned call outstanding, and a new
/// chain that wants the same call waits for the late answer (which is drained, and counted) before it makes the call.
/// The wait is bounded by the new chain's own deadline, and an entry no answer came for is forgotten after
/// `expiry` (unless a chain waits for it: that chain's deadline ends the wait), so a call Core Bluetooth never answers
/// cannot hold a peripheral's discoveries back for ever.
public struct DiscoveryLedger<Token: Hashable> {
    public typealias Step = DiscoveryChain<Token>.Step

    /// How long a call without an answer is kept outstanding.
    public static var expiry: UInt64 { 3 * BluetoothLimits.radioChainTimeout }
    /// The most calls kept outstanding at one time (a chain makes one call at a time, so a handful at most).
    public static var kept: Int { 16 }

    public enum Issue: Equatable {
        /// Make the call now.
        case now
        /// The same call is outstanding from a chain that was abandoned: wait for its answer.
        case deferred
    }

    public enum Route: Equatable {
        /// The callback is the chain's to take (or to ignore, if it waits for another).
        case chain
        /// The callback is the late answer of an abandoned call, and is not the chain's. `issue` is the call the new
        /// chain was waiting to make: made now (it is outstanding from now on).
        case drained(issue: Step?)
    }

    private var outstanding: [(step: Step, at: UInt64)] = []
    private var deferred: Step?
    /// Late answers drained, and calls that waited for one (for the tests).
    public private(set) var drained = 0
    public private(set) var deferrals = 0

    public init() {}

    public var isEmpty: Bool { outstanding.isEmpty && deferred == nil }
    public var outstandingCount: Int { outstanding.count }

    /// A chain wants to make `step`.
    public mutating func issue(_ step: Step, at now: UInt64) -> Issue {
        expire(now)
        if outstanding.contains(where: { $0.step == step }) {
            deferred = step
            deferrals += 1
            return .deferred
        }
        record(step, at: now)
        return .now
    }

    /// Core Bluetooth called back for `step`.
    public mutating func callback(_ step: Step, at now: UInt64) -> Route {
        expire(now)
        guard let index = outstanding.firstIndex(where: { $0.step == step }) else { return .chain }
        outstanding.remove(at: index)
        guard deferred == step else { return .chain }
        // The answer was the abandoned call's: the new chain's call is made now.
        deferred = nil
        drained += 1
        record(step, at: now)
        return .drained(issue: step)
    }

    /// The chain that waited was abandoned: its call is not made when the late answer comes.
    public mutating func cancelDeferred() {
        deferred = nil
    }

    private mutating func record(_ step: Step, at now: UInt64) {
        outstanding.append((step, now))
        if outstanding.count > Self.kept { outstanding.removeFirst(outstanding.count - Self.kept) }
    }

    private mutating func expire(_ now: UInt64) {
        // A call a chain waits for is kept past the expiry: its late answer is that chain's to drain, and the chain's own
        // deadline (the radio abandons it, and `cancelDeferred` follows) bounds the wait.
        outstanding.removeAll { now >= $0.at && now - $0.at >= Self.expiry && $0.step != deferred }
        if let deferred, !outstanding.contains(where: { $0.step == deferred }) { self.deferred = nil }
    }
}

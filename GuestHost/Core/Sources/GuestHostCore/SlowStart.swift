// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The slow-start notice and its stop request. An unfinished boot keeps its
/// time and stop state across guest restarts. The caller supplies readings
/// of a monotonic clock that excludes time the guest is held.
public struct SlowStart: Equatable, Sendable {
    /// How long an ordinary start runs before the boot screen says so.
    public static let threshold: TimeInterval = 180
    /// How long a start does that is the guest's first, or the first after an
    /// update.
    public static let firstStartThreshold: TimeInterval = 480

    /// The reading when the start under way began; nil when none is.
    public private(set) var began: TimeInterval?
    /// The start is one that is long by its nature: a first start, or the
    /// first after an update.
    public private(set) var longByNature = false
    /// A long start that uses the ordinary wait before showing the notice.
    public private(set) var usesOrdinaryPatience = false
    /// The notice is up.
    public private(set) var showing = false
    /// The person asked to stop the start, and the run has not ended yet.
    public private(set) var stopping = false
    /// How many times the guest restarted itself in this start.
    public private(set) var restarts = 0

    public init() {}

    /// How long the start under way runs before the notice.
    public var patience: TimeInterval {
        longByNature && !usesOrdinaryPatience ? Self.firstStartThreshold : Self.threshold
    }

    /// Begins timing a fresh start. A caller can keep the ordinary wait for
    /// a long start while still presenting the wording for a first start.
    public mutating func begin(
        at reading: TimeInterval, longByNature: Bool, usesOrdinaryPatience: Bool = false
    ) {
        self = SlowStart()
        began = reading
        self.longByNature = longByNature
        self.usesOrdinaryPatience = usesOrdinaryPatience
    }

    /// The guest restarted in place. The start continues when it was
    /// unfinished (`startUnfinished`), with its count of restarts; a running
    /// session's restart begins a boot of its own.
    public mutating func guestRestarted(at reading: TimeInterval, startUnfinished: Bool) {
        if startUnfinished, began != nil {
            restarts += 1
        } else {
            begin(at: reading, longByNature: false)
        }
    }

    /// The boot finished or the run ended.
    public mutating func finish() {
        self = SlowStart()
    }

    /// Seconds into the start at `reading`; zero before it began or for a
    /// reading before its beginning.
    public func elapsedSeconds(at reading: TimeInterval) -> Int {
        guard let began else { return 0 }
        return Int(max(reading - began, 0))
    }

    /// Looks at the clock. Returns true on the call that puts the notice up,
    /// once for each start.
    @discardableResult
    public mutating func update(at reading: TimeInterval) -> Bool {
        guard let began, !showing, reading - began >= patience else { return false }
        showing = true
        return true
    }

    /// The person chose Stop. Returns false when it was chosen before, which
    /// changes nothing.
    @discardableResult
    public mutating func requestStop() -> Bool {
        guard began != nil, !stopping else { return false }
        stopping = true
        return true
    }
}

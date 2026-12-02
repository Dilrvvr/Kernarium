// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Which plans reach iOS's Now Playing display. iOS extrapolates the position
/// from the elapsed time and the rate it was given, so a plan is published
/// when something other than the passing of time changed: a field, the
/// commands, the rate, or a position that is not where the last one's
/// extrapolation puts it (a seek, a skip, a track that began again).
public struct NowPlayingPublication: Equatable, Sendable {
    /// How far a position may be from the last one's extrapolation before it
    /// is a change, in seconds.
    public static let positionTolerance = 1.5
    /// The least time between two writes to iOS's Now Playing display: a guest
    /// that changes its media at will gets no more writes than this allows, and
    /// the last state it left is the one that is shown.
    public static let minimumInterval = 1.0
    /// The least time between two writes of a change from playing to paused or
    /// back. The glyph and the sound are what the person is watching, so this
    /// change is not held for the interval; the model applies four frames a
    /// second at most, which is what this repeats.
    public static let flipInterval = 0.25

    private var last: NowPlayingPlan?
    private var lastAt = 0.0

    public init() {}

    /// Whether `plan` (nil: no card) must be given to iOS at `now`. It
    /// remembers the plan it said yes to.
    public mutating func shouldPublish(_ plan: NowPlayingPlan?, now: Double) -> Bool {
        guard Self.differs(plan, from: last, lastAt: lastAt, now: now) else { return false }
        last = plan
        lastAt = now
        return true
    }

    /// How long from `now` the owner must wait before it writes `plan` (nil:
    /// no card) over `shown`, which it wrote at `lastWrite`; nil when it may
    /// write now or has nothing to write. A change inside the interval waits for
    /// its end, and the state that is true then is the one written; a change of
    /// playing and paused waits only for `flipInterval`.
    public func wait(for plan: NowPlayingPlan?, shown: NowPlayingPlan?, lastWrite: Double?, now: Double) -> Double? {
        guard let lastWrite else { return nil }
        let takesCardAway = plan == nil && shown != nil
        guard takesCardAway || wouldPublish(plan, now: now) else { return nil }
        let flips = plan != nil && shown != nil && plan?.playback != shown?.playback
        let remaining = (flips ? Self.flipInterval : Self.minimumInterval) - max(now - lastWrite, 0)
        return remaining > 0 ? remaining : nil
    }

    /// Whether `shouldPublish` would say yes, without remembering the plan.
    public func wouldPublish(_ plan: NowPlayingPlan?, now: Double) -> Bool {
        Self.differs(plan, from: last, lastAt: lastAt, now: now)
    }

    /// Forgets what was published: the next plan is published.
    public mutating func reset() {
        last = nil
        lastAt = 0
    }

    static func differs(_ plan: NowPlayingPlan?, from last: NowPlayingPlan?, lastAt: Double, now: Double) -> Bool {
        guard let plan, let last else { return (plan == nil) != (last == nil) }
        var rest = plan
        rest.elapsedSeconds = last.elapsedSeconds
        if rest != last { return true }
        switch (plan.elapsedSeconds, last.elapsedSeconds) {
        case (nil, nil): return false
        case (let new?, let old?):
            let expected = old + last.rate * max(now - lastAt, 0)
            return abs(new - expected) > Self.positionTolerance
        default: return true
        }
    }
}

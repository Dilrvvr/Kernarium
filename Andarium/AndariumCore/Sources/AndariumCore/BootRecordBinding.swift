// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the application knows of the boot under way, to tell the runtime's
/// session record of it from any other that may be on disk. A record is the
/// boot's when it is of this process, says the restart count the application
/// counted for this boot and is distinct from the record present at start.
///
/// No comparison of the wall clock is part of it: the system clock may step
/// while the run prepares its disk, and the runtime stamps its record with
/// whatever the clock says then, so a record that is the boot's must never be
/// refused for an earlier time.
public struct BootRecordBinding: Equatable, Sendable {
    private struct Leftover: Equatable, Sendable {
        var started: Date?
        var restarts: Int?
        var running: Bool
    }

    /// This process: the record's `pid`. A record of an earlier launch is of
    /// another process; one whose process id came round again is the leftover.
    public var processID: Int
    /// How many times the runtime restarted the guest in place in this run
    /// (`GuestRestartEvent.began`'s count), which is the `restarts` its record
    /// says of the boot that follows. A restart makes it one more at once; the
    /// record of the boot before says the number before, or has ended, until
    /// the runtime begins the next.
    public var restarts: Int
    private var leftover: Leftover?
    private var handoverUnproven = false

    /// `recordAtStart` is the record the file holds as the run begins (nil
    /// where there is none).
    public init(processID: Int, restarts: Int = 0, recordAtStart: SessionRecord? = nil) {
        self.processID = processID
        self.restarts = restarts
        if let record = recordAtStart, record.processID == processID {
            leftover = Leftover(started: record.started, restarts: record.restarts, running: record.running)
        }
    }

    /// Whether `record` is the record of the boot under way. A record
    /// that does not say its restart count (a guest whose console reports no
    /// boot) is not: nothing then binds it to this boot.
    private func accepts(_ record: SessionRecord) -> Bool {
        guard record.running == (record.end == "running"), record.processID == processID,
            record.restarts == restarts, record.started?.timeIntervalSince1970.isFinite == true,
            record.running || record.ended?.timeIntervalSince1970.isFinite == true
        else { return false }
        guard let old = leftover, old.started == record.started, old.restarts == record.restarts
        else { return true }
        // A prior ended record cannot become running again. Two ended records
        // can share the same start second, so prefer the scanner in that case.
        return record.running && !old.running
    }

    public func current(_ result: SessionRecord.ReadResult) -> SessionRecord.ReadResult {
        if handoverUnproven { return .unknown }
        if case let .present(record) = result, !accepts(record) { return .missing }
        return result
    }

    /// A rename separates the files. The runtime fences the old state writer
    /// before redirecting its descriptor to the new file.
    public mutating func retired(_ outcome: RunRecord.Retirement) {
        switch outcome {
        case .moved: leftover = nil
        case .nothing: break
        case .stays, .emptied, .unknown: handoverUnproven = true
        }
    }

    public func read(at url: URL) -> SessionRecord.ReadResult {
        guard !handoverUnproven else { return .unknown }
        return current(SessionRecord.readResult(at: url))
    }
}

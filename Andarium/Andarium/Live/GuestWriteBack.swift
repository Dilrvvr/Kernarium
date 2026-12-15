// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import GuestHostCore

/// Where one run's write-back work stands. A run has one sync outstanding at
/// most: a sync that is stuck (a host flush that does not return) is not
/// joined by a second, so repeated time-outs cannot pile up workers. The work
/// is the run's own, too: a request made under an earlier run's mark, or one
/// that has not started when the run ends, is dropped instead of reaching the
/// guest that boots next. The application hands one gate to every action of a
/// run (`LiveRuntime`).
nonisolated final class GuestWriteBackGate: @unchecked Sendable {
    /// What the gate said to a request.
    enum Admission: Equatable, Sendable {
        /// The request may run; `generation` names the run's state it was
        /// admitted in.
        case admitted(generation: Int)
        /// A sync of this run is still outstanding.
        case outstanding
        /// The request belongs to a run that is over.
        case stale
    }

    private let lock = NSLock()
    private var run: GuestRunMark?
    private var generation = 0
    private var busy = false

    init() {}

    /// A run begins (a start, a restart of the guest): its mark is the one a
    /// request must carry from now on, and the work of an earlier run no
    /// longer counts.
    func begin(run mark: GuestRunMark) {
        lock.withLock {
            run = mark
            generation += 1
            busy = false
        }
    }

    /// Takes the run's one place for a sync. A request that names no run
    /// (`mark` nil) is the run's own, and the first mark a gate hears is
    /// taken for the run it has not been told of yet.
    func admit(run mark: GuestRunMark?) -> Admission {
        lock.withLock {
            if let mark {
                if let run, run != mark { return .stale }
                if run == nil { run = mark }
            }
            guard !busy else { return .outstanding }
            busy = true
            return .admitted(generation: generation)
        }
    }

    /// Whether the run the request was admitted in is still the run.
    func isCurrent(generation admitted: Int) -> Bool {
        lock.withLock { generation == admitted }
    }

    /// The admitted sync is over, however it ended. A sync of an earlier run
    /// leaves the place of the run that followed it alone.
    func finish(generation admitted: Int) {
        lock.withLock {
            if generation == admitted { busy = false }
        }
    }
}

/// Asks the guest to write its storage back after the host has put something
/// there that the person expects to find again: an installed app, an imported
/// file. Android streams an APK into the page cache without forcing it to the
/// disk, and the page cache is memory of this process, so an app that iOS ends
/// without warning soon after the "installed" answer would lose the app. The
/// request is the runtime's sync (`GuestSettle.sync()`): the guest's reply,
/// which is bounded, and then a flush of the host's files, which is not.
///
/// So the action does not wait on the sync itself. It runs on a worker, and
/// the action waits for it at most `bound`, in all, for the reply and the flush
/// together; a sync that is confirmed in time (the usual few tens of
/// milliseconds) ends the wait at once. A request that is refused, unconfirmed
/// or late is logged and goes no further: the install or the copy it follows
/// has succeeded, and the guest writes its pages back by itself within the
/// seconds the kernel arguments allow (`guest_writeback.hpp`). A request is
/// made on the thread of the operation, after the guest's own answer, outside
/// any retry and with the operation's watchdog disarmed.
nonisolated struct GuestWriteBack: Sendable {
    /// How long an action waits for the guest's answer and the host's flush.
    /// The runtime bounds the answer at three and a half seconds; the rest is
    /// the flush.
    static let defaultBound = Duration.seconds(5)

    /// What a request came to, for a test.
    enum Outcome: Equatable, Sendable {
        /// The sync returned within the bound, with this report.
        case finished(GuestSettle)
        /// The sync was still running when the bound passed. Its worker keeps
        /// the run's place until it returns.
        case timedOut
        /// An earlier sync of the run was still outstanding: none was started.
        case alreadyRunning
        /// The request belongs to a run that is over: none was started.
        case staleRun
    }

    /// The runtime's sync; a test names a recording one.
    var settle: @Sendable () -> GuestSettle = { GuestSettle.sync() }
    /// Where the outcome is logged, with the application's prefix.
    var log: @Sendable (String) -> Void = { print("Andarium: " + $0) }
    /// The run's write-back work, shared by every action of the run.
    var gate = GuestWriteBackGate()
    /// The run the action belongs to (`GuestRunMark`); nil for none.
    var run: GuestRunMark?
    /// The most an action waits for the sync.
    var bound = GuestWriteBack.defaultBound

    /// Requests the sync and logs what it reported, `reason` naming the action.
    /// It does not throw and returns within `bound` whatever the sync does:
    /// its outcome never changes the action's.
    @discardableResult
    func request(reason: String) -> Outcome {
        let generation: Int
        switch gate.admit(run: run) {
        case .stale:
            log("guest write-back on \(reason) dropped: its run is over")
            return .staleRun
        case .outstanding:
            log("guest write-back on \(reason) not started: the run's earlier sync is still running")
            return .alreadyRunning
        case let .admitted(admitted):
            generation = admitted
        }
        let finished = DispatchSemaphore(value: 0)
        let report = Report()
        let gate = gate
        let settle = settle
        let log = log
        DispatchQueue.global(qos: .userInitiated).async {
            defer { finished.signal() }
            guard gate.isCurrent(generation: generation) else {
                gate.finish(generation: generation)
                log("guest write-back on \(reason) dropped: its run ended before it began")
                return
            }
            let result = settle()
            gate.finish(generation: generation)
            // Logged before the action is let go, so the log reads in the
            // order the work happened; a late one is logged all the same.
            log(result.logLine(reason: reason))
            report.set(result)
        }
        let parts = bound.components
        let seconds = Double(parts.seconds) + Double(parts.attoseconds) / 1e18
        guard finished.wait(timeout: .now() + seconds) == .success else {
            log("guest write-back on \(reason) still running after \(String(format: "%.1f", seconds)) s: not waited for")
            return .timedOut
        }
        return report.value.map(Outcome.finished) ?? .staleRun
    }

    /// Requests the sync on a worker and returns at once, for an action that
    /// has a limit of its own and has already succeeded (the boot's Magisk app,
    /// which `RootAppStep` bounds as a whole): the wait that `request` makes
    /// would be counted against that limit, and an install the package manager
    /// answered would be reported as a failure. The request is the run's own
    /// all the same, and the run's one place for a sync still holds.
    func requestWithoutWaiting(reason: String) {
        let request = self
        DispatchQueue.global(qos: .utility).async { request.request(reason: reason) }
    }

    /// What the worker hands the action that waits for it.
    private nonisolated final class Report: @unchecked Sendable {
        private let lock = NSLock()
        private var result: GuestSettle?

        var value: GuestSettle? { lock.withLock { result } }

        func set(_ settled: GuestSettle) {
            lock.withLock { result = settled }
        }
    }
}

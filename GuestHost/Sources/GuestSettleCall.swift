// SPDX-License-Identifier: GPL-2.0-or-later

import Dispatch
import GuestHostCore

/// The runtime's calls that write the guest's storage back, with what each
/// reports about the guest (`kernarium_runtime_settle`). A call that does not
/// fill the report leaves it "not reported", which no application calls
/// settled. They run on the callers' queues, never on the main actor.
nonisolated extension GuestSettle {
    static func sync() -> GuestSettle {
        report { kernarium_runtime_loader_sync($0) }
    }

    static func quiesce() -> GuestSettle {
        report { kernarium_runtime_loader_quiesce($0) }
    }

    /// Like `quiesce()`, with the guest's RAM kept in the process.
    static func quiesceResident() -> GuestSettle {
        report { kernarium_runtime_loader_quiesce_resident($0) }
    }

    /// Settles the host's GPU and video work for the process the system is about
    /// to end (`kernarium_runtime_settle_for_termination_function`), after the
    /// guest was quiesced. The wait is no longer than `longestHostSettle` and
    /// ends with `deadline`, the time the termination edge holds the main thread
    /// for, at most 100 ms short of it. Returns the runtime's answer.
    @discardableResult
    static func settleHostForTermination(until deadline: DispatchTime?, now: DispatchTime = .now()) -> Int32 {
        kernarium_runtime_loader_settle_for_termination(
            Int32(hostSettleBound(until: deadline, now: now)))
    }

    /// How long a host settle waits: `longestHostSettle`, or what is left of the
    /// edge's wait when that is less, and never under 100 ms (the shortest the
    /// runtime accepts).
    static func hostSettleBound(until deadline: DispatchTime?, now: DispatchTime = .now()) -> Int {
        guard let deadline else { return longestHostSettle }
        let left = Int(
            clamping: (Int64(deadline.uptimeNanoseconds) - Int64(now.uptimeNanoseconds)) / 1_000_000)
        return min(longestHostSettle, max(100, left))
    }

    /// The longest a host settle for the termination waits, in milliseconds.
    static let longestHostSettle = 1500

    private static func report(
        _ call: (UnsafeMutablePointer<kernarium_runtime_settle>) -> Int32
    ) -> GuestSettle {
        var report = kernarium_runtime_settle(
            struct_size: UInt32(MemoryLayout<kernarium_runtime_settle>.size),
            reserved: 0,
            guest_storage: UInt32(KERNARIUM_RUNTIME_GUEST_STORAGE_NOT_REPORTED),
            guest_suspension: UInt32(KERNARIUM_RUNTIME_GUEST_SUSPENSION_NOT_ASKED)
        )
        let unflushed = call(&report)
        return GuestSettle(
            unflushed: unflushed,
            rawStorage: report.guest_storage,
            rawSuspension: report.guest_suspension
        )
    }
}

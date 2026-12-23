// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// What Home says at the next launch of a session that ended without Android saying so: a kernel that was
/// refused or returned (C20, C21), a restart loop the guard stopped (C27), the host's own fault or exit
/// (C24) and an uncaught exception (C25). The records are written as the runtime writes them; the rows pin
/// the notice each leaves today.
@Suite(.serialized)
@MainActor
struct NextLaunchNoticeTests {
    private let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    private func model() -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host,
            system: SystemInfo(
                version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        model.driver = StubDriver(plan: .normal)
        return model
    }

    private func diagnostics() throws -> URL {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-notice-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        return directory
    }

    /// A record as the runtime writes it: the memory slot, padded to 256 bytes, then the state.
    private func record(_ state: String) -> String {
        var slot = "uml-session 9\nmemory at 1\n"
        slot += String(repeating: " ", count: 255 - slot.utf8.count) + "\n"
        return slot + state
    }

    /// The notice the next launch shows for a record that ended as `end` (with `status` and `message`).
    private func notice(
        end: String, status: Int, message: String? = nil, state: String = "ended"
    ) throws -> SessionEndNotice? {
        let directory = try diagnostics()
        defer { try? FileManager.default.removeItem(at: directory) }
        var body = "state \(state)\nend \(end)\nstatus \(status)\npid 7\nstarted 1794114290\nended 1794114295\n"
        if let message { body += "message \(message)\n" }
        try record(body).write(
            to: directory.appendingPathComponent(BugReportAttachments.sessionRecord), atomically: true, encoding: .utf8)
        let launched = model()
        launched.adoptDiagnostics(in: directory, containers: [], endedOutOfForeground: false)
        if case let .sessionEnded(notice)? = launched.notice { return notice }
        return nil
    }

    private static let stoppedNotice = SessionEndNotice(
        title: "Android stopped", text: "Android stopped unexpectedly.")
    private static let crashedNotice = SessionEndNotice(
        title: "Andarium crashed", text: "Andarium stopped on an error of its own while Android was running.",
        textAskingForFeedback:
            "Andarium stopped on an error of its own while Android was running. Sending feedback helps fix it.")

    /// A kernel the loader refused (C20, with its own reason in the record) and one that returned with a
    /// status (C21) end as `failed`: the card is the generic one, whatever the status and reason.
    @Test func aKernelThatFailedLeavesTheGenericCardWhateverItsStatusAndReason() throws {
        #expect(try notice(end: "failed", status: 126, message: "UML ELF: cannot open the kernel") == Self.stoppedNotice)
        #expect(try notice(end: "failed", status: 7) == Self.stoppedNotice)
        #expect(try notice(end: "failed", status: 0) == Self.stoppedNotice)
    }

    /// A restart loop the guard stopped (C27) ends its record as `restart-loop`: a bad end, with the generic
    /// card, and no longer an orderly "restarted".
    @Test func aRestartLoopTheGuardStoppedLeavesTheGenericCardAndAnOrderlyRestartNone() throws {
        #expect(try notice(end: "restart-loop", status: -100, message: "restarted too early") == Self.stoppedNotice)
        #expect(try notice(end: "restarted", status: 0) == nil)
    }

    /// The host's own fault (C24) and its exit while the guest ran say Andarium crashed.
    @Test func theHostsOwnFaultOrExitSaysAndariumCrashed() throws {
        #expect(
            try notice(
                end: "host-fault", status: 11,
                message: "signal=11 pc=0x0000000102030405 address=0x0000000000000008") == Self.crashedNotice)
        #expect(try notice(end: "process-exit", status: 1) == Self.crashedNotice)
    }

    /// An uncaught exception (C25) leaves a record still running and the start record's note of it: the
    /// card says Andarium crashed, not that iOS ended it.
    @Test func anUncaughtExceptionSaysAndariumCrashed() throws {
        let directory = try diagnostics()
        defer { try? FileManager.default.removeItem(at: directory) }
        try record("state running\nend running\nstatus 0\npid 7\nstarted 1794114339\n").write(
            to: directory.appendingPathComponent(BugReportAttachments.sessionRecord), atomically: true, encoding: .utf8)
        let startFile = directory.appendingPathComponent(BugReportAttachments.startRecord)
        var start = StartRecord(
            translatedLibraries: .on, engine: .jit, processID: 7, at: Date(timeIntervalSince1970: 1_794_114_339))
        #expect(start.write(to: startFile))
        #expect(UncaughtExceptionNote.note(name: "NSGenericException", reason: "bad constraint", in: startFile))
        let launched = model()
        launched.adoptDiagnostics(in: directory, containers: [], endedOutOfForeground: false)
        #expect(launched.notice == .sessionEnded(Self.crashedNotice))
    }
}

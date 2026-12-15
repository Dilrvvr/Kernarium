// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the ADB exchange observed for a Recovery reboot or power-off request.
public enum RecoveryControlOutcome: Equatable, Sendable {
    /// Recovery acknowledged the command and closed the stream cleanly.
    case acknowledged
    /// The connection dropped after the command was sent, before a clean reply.
    case connectionDropped
}

/// Where Recovery is asked to reboot.
public enum RecoveryRebootTarget: String, Equatable, Sendable {
    /// Normal Android (`"reboot:"`).
    case system = "reboot:"
    /// Back into Recovery (`"reboot:recovery"`).
    case recovery = "reboot:recovery"

    /// Opens the ADB reboot service; works in both Recovery's `adbd` and
    /// `minadbd` (sideload mode). Reports whether the daemon answered cleanly or
    /// dropped the connection after the request was written.
    @discardableResult
    public static func reboot(_ target: RecoveryRebootTarget, on connection: AdbConnection) throws -> RecoveryControlOutcome {
        var requestSent = false
        do {
            let stream = try connection.open(target.rawValue, outputLimit: 4096) {
                requestSent = true
            }
            _ = try stream.readToEnd(limit: 4096)
            stream.close()
            return .acknowledged
        } catch let error as AdbError {
            if requestSent, isDisconnect(error) {
                return .connectionDropped
            }
            throw error
        }
    }
}

private func isDisconnect(_ error: AdbError) -> Bool {
    switch error {
    case .guestGone, .streamClosed, .io(ECONNRESET), .io(EPIPE): true
    default: false
    }
}

/// Errors specific to Recovery host controls.
public enum RecoveryOperationError: Error, Equatable, Sendable {
    /// Recovery is in `Apply from ADB` (`minadbd`) mode, which has no shell
    /// service for `reboot -p`.
    case sideloadActive
}

/// Powers off the Recovery guest via `reboot -p` in Recovery's `adbd` shell.
public enum RecoveryPowerOff {
    public static let command = "reboot -p"

    @discardableResult
    public static func powerOff(on connection: AdbConnection) throws -> RecoveryControlOutcome {
        if connection.banner.text.hasPrefix("sideload") {
            throw RecoveryOperationError.sideloadActive
        }
        var requestSent = false
        do {
            let result = try connection.runShell(command, limit: 16_384, sent: { requestSent = true })
            if let code = result.exitCode, code != 0 {
                throw AdbError.remote(result.text)
            }
            return .acknowledged
        } catch let error as AdbError {
            switch error {
            case .serviceRefused where connection.banner.text.hasPrefix("sideload"):
                throw RecoveryOperationError.sideloadActive
            default:
                if requestSent, isDisconnect(error) {
                    return .connectionDropped
                }
                throw error
            }
        }
    }
}

/// Diagnostic texts read from Recovery's ramdisk over ADB shell when available.
public struct RecoveryGuestLogs: Equatable, Sendable {
    public static let shellCommand =
        "printf '=== CMDLINE ===\\n'; cat /proc/cmdline 2>/dev/null || true; "
        + "printf '\\n=== LAST_INSTALL ===\\n'; cat /tmp/last_install 2>/dev/null || true; "
        + "printf '\\n=== RECOVERY_LOG ===\\n'; tail -c 262144 /tmp/recovery.log 2>/dev/null || true"
    public static let maxOutputBytes = 300_000

    /// Why none of the logs could be read, when none was.
    public enum Unavailable: Equatable, Sendable {
        /// Recovery is in `Apply from ADB` mode, whose adbd has no shell.
        case sideload
        /// Recovery did not answer, or the command failed.
        case noAnswer
    }

    public var commandLine: String?
    public var lastInstall: String?
    public var recoveryLog: String?
    public var unavailable: Unavailable?

    public init(
        commandLine: String? = nil, lastInstall: String? = nil, recoveryLog: String? = nil,
        unavailable: Unavailable? = nil
    ) {
        self.commandLine = commandLine
        self.lastInstall = lastInstall
        self.recoveryLog = recoveryLog
        self.unavailable = unavailable
    }

    public static func parse(_ output: String) -> RecoveryGuestLogs {
        func extract(between start: String, and end: String?) -> String? {
            guard let startRange = output.range(of: start) else { return nil }
            let afterStart = startRange.upperBound
            let endBound = end.flatMap { output.range(of: $0, range: afterStart..<output.endIndex)?.lowerBound }
                ?? output.endIndex
            let trimmed = output[afterStart..<endBound].trimmingCharacters(in: .whitespacesAndNewlines)
            return trimmed.isEmpty ? nil : trimmed
        }
        return RecoveryGuestLogs(
            commandLine: extract(between: "=== CMDLINE ===", and: "=== LAST_INSTALL ==="),
            lastInstall: extract(between: "=== LAST_INSTALL ===", and: "=== RECOVERY_LOG ==="),
            recoveryLog: extract(between: "=== RECOVERY_LOG ===", and: nil)
        )
    }

    public static func collect(on connection: AdbConnection) -> RecoveryGuestLogs {
        guard !connection.banner.text.hasPrefix("sideload") else { return RecoveryGuestLogs(unavailable: .sideload) }
        guard let result = try? connection.runShell(shellCommand, limit: maxOutputBytes) else {
            return RecoveryGuestLogs(unavailable: .noAnswer)
        }
        return parse(result.text)
    }
}

/// Builds a masked plain-text diagnostic report for Recovery sessions.
public enum RecoveryLogReport {
    public static func text(
        appVersion: String, system: SystemInfo, sessionRecord: String?, guestLogs: RecoveryGuestLogs,
        containers: [String] = [], identifiers: GuestIdentifiers = .none, now: Date = Date()
    ) -> String {
        let formatter = ISO8601DateFormatter()
        formatter.formatOptions = [.withInternetDateTime]
        formatter.timeZone = TimeZone(secondsFromGMT: 0)

        var sections: [String] = [
            """
            Andarium Recovery Log
            Captured: \(formatter.string(from: now))
            App: \(appVersion)
            System: Android \(system.version) (\(system.release))
            Kernel: \(system.kernel)
            """
        ]

        let commandLine = guestLogs.commandLine.map {
            GuestLogMasking.masked($0, containers: containers, identifiers: identifiers)
        }
        let lastInstall = guestLogs.lastInstall.map {
            GuestLogMasking.masked($0, containers: containers, identifiers: identifiers)
        }
        let recoveryLog = guestLogs.recoveryLog.map {
            GuestLogMasking.masked($0, containers: containers, identifiers: identifiers)
        }
        let maskedRecord = sessionRecord.map {
            GuestLogMasking.masked(
                $0.trimmingCharacters(in: .newlines), containers: containers, identifiers: identifiers)
        }

        // What a missing part says: the cause known, or that Recovery had nothing there.
        let missing =
            switch guestLogs.unavailable {
            case .sideload: "(unavailable: Recovery is in Apply from ADB mode)"
            case .noAnswer: "(unavailable: Recovery's logs could not be read over adb)"
            case nil: "(empty or missing in Recovery)"
            }

        sections.append("""
            == Kernel Command Line ==
            \(commandLine ?? missing)
            """)

        if let lastInstall {
            sections.append("""
                == /tmp/last_install ==
                \(lastInstall)
                """)
        }

        sections.append("""
            == /tmp/recovery.log ==
            \(recoveryLog ?? missing)
            """)

        if let maskedRecord, !maskedRecord.isEmpty {
            sections.append("""
                == Host Session Record ==
                \(maskedRecord)
                """)
        }

        return sections.joined(separator: "\n\n") + "\n"
    }

    /// The fields of the record of the boot under way, from one reading of it, with its kernel
    /// output masked on its own: the record keeps the last bytes of that output, so its first line
    /// may begin in the middle of an argument. The record's `summary` is not used, which says how an
    /// earlier process ended.
    public static func sessionSection(
        _ record: SessionRecord, containers: [String] = [], identifiers: GuestIdentifiers = .none
    ) -> String {
        let formatter = ISO8601DateFormatter()
        formatter.formatOptions = [.withInternetDateTime]
        formatter.timeZone = TimeZone(secondsFromGMT: 0)

        var lines = [
            "state: \(record.running ? "running" : "ended")",
            "end: \(record.end)",
            "process: \(record.processID)",
        ]
        if let started = record.started { lines.append("started: \(formatter.string(from: started))") }
        if let progress = record.bootProgress { lines.append("boot: \(progress.rawValue)") }
        if let ramdisk = record.ramdisk { lines.append("ramdisk: \(ramdisk.rawValue)") }
        if let restarts = record.restarts { lines.append("restarts: \(restarts)") }
        if let memory = record.memory {
            var line = "memory: \(memory.footprintBytes >> 20) MiB, peak \(memory.peakBytes >> 20) MiB"
            if let available = memory.availableBytes { line += ", \(available >> 20) MiB available" }
            lines.append(line)
        }
        if let terms = record.terms { lines.append("terms: \(terms)") }
        if let peak = record.peakTerms { lines.append("peak terms: \(peak)") }
        if let message = record.message { lines.append("message: \(message)") }
        if let output = record.kernelOutput, !output.isEmpty {
            lines.append("")
            lines.append(
                GuestLogMasking.masked(output, containers: containers, identifiers: identifiers)
                    .trimmingCharacters(in: .newlines))
        }
        return lines.joined(separator: "\n")
    }

    public static func masked(
        _ text: String, containers: [String] = [], identifiers: GuestIdentifiers = .none
    ) -> String {
        GuestLogMasking.masked(text, containers: containers, identifiers: identifiers)
    }
}

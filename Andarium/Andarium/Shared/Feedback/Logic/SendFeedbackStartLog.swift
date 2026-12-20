// SPDX-License-Identifier: GPL-2.0-or-later

#if FEEDBACK_MAIL

import AndariumCore
import Foundation

/// The log a sheet opened during a start attaches by itself: a small text file
/// with the step the start has reached, the time on the notice's clock, the
/// kind of start and what the virtual machine printed while starting, for this
/// boot only. It is in English, for whoever reads the mail, as the information
/// block is, and the person sees it as a row they can remove.
nonisolated enum SendFeedbackStartLog {
    /// The most of the printed output the file holds. The runtime's session
    /// record keeps 4 KiB of a boot's output (`session_kernel_output_bytes`); a
    /// longer text is cut from its start, to the last whole line.
    static let outputLimit = 4096

    static func kindName(_ kind: BootKind) -> String {
        switch kind {
        case .normal: "ordinary start"
        case .firstStart: "first start"
        case .upgrade: "first start after an update"
        case .recovery: "Recovery start"
        case .restart: "restart"
        }
    }

    /// The record and console tail have already been bound to this boot.
    static func text(
        step: String, seconds: Int, kind: BootKind, restarts: Int,
        stages: [StartTimeline.Stage: Int] = [:], record: SessionRecord.ReadResult = .missing,
        now: Date = .now, console: @autoclosure () -> String? = nil, containers: [String] = [],
        identifiers: GuestIdentifiers = .none
    ) -> String {
        var lines = [
            "Start log",
            "Step: \(step)",
            "Time: \(Formats.elapsed(seconds))",
            "Start: \(kindName(kind))",
        ]
        if restarts > 0 { lines.append("Restarts in this start: \(restarts)") }
        let times = StartTimeline.Stage.allCases.map { stage in
            "\(stage.rawValue)=\(stages[stage].map(String.init) ?? "-")"
        }
        lines.append("Stages (s): " + times.joined(separator: " "))
        lines.append(recordLine(record, now: now))
        lines.append("")
        func quote(_ output: String?) -> String {
            guard let output else { return "" }
            let text = masked(limited(output), containers: containers, identifiers: identifiers)
                .trimmingCharacters(in: .newlines)
            return limited(text + "\n").trimmingCharacters(in: .newlines)
        }
        let recordOutput = quote(record.record?.kernelOutput)
        let printed = recordOutput.isEmpty ? quote(console()) : recordOutput
        let source: String
        if printed.isEmpty {
            source = ""
        } else if recordOutput.isEmpty {
            source = " — app console"
        } else {
            source = record.record?.running == true ? " — session record" : " — ended session record"
        }
        lines.append("Printed while starting, this boot only (the last \(outputLimit) bytes at most)\(source):")
        lines.append(printed.isEmpty ? "(nothing yet)" : printed)
        return lines.joined(separator: "\n") + "\n"
    }

    private static func recordLine(_ result: SessionRecord.ReadResult, now: Date) -> String {
        switch result {
        case .missing: return "Record: missing"
        case .unknown: return "Record: unknown"
        case .unparseable: return "Record: unparseable"
        case let .present(record):
            let ends = [
                "running", "powered-off", "restarted", "stopped", "failed", "guest-panic", "kernel-abort",
                "kernel-exit", "hibernation-restore-failed", "process-exit", "host-fault",
            ]
            let end = ends.contains(record.end) ? record.end : "unknown"
            let state = record.running ? "running" : "ended"
            let boot = record.bootProgress?.rawValue ?? "-"
            let restarts = record.restarts.map(String.init) ?? "-"
            let age = record.memory.flatMap { memory -> Int? in
                let seconds = now.timeIntervalSince(memory.at)
                return seconds >= 0 ? Int(exactly: seconds.rounded(.down)) : nil
            }
            let bytes = record.kernelOutput?.utf8.count ?? 0
            return "Record: present state=\(state) end=\(end) boot=\(boot) restarts=\(restarts)"
                + " memory_age_s=\(age.map(String.init) ?? "-") output_bytes=\(bytes)"
        }
    }

    /// Up to `outputLimit` bytes, without a partial line at the cut.
    static func limited(_ output: String) -> String {
        guard output.utf8.count > outputLimit else { return output }
        // Include the preceding byte so that a line already aligned with
        // the limit can be kept in full.
        let bytes = output.utf8.suffix(outputLimit + 1)
        return String(decoding: bytes.drop(while: { $0 != 0x0a }).dropFirst(), as: UTF8.self)
    }

    static func masked(_ text: String, containers: [String] = [], identifiers: GuestIdentifiers = .none) -> String {
        GuestLogMasking.masked(text, containers: containers, identifiers: identifiers)
    }
}

#endif

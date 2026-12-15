// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// What one Recovery log is made of. All of it is read on the main actor at
/// the moment the person asks, and `RecoveryLogStaging` turns it into a file
/// away from that actor.
nonisolated struct RecoveryLogInputs: Sendable {
    var appVersion: String
    var system: SystemInfo
    /// The record of the boot under way, bound to this boot; nil when it has none to give.
    var hostRecord: SessionRecord?
    var guestLogs: RecoveryGuestLogs
    var containers: [String]
    var identifiers: GuestIdentifiers
    /// The folder the file goes into (`BugReportStaging.directory`).
    var folder: URL
}

nonisolated enum RecoveryLogStaging {
    /// Masks everything the log holds and writes it into `inputs.folder` as one
    /// file. A full-size Recovery log is a few hundred thousand bytes to mask,
    /// so this runs on a worker, never on the main actor.
    static func stage(_ inputs: RecoveryLogInputs) throws -> URL {
        let hostRecordText = inputs.hostRecord.map {
            RecoveryLogReport.sessionSection($0, containers: inputs.containers, identifiers: inputs.identifiers)
        }
        let report = RecoveryLogReport.text(
            appVersion: inputs.appVersion, system: inputs.system, sessionRecord: hostRecordText,
            guestLogs: inputs.guestLogs, containers: inputs.containers, identifiers: inputs.identifiers)
        try FileManager.default.createDirectory(at: inputs.folder, withIntermediateDirectories: true)
        let formatter = DateFormatter()
        formatter.locale = Locale(identifier: "en_US_POSIX")
        formatter.dateFormat = "yyyyMMdd-HHmmss"
        let file = inputs.folder.appendingPathComponent("recovery-log-\(formatter.string(from: Date())).txt")
        try Data(report.utf8).write(to: file, options: .atomic)
        return file
    }
}

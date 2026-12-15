// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// What the guest's operations are for, which the words of a failure follow.
nonisolated enum AdbActivity {
    case installApp
    case bugReport
    /// Browsing the guest's files, importing and exporting.
    case files
    /// Turning Android’s screen reader on or off.
    case screenReader
    /// Rebooting or powering off Recovery.
    case recoveryControl

    /// Each sentence is whole for each activity, so a language is free to
    /// order the words of the activity as it needs.
    fileprivate var notReady: String {
        switch self {
        case .installApp: String(localized: "The virtual machine isn\u{2019}t ready to install apps. Try again in a moment.")
        case .bugReport: String(localized: "The virtual machine isn\u{2019}t ready to make a bug report. Try again in a moment.")
        case .files: String(localized: "The virtual machine isn\u{2019}t ready to open its files. Try again in a moment.")
        case .screenReader: String(localized: "The virtual machine isn\u{2019}t ready yet. Try again in a moment.")
        case .recoveryControl: String(localized: "Recovery isn\u{2019}t answering yet. Try again in a moment.")
        }
    }

    fileprivate var stoppedResponding: String {
        switch self {
        case .installApp: String(localized: "The virtual machine stopped responding while installing the app.")
        case .bugReport: String(localized: "The virtual machine stopped responding while making the bug report.")
        case .files: String(localized: "The virtual machine stopped responding while copying the files.")
        case .screenReader: String(localized: "The virtual machine stopped responding while changing Android\u{2019}s screen reader.")
        case .recoveryControl: String(localized: "Recovery stopped responding while carrying out the command.")
        }
    }

    fileprivate var couldNot: String {
        switch self {
        case .installApp: String(localized: "The virtual machine couldn\u{2019}t install the app.")
        case .bugReport: String(localized: "The virtual machine couldn\u{2019}t make the bug report.")
        case .files: String(localized: "The virtual machine couldn\u{2019}t copy the file.")
        case .screenReader: String(localized: "The virtual machine couldn\u{2019}t change Android\u{2019}s screen reader.")
        case .recoveryControl: String(localized: "Recovery couldn\u{2019}t carry out the command.")
        }
    }
}

/// An adb failure in the words an alert shows.
nonisolated struct AdbFailure: LocalizedError, Equatable {
    var message: String

    var errorDescription: String? { message }

    init(message: String) {
        self.message = message
    }

    init(_ error: AdbError, activity: AdbActivity) {
        switch error {
        case .refused:
            message = activity.notReady
        case .notAnswering:
            // Recovery is on screen and Android is not running: its own words, below, name Recovery.
            message =
                activity == .recoveryControl
                ? activity.notReady
                : String(localized: "The virtual machine isn\u{2019}t answering yet. Try again once it has started.")
        case .keyRejected:
            message =
                activity == .recoveryControl
                ? activity.couldNot
                : String(
                    localized: "Android didn\u{2019}t accept Andarium\u{2019}s key. Restart Android and try again.")
        case .guestGone, .streamClosed:
            // adbd restarts when the guest's USB debugging turns off, which
            // ends a connection in use; the next try reaches the new one.
            message =
                activity == .recoveryControl
                ? activity.couldNot
                : String(localized: "The connection to Android was reset. Try again.")
        case .timedOut:
            message = activity.stoppedResponding
        case let .remote(text):
            message = Self.remote(text, activity: activity)
        case .serviceRefused, .protocolViolation, .io, .cancelled:
            message = activity.couldNot
        }
    }

    /// The text of a `FAIL` from the guest, with the one it sends for a
    /// report under way in plain words.
    private static func remote(_ text: String, activity: AdbActivity) -> String {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        let lower = trimmed.lowercased()
        if activity == .bugReport, lower.contains("in progress") {
            return String(localized: "The virtual machine is already making a bug report.")
        }
        if activity == .files {
            if lower.contains("no space left") { return String(localized: "Not enough space in the virtual machine.") }
            if lower.contains("permission denied") || lower.contains("read-only") {
                return String(localized: "Android doesn\u{2019}t allow changes to this folder.")
            }
        }
        return trimmed.isEmpty ? activity.couldNot : trimmed
    }
}

/// Why ADB over network did not start.
nonisolated enum AdbNetworkMessages {
    static func cannotStart(_ error: Error) -> String {
        if let adb = error as? AdbError, adb == .io(EADDRINUSE) {
            return String(
                localized: "Port \(String(AdbNetworkBridge.defaultPort)) is already in use on this device.",
                comment: "The ADB over network port, written as plain digits (5555), never grouped.")
        }
        return String(localized: "ADB over network could not start.")
    }
}

/// Recovery-specific failure wording.
nonisolated enum RecoveryMessages {
    static func presented(_ error: Error, activity: AdbActivity) -> Error {
        if error is CancellationError { return error }
        if let cocoa = error as? CocoaError, cocoa.code == .userCancelled { return CancellationError() }
        if let recovery = error as? RecoveryOperationError {
            return AdbFailure(message: message(for: recovery))
        }
        guard let adb = error as? AdbError else { return error }
        return adb == .cancelled ? CancellationError() : AdbFailure(adb, activity: activity)
    }

    static func message(for error: RecoveryOperationError) -> String {
        switch error {
        case .sideloadActive:
            String(localized: "Leave Apply from ADB on the Recovery screen first, or use Force stop.")
        }
    }
}

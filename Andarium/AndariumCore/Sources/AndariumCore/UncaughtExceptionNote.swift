// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Synchronization

/// Puts an uncaught exception's name and reason into the start record
/// (`StartRecord`), the application's own record of the session that is under
/// way, before the process ends. The system's crash report of such an end says
/// only "abort() called", and the exception that UIKit raised for a constraint
/// between two view trees, say, is on the device's console alone.
///
/// The handler runs on the thread that raised, before the runtime ends the
/// process, so it does what a record needs and no more: it reads the start
/// record, adds the two lines and writes it again in one atomic replacement,
/// which leaves the record as it was when it fails. Then the handler that was
/// installed before it runs, whatever it is. A start whose record the
/// application has not written yet has nothing to add to, and an exception
/// that arrives then (the Home screen's, say) leaves no word of its own.
public enum UncaughtExceptionNote {
    private struct State {
        /// Where the start record of the session under way is.
        var record: URL?
        var installed = false
        var previous: NSUncaughtExceptionHandler?
    }

    private static let state = Mutex(State())

    /// Names the session's start record, which `StartRecord.write` has just
    /// written, and puts the handler in front of the one that is installed,
    /// once for the process.
    public static func install(startRecord url: URL) {
        let first = state.withLock { state -> Bool in
            state.record = url
            guard !state.installed else { return false }
            state.installed = true
            state.previous = NSGetUncaughtExceptionHandler()
            return true
        }
        guard first else { return }
        NSSetUncaughtExceptionHandler { exception in
            UncaughtExceptionNote.handle(exception)
        }
    }

    private static func handle(_ exception: NSException) {
        let (url, previous) = state.withLock { ($0.record, $0.previous) }
        if let url { note(name: exception.name.rawValue, reason: exception.reason, in: url) }
        previous?(exception)
    }

    /// Adds the exception to the start record at `url`: its name, and its
    /// reason when it has one. False when there is no record to add to (it is
    /// not there, or it is not a start record) or the replacement could not be
    /// written; the record is then as it was.
    @discardableResult
    public static func note(name: String, reason: String?, in url: URL) -> Bool {
        guard var record = StartRecord.read(at: url) else { return false }
        record.exception = StartRecord.UncaughtException(name: name, reason: reason)
        return record.write(to: url, removingFirst: false)
    }
}

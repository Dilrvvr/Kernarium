// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Where the files of an email feedback draft are staged (its screenshots,
/// start logs and attachments): `SendFeedbackStaging`'s root, which a build
/// made with a receiver uses. A process that ended with a draft open leaves
/// the folder behind, and a build without a receiver may find what an older
/// build or one made with a receiver left, so every launch removes it
/// (`AndariumProcess.sweepLeftovers`). The launch sweep runs once as the
/// process starts, before any sheet exists, so it never meets a live draft.
nonisolated enum LegacyFeedbackFolder {
    static func directory(in temporary: URL = FileManager.default.temporaryDirectory) -> URL {
        temporary.appendingPathComponent("Feedback", isDirectory: true)
    }

    /// Removes the folder with everything in it.
    static func sweep(in temporary: URL = FileManager.default.temporaryDirectory) {
        try? FileManager.default.removeItem(at: directory(in: temporary))
    }
}

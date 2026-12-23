// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import UIKit

/// The Copy buttons' write. iOS's pasteboard service answers it without a time limit, so it runs off the main
/// thread, one write after the other, and what a button says of it comes once the words are on the pasteboard.
enum PasteboardCopy {
    static let queue = DispatchQueue(label: "andarium.copy", qos: .userInitiated)

    /// Writes `text` and then calls `done` on the main thread. iOS tells of a change on the thread that made it, and
    /// the clipboard's looks hear it on the main one (`ClipboardSync`), so the write is told there too.
    static func write(
        _ text: String, to pasteboard: UIPasteboard = .general, done: @escaping @MainActor @Sendable () -> Void
    ) {
        queue.async {
            pasteboard.string = text
            DispatchQueue.main.async {
                MainActor.assumeIsolated {
                    NotificationCenter.default.post(name: UIPasteboard.changedNotification, object: pasteboard)
                    done()
                }
            }
        }
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
import UIKit
@testable import Andarium

/// The Copy buttons' write (`PasteboardCopy`): off the main thread, one after the other, and told on the main one once
/// the words are on the pasteboard.
@MainActor
struct PasteboardCopyTests {
    @Test(.timeLimit(.minutes(1))) func theWordsAreWrittenOffTheMainThreadAndToldOnceTheyAreThere() async throws {
        let pasteboard = UIPasteboard.withUniqueName()
        defer { UIPasteboard.remove(withName: pasteboard.name) }
        let told = Told()
        let observer = NotificationCenter.default.addObserver(
            forName: UIPasteboard.changedNotification, object: pasteboard, queue: nil
        ) { _ in if Thread.isMainThread { MainActor.assumeIsolated { told.changes += 1 } } }
        defer { NotificationCenter.default.removeObserver(observer) }
        // A pasteboard service that does not answer, which holds the writes' queue.
        let silent = DispatchSemaphore(value: 0)
        PasteboardCopy.queue.async { silent.wait() }
        PasteboardCopy.write("first", to: pasteboard) { told.done.append(pasteboard.string ?? "nothing") }
        PasteboardCopy.write("second", to: pasteboard) { told.done.append(pasteboard.string ?? "nothing") }
        #expect(told.done.isEmpty, "the call returned while the write waits")
        #expect(pasteboard.string == nil, "nothing is written while the queue is held")
        silent.signal()
        #expect(await ClipboardNoticePace.until { told.done.count == 2 })
        #expect(told.done.last == "second")
        #expect(pasteboard.string == "second")
        #expect(told.changes == 2, "each write is told on the main thread")
    }

    @MainActor private final class Told {
        var done: [String] = []
        var changes = 0
    }
}

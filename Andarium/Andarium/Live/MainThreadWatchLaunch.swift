// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import UIKit

#if DEBUG || MAIN_THREAD_WATCH
/// The record of a main thread that stops answering (`AndariumMainThreadWatch`),
/// kept beside the session record for the bug report. Only a build with
/// MAIN_THREAD_WATCH starts it (`MAIN_THREAD_WATCH_CONDITION`, Andarium.xcconfig).
@MainActor
enum MainThreadWatchLaunch {
    private static var watch: AndariumMainThreadWatch?
    private static var observers: [any NSObjectProtocol] = []

    static func start(in directory: URL) {
        guard watch == nil else { return }
        let watch = AndariumMainThreadWatch(
            file: record(in: directory), rule: andarium_main_thread_rule(),
            limit: UInt(BugReportAttachments.maximumMainThreadBytes))
        guard watch.start() else { return }
        self.watch = watch
        observers = follow(watch, NotificationCenter.default)
    }

    /// Where this launch writes, in a directory that may not be there yet. The record of a freeze outlives the
    /// launches after it; one without a freeze does not.
    static func record(in directory: URL) -> URL {
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let url = directory.appendingPathComponent(BugReportAttachments.mainThreadRecord)
        if let last = BoundedFile.text(url, limit: BugReportAttachments.maximumMainThreadBytes),
            last.contains("\nfreeze ")
        {
            let previous = directory.appendingPathComponent(BugReportAttachments.previousMainThreadRecord)
            try? FileManager.default.removeItem(at: previous)
            try? FileManager.default.moveItem(at: url, to: previous)
        }
        return url
    }

    /// Lets `watch` count only while the application is in front. The launch is over when the application first
    /// becomes active; from then on a return counts from its beginning, before anything answers to it.
    static func follow(_ watch: AndariumMainThreadWatch, _ center: NotificationCenter) -> [any NSObjectProtocol] {
        var launched = false
        func observe(_ name: Notification.Name, _ act: @escaping @MainActor () -> Void) -> any NSObjectProtocol {
            center.addObserver(forName: name, object: nil, queue: nil) { _ in MainActor.assumeIsolated(act) }
        }
        return [
            observe(UIApplication.didBecomeActiveNotification) {
                launched = true
                watch.resume()
            },
            observe(UIApplication.willEnterForegroundNotification) { if launched { watch.resume() } },
            observe(UIApplication.willResignActiveNotification) { watch.rest() },
        ]
    }
}
#endif

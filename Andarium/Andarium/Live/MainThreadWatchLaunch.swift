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
        guard watch == nil,
            let watch = AndariumMainThreadWatch(
                rule: andarium_main_thread_rule(), limit: UInt(BugReportAttachments.maximumMainThreadBytes)),
            watch.start(file: { record(in: directory) })
        else { return }
        self.watch = watch
        observers = follow(watch, NotificationCenter.default)
    }

    /// Where this launch writes, in a directory that may not be there yet. The record of a freeze outlives the
    /// launches after it; one without a freeze does not. Nil when a record is there that cannot be read or put aside:
    /// it is worth more than this launch's.
    nonisolated static func record(in directory: URL) -> URL? {
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let url = directory.appendingPathComponent(BugReportAttachments.mainThreadRecord)
        let last: Data
        do {
            last = try Data(contentsOf: url)
        } catch CocoaError.fileReadNoSuchFile {
            return url
        } catch {
            return nil
        }
        guard last.range(of: Data("\nfreeze ".utf8)) != nil else { return url }
        // In one step: there is never a moment without either record.
        let previous = directory.appendingPathComponent(BugReportAttachments.previousMainThreadRecord)
        return rename(url.path, previous.path) == 0 ? url : nil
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

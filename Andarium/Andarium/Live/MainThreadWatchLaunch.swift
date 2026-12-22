// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Foundation
import UIKit

#if MAIN_THREAD_WATCH
/// A test build's record of a main thread that stops answering
/// (`AndariumMainThreadWatch`), kept beside the session record. A build has it
/// only with `DISTRIBUTION_CONDITIONS=MAIN_THREAD_WATCH`, and a Release one with
/// `GCC_PREPROCESSOR_DEFINITIONS=MAIN_THREAD_WATCH=1` as well.
@MainActor
enum MainThreadWatchLaunch {
    static let file = "main-thread.txt"
    static let previousFile = "previous-main-thread.txt"

    private static var watch: AndariumMainThreadWatch?
    private static var observers: [any NSObjectProtocol] = []

    static func start(in directory: URL) {
        guard watch == nil else { return }
        let url = directory.appendingPathComponent(file)
        // The record of a freeze outlives the launches after it; one without a freeze does not.
        if let last = try? String(contentsOf: url, encoding: .utf8), last.contains("\nfreeze ") {
            let previous = directory.appendingPathComponent(previousFile)
            try? FileManager.default.removeItem(at: previous)
            try? FileManager.default.moveItem(at: url, to: previous)
        }
        try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        let watch = AndariumMainThreadWatch(
            file: url, rule: andarium_main_thread_rule(), symbolNames: true)
        guard watch.start() else { return }
        self.watch = watch
        note(UIApplication.didBecomeActiveNotification) { "active" }
        note(UIApplication.willResignActiveNotification) { "inactive" }
        note(UIApplication.didEnterBackgroundNotification) { "background" }
        note(UIApplication.willEnterForegroundNotification) { "foreground" }
        note(UIAccessibility.voiceOverStatusDidChangeNotification) {
            UIAccessibility.isVoiceOverRunning ? "voiceover on" : "voiceover off"
        }
        note(UIDevice.orientationDidChangeNotification) { "turned" }
    }

    private static func note(_ name: Notification.Name, _ words: @escaping @MainActor () -> StaticString) {
        let observer = NotificationCenter.default.addObserver(forName: name, object: nil, queue: nil) { _ in
            MainActor.assumeIsolated {
                words().withUTF8Buffer { bytes in
                    watch?.note(UnsafeRawPointer(bytes.baseAddress!).assumingMemoryBound(to: CChar.self))
                }
            }
        }
        observers.append(observer)
    }
}
#endif

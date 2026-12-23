// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import UIKit
import os

/// The device's side of the Clipboard switch's guided setup (`ClipboardSetup`). The look asks the pasteboard for no
/// content. The first paste takes the first item that has text, as a run's reads do, off the main thread, and is
/// over when iOS has answered; its text is thrown away.
@MainActor
final class ClipboardTurnOn: ClipboardSetupDevice {
    private let pasteboard: any ClipboardPasteboard
    private let reads: ClipboardSync.ReadRunner
    private let clock: @MainActor () -> Int64
    private let center: NotificationCenter
    private let active: @MainActor () -> Bool
    private let queue: DispatchQueue

    nonisolated private static let metadata = DispatchQueue(label: "andarium.pasteboard.setup", qos: .userInitiated)

    init(
        pasteboard: (any ClipboardPasteboard)? = nil,
        reads: @escaping ClipboardSync.ReadRunner = ClipboardSync.readOffMainThread,
        clock: @escaping @MainActor () -> Int64 = { Int64(DispatchTime.now().uptimeNanoseconds / 1_000_000) },
        center: NotificationCenter = .default,
        active: @escaping @MainActor () -> Bool = { UIApplication.shared.applicationState == .active },
        queue: DispatchQueue? = nil
    ) {
        self.pasteboard = pasteboard ?? SystemPasteboard()
        self.reads = reads
        self.clock = clock
        self.center = center
        self.active = active
        self.queue = queue ?? Self.metadata
    }

    var inFront: Bool { active() }

    func look(ownWrite: Int?) async -> ClipboardSetup.Look {
        let pasteboard = pasteboard
        return await withCheckedContinuation { continuation in
            queue.async {
                let hasStrings = pasteboard.hasStrings
                continuation.resume(
                    returning: ClipboardSetup.Look(
                        hasStrings: hasStrings, ownWrite: ownWrite == pasteboard.changeCount))
            }
        }
    }

    func paste() async -> ClipboardSetup.Read {
        final class Watch { var background = false }
        let watch = Watch()
        let started = clock()
        let observer = center.addObserver(
            forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: nil
        ) { _ in
            MainActor.assumeIsolated { watch.background = true }
        }
        defer { center.removeObserver(observer) }
        let pasteboard = pasteboard
        // The count when the read began, and whether there was anything to read then.
        let before = OSAllocatedUnfairLock<(count: Int, hasStrings: Bool)?>(initialState: nil)
        let found = await withCheckedContinuation { (continuation: CheckedContinuation<ClipboardRead, Never>) in
            reads({
                let count = pasteboard.changeCount
                let hasStrings = pasteboard.hasStrings
                before.withLock { $0 = (count, hasStrings) }
                guard hasStrings else { return ClipboardRead(count: count, hasStrings: false, body: nil) }
                return PasteboardRead.take(at: pasteboard, count: count)
            }) { continuation.resume(returning: $0) }
        }
        let began = before.withLock(\.self)
        return ClipboardSetup.Read(
            took: clock() - started, hasText: found.body.map { !$0.plain.isEmpty } ?? false,
            background: watch.background, changed: began?.hasStrings != true || began?.count != found.count)
    }

    /// The observers `follow` registered. They are never removed.
    private static var followers: [any NSObjectProtocol] = []

    /// Follows, for as long as the application runs, what the setup needs to hear of: the application coming to the
    /// front, and its own writes to the pasteboard (iOS tells of no others).
    static func follow(
        _ model: AppModel, pasteboard: UIPasteboard = .general, center: NotificationCenter = .default
    ) {
        let front = center.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) {
            [weak model] _ in MainActor.assumeIsolated { model?.clipboardBecameActive() }
        }
        let written = pasteboard
        let writes = center.addObserver(forName: UIPasteboard.changedNotification, object: pasteboard, queue: .main) {
            [weak model] _ in
            // The count is asked off the main thread, as all the pasteboard's metadata is.
            metadata.async {
                let count = written.changeCount
                DispatchQueue.main.async { MainActor.assumeIsolated { model?.clipboardWrote(changeCount: count) } }
            }
        }
        followers += [front, writes]
    }
}

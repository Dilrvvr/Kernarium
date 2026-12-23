// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import UIKit
import os

/// The device's side of the Clipboard switch's guided setup (`ClipboardSetup`). The look asks the pasteboard for no
/// content. The first paste takes the first item that has text, as a run's reads do, off the main thread, and is
/// over when iOS has answered; its text goes nowhere. The Copy page is served while it is up and the application is
/// in front, and what its button copied is taken out of the pasteboard again.
@MainActor
final class ClipboardTurnOn: ClipboardSetupDevice {
    private let pasteboard: any ClipboardPasteboard
    private let reads: ClipboardSync.ReadRunner
    private let clock: @MainActor () -> Int64
    private let center: NotificationCenter
    private let active: @MainActor () -> Bool
    private let queue: DispatchQueue
    private let pause: @MainActor () async -> Void

    /// The Copy page's server, and whether anything still waits for the page's copy.
    private var server: ClipboardCopyServer?
    private var serving = false
    private var backgrounding: (any NSObjectProtocol)?
    /// The pasteboard's change count when the page was served, and the one its copy left.
    private var servedCount: Int?
    private var copiedCount: Int?
    /// What was there of the application's own, to put back.
    private var kept: (body: ClipboardFrame.Body, options: ClipboardWriteOptions)?
    /// What the last read gave.
    private var lastBody: ClipboardFrame.Body?

    /// How often the pasteboard is asked for its count while the page is up: the web view's copy is told by nothing
    /// else.
    static let copyPollInterval = Duration.milliseconds(250)

    nonisolated private static let metadata = DispatchQueue(label: "andarium.pasteboard.setup", qos: .userInitiated)

    init(
        pasteboard: (any ClipboardPasteboard)? = nil,
        reads: @escaping ClipboardSync.ReadRunner = ClipboardSync.readOffMainThread,
        clock: @escaping @MainActor () -> Int64 = { Int64(DispatchTime.now().uptimeNanoseconds / 1_000_000) },
        center: NotificationCenter = .default,
        active: @escaping @MainActor () -> Bool = { UIApplication.shared.applicationState == .active },
        queue: DispatchQueue? = nil,
        pause: @escaping @MainActor () async -> Void = { try? await Task.sleep(for: ClipboardTurnOn.copyPollInterval) }
    ) {
        self.pasteboard = pasteboard ?? SystemPasteboard()
        self.reads = reads
        self.clock = clock
        self.center = center
        self.active = active
        self.queue = queue ?? Self.metadata
        self.pause = pause
    }

    var inFront: Bool { active() }

    func look(ownWrite: Int?) async -> ClipboardSetup.Look {
        let pasteboard = pasteboard
        return await withCheckedContinuation { continuation in
            queue.async {
                let hasStrings = pasteboard.hasStrings
                continuation.resume(
                    returning: ClipboardSetup.Look(
                        hasStrings: hasStrings, ownWrite: ownWrite == pasteboard.changeCount,
                        empty: !hasStrings && pasteboard.numberOfItems == 0))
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
        lastBody = found.body
        return ClipboardSetup.Read(
            took: clock() - started, hasText: found.body.map { !$0.plain.isEmpty } ?? false,
            background: watch.background, changed: began?.hasStrings != true || began?.count != found.count)
    }

    func openCopyPage(keepingOwnText: Bool) async -> ClipboardCopyPageOpening {
        closeCopyPage()
        kept = nil
        copiedCount = nil
        servedCount = nil
        if keepingOwnText {
            let count = await ask { $0.changeCount }
            let read = await paste()
            guard !ClipboardHost.iOSAsked(took: read.took, background: read.background) else { return .read(read) }
            guard let body = lastBody else { return .failed }
            kept = (body, pasteboard.ownWriteOptions(at: count))
        }
        let served = await ask { $0.changeCount }
        let language = Bundle.main.preferredLocalizations.first ?? "en"
        let server = ClipboardCopyServer(
            page: ClipboardCopyPage.html(
                line: ClipboardWords.copyPageLine, button: ClipboardWords.copyPageButton, language: language))
        self.server = server
        guard let url = await server.start(), self.server === server else {
            server.stop()
            return .failed
        }
        servedCount = served
        serving = true
        backgrounding = center.addObserver(
            forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: nil
        ) { _ in server.stop() }
        return .page(url)
    }

    func awaitCopy() async -> Bool {
        while let servedCount {
            let count = await ask { $0.changeCount }
            guard !Task.isCancelled else { return false }
            if count != servedCount, active() {
                copiedCount = count
                return true
            }
            guard serving else { return false }
            await pause()
        }
        return false
    }

    func closeCopyPage() {
        serving = false
        server?.stop()
        server = nil
        if let backgrounding { center.removeObserver(backgrounding) }
        backgrounding = nil
    }

    func takeBackCopy() async {
        let (count, text, own) = (copiedCount, lastBody?.plain, kept)
        kept = nil
        copiedCount = nil
        servedCount = nil
        guard let count else { return }
        // Only what is certainly the page's, or what nothing told apart from it: one item of text, still the newest.
        let newest = await ask { $0.changeCount == count && $0.numberOfItems == 1 && $0.hasStrings }
        guard newest, text == nil || text == ClipboardCopyPage.word else { return }
        if let own {
            guard own.options.expiresAfterMilliseconds != 0 else { return pasteboard.clear() }
            pasteboard.write(own.body, options: own.options)
        } else {
            pasteboard.clear()
        }
    }

    /// One question to the pasteboard about no content, off the main thread.
    private func ask<Answer: Sendable>(_ question: @escaping @Sendable (any ClipboardPasteboard) -> Answer) async
        -> Answer
    {
        let pasteboard = pasteboard
        return await withCheckedContinuation { continuation in
            queue.async { continuation.resume(returning: question(pasteboard)) }
        }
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

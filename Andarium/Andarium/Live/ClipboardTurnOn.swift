// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import UIKit
import os

/// The device's side of the Clipboard switch's guided setup (`ClipboardSetup`). Every call to the pasteboard is made
/// on its worker, and ends when the system's service answers. The look asks for no content. The first paste takes
/// the first item that has text, as a run's reads do, and is over when iOS has answered; its text goes nowhere and is
/// not kept. The Copy page is served while it is up and the application is in front; what its button copied is taken
/// out of the pasteboard again only where the paste read it and it is the page's word.
@MainActor
final class ClipboardTurnOn: ClipboardSetupDevice {
    private let pasteboard: any ClipboardPasteboard
    private let reads: ClipboardSync.ReadRunner
    private let worker: ClipboardSync.Worker
    private let clock: @Sendable () -> Int64
    private let center: NotificationCenter
    private let active: @MainActor () -> Bool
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
    /// Whether the last first paste read the page's word.
    private var readTheWord = false

    /// How often the pasteboard is asked for its count while the page is up: the web view's copy is told by nothing
    /// else.
    static let copyPollInterval = Duration.milliseconds(250)

    init(
        pasteboard: (any ClipboardPasteboard)? = nil,
        reads: @escaping ClipboardSync.ReadRunner = ClipboardSync.readOffMainThread,
        worker: @escaping ClipboardSync.Worker = ClipboardSync.workOffMainThread,
        clock: @escaping @Sendable () -> Int64 = PasteboardRead.monotonic,
        center: NotificationCenter = .default,
        active: @escaping @MainActor () -> Bool = { UIApplication.shared.applicationState == .active },
        pause: @escaping @MainActor () async -> Void = { try? await Task.sleep(for: ClipboardTurnOn.copyPollInterval) }
    ) {
        self.pasteboard = pasteboard ?? SystemPasteboard()
        self.reads = reads
        self.worker = worker
        self.clock = clock
        self.center = center
        self.active = active
        self.pause = pause
    }

    var inFront: Bool { active() }

    func look(ownWrite: Int?) async -> ClipboardSetup.Look {
        await ask { pasteboard in
            let hasStrings = pasteboard.hasStrings
            return ClipboardSetup.Look(
                hasStrings: hasStrings, ownWrite: ownWrite == pasteboard.changeCount,
                empty: !hasStrings && pasteboard.numberOfItems == 0)
        }
    }

    func paste() async -> ClipboardSetup.Read {
        let (read, body) = await firstPaste()
        readTheWord = body?.plain == ClipboardCopyPage.word
        return read
    }

    /// The first paste, and the text it gave, which only the caller's use of it keeps.
    private func firstPaste() async -> (ClipboardSetup.Read, ClipboardFrame.Body?) {
        final class Watch { var background = false }
        let watch = Watch()
        let observer = center.addObserver(
            forName: UIApplication.didEnterBackgroundNotification, object: nil, queue: nil
        ) { _ in
            MainActor.assumeIsolated { watch.background = true }
        }
        defer { center.removeObserver(observer) }
        let pasteboard = pasteboard
        let clock = clock
        // The count when the read began, and whether there was anything to read then.
        let before = OSAllocatedUnfairLock<(count: Int, hasStrings: Bool)?>(initialState: nil)
        let found = await withCheckedContinuation { (continuation: CheckedContinuation<ClipboardRead, Never>) in
            reads({
                let count = pasteboard.changeCount
                let hasStrings = pasteboard.hasStrings
                before.withLock { $0 = (count, hasStrings) }
                guard hasStrings else { return ClipboardRead(count: count, hasStrings: false, body: nil) }
                return PasteboardRead.take(at: pasteboard, count: count, clock: clock)
            }) { continuation.resume(returning: $0) }
        }
        let began = before.withLock(\.self)
        let read = ClipboardSetup.Read(
            took: found.took, hasText: found.body.map { !$0.plain.isEmpty } ?? false,
            background: watch.background, changed: began?.hasStrings != true || began?.count != found.count)
        return (read, found.body)
    }

    func openCopyPage(keepingOwnText: Bool) async -> ClipboardCopyPageOpening {
        closeCopyPage()
        kept = nil
        copiedCount = nil
        servedCount = nil
        readTheWord = false
        if keepingOwnText {
            let count = await ask { $0.changeCount }
            let (read, body) = await firstPaste()
            guard !ClipboardHost.iOSAsked(took: read.took, background: read.background) else { return .read(read) }
            guard let body else { return .failed }
            let options = await ask { $0.ownWriteOptions(at: count) }
            kept = (body, options)
        }
        let served = await ask { $0.changeCount }
        let language = Bundle.main.preferredLocalizations.first ?? "en"
        let server = ClipboardCopyServer(
            page: ClipboardCopyPage.html(
                line: ClipboardWords.copyPageLine.keepingTogether, button: ClipboardWords.copyPageButton,
                language: language))
        self.server = server
        guard let url = await server.start(), self.server === server else {
            server.stop()
            kept = nil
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
            guard !Task.isCancelled else { break }
            if count != servedCount, active() {
                copiedCount = count
                return true
            }
            guard serving else { break }
            await pause()
        }
        // Nothing was copied, so nothing is to be put back.
        kept = nil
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
        let (count, word, own) = (copiedCount, readTheWord, kept)
        kept = nil
        copiedCount = nil
        servedCount = nil
        readTheWord = false
        // Only a text that was read and is the page's word, still the newest: a sample word left behind is harmless,
        // and what a person copied is never lost.
        guard let count, word else { return }
        await ask { pasteboard in
            guard pasteboard.changeCount == count, pasteboard.numberOfItems == 1, pasteboard.hasStrings else { return }
            guard let own else { return pasteboard.clear() }
            guard own.options.expiresAfterMilliseconds != 0 else { return pasteboard.clear() }
            pasteboard.write(own.body, options: own.options)
        }
    }

    /// One call to the pasteboard, on its worker.
    private func ask<Answer: Sendable>(_ question: @escaping @Sendable (any ClipboardPasteboard) -> Answer) async
        -> Answer
    {
        let pasteboard = pasteboard
        return await withCheckedContinuation { continuation in
            worker {
                let answer = question(pasteboard)
                return { continuation.resume(returning: answer) }
            }
        }
    }

    /// The observers `follow` registered. They are never removed.
    private static var followers: [any NSObjectProtocol] = []

    /// Follows, for as long as the application runs, what the setup needs to hear of: the application coming to the
    /// front, and its own writes to the pasteboard named `name` (iOS tells of no others).
    static func follow(
        _ model: AppModel, name: UIPasteboard.Name = .general, center: NotificationCenter = .default
    ) {
        let front = center.addObserver(forName: UIApplication.didBecomeActiveNotification, object: nil, queue: .main) {
            [weak model] _ in MainActor.assumeIsolated { model?.clipboardBecameActive() }
        }
        let writes = center.addObserver(forName: UIPasteboard.changedNotification, object: nil, queue: .main) {
            [weak model] notification in
            guard let written = notification.object as? UIPasteboard else { return }
            // Asked on the worker, as every call to the pasteboard is made.
            PasteboardWorker.queue.async {
                guard written.name == name else { return }
                let count = written.changeCount
                DispatchQueue.main.async { MainActor.assumeIsolated { model?.clipboardWrote(changeCount: count) } }
            }
        }
        followers += [front, writes]
    }
}

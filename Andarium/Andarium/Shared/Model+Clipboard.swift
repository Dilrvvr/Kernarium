// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The device's side of the guided setup (`ClipboardSetup`): whether the application is in front, a look that reads
/// no content, the first paste, and the Copy page.
@MainActor
protocol ClipboardSetupDevice: AnyObject {
    var inFront: Bool { get }
    /// `ownWrite` is the pasteboard's change count after the application last wrote to it.
    func look(ownWrite: Int?) async -> ClipboardSetup.Look
    func paste() async -> ClipboardSetup.Read
    /// Serves the Copy page, having kept the application's own text where `keepingOwnText`.
    func openCopyPage(keepingOwnText: Bool) async -> ClipboardCopyPageOpening
    /// Waits until the page's button has copied. False when the page was closed first, or the wait cancelled.
    func awaitCopy() async -> Bool
    /// The page is served no more and nothing waits for it.
    func closeCopyPage()
    /// Where the page's copy is still the newest, takes it out of the pasteboard, or puts back what was there.
    func takeBackCopy() async
}

enum ClipboardCopyPageOpening: Equatable {
    case page(URL)
    /// Reading the application's own text brought iOS's question: that was the first paste.
    case read(ClipboardSetup.Read)
    case failed
}

extension AppModel {
    /// Whether Home has the Clipboard row: a release that offers the clipboard,
    /// in a version that offers automatic sync.
    var clipboardRowShown: Bool { clipboardOffered && clipboardSyncOffered }

    /// Whether a run that starts now copies both ways: the guest's choice, which
    /// is off until the person turns it on, only where the row is shown, and not
    /// after iOS was seen to deny the reads.
    var clipboardShownOn: Bool { clipboardRowShown && guest?.clipboard == true && !clipboardStopped }

    /// Whether the row is off because iOS was seen to deny the reads.
    var clipboardDenialSeen: Bool { clipboardStopped && clipboardAccess == .denied }

    /// Whether a run with the switch `switchOn` writes Android's copies to this
    /// device (`ClipboardFeature`).
    func clipboardReceivesAndroidCopies(switchOn: Bool) -> Bool {
        ClipboardFeature.receivesAndroidCopies(
            switchOn: switchOn, syncOffered: clipboardSyncOffered, withoutSync: clipboardCopiesWithoutSync)
    }

    /// The Clipboard switch. It exists on Home, so it can only change between
    /// runs, and the start reads it (`LiveRuntime`). Turning it on starts the
    /// guided setup.
    func setClipboard(_ on: Bool) {
        // Where nothing draws the row, what the guest stored stays as it is for
        // the version and release that draw it.
        guard clipboardRowShown, guest != nil else { return }
        guard on else {
            endClipboardSetupWork()
            clipboardSetup = ClipboardSetup()
            keepClipboard(false)
            return
        }
        clipboardStopped = false
        clipboardGuideOver = false
        keepClipboard(true)
        startClipboardSetup()
    }

    private func keepClipboard(_ on: Bool) {
        guest?.clipboard = on
        persistNow()
    }

    private func startClipboardSetup() {
        endClipboardSetupWork()
        clipboardSetup = ClipboardSetup()
        guard let device = clipboardDevice else { return }
        let ownWrite = clipboardOwnWrite
        clipboardSetupTask = Task { [weak self] in
            let look = await device.look(ownWrite: ownWrite)
            // The person may have turned the switch off meanwhile.
            guard let self, self.clipboardShownOn else { return }
            self.clipboardSetup.start(
                look, active: device.inFront, last: self.clipboardAccess, iOSHasAsked: self.clipboardIOSHasAsked)
        }
    }

    /// The first button of the sheet's first screen: the first paste, by way of the Copy page where there is nothing
    /// to paste.
    func continueClipboardSetup() {
        switch clipboardSetup.step {
        case .readyToPaste: pasteInClipboardSetup()
        case .readyToCopy: openClipboardCopyPage()
        default: break
        }
    }

    private func pasteInClipboardSetup() {
        guard let device = clipboardDevice, clipboardSetup.paste(active: device.inFront) else { return }
        clipboardSetupTask = Task { [weak self] in
            await self?.makeClipboardSetupPaste(on: device)
        }
    }

    /// The first paste and what it showed. Where it found the pasteboard changed or emptied, a look tells what the
    /// sheet's button is to do now.
    private func makeClipboardSetupPaste(on device: any ClipboardSetupDevice) async {
        let read = await device.paste()
        clipboardSetupRead(read)
        guard read.changed, !Task.isCancelled, clipboardSetup.step == .readyToPaste else { return }
        let look = await device.look(ownWrite: clipboardOwnWrite)
        guard !Task.isCancelled else { return }
        clipboardSetup.becameActive(look)
    }

    private func clipboardSetupRead(_ read: ClipboardSetup.Read) {
        if ClipboardHost.iOSAsked(took: read.took, background: read.background) { clipboardIOSHasAsked = true }
        // A setup that was left while the read was under way takes nothing of it.
        guard !Task.isCancelled,
            let outcome = clipboardSetup.pasted(read, iOSHasAsked: clipboardIOSHasAsked)
        else { return }
        clipboardAccess = ClipboardAccessPreference.State(outcome)
    }

    private func openClipboardCopyPage() {
        guard let device = clipboardDevice, clipboardSetup.openCopyPage(active: device.inFront) else { return }
        clipboardCopyPageFailed = false
        let ownWrite = clipboardOwnWrite
        clipboardSetupTask = Task { [weak self] in
            // What came since the sheet did is not overwritten.
            let look = await device.look(ownWrite: ownWrite)
            guard let self, !Task.isCancelled else { return }
            self.clipboardSetup.looked(beforeCopyPage: look)
            guard self.clipboardSetup.step == .copyPage else {
                if self.clipboardSetup.paste(active: device.inFront) { await self.makeClipboardSetupPaste(on: device) }
                return
            }
            let opening = await device.openCopyPage(keepingOwnText: look.hasStrings)
            // The sheet may have gone meanwhile.
            guard !Task.isCancelled else { return device.closeCopyPage() }
            switch opening {
            case .failed: self.clipboardSetup.copyPageFailed()
            case .read(let read):
                if self.clipboardSetup.copied(active: true) { self.clipboardSetupRead(read) }
            case .page(let url): await self.showClipboardCopyPage(url, on: device)
            }
        }
    }

    /// The page is up until its copy, its close or its failure.
    private func showClipboardCopyPage(_ url: URL, on device: any ClipboardSetupDevice) async {
        clipboardCopyPageURL = url
        clipboardCopyPageWait = Task { [weak self] in
            await self?.clipboardCopyPageSleep(Self.clipboardCopyPageLoadLimit)
            guard !Task.isCancelled else { return }
            self?.clipboardCopyPageDidLoad(false)
        }
        let copied = await device.awaitCopy()
        guard !Task.isCancelled else { return }
        clipboardCopyPageWait?.cancel()
        clipboardCopyPageWait = nil
        clipboardCopyPageURL = nil
        device.closeCopyPage()
        guard copied else {
            if clipboardCopyPageFailed { clipboardSetup.copyPageFailed() } else { clipboardSetup.copyPageClosed() }
            return
        }
        guard clipboardSetup.copied(active: device.inFront) else { return }
        clipboardSetupRead(await device.paste())
        // Whether or not the setup was left meanwhile.
        await device.takeBackCopy()
    }

    static let clipboardCopyPageLoadLimit = Duration.seconds(5)

    /// The page's first load ended, or took too long.
    func clipboardCopyPageDidLoad(_ loaded: Bool) {
        guard clipboardCopyPageURL != nil else { return }
        clipboardCopyPageWait?.cancel()
        clipboardCopyPageWait = nil
        guard !loaded else { return }
        clipboardCopyPageFailed = true
        clipboardCopyPageURL = nil
        clipboardDevice?.closeCopyPage()
    }

    /// The person closed the page. A copy it made before is found all the same.
    func clipboardCopyPageClosed() {
        guard clipboardCopyPageURL != nil else { return }
        clipboardCopyPageURL = nil
        clipboardDevice?.closeCopyPage()
    }

    /// The sheet is gone or the setup is over: nothing of it goes on.
    private func endClipboardSetupWork() {
        clipboardSetupTask?.cancel()
        clipboardCopyPageWait?.cancel()
        clipboardCopyPageWait = nil
        clipboardCopyPageURL = nil
        clipboardDevice?.closeCopyPage()
    }

    /// The setup's Open Settings. Nothing is claimed of what is done there: the next copy shows what holds.
    func openSettingsFromClipboardSetup() {
        guard clipboardSetup.openSettings() else { return }
        leaveForClipboardSettings()
    }

    private func leaveForClipboardSettings() {
        clipboardGuideOver = true
        clipboardStopped = false
        clipboardAccess = .unknown
        clipboardResumesReads?()
        openSettings()
    }

    /// The application is in front again, which the setup waits for after Settings or for a first copy.
    func clipboardBecameActive() {
        guard let device = clipboardDevice,
            clipboardSetup.step == .inSettings || clipboardSetup.step == .nothingToPaste
                || clipboardSetup.step == .readyToCopy || clipboardSetup.step == .readyToPaste
        else { return }
        let ownWrite = clipboardOwnWrite
        clipboardSetupTask = Task { [weak self] in
            let look = await device.look(ownWrite: ownWrite)
            guard !Task.isCancelled else { return }
            self?.clipboardSetup.becameActive(look)
        }
    }

    /// Done, on the sheet's last screen. The notice over Android may still tell once that iOS asks.
    func finishClipboardSetup() {
        endClipboardSetupWork()
        clipboardSetup.finish()
    }

    /// Not now, and a swipe that closes the sheet: the person is not guided again until the switch is turned on again.
    func skipClipboardSetup() {
        guard clipboardSetup.screen != nil else { return }
        endClipboardSetupWork()
        clipboardSetup.skip()
        clipboardGuideOver = true
    }

    /// Whether Home's row says that iOS asks before each paste.
    var clipboardAsksEachTime: Bool { clipboardShownOn && clipboardAccess == .asked }

    /// Home's line was tapped: the Settings step alone.
    func showClipboardSettingsStep() {
        guard clipboardAsksEachTime else { return }
        clipboardSetup.showSettings()
    }

    /// The application wrote to the pasteboard: a read of its own text shows nothing of the setting.
    func clipboardWrote(changeCount: Int) { clipboardOwnWrite = changeCount }

    /// iOS asked about one of a run's reads (`ClipboardSync.readAsked`); `refused` where nothing came of it. A copy
    /// that went through is told once, with the way to Settings, and a refusal by the end of the run's reads.
    func clipboardReadAsked(refused: Bool) {
        clipboardIOSHasAsked = true
        clipboardAccess = .asked
        guard !clipboardGuideOver else { return }
        clipboardSetup.observed(.asked)
        guard !refused, clipboardSetup.screen == nil else { return }
        clipboardGuideOver = true
        showClipboardSettingsNotice(.asked)
    }

    private func showClipboardSettingsNotice(_ kind: ClipboardSettingsNotice) {
        clipboardSettingsNotice = kind
        announce("\(ClipboardWords.settingsNoticeTitle(kind)). \(ClipboardWords.accessMessage)")
    }

    /// The run's reads ended (`ClipboardSync.readsStopped`). After a refusal only that run reads no more; a Deny also
    /// turns the switch off, so that a run that starts after copies neither way until the person turns it on again.
    /// The run's first end is told.
    func clipboardReadsStopped(_ why: ClipboardHost.ReadStop, notify: Bool) {
        if why == .denied {
            clipboardAccess = .denied
            clipboardStopped = true
            if !clipboardGuideOver { clipboardSetup.observed(.denied) }
        }
        guard notify else { return }
        showClipboardSettingsNotice(.stopped)
    }

    /// A read went through with no question, of a copy made elsewhere.
    func clipboardReadAllowed() {
        clipboardAccess = .allowed
        if !clipboardGuideOver { clipboardSetup.observed(.allowed) }
    }

    /// The notice's Open Settings: the run's reads go on when the person is back.
    func openSettingsFromClipboardNotice() {
        clipboardSettingsNotice = nil
        _ = clipboardSetup.openSettings()
        leaveForClipboardSettings()
    }

    /// Not now: the run has no further notice of this kind.
    func dismissClipboardSettingsNotice() { clipboardSettingsNotice = nil }
}

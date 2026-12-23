// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore

/// The device's side of the guided setup (`ClipboardSetup`): whether the application is in front, a look that reads
/// no content and the first paste.
@MainActor
protocol ClipboardSetupDevice: AnyObject {
    var inFront: Bool { get }
    /// `ownWrite` is the pasteboard's change count after the application last wrote to it.
    func look(ownWrite: Int?) async -> ClipboardSetup.Look
    func paste() async -> ClipboardSetup.Read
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

    /// The setup's first paste.
    func pasteInClipboardSetup() {
        guard let device = clipboardDevice, clipboardSetup.paste(active: device.inFront) else { return }
        clipboardSetupTask = Task { [weak self] in
            let read = await device.paste()
            guard let self else { return }
            if ClipboardHost.iOSAsked(took: read.took, background: read.background) {
                self.clipboardIOSHasAsked = true
            }
            guard let outcome = self.clipboardSetup.pasted(read, iOSHasAsked: self.clipboardIOSHasAsked) else { return }
            self.clipboardAccess = ClipboardAccessPreference.State(outcome)
        }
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
        else { return }
        let ownWrite = clipboardOwnWrite
        clipboardSetupTask = Task { [weak self] in
            let look = await device.look(ownWrite: ownWrite)
            self?.clipboardSetup.becameActive(look)
        }
    }

    func finishClipboardSetup() {
        clipboardSetup.finish()
        clipboardGuideOver = true
    }

    /// Not now: the person is not guided again until the switch is turned on again.
    func skipClipboardSetup() {
        clipboardSetup.skip()
        clipboardGuideOver = true
    }

    /// The application wrote to the pasteboard: a read of its own text shows nothing of the setting.
    func clipboardWrote(changeCount: Int) { clipboardOwnWrite = changeCount }

    /// iOS asked about one of a run's reads (`ClipboardSync.readAsked`).
    func clipboardReadAsked() {
        clipboardIOSHasAsked = true
        clipboardAccess = .asked
        if !clipboardGuideOver { clipboardSetup.observed(.asked) }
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
        clipboardStopNoticeShowing = true
        announce("\(ClipboardWords.stoppedTitle). \(ClipboardWords.accessMessage)")
    }

    /// A read went through with no question, of a copy made elsewhere.
    func clipboardReadAllowed() {
        clipboardAccess = .allowed
        if !clipboardGuideOver { clipboardSetup.observed(.allowed) }
    }

    /// The notice's Open Settings: the run's reads go on when the person is back.
    func openSettingsFromClipboardNotice() {
        clipboardStopNoticeShowing = false
        _ = clipboardSetup.openSettings()
        leaveForClipboardSettings()
    }

    /// Not now: the run has no further notice.
    func dismissClipboardStopNotice() { clipboardStopNoticeShowing = false }
}

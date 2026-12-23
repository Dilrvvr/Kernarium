// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import SwiftUI

/// What the person is told about a paste. Each outcome of the clipboard bridge
/// that the person asked for shows one notice: a paste that could not be made
/// (K8, from the Paste control), or a tap of the control whose text went
/// through (C3). A later outcome replaces the one showing.
enum ClipboardNotice: Equatable {
    case failed
    case sent

    /// How long a notice stays.
    static let lingerFor = Duration.seconds(4)
}

/// The notice that leads to Settings: iOS asked about a copy that went through, or this run's copies no longer go by
/// themselves.
enum ClipboardSettingsNotice: Equatable {
    case asked
    case stopped
}

extension ClipboardWords {
    static func notice(_ kind: ClipboardNotice) -> String {
        switch kind {
        case .failed: pasteFailed
        case .sent: pasteSent
        }
    }
}

extension AppModel {
    /// The run's clipboard could not paste: K8.
    func clipboardPasteFailed() { showClipboardNotice(.failed) }

    /// The run's clipboard sent the Paste control's text to Android: C3. The Settings sheet can cover the notice
    /// for the whole of its time, so a confirmation that comes while Settings is open waits until it is gone.
    func clipboardPasteSent() {
        guard session.reader.settingsOpen == 0 else {
            heldClipboardNotice = .sent
            return
        }
        showClipboardNotice(.sent)
    }

    /// Settings has closed: what came while it was open shows now.
    func releaseHeldClipboardNotice() {
        guard let held = heldClipboardNotice else { return }
        showClipboardNotice(held)
    }

    private func showClipboardNotice(_ kind: ClipboardNotice) {
        heldClipboardNotice = nil
        clipboardNotice = kind
        announce(ClipboardWords.notice(kind))
        clipboardNoticeExpiry?.cancel()
        clipboardNoticeExpiry = Task { [weak self] in
            await self?.clipboardNoticeSleep(ClipboardNotice.lingerFor)
            guard !Task.isCancelled else { return }
            self?.clipboardNoticeExpiry = nil
            self?.clipboardNotice = nil
        }
    }

    /// The run is over, or its clipboard is gone: nothing shows, and no offer is up.
    func endClipboardNotice() {
        endClipboardOffer()
        clipboardSettingsNotice = nil
        clipboardResumesReads = nil
        heldClipboardNotice = nil
        clipboardNoticeExpiry?.cancel()
        clipboardNoticeExpiry = nil
        clipboardNotice = nil
    }
}

/// The notice over the session about the reads, in the shape of the location notice: Open Settings, where the setting
/// is, and Not now. It stays until the person answers it or the run ends. That this run's copies no longer go by
/// themselves comes once in a run; that iOS asked comes once for each time the switch is turned on.
struct ClipboardSettingsNoticeBanner: View {
    let kind: ClipboardSettingsNotice
    let openSettings: () -> Void
    let notNow: () -> Void

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: kind == .stopped ? "exclamationmark.triangle.fill" : "doc.on.clipboard")
                .font(.title3)
                .foregroundStyle(kind == .stopped ? Color.orange : Color.accentColor)
                .frame(width: 28)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 8) {
                VStack(alignment: .leading, spacing: 2) {
                    Text(ClipboardWords.settingsNoticeTitle(kind))
                        .noticeTitleText()
                        .fixedSize(horizontal: false, vertical: true)
                    Text(ClipboardWords.accessMessage.keepingTogether)
                        .noticeBodyText()
                        .fixedSize(horizontal: false, vertical: true)
                }
                HStack(spacing: 8) {
                    Button(NetworkWords.settingsLabel, action: openSettings)
                        .noticePrimaryButton(first: true)
                        .accessibilityHint(NetworkWords.settingsHint)
                        .accessibilityIdentifier("clipboard-notice-settings")
                    Button(action: notNow) { Text(LocationNoticeWords.notNow).noticeButtonWords() }
                        .buttonStyle(.bordered)
                        .accessibilityIdentifier("clipboard-notice-not-now")
                }
                .controlSize(.small)
            }
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .frame(maxWidth: 480, alignment: .leading)
        .noticeBacking()
        .padding(.horizontal, 24)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier(kind == .stopped ? "clipboard-notice-stopped" : "clipboard-notice-asked")
        .turnedSlot(.clipboardStop)
    }
}

/// The notice over the session about a paste: one line, no button, gone by itself.
struct ClipboardNoticeBanner: View {
    let kind: ClipboardNotice

    var body: some View {
        HStack(alignment: .center, spacing: 12) {
            Image(systemName: kind == .failed ? "exclamationmark.triangle.fill" : "checkmark.circle.fill")
                .font(.title3)
                .foregroundStyle(kind == .failed ? Color.orange : Color.accentColor)
                .frame(width: 28)
                .accessibilityHidden(true)
            Text(ClipboardWords.notice(kind))
                .noticeTitleText()
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .frame(maxWidth: 480, alignment: .leading)
        .noticeBacking()
        .padding(.horizontal, 24)
        .accessibilityElement(children: .combine)
        .accessibilityIdentifier(kind == .failed ? "clipboard-notice-failed" : "clipboard-notice-sent")
        .turnedSlot(.clipboardNotice)
    }
}

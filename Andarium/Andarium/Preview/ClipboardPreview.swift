// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// What the Paste card's control talks to in the Simulator preview (`-screen session-clipboard-offer`): no guest
/// runs, so a tap ends the offer as the run's clipboard does, and the text the control loads is what the person is
/// told went to Android, which is what the preview UI test looks for.
@MainActor
final class PreviewClipboardPasting: ClipboardPasting {
    private weak var model: AppModel?
    private var tapNo = 0
    private var cancelLoad: (() -> Void)?

    init(model: AppModel) { self.model = model }

    func pasteControlActivated() -> Int? {
        model?.endClipboardOffer()
        tapNo += 1
        return tapNo
    }

    /// Holding the cancel holds the load, which the card's view does not, as the run's clipboard does.
    func pasteControlLoading(cancel: @escaping () -> Void) { cancelLoad = cancel }

    func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?) {
        if body == nil { model?.clipboardPasteFailed() } else { model?.clipboardPasteSent() }
    }
}

extension AppModel {
    /// The card of a copy made on this device, up and not timed: a screen of the preview holds still.
    func previewClipboardOffer() {
        clipboardOfferNumber += 1
        clipboardOffer = ClipboardOffer(id: clipboardOfferNumber, saidAt: .now)
    }

    /// The notice about the reads that leads to Settings.
    func previewClipboardSettingsNotice(_ kind: ClipboardSettingsNotice) { clipboardSettingsNotice = kind }

    /// The guided setup on the screen that `screen` names: `home-clipboard-setup` and its states.
    func previewClipboardSetup(_ screen: String) {
        var setup = ClipboardSetup()
        let text = ClipboardSetup.Look(hasStrings: true, ownWrite: false)
        let nothing = ClipboardSetup.Look(hasStrings: false, ownWrite: false, empty: true)
        func firstPaste(took: Int64) {
            setup.start(text, active: true, last: .unknown, iOSHasAsked: false)
            guard setup.paste(active: true) else { return }
            _ = setup.pasted(.init(took: took, hasText: true), iOSHasAsked: false)
        }
        switch screen {
        case "home-clipboard-setup": setup.start(text, active: true, last: .unknown, iOSHasAsked: false)
        case "home-clipboard-setup-asked": firstPaste(took: 5_000)
        case "home-clipboard-setup-settings": setup.showSettings()
        case "home-clipboard-setup-denied": setup.start(text, active: true, last: .denied, iOSHasAsked: true)
        case "home-clipboard-setup-allowed": firstPaste(took: 30)
        case "home-clipboard-setup-returned":
            setup.showSettings()
            _ = setup.openSettings()
            setup.becameActive(nothing)
        case "home-clipboard-setup-later":
            setup.start(.init(hasStrings: false, ownWrite: false), active: true, last: .unknown, iOSHasAsked: false)
        case "home-clipboard-setup-copy":
            setup.start(nothing, active: true, last: .unknown, iOSHasAsked: false)
            _ = setup.openCopyPage(active: true)
            previewClipboardCopyPage()
        default: return
        }
        clipboardSetup = setup
    }

    /// The Copy page as a run serves it; its button writes the Simulator's pasteboard.
    private func previewClipboardCopyPage() {
        let language = Bundle.main.preferredLocalizations.first ?? "en"
        let server = ClipboardCopyServer(
            page: ClipboardCopyPage.html(
                line: ClipboardWords.copyPageLine.keepingTogether, button: ClipboardWords.copyPageButton,
                language: language))
        Task {
            // The sheet that the page covers is up first.
            try? await Task.sleep(for: .seconds(1))
            guard let url = await server.start() else { return }
            clipboardCopyPageURL = url
            try? await Task.sleep(for: ClipboardCopyServer.lifetime)
            server.stop()
        }
    }
}

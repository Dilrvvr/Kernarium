// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore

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
        clipboardOffer = ClipboardOffer(id: clipboardOfferNumber)
    }

    /// The notice that this device's copies no longer go to Android by themselves.
    func previewClipboardStopNotice() { clipboardStopNoticeShowing = true }
}

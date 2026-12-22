// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The statistics capsule and the notices below it, over Android's picture on a display that does not fold, in the
/// turned layer: both hang from the person's top, whichever edge of the glass that is (`TurnedLayer`).
struct SessionHud<Stats: View, Notices: View>: View {
    @Environment(AppModel.self) private var model
    @ViewBuilder let stats: () -> Stats
    @ViewBuilder let notices: () -> Notices

    var body: some View {
        TurnedLayer(keys: model.sideKeysGlassEdge, instant: model.clipboardOffer != nil) {
            SessionHudContent(stats: stats, notices: notices)
        }
    }
}

extension SessionHud where Notices == SessionNoticesOverlay {
    init(@ViewBuilder stats: @escaping () -> Stats) {
        self.init(stats: stats, notices: { SessionNoticesOverlay() })
    }
}

private struct SessionHudContent<Stats: View, Notices: View>: View {
    @Environment(AppModel.self) private var model
    /// The turn the layer draws, not the turn Android is at: the capsule's lift is for where the glass's top is.
    @Environment(\.androidTurn) private var turn
    @ViewBuilder let stats: () -> Stats
    @ViewBuilder let notices: () -> Notices
    @State private var besidePrompt: CGFloat?

    var body: some View {
        Color.clear
            .onGeometryChange(for: CGFloat?.self) { TurnedHudPlacement.besidePromptWidth(area: $0.size) } action: {
                besidePrompt = $0
            }
            .overlay(alignment: .top) {
                if model.session.showStats {
                    stats()
                        .transition(.move(edge: .top).combined(with: .opacity))
                        .padding(.top, TurnedHudPlacement.capsuleTop(turn: turn, lift: model.hudLift(turn: turn)))
                        .allowsHitTesting(false)
                        .turnedSlot(.capsule)
                }
            }
            .overlay(alignment: .top) {
                notices()
                    .environment(\.faceIDBesidePrompt, besidePrompt)
            }
    }
}

/// Where the Paste card is drawn when it does not turn with Android (`TurnedViews.pasteCardTurns`): upright, at
/// the glass's top, outside the turned layer. The notices' column leaves it out then.
struct UprightPasteCard: View {
    @Environment(AppModel.self) private var model
    @Environment(\.androidTurn) private var turn

    var body: some View {
        if !TurnedViews.pasteCardTurns, turn != .upright, let offer = model.clipboardOffer,
            let paste = model.clipboardPaste
        {
            ClipboardOfferBanner(paste: paste, close: { model.endClipboardOffer() })
                .id(offer.id)
                .transaction { $0.animation = nil }
                .transition(.identity)
                .padding(.top, StatsPlacement.noticeTop(statsShowing: false, lift: model.hudLift))
                .frame(maxHeight: .infinity, alignment: .top)
        }
    }
}

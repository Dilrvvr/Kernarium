// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import CoreGraphics

extension AppModel {
    /// The turn the views over Android's picture draw for. Where the interface turns by itself (an iPad, a folding
    /// iPhone's inner display) the views are as the interface is, and Android's turn does not touch them. A folding
    /// iPhone's cover keeps its own plan for the pieces (`FoldSessionOverlay`), so they stay upright there, the keys'
    /// symbols with them.
    var androidTurn: AndroidTurn {
        hostDrivesGuestRotation || foldPose != .plain ? .upright : shownAndroidTurn
    }

    /// The glass edge the side keys are on, closed or open, where they are on an edge, as the layout names it (left
    /// is the leading edge, right the trailing one): the cards at the person's top keep clear of them when the edge
    /// is the person's top.
    var sideKeysGlassEdge: GlassEdge? {
        guard session.keysOnAnEdge, !keyBarShown else { return nil }
        return switch session.keysSide {
        case .left: .left
        case .right: .right
        case .bottom: nil
        }
    }

    /// Which of the notices, cards and the pill that hang over Android's picture (`SessionNoticesOverlay`) do now.
    private var noticesUp: [Bool] {
        let opening = androidApps.open.pending.map { $0.stage == .opening || $0.stage == .launching } ?? false
        return [
            networkDenialShowing != nil, graphicsNotice.isShowing, edgesNoticeShowing, guideButtonNoticeShowing,
            thermalNotice.isShowing,
            cameraNoticeShowing, opening, androidApps.open.banner != nil, locationBanner != nil,
            locationConfirmationShowing, clipboardSettingsNotice != nil, clipboardNotice != nil, clipboardOffer != nil,
            FaceIDPromptSlot.showing(self),
        ]
    }

    /// A notice, card or pill hangs over Android's picture (`SessionNoticesOverlay`).
    var noticesShowing: Bool { noticesUp.contains(true) }

    /// Each piece that can come up over Android's picture, in a fixed order: the notices above, then the reader's
    /// card and the cards of a task or a pause, which cover the whole of it.
    var piecesOverAndroid: [Bool] { noticesUp + [session.reader.card != nil, busy != nil, spacePause != nil] }

    /// How far the capsule and the notices hang below the sensor housing (`hudLift`): the housing is at the glass's
    /// top, which is the person's top only while Android is upright.
    func hudLift(turn: AndroidTurn) -> CGFloat {
        turn == .upright ? hudLift : 0
    }

    /// Android's display is turned (`AndroidTurnWatch`).
    func androidTurned(to turn: AndroidTurn) {
        turnPresenter.observe(turn)
        publishTurn()
    }

    /// A finger came down on one of Andarium's own views, or went up. The views keep the turn they were in while
    /// one is down, so that a gesture keeps the frame it began in (`AndroidTurnPresenter`).
    func ownTouchBegan() {
        turnPresenter.touchBegan()
        publishTurn()
    }

    func ownTouchEnded() {
        turnPresenter.touchEnded()
        publishTurn()
    }

    /// The application stopped getting touches (it went inactive) before they ended.
    func ownTouchesLost() {
        turnPresenter.fingersLost()
        publishTurn()
    }

    /// The run ended, or Android can no longer be asked: the views are upright.
    func androidTurnEnded() {
        turnPresenter.reset()
        publishTurn()
    }

    private func publishTurn() {
        if shownAndroidTurn != turnPresenter.shown { shownAndroidTurn = turnPresenter.shown }
    }
}

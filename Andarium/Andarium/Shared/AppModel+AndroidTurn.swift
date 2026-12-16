// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import CoreGraphics

extension AppModel {
    /// The turn the views over Android's picture draw for. Where the interface turns by itself (an iPad, a folding
    /// iPhone's inner display) the views are as the interface is, and Android's turn does not touch them.
    var androidTurn: AndroidTurn {
        hostDrivesGuestRotation ? .upright : turnPresenter.shown
    }

    /// The glass edge the side keys are on, closed or open, where they are on an edge: the cards at the person's top
    /// keep clear of them when the edge is the person's top.
    var sideKeysGlassEdge: GlassEdge? {
        guard session.keysOnAnEdge, !keyBarShown else { return nil }
        return switch session.keysSide {
        case .left: .left
        case .right: .right
        case .bottom: nil
        }
    }

    /// How far the capsule and the notices hang below the sensor housing (`hudLift`): the housing is at the glass's
    /// top, which is the person's top only while Android is upright.
    func hudLift(turn: AndroidTurn) -> CGFloat {
        turn == .upright ? hudLift : 0
    }

    /// Android's display is turned (`AndroidTurnWatch`).
    func androidTurned(to turn: AndroidTurn) {
        turnPresenter.observe(turn)
    }

    /// A finger came down on one of Andarium's own views, or went up. The views keep the turn they were in while
    /// one is down, so that a gesture keeps the frame it began in (`AndroidTurnPresenter`).
    func ownTouchBegan() { turnPresenter.touchBegan() }
    func ownTouchEnded() { turnPresenter.touchEnded() }
    /// The application stopped getting touches (it went inactive) before they ended.
    func ownTouchesLost() { turnPresenter.fingersLost() }

    /// The run ended, or Android can no longer be asked: the views are upright.
    func androidTurnEnded() { turnPresenter.reset() }
}

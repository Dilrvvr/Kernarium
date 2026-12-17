// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import AndariumCore

/// The turn of Android's screen and what the views over it take from it: the angle, the person's area inside the
/// glass, the glass's insets seen from the person, and the hold that keeps a gesture in the frame it began in.
struct AndroidTurnTests {
    @Test(arguments: [(0, AndroidTurn.upright), (1, .left), (2, .upsideDown), (3, .right)])
    func theQuarterTurnsOfTheDisplayAreTheTurn(turns: Int, turn: AndroidTurn) {
        #expect(AndroidTurn(quarterTurns: turns) == turn)
        #expect(turn.quarterTurns == turns)
    }

    @Test(arguments: [-1, 4, 7, 90])
    func anythingElseIsNoTurn(turns: Int) {
        #expect(AndroidTurn(quarterTurns: turns) == nil)
    }

    /// The angle that draws a view laid out for the person onto the glass: the person's top is the glass edge that
    /// the view's top turns to, which SwiftUI's clockwise angle names.
    @Test(arguments: [
        (AndroidTurn.upright, 0), (.left, 90), (.upsideDown, 180), (.right, -90),
    ])
    func theAngleTurnsThePersonsTopOntoTheGlass(turn: AndroidTurn, degrees: Int) {
        #expect(turn.degrees == degrees)
    }

    @Test(arguments: [
        (AndroidTurn.upright, GlassEdge.top), (.left, .right), (.upsideDown, .bottom), (.right, .left),
    ])
    func thePersonsTopIsAGlassEdge(turn: AndroidTurn, edge: GlassEdge) {
        #expect(turn.personTop == edge)
    }

    @Test func onlyAQuarterTurnIsSideways() {
        #expect(AndroidTurn.allCases.filter(\.sideways) == [.left, .right])
    }

    @Test func aSidewaysTurnSwapsTheWidthAndTheHeight() {
        #expect(AndroidTurn.upright.personSize(width: 390, height: 844) == PersonSize(width: 390, height: 844))
        #expect(AndroidTurn.upsideDown.personSize(width: 390, height: 844) == PersonSize(width: 390, height: 844))
        #expect(AndroidTurn.left.personSize(width: 390, height: 844) == PersonSize(width: 844, height: 390))
        #expect(AndroidTurn.right.personSize(width: 390, height: 844) == PersonSize(width: 844, height: 390))
    }

    /// Four different insets make each side tell: the Dynamic Island (59 at the glass's top), the home indicator
    /// (34 at its bottom), and a value on each side edge.
    private static let glass = GlassInsets(top: 59, left: 7, bottom: 34, right: 11)

    @Test func uprightTheInsetsAreTheGlasss() {
        #expect(AndroidTurn.upright.personInsets(Self.glass) == Self.glass)
    }

    @Test func turnedLeftThePersonsTopIsTheGlasssRightEdge() {
        // The person's top is the glass's right, their left the glass's top, their bottom the glass's left and their
        // right the glass's bottom.
        #expect(AndroidTurn.left.personInsets(Self.glass) == GlassInsets(top: 11, left: 59, bottom: 7, right: 34))
    }

    @Test func turnedRightThePersonsTopIsTheGlasssLeftEdge() {
        #expect(AndroidTurn.right.personInsets(Self.glass) == GlassInsets(top: 7, left: 34, bottom: 11, right: 59))
    }

    @Test func upsideDownEveryInsetIsTheOppositeOne() {
        #expect(AndroidTurn.upsideDown.personInsets(Self.glass) == GlassInsets(top: 34, left: 11, bottom: 59, right: 7))
    }

    @Test(arguments: AndroidTurn.allCases)
    func turningThePersonsAreaBackGivesTheGlassesInsetsAgain(turn: AndroidTurn) {
        // The person's insets, seen from the glass: each is the glass's own when the area is turned back.
        let person = turn.personInsets(Self.glass)
        let back = AndroidTurn(quarterTurns: (4 - turn.quarterTurns) % 4)?.personInsets(person)
        #expect(back == Self.glass)
    }

    /// Left and right are the physical edges, so a right-to-left layout does not move them.
    @Test func theInsetsNameThePhysicalEdgesAndNotTheLeadingOnes() {
        let physical = GlassInsets(top: 0, left: 5, bottom: 0, right: 0)
        // Turned left, the glass's left edge is the person's bottom whatever the layout direction.
        #expect(AndroidTurn.left.personInsets(physical).bottom == 5)
        #expect(AndroidTurn.right.personInsets(physical).bottom == 0)
    }

    @Test(arguments: [
        (AndroidTurn.left, GlassEdge.right, true), (.left, .left, false), (.right, .left, true),
        (.right, .right, false), (.upright, .left, false), (.upright, .right, false),
        (.upsideDown, .left, false), (.upsideDown, .right, false),
    ])
    func theClosedKeysLieAlongThePersonsTopOnlyOnTheEdgeThatIsTheTop(turn: AndroidTurn, keys: GlassEdge, along: Bool) {
        #expect(turn.keysLieAlongPersonTop(on: keys) == along)
    }

    @Test(arguments: [
        (AndroidTurn.left, GlassEdge.left, true), (.left, .right, false), (.right, .right, true),
        (.right, .left, false), (.upright, .left, false), (.upright, .right, false),
        (.upsideDown, .left, false), (.upsideDown, .right, false), (.upright, .bottom, true),
        (.upsideDown, .top, true),
    ])
    func theClosedKeysLieAlongThePersonsBottomOnlyOnTheEdgeAcrossFromTheTop(
        turn: AndroidTurn, keys: GlassEdge, along: Bool
    ) {
        #expect(turn.keysLieAlongPersonBottom(on: keys) == along)
    }

    @Test(arguments: [(GlassEdge.top, GlassEdge.bottom), (.left, .right), (.bottom, .top), (.right, .left)])
    func anEdgeHasItsOppositeAcrossTheGlass(edge: GlassEdge, opposite: GlassEdge) {
        #expect(edge.opposite == opposite)
    }

    /// An edge a layout names by its leading side is the glass's other physical side where the layout runs right to
    /// left; the top and the bottom are the same in both.
    @Test(arguments: [
        (GlassEdge.left, false, GlassEdge.left), (.left, true, .right), (.right, false, .right), (.right, true, .left),
        (.top, false, .top), (.top, true, .top), (.bottom, false, .bottom), (.bottom, true, .bottom),
    ])
    func anEdgeNamedByTheLayoutIsMirroredOnlyWhereTheLayoutRunsRightToLeft(
        edge: GlassEdge, rightToLeft: Bool, physical: GlassEdge
    ) {
        #expect(edge.mirrored(rightToLeft: rightToLeft) == physical)
    }

    // MARK: The hold

    /// A slide on the glass, as a drag reports it (right and down positive), and how far it goes toward the
    /// person's top: toward the glass's top upright, toward its right edge turned left, and so on.
    @Test(arguments: [
        (AndroidTurn.upright, 0.0, -10.0, 10.0), (.upright, 4.0, 0.0, 0.0), (.upright, 0.0, 10.0, -10.0),
        (.left, 10.0, 0.0, 10.0), (.left, -10.0, 0.0, -10.0), (.left, 0.0, -9.0, 0.0),
        (.right, -10.0, 0.0, 10.0), (.right, 10.0, 0.0, -10.0), (.right, 0.0, 7.0, 0.0),
        (.upsideDown, 0.0, 10.0, 10.0), (.upsideDown, 0.0, -10.0, -10.0), (.upsideDown, 6.0, 0.0, 0.0),
    ])
    func aSlideTowardThePersonsTopIsUp(turn: AndroidTurn, dx: Double, dy: Double, up: Double) {
        #expect(turn.towardPersonTop(dx: dx, dy: dy) == up)
    }

    @Test func aTurnIsShownAtOnceWhenNoFingerIsDown() {
        var presenter = AndroidTurnPresenter()
        presenter.observe(.left)
        #expect(presenter.shown == .left)
    }

    @Test func aTurnWaitsForTheFingerThatIsDown() {
        var presenter = AndroidTurnPresenter()
        presenter.touchBegan()
        presenter.observe(.right)
        #expect(presenter.shown == .upright && presenter.observed == .right && presenter.isHolding)
        presenter.touchEnded()
        #expect(presenter.shown == .right && !presenter.isHolding)
    }

    @Test func theTurnWaitsForTheLastFinger() {
        var presenter = AndroidTurnPresenter()
        presenter.touchBegan()
        presenter.touchBegan()
        presenter.observe(.left)
        presenter.touchEnded()
        #expect(presenter.shown == .upright)
        presenter.touchEnded()
        #expect(presenter.shown == .left)
    }

    @Test func twoQuickTurnsUnderOneFingerShowTheLastOne() {
        var presenter = AndroidTurnPresenter()
        presenter.touchBegan()
        presenter.observe(.left)
        presenter.observe(.upright)
        presenter.touchEnded()
        #expect(presenter.shown == .upright)
    }

    @Test func aFingerThatEndsTwiceDoesNotHoldTheNextTurn() {
        var presenter = AndroidTurnPresenter()
        presenter.touchEnded()
        presenter.touchEnded()
        presenter.observe(.left)
        #expect(presenter.shown == .left)
    }

    @Test func fingersLostAtOnceFreeTheTurn() {
        var presenter = AndroidTurnPresenter()
        presenter.touchBegan()
        presenter.observe(.right)
        presenter.fingersLost()
        #expect(presenter.shown == .right && !presenter.isHolding)
        // Nothing holds the next turn either.
        presenter.observe(.left)
        #expect(presenter.shown == .left)
    }

    @Test func theEndOfTheRunIsUprightWhateverHoldsIt() {
        var presenter = AndroidTurnPresenter()
        presenter.observe(.left)
        presenter.touchBegan()
        presenter.reset()
        #expect(presenter.shown == .upright && presenter.observed == .upright && !presenter.isHolding)
    }
}

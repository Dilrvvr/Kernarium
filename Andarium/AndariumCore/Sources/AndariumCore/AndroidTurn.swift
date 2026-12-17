// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// How Android has turned its screen on a phone whose interface stays upright, as its window manager says it
/// (`AndroidDisplayRotation`): the views Andarium draws over Android's picture turn with it. A turn is the display's
/// rotation, so a game that holds one turns the views, and a phone turn that Android ignores does not.
public enum AndroidTurn: Int, CaseIterable, Sendable {
    case upright = 0
    /// The device turned counter-clockwise: the person's top is the glass's right edge.
    case left = 1
    case upsideDown = 2
    /// The device turned clockwise: the person's top is the glass's left edge.
    case right = 3

    /// The display's rotation, 0 to 3; nil for anything else.
    public init?(quarterTurns: Int) {
        self.init(rawValue: quarterTurns)
    }

    public var quarterTurns: Int { rawValue }

    /// The angle, clockwise, that draws a view laid out for the person onto the glass.
    public var degrees: Int {
        switch self {
        case .upright: 0
        case .left: 90
        case .upsideDown: 180
        case .right: -90
        }
    }

    public var sideways: Bool { self == .left || self == .right }

    /// The glass edge that is the person's top.
    public var personTop: GlassEdge {
        switch self {
        case .upright: .top
        case .left: .right
        case .upsideDown: .bottom
        case .right: .left
        }
    }

    /// The size of the person's area inside a glass of this size: sideways, the glass's width is its height.
    public func personSize(width: Double, height: Double) -> PersonSize {
        sideways ? PersonSize(width: height, height: width) : PersonSize(width: width, height: height)
    }

    /// The glass's insets (its safe area) as the person sees them: each person's edge takes the inset of the glass
    /// edge it is turned onto.
    public func personInsets(_ glass: GlassInsets) -> GlassInsets {
        switch self {
        case .upright:
            glass
        case .left:
            GlassInsets(top: glass.right, left: glass.top, bottom: glass.left, right: glass.bottom)
        case .upsideDown:
            GlassInsets(top: glass.bottom, left: glass.right, bottom: glass.top, right: glass.left)
        case .right:
            GlassInsets(top: glass.left, left: glass.bottom, bottom: glass.right, right: glass.top)
        }
    }

    /// How far a movement on the glass goes toward the person's top, as a drag reports it (right and down
    /// positive): toward the glass's top upright, its right edge turned left, its bottom upside down and its left
    /// edge turned right.
    public func towardPersonTop(dx: Double, dy: Double) -> Double {
        switch self {
        case .upright: -dy
        case .left: dx
        case .upsideDown: dy
        case .right: -dx
        }
    }

    /// Whether the closed side keys, on the glass edge `keys`, lie along the person's top: what the views at the
    /// person's top keep clear of.
    public func keysLieAlongPersonTop(on keys: GlassEdge) -> Bool {
        personTop == keys
    }

    /// Whether the closed side keys, on the glass edge `keys`, lie along the person's bottom: what a column that
    /// grows down from the person's top keeps clear of at its foot.
    public func keysLieAlongPersonBottom(on keys: GlassEdge) -> Bool {
        personTop.opposite == keys
    }
}

/// An edge of the glass, as the person who holds the phone upright sees it: physical, so a layout that reads from
/// the right does not move it.
public enum GlassEdge: Sendable {
    case top, left, bottom, right

    /// The edge across the glass.
    public var opposite: GlassEdge {
        switch self {
        case .top: .bottom
        case .left: .right
        case .bottom: .top
        case .right: .left
        }
    }

    /// The same place in the other layout direction: an edge a layout names by its leading and trailing sides
    /// (`.left` for leading) is physically the other side where the layout runs right to left. Top and bottom stay.
    public func mirrored(rightToLeft: Bool) -> GlassEdge {
        guard rightToLeft else { return self }
        return switch self {
        case .left: .right
        case .right: .left
        case .top, .bottom: self
        }
    }
}

/// Insets on the four physical edges.
public struct GlassInsets: Equatable, Sendable {
    public var top: Double
    public var left: Double
    public var bottom: Double
    public var right: Double

    public init(top: Double = 0, left: Double = 0, bottom: Double = 0, right: Double = 0) {
        self.top = top
        self.left = left
        self.bottom = bottom
        self.right = right
    }
}

public struct PersonSize: Equatable, Sendable {
    public var width: Double
    public var height: Double

    public init(width: Double, height: Double) {
        self.width = width
        self.height = height
    }
}

/// What the views draw for: Android's turn, held while a finger is down on one of Andarium's own views so that a
/// gesture keeps the frame it began in. A finger on Android's picture does not hold it: the person is there for
/// Android's turn.
public struct AndroidTurnPresenter: Equatable, Sendable {
    /// What Android says.
    public private(set) var observed = AndroidTurn.upright
    /// What the views draw.
    public private(set) var shown = AndroidTurn.upright
    private var fingers = 0

    public init() {}

    public var isHolding: Bool { fingers > 0 }

    public mutating func observe(_ turn: AndroidTurn) {
        observed = turn
        if fingers == 0 { shown = turn }
    }

    public mutating func touchBegan() {
        fingers += 1
    }

    public mutating func touchEnded() {
        guard fingers > 0 else { return }
        fingers -= 1
        if fingers == 0 { shown = observed }
    }

    /// Every finger is gone without being counted out (the application went inactive).
    public mutating func fingersLost() {
        fingers = 0
        shown = observed
    }

    /// The run ended: nothing holds the views upright or turned.
    public mutating func reset() {
        fingers = 0
        observed = .upright
        shown = .upright
    }
}

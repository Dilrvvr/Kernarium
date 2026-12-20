// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import Testing
import UIKit

@testable import Andarium

/// The layer that turns the cards over Android's picture onto the glass: where the person's corners land for each turn,
/// inside which part of the safe area, in either layout direction, and when a turn is drawn.
@MainActor
@Suite(.serialized)
struct TurnedLayerTests {
    static let glass = CGSize(width: 390, height: 844)
    static let mark = CGSize(width: 40, height: 20)
    static let turns: [AndroidTurn] = [.upright, .left, .upsideDown, .right]

    /// A mark at the person's top-left corner and one at the bottom-right, whatever the layout direction. Each is one
    /// accessibility element of its own size.
    private struct Marks: View {
        private func mark(_ name: String) -> some View {
            Color.clear.frame(width: TurnedLayerTests.mark.width, height: TurnedLayerTests.mark.height)
                .accessibilityElement().accessibilityLabel(name)
        }

        var body: some View {
            VStack(spacing: 0) {
                HStack(spacing: 0) {
                    mark("A")
                    Spacer(minLength: 0)
                }
                Spacer(minLength: 0)
                HStack(spacing: 0) {
                    Spacer(minLength: 0)
                    mark("B")
                }
            }
            .environment(\.layoutDirection, .leftToRight)
        }
    }

    /// What the hosted layer drew: the glass frames of the marks as VoiceOver finds them, and the glass's safe area as
    /// UIKit gave it, physical edge by edge.
    private struct Drawn {
        var frames: [String: CGRect]
        /// The labels in the order VoiceOver goes through them.
        var order: [String] = []
        var insets: UIEdgeInsets
        /// The glass frames of the scroll views in the layer.
        var scrolls: [CGRect] = []
        /// For each probed glass point: whether a touch there lands in a scroll view.
        var hitsScroll: [Bool] = []
    }

    /// Hosts `root` on a glass of `Self.glass` whose safe area is the window's and a little more on every edge, with a
    /// different amount on each.
    private func draw<Root: View>(
        _ root: Root, rightToLeft: Bool = false, then later: (root: Root, after: [Duration])? = nil,
        steps: [(root: Root, wait: Duration)] = [], probes: [CGPoint] = []
    ) async throws -> [Drawn] {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let host = UIHostingController(rootView: root)
        host.additionalSafeAreaInsets = UIEdgeInsets(top: 20, left: 3, bottom: 14, right: 5)
        if rightToLeft {
            // What a right-to-left language does: the interface's direction, which SwiftUI's environment follows.
            host.traitOverrides.layoutDirection = .rightToLeft
        }
        container.addChild(host)
        let holder = UIView(frame: CGRect(origin: .zero, size: Self.glass))
        container.view.addSubview(holder)
        host.view.frame = holder.bounds
        holder.addSubview(host.view)
        host.didMove(toParent: container)
        defer {
            host.willMove(toParent: nil)
            host.view.removeFromSuperview()
            host.removeFromParent()
            holder.removeFromSuperview()
        }
        try await Task.sleep(for: .milliseconds(500))
        func look() -> Drawn {
            host.view.layoutIfNeeded()
            var found: [String: CGRect] = [:]
            var order: [String] = []
            for (label, frame) in FoldSessionHostingTests.labelled(in: host.view, relativeTo: holder) {
                found[label] = frame
                order.append(label)
            }
            var scrolls: [CGRect] = []
            func collect(_ view: UIView) {
                if view is UIScrollView { scrolls.append(view.convert(view.bounds, to: holder)) }
                for subview in view.subviews { collect(subview) }
            }
            collect(host.view)
            let hits = probes.map { point -> Bool in
                var view = host.view.hitTest(host.view.convert(point, from: holder), with: nil)
                while let current = view {
                    if current is UIScrollView { return true }
                    view = current.superview
                }
                return false
            }
            return Drawn(
                frames: found, order: order, insets: host.view.safeAreaInsets, scrolls: scrolls, hitsScroll: hits)
        }
        var drawn = [look()]
        if let later {
            host.rootView = later.root
            for wait in later.after {
                try await Task.sleep(for: wait)
                drawn.append(look())
            }
        }
        for step in steps {
            host.rootView = step.root
            try await Task.sleep(for: step.wait)
            drawn.append(look())
        }
        return drawn
    }

    private func draw<Root: View>(_ root: Root, rightToLeft: Bool = false, probes: [CGPoint] = []) async throws
        -> Drawn
    {
        try #require(await draw(root, rightToLeft: rightToLeft, then: nil, probes: probes).first)
    }

    private func layer(_ turn: AndroidTurn, instant: Bool = false, halfFade: Double = 0.15) -> some View {
        TurnedLayer(instant: instant, halfFade: halfFade) { Marks() }.environment(\.androidTurn, turn)
    }

    /// Where the person's top-left corner mark (A) and bottom-right one (B) lie on the glass, from the glass's insets:
    /// a quarter turn puts the person's top on the glass's right edge (`left`) or its left edge (`right`), a half turn
    /// puts it at the bottom. The marks are 40 x 20 for the person and 20 x 40 on the glass in a quarter turn.
    private func expected(_ turn: AndroidTurn, _ inset: UIEdgeInsets) -> (a: CGPoint, b: CGPoint) {
        let w = Self.glass.width
        let h = Self.glass.height
        switch turn {
        case .upright:
            return (CGPoint(x: inset.left, y: inset.top), CGPoint(x: w - inset.right - 40, y: h - inset.bottom - 20))
        case .left:
            return (CGPoint(x: w - inset.right - 20, y: inset.top), CGPoint(x: inset.left, y: h - inset.bottom - 40))
        case .upsideDown:
            return (CGPoint(x: w - inset.right - 40, y: h - inset.bottom - 20), CGPoint(x: inset.left, y: inset.top))
        case .right:
            return (CGPoint(x: inset.left, y: h - inset.bottom - 40), CGPoint(x: w - inset.right - 20, y: inset.top))
        }
    }

    @Test(arguments: turns)
    func eachTurnPutsThePersonsCornersOnTheGlassInsideItsSafeArea(_ turn: AndroidTurn) async throws {
        let drawn = try await draw(layer(turn))
        let want = expected(turn, drawn.insets)
        let a = try #require(drawn.frames["A"], "no A among \(drawn.frames.keys)")
        let b = try #require(drawn.frames["B"], "no B among \(drawn.frames.keys)")
        #expect(
            drawn.insets.top >= 20 && drawn.insets.bottom >= 14 && drawn.insets.left >= 3 && drawn.insets.right >= 5)
        #expect(abs(a.minX - want.a.x) < 1.5 && abs(a.minY - want.a.y) < 1.5, "\(turn): A is at \(a), not \(want.a)")
        #expect(abs(b.minX - want.b.x) < 1.5 && abs(b.minY - want.b.y) < 1.5, "\(turn): B is at \(b), not \(want.b)")
        let sideways = turn == .left || turn == .right
        #expect(abs(a.width - (sideways ? Self.mark.height : Self.mark.width)) < 1.5, "\(turn): A is \(a)")
    }

    @Test(arguments: turns)
    func theGlassesInsetsAreTheSameWhateverTheLayoutDirection(_ turn: AndroidTurn) async throws {
        // In a right-to-left language the glass's leading edge is its right: the same physical insets arrive as
        // leading and trailing swapped, and the marks lie where they did.
        let leftToRight = try await draw(layer(turn))
        let rightToLeft = try await draw(layer(turn), rightToLeft: true)
        #expect(leftToRight.insets == rightToLeft.insets)
        let want = expected(turn, rightToLeft.insets)
        let a = try #require(rightToLeft.frames["A"])
        let b = try #require(rightToLeft.frames["B"])
        #expect(abs(a.minX - want.a.x) < 1.5 && abs(a.minY - want.a.y) < 1.5, "\(turn), right to left: A is at \(a)")
        #expect(abs(b.minX - want.b.x) < 1.5 && abs(b.minY - want.b.y) < 1.5, "\(turn), right to left: B is at \(b)")
    }

    /// The first piece's place at the person's top is the pieces' own (`TurnedHudPlacement`): the layer leaves the
    /// person's top to them, with the keys on that edge or not.
    @Test(arguments: [(AndroidTurn.left, GlassEdge.right), (.right, .left)], [false, true])
    func aLayerAddsNothingAtThePersonsTopWhereTheClosedKeysLieAlongIt(
        _ cases: (AndroidTurn, GlassEdge), rightToLeft: Bool
    ) async throws {
        let (turn, edge) = cases
        // The layout names an edge by its leading side: where it runs right to left the same name is the other edge.
        let named = edge.mirrored(rightToLeft: rightToLeft)
        let free = try #require(try await draw(layer(turn), rightToLeft: rightToLeft).frames["A"])
        let keyed = try #require(
            try await draw(
                TurnedLayer(keys: named) { Marks() }.environment(\.androidTurn, turn), rightToLeft: rightToLeft
            )
            .frames["A"])
        #expect(abs(free.minX - keyed.minX) < 1.5 && abs(free.maxX - keyed.maxX) < 1.5, "\(turn): \(free), \(keyed)")
    }

    /// The keys on the edge the layout names by its trailing side (`.right`, the default) are on the glass's left edge
    /// where the layout runs right to left, and the column ends above them there when that is the person's bottom.
    @Test func theKeysEdgeIsTheLayoutsAndTheFootsRoomFollowsItWhereTheLayoutRunsRightToLeft() async throws {
        let room = TurnedHudPlacement.keysAtFoot
        func layer(keys: GlassEdge?) -> some View {
            // Turned left, the person's bottom is the glass's left edge.
            TurnedLayer(keys: keys) { Marks() }.environment(\.androidTurn, .left)
        }
        let free = try #require(try await draw(layer(keys: nil), rightToLeft: true).frames["B"])
        let trailing = try #require(try await draw(layer(keys: .right), rightToLeft: true).frames["B"])
        let leading = try #require(try await draw(layer(keys: .left), rightToLeft: true).frames["B"])
        #expect(abs(trailing.minX - free.minX - room) < 1.5, "trailing keys are on the glass's left: \(trailing)")
        #expect(abs(leading.minX - free.minX) < 1.5, "leading keys are on the glass's right edge: \(leading)")
        // Left to right, the same names are the physical edges.
        let right = try #require(try await draw(layer(keys: .right)).frames["B"])
        let left = try #require(try await draw(layer(keys: .left)).frames["B"])
        let plain = try #require(try await draw(layer(keys: nil)).frames["B"])
        #expect(abs(right.minX - plain.minX) < 1.5)
        #expect(abs(left.minX - plain.minX - room) < 1.5)
    }

    /// A column that grows down from the person's top ends above keys that lie along the person's bottom, which
    /// is the glass's right edge turned right and its left edge turned left.
    @Test(arguments: [(AndroidTurn.right, GlassEdge.right), (.left, .left)])
    func aLayerEndsAboveTheClosedKeysWhereTheyLieAlongThePersonsBottom(turn: AndroidTurn, keys: GlassEdge) async throws
    {
        let clear = TurnedHudPlacement.keysAtFoot
        let free = try #require(
            try await draw(TurnedLayer { Marks() }.environment(\.androidTurn, turn)).frames["B"])
        let keyed = try #require(
            try await draw(TurnedLayer(keys: keys) { Marks() }.environment(\.androidTurn, turn)).frames["B"])
        // B is the person's bottom-right mark.
        let moved = turn == .right ? free.maxX - keyed.maxX : keyed.minX - free.minX
        #expect(abs(moved - clear) < 1.5, "\(turn): free \(free), keyed \(keyed), clearance \(clear)")
        #expect(abs(moved - 20) < 1.5, "the room is the keys' glass and 8 points: \(moved)")
        // Keys on the other edge are no hindrance at the bottom.
        let apart = try #require(
            try await draw(TurnedLayer(keys: keys.opposite) { Marks() }.environment(\.androidTurn, turn)).frames["B"])
        #expect(abs(apart.minX - free.minX) < 1.5 && abs(apart.maxX - free.maxX) < 1.5, "\(turn): \(apart)")
    }

    // MARK: The column's scroll form

    /// Cards too tall together for the person's height when Android is turned, in the notices' column.
    private struct TallColumn: View {
        var keys: GlassEdge?
        /// How wide a card may grow: the notices' width, or more where a card sets none of its own.
        var cardMaxWidth = NoticeBacking.cardWidth
        var body: some View {
            TurnedLayer(keys: keys) {
                NoticeColumn {
                    VStack(spacing: 8) {
                        ForEach(0..<8, id: \.self) { number in
                            Color.blue.frame(height: 90).frame(maxWidth: cardMaxWidth).noticeBacking()
                                .padding(.horizontal, NoticeColumn<EmptyView>.inset)
                                .accessibilityElement().accessibilityLabel("card \(number)")
                        }
                    }
                }
            }
        }
    }

    @Test(arguments: [AndroidTurn.left, .right])
    func theScrollFormKeepsTheColumnsWidthAndLeavesTheRestOfAndroidsPictureTouchable(_ turn: AndroidTurn) async throws {
        // On the glass the person's width runs down the screen: the column is centred along it, and a touch near the
        // top or the bottom of the screen, beside the column, is Android's.
        let w = Self.glass.width
        let h = Self.glass.height
        let probes = [CGPoint(x: w / 2, y: 60), CGPoint(x: w / 2, y: h - 60), CGPoint(x: w / 2, y: h / 2)]
        let drawn = try await draw(TallColumn().environment(\.androidTurn, turn), probes: probes)
        let scroll = try #require(drawn.scrolls.first, "no scroll view: the cards fit in \(drawn.frames)")
        #expect(drawn.scrolls.count == 1)
        #expect(
            scroll.height <= NoticeColumn<EmptyView>.scrollWidth + 1,
            "\(turn): the scroll view is \(scroll.height) wide for the person, the column \(NoticeColumn<EmptyView>.scrollWidth)"
        )
        let middle = (drawn.insets.top + h - drawn.insets.bottom) / 2
        #expect(abs(scroll.midY - middle) < 1.5, "\(turn): the scroll view is centred in the safe area: \(scroll)")
        #expect(
            drawn.hitsScroll == [false, false, true], "\(turn): touches land in the scroll view: \(drawn.hitsScroll)")
    }

    @Test(arguments: [AndroidTurn.left, .right])
    func theScrollFormIsNoWiderThanTheColumnWhateverWidthTheCardsAsk(_ turn: AndroidTurn) async throws {
        let drawn = try await draw(TallColumn(cardMaxWidth: .infinity).environment(\.androidTurn, turn))
        let scroll = try #require(drawn.scrolls.first, "no scroll view: the cards fit in \(drawn.frames)")
        #expect(
            scroll.height <= NoticeColumn<EmptyView>.scrollWidth + 1,
            "\(turn): the scroll view is \(scroll.height) wide for the person, the column \(NoticeColumn<EmptyView>.scrollWidth)"
        )
    }

    @Test(arguments: [(AndroidTurn.right, GlassEdge.right), (.left, .left)])
    func theScrollFormStaysClearOfKeysAlongThePersonsBottom(turn: AndroidTurn, keys: GlassEdge) async throws {
        let free = try #require(try await draw(TallColumn().environment(\.androidTurn, turn)).scrolls.first)
        let keyed = try #require(try await draw(TallColumn(keys: keys).environment(\.androidTurn, turn)).scrolls.first)
        let clear = TurnedHudPlacement.keysAtFoot
        let moved = turn == .right ? free.maxX - keyed.maxX : keyed.minX - free.minX
        #expect(abs(moved - clear) < 1.5, "\(turn): free \(free), keyed \(keyed)")
    }

    // MARK: The turn in two moves

    /// The layer goes upright to `left` with each half of the fade a second long: where A is after 0.4 s and after
    /// the turn is over.
    private func switching(instant: Bool) async throws -> (early: Drawn, late: Drawn) {
        let drawn = try await draw(
            layer(.upright, instant: instant, halfFade: 1.0),
            then: (
                layer(.left, instant: instant, halfFade: 1.0),
                [.milliseconds(400), .milliseconds(2600)]
            ))
        return (drawn[1], drawn[2])
    }

    @Test func aTurnFadesOutThenTakesItsPlaceThenFadesIn() async throws {
        let drawn = try await switching(instant: false)
        let upright = expected(.upright, drawn.early.insets).a
        let left = expected(.left, drawn.late.insets).a
        // Halfway through its fade out the layer is hidden from VoiceOver, and where it is seen it is not yet where it
        // is going.
        if let early = drawn.early.frames["A"] {
            #expect(
                abs(early.minX - upright.x) < 1.5 && abs(early.minY - upright.y) < 1.5,
                "the card moved at once: \(early)")
        }
        let late = try #require(drawn.late.frames["A"])
        #expect(
            abs(late.minX - left.x) < 1.5 && abs(late.minY - left.y) < 1.5, "the card never took its place: \(late)")
    }

    @Test func aTurnIsAtItsPlaceAtOnceWhileAPasteCardIsUp() async throws {
        let drawn = try await switching(instant: true)
        let left = expected(.left, drawn.early.insets).a
        let early = try #require(
            drawn.early.frames["A"], "the card was hidden: a control that fades is not pasted from")
        #expect(abs(early.minX - left.x) < 1.5 && abs(early.minY - left.y) < 1.5, "the card waited: \(early)")
    }

    @Test func aTurnTakenBackBeforeItsFadeEndsLeavesTheLayerSeen() async throws {
        // Upright to left and, a third of the way through the fade out, back: the layer must not stay hidden.
        let drawn = try await draw(
            layer(.upright, halfFade: 1.0),
            steps: [
                (layer(.left, halfFade: 1.0), .milliseconds(300)),
                (layer(.upright, halfFade: 1.0), .milliseconds(2400)),
            ])
        let last = try #require(drawn.last)
        let upright = expected(.upright, last.insets).a
        let a = try #require(last.frames["A"], "the layer stayed faded out")
        #expect(abs(a.minX - upright.x) < 1.5 && abs(a.minY - upright.y) < 1.5, "A is at \(a)")
    }

    /// The layer over a stand-in for the closed keys, which sits at the glass's top left corner: where the person's
    /// top is another edge, the keys' position would put them first if the layer did not take priority.
    private struct OverTheKeys: View {
        let turn: AndroidTurn
        var body: some View {
            ZStack(alignment: .topLeading) {
                TurnedLayer { Marks() }.environment(\.androidTurn, turn)
                Color.clear.frame(width: 30, height: 30).accessibilityElement().accessibilityLabel("K")
            }
        }
    }

    @Test(arguments: [AndroidTurn.left, .upsideDown])
    func aTurnedLayerIsReadBeforeTheKeys(_ turn: AndroidTurn) async throws {
        let drawn = try await draw(OverTheKeys(turn: turn))
        let keys = try #require(drawn.order.firstIndex(of: "K"), "no keys among \(drawn.order)")
        let a = try #require(drawn.order.firstIndex(of: "A"), "no A among \(drawn.order)")
        let b = try #require(drawn.order.firstIndex(of: "B"), "no B among \(drawn.order)")
        #expect(a < keys && b < keys, "\(turn): VoiceOver reads \(drawn.order)")
    }
}

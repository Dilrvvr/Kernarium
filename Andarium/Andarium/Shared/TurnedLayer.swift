// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

extension EnvironmentValues {
    /// How Android has turned its screen (`AppModel.androidTurn`). The interface of an iPhone stays upright, so a
    /// view over Android's picture turns by it: the turned layer does it for a card, and a key turns its symbol.
    @Entry var androidTurn: AndroidTurn = .upright
    /// The room a turned layer has for its content, as the person sees it (`TurnedLayer`).
    @Entry var turnedRoom: CGSize = .zero
    /// Whether the pieces of a turned layer without a box of its own are read after the keys (`TurnedLayer.boxed`).
    @Entry var turnedPiecesFollowKeys = false
}

extension EdgeInsets {
    /// The size of what these insets surround, inside `size`.
    func grown(_ size: CGSize) -> CGSize {
        CGSize(width: size.width + leading + trailing, height: size.height + top + bottom)
    }
}

extension AndroidTurn {
    /// The angle that turns a view laid out for the person onto the glass.
    var angle: Angle { .degrees(Double(degrees)) }

    /// The angle `rotationEffect` takes to do it in `direction`: SwiftUI turns a view the other way round where the
    /// layout runs right to left, as its horizontal axis is mirrored there.
    func angle(in direction: LayoutDirection) -> Angle {
        .degrees(Double(degrees) * (direction == .rightToLeft ? -1 : 1))
    }

    /// The glass's safe area as padding for a view laid out for the person: `personInsets` on the physical edges,
    /// and back into the layout direction's leading and trailing.
    func personPadding(_ glass: EdgeInsets, layoutDirection: LayoutDirection) -> EdgeInsets {
        let rightToLeft = layoutDirection == .rightToLeft
        let person = personInsets(
            GlassInsets(
                top: glass.top, left: rightToLeft ? glass.trailing : glass.leading, bottom: glass.bottom,
                right: rightToLeft ? glass.leading : glass.trailing))
        return EdgeInsets(
            top: person.top, leading: rightToLeft ? person.right : person.left, bottom: person.bottom,
            trailing: rightToLeft ? person.left : person.right)
    }
}

/// Which views over Android's picture turn with it. One place decides, for the views whose turning is a risk.
enum TurnedViews {
    /// The Paste card turns with the other cards. iOS pastes without asking only from an opaque control that nothing
    /// covers; a turned control is that in the Simulator, and a real iPhone may think otherwise. Where it does,
    /// this is false, and the card alone stays upright (`SessionNoticesOverlay`, `SessionView`).
    @MainActor static var pasteCardTurns = true
}

/// The statistics capsule and the cards over Android's picture, laid out for the person and turned onto the glass
/// with Android: the layer is the glass, its content is the person's area (the glass's width and height swapped
/// when Android is sideways, inside the safe area as the person sees it), and a quarter turn or a half turn puts
/// it onto the glass. Hit testing follows the turn.
///
/// A turn is drawn in two moves: the layer fades out where it was, takes its new place, and fades in, 0.3 s in
/// all. The content stays one instance, so a card's timers, its scroll place and the controls on it are untouched.
/// While a Paste card is up (`instant`) the new place comes at once: iOS pastes without asking only from a control
/// that is opaque and uncovered when it is tapped (`ClipboardOfferBanner`).
struct TurnedLayer<Content: View>: View {
    /// What Android's turn is (the environment's); the layer draws it in its own time.
    @Environment(\.androidTurn) private var turn
    @Environment(\.layoutDirection) private var layoutDirection
    /// The edge the closed side keys are on, where they are, as the layout names it (`.left` is the leading side, as
    /// `SessionState.keysEdge` says it): a column that grows down from the top ends above them when it is the
    /// person's bottom (`TurnedHudPlacement.keysAtFoot`). The first piece at the person's top is as near the edge
    /// with the keys there as without them (`TurnedHudPlacement.sidewaysFirstPiece`).
    var keys: GlassEdge?
    var alignment: Alignment = .top
    /// The content takes the person's safe area as padding.
    var insetted = true
    var instant = false
    /// Whether VoiceOver has the layer as one box around its pieces. iOS 26 answers a finger anywhere in a box with the
    /// box, though nothing of the layer is there: where the screen under the layer takes touches between and beside the
    /// pieces, each piece is a box of its own beside that screen's views, and its place in the order is its
    /// `turnedSlot`'s alone.
    var boxed = true
    /// Each half of a turn's fade, in seconds: 0.3 s in all.
    var halfFade = 0.15
    @ViewBuilder let content: () -> Content

    /// The turn on the glass; nil until the first turn after the layer appeared.
    @State private var drawn: AndroidTurn?
    @State private var visible = true

    var body: some View {
        let shown = drawn ?? turn
        // The reader keeps to the safe area, and says how much it keeps out: the glass is the safe area and its insets,
        // and the person's area is the glass turned. (A reader that ignored the safe area would be told none.)
        GeometryReader { geo in
            let glass = geo.safeAreaInsets.grown(geo.size)
            let person = shown.personSize(width: glass.width, height: glass.height)
            let insets =
                insetted ? shown.personPadding(geo.safeAreaInsets, layoutDirection: layoutDirection) : EdgeInsets()
            // The keys' edge is the layout's; the glass's is physical.
            let keysOnGlass = keys.map { $0.mirrored(rightToLeft: layoutDirection == .rightToLeft) }
            let footClearance =
                keysOnGlass.map { shown.keysLieAlongPersonBottom(on: $0) } == true ? TurnedHudPlacement.keysAtFoot : 0
            // Places are the reader's own: its origin is the safe area's top corner on the leading side, and its
            // horizontal axis runs from there (toward the left in a right-to-left layout).
            content()
                .environment(\.androidTurn, shown)
                .environment(
                    \.turnedRoom,
                    CGSize(
                        width: max(person.width - insets.leading - insets.trailing, 0),
                        height: max(person.height - insets.top - insets.bottom - footClearance, 0))
                )
                .padding(.top, insets.top)
                .padding(.leading, insets.leading)
                .padding(.trailing, insets.trailing)
                .padding(.bottom, insets.bottom + footClearance)
                .frame(width: person.width, height: person.height, alignment: alignment)
                .rotationEffect(shown.angle(in: layoutDirection))
                .position(x: glass.width / 2 - geo.safeAreaInsets.leading, y: glass.height / 2 - geo.safeAreaInsets.top)
        }
        .opacity(visible ? 1 : 0)
        .modifier(TurnedLayerReading(boxed: boxed, turned: shown != .upright))
        .task(id: turn) { await follow(turn) }
    }

    private func follow(_ target: AndroidTurn) async {
        let place = { (to: AndroidTurn) in
            var transaction = Transaction()
            transaction.disablesAnimations = true
            withTransaction(transaction) { drawn = to }
        }
        // The first turn the layer sees is the one it appears in: it is drawn as it is.
        guard let current = drawn else {
            place(target)
            return
        }
        if current == target {
            if !visible { withAnimation(.easeIn(duration: halfFade)) { visible = true } }
            return
        }
        if instant {
            place(target)
            visible = true
            return
        }
        withAnimation(.easeOut(duration: halfFade)) { visible = false }
        do { try await Task.sleep(for: .seconds(halfFade)) } catch { return }
        place(target)
        withAnimation(.easeIn(duration: halfFade)) { visible = true }
    }
}

/// The turned layer's place in VoiceOver's order: before the keys while Android is turned.
private struct TurnedLayerReading: ViewModifier {
    let boxed: Bool
    let turned: Bool

    func body(content: Content) -> some View {
        if boxed {
            // The tree orders the layer's pieces by their ranks (`TurnedSlot`, `TurnedReadingRank`) only where they are
            // above the layer's own priority, and a priority on a view that is no element of its own is every
            // element's under it.
            content
                .accessibilityElement(children: .contain)
                .accessibilitySortPriority(turned ? 1 : 0)
        } else {
            content.environment(\.turnedPiecesFollowKeys, !turned)
        }
    }
}

/// The ranks of a card's parts in VoiceOver's order: the title, the line, the card's first button, its other
/// buttons, the close. The accessibility tree follows glass positions, which a turned card reverses, and a close in a
/// card's corner reads before its words; the ranks give the order the person reads in, whichever way Android is turned.
/// The tree orders a container's children by their priorities only where they are above the container's own, so a
/// card's parts rank above every slot (`TurnedSlot`), as the slots rank above the layer.
enum TurnedReadingRank {
    private static let above = Double(TurnedSlot.allCases.count + 1)

    static let title = above + 4
    static let line = above + 3
    /// The button that comes first on the card: its main button, or the Paste control.
    static let primary = above + 2
    static let button = above + 1
    static let close = above + 0.5
}

/// The places of the pieces over Android's picture, in the order the person sees them from the top: the statistics
/// capsule, then the notices' column from its top. A piece of a later place is read after.
enum TurnedSlot: Int, CaseIterable {
    case capsule, faceID, paste, appOpenPill, appOpenFailure, network, graphics, edges, guideButton, thermal, camera,
        location, locationOn, clipboardStop, clipboardNotice

    /// Above the layer's own priority and below every rank of `TurnedReadingRank`.
    var rank: Double { Double(Self.allCases.count - rawValue + 1) }

    /// The same order after the display and the keys, whose priority is 0.
    var rankAfterKeys: Double { rank / 100 - 1 }

    /// The message bar's rank while Android is turned: the bar lies over the pieces, so a finger must find it first.
    static var barOverPieces: Double { Double(allCases.count + 2) }
}

extension View {
    /// A part of a card, read in the place `TurnedReadingRank` gives it.
    func turnedReadingOrder(_ rank: Double) -> some View { accessibilitySortPriority(rank) }

    /// A card or the capsule in its place of the column: VoiceOver reads the pieces in the person's order from the
    /// top while Android is turned, where the glass's positions would put the lower or the further ones first. Put it
    /// on the card's container, last.
    func turnedSlot(_ slot: TurnedSlot) -> some View { modifier(TurnedSlotReading(slot: slot)) }
}

private struct TurnedSlotReading: ViewModifier {
    let slot: TurnedSlot
    @Environment(\.turnedPiecesFollowKeys) private var followsKeys

    func body(content: Content) -> some View {
        content.turnedReadingOrder(followsKeys ? slot.rankAfterKeys : slot.rank)
    }
}

/// A key's symbol, turned with Android while the key stays where it is: a turn of the person's hand does not move
/// the keys under it, and the symbols read upright.
struct TurnedGlyph: ViewModifier {
    @Environment(\.androidTurn) private var turn
    @Environment(\.layoutDirection) private var layoutDirection
    @Environment(\.accessibilityReduceMotion) private var reduceMotion

    func body(content: Content) -> some View {
        content
            .rotationEffect(turn.angle(in: layoutDirection))
            // Under Reduce Motion the symbol changes without spinning.
            .animation(Self.animation(reduceMotion: reduceMotion), value: turn)
    }

    static func animation(reduceMotion: Bool) -> Animation? { reduceMotion ? nil : .snappy }
}

extension View {
    func turnedGlyph() -> some View { modifier(TurnedGlyph()) }
}

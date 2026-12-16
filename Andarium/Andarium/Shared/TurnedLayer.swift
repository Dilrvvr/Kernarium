// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

extension EnvironmentValues {
    /// How Android has turned its screen (`AppModel.androidTurn`). The interface of an iPhone stays upright, so a
    /// view over Android's picture turns by it: the turned layer does it for a card, and a key turns its symbol.
    @Entry var androidTurn: AndroidTurn = .upright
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
    /// The glass edge the closed side keys are on, where they are: the cards keep clear of them when it is the
    /// person's top.
    var keys: GlassEdge?
    var alignment: Alignment = .top
    /// The content takes the person's safe area as padding.
    var insetted = true
    var instant = false
    /// Each half of a turn's fade, in seconds: 0.3 s in all.
    var halfFade = 0.15
    @ViewBuilder let content: () -> Content

    /// The turn on the glass; nil until the first turn after the layer appeared.
    @State private var drawn: AndroidTurn?
    @State private var visible = true

    /// What the person's top keeps clear: the closed keys' touch frame and a little more.
    static var keysClearance: CGFloat { ClosedKeysPlacement.size.width + 8 }

    var body: some View {
        let shown = drawn ?? turn
        // The reader keeps to the safe area, and says how much it keeps out: the glass is the safe area and its insets,
        // and the person's area is the glass turned. (A reader that ignored the safe area would be told none.)
        GeometryReader { geo in
            let glass = geo.safeAreaInsets.grown(geo.size)
            let person = shown.personSize(width: glass.width, height: glass.height)
            let insets =
                insetted ? shown.personPadding(geo.safeAreaInsets, layoutDirection: layoutDirection) : EdgeInsets()
            let clearance = keys.map { shown.keysLieAlongPersonTop(on: $0) } == true ? Self.keysClearance : 0
            // Places are the reader's own: its origin is the safe area's top corner on the leading side, and its
            // horizontal axis runs from there (toward the left in a right-to-left layout).
            content()
                .environment(\.androidTurn, shown)
                .padding(.top, insets.top + clearance)
                .padding(.leading, insets.leading)
                .padding(.trailing, insets.trailing)
                .padding(.bottom, insets.bottom)
                .frame(width: person.width, height: person.height, alignment: alignment)
                .rotationEffect(shown.angle(in: layoutDirection))
                .position(x: glass.width / 2 - geo.safeAreaInsets.leading, y: glass.height / 2 - geo.safeAreaInsets.top)
        }
        .opacity(visible ? 1 : 0)
        // VoiceOver reads the layer before the keys, as the notices are before them on an upright phone.
        .accessibilitySortPriority(shown == .upright ? 0 : 1)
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

/// The ranks of a card's parts while Android is turned: the title, the line, the buttons, the close.
enum TurnedReadingRank {
    static let title = 4.0
    static let line = 3.0
    static let control = 2.0
    static let button = 1.0
    static let close = 0.5
}

/// While Android is turned, VoiceOver reads a card's title, its line, then its buttons: the order the accessibility
/// tree gives follows glass positions, which a turned card reverses. Upright it keeps today's order.
struct TurnedReadingOrder: ViewModifier {
    let rank: Double
    @Environment(\.androidTurn) private var turn

    func body(content: Content) -> some View {
        content.accessibilitySortPriority(turn == .upright ? 0 : rank)
    }
}

extension View {
    /// A button or control of a card, read after its words while Android is turned.
    func turnedReadingOrder(_ rank: Double) -> some View { modifier(TurnedReadingOrder(rank: rank)) }
}

/// A key's symbol, turned with Android while the key stays where it is: a turn of the person's hand does not move
/// the keys under it, and the symbols read upright.
struct TurnedGlyph: ViewModifier {
    @Environment(\.androidTurn) private var turn
    @Environment(\.layoutDirection) private var layoutDirection

    func body(content: Content) -> some View {
        content
            .rotationEffect(turn.angle(in: layoutDirection))
            .animation(.snappy, value: turn)
    }
}

extension View {
    func turnedGlyph() -> some View { modifier(TurnedGlyph()) }
}

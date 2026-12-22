// SPDX-License-Identifier: GPL-2.0-or-later

import SwiftUI
import UIKit

/// The application's cards, keys and message bar that take their own touches over Android's picture, for VoiceOver
/// would find Android's screen under a finger on them, and give their touches to Android while its screen reader is on
/// (`AppModel.touchCovers`).
///
/// A view is in the list while it is on screen (`View.takesTouchesFromAndroid`), and is asked where it is each time
/// somebody wants to know. It reports no move of its own: SwiftUI drops a view's third change within one frame, of a
/// preference as of `onGeometryChange` and `onChange`, and a place lost that way stays wrong until the view moves
/// again. Nor is anything drawn or laid out anew because a card or the side keys move.
@MainActor
final class TouchCovers {
    /// The order the places are given in, whichever view came first.
    enum Kind: Int {
        case card, sideKeys, messageBar
    }

    private var views: [(id: UUID, kind: Kind, places: @MainActor () -> [CGRect])] = []

    /// Where the views are now, in the window's coordinates.
    var places: [CGRect] { views.flatMap { $0.places() } }

    func add(_ id: UUID, _ kind: Kind, places: @escaping @MainActor () -> [CGRect]) {
        remove(id)
        let index = views.firstIndex { $0.kind.rawValue > kind.rawValue } ?? views.endIndex
        views.insert((id, kind, places), at: index)
    }

    func remove(_ id: UUID) {
        views.removeAll { $0.id == id }
    }
}

extension EnvironmentValues {
    /// Where the views over Android's picture say that they take their own touches; nil for views that are over none.
    @Entry var touchCovers: TouchCovers?
}

private struct TakesTouchesFromAndroid: ViewModifier {
    let kind: TouchCovers.Kind
    let covered: @MainActor (CGRect) -> [CGRect]
    @Environment(\.touchCovers) private var covers
    @State private var id = UUID()

    func body(content: Content) -> some View {
        content.background {
            GeometryReader { proxy in
                // The proxy answers with the view's place at the moment it is asked, also long after this ran.
                Color.clear
                    .onAppear { [covers, id, kind, covered] in
                        covers?.add(id, kind) {
                            // Empty for a view that is gone.
                            let frame = proxy.frame(in: .global)
                            return frame.isEmpty ? [] : covered(frame)
                        }
                    }
                    .onDisappear { [covers, id] in covers?.remove(id) }
            }
        }
    }
}

/// What the notices over Android's screen are drawn on, and in. A notice's
/// words are read over a screen the person cannot choose, and glass shows
/// whatever Android draws behind it: over a light screen in dark mode the
/// heat notice's title measured 2.0:1 and its lines 2.4:1. A notice is
/// therefore an opaque card (the colour of the app's other cards, with no
/// glass under it) and the line under its title is a darker grey than the
/// system's secondary one. The network, graphics memory, heat, camera,
/// location and app opening notices, the failed-open banner and the card that
/// says Android is paused for want of space share this, and so do the two
/// cards over a running session, the one that asks about Android's screen
/// reader and the one that covers the screens while a task runs, and so may
/// any notice that follows them (`View.noticeBacking`). Glass stays on the
/// side keys and the statistics capsule, which carry no sentence to read.
enum NoticeBacking {
    /// The corner radius of a notice that is a card; the capsule is a capsule.
    static let cornerRadius: CGFloat = 22

    /// The edge of the card: a hairline, and a thicker one while Increase
    /// Contrast is on, where the card's colour sits near the colour behind it.
    static let hairline: CGFloat = 0.5
    static let increasedContrastEdge: CGFloat = 1

    static func edgeWidth(contrast: ColorSchemeContrast) -> CGFloat {
        contrast == .increased ? increasedContrastEdge : hairline
    }

    /// The soft shadow under the card's shape (not under its words).
    static let shadowOpacity: Double = 0.18
    static let shadowRadius: CGFloat = 6
    static let shadowOffset: CGFloat = 2

    /// How far the shadow reaches past the card on any side: the room a view
    /// that clips (a scroll view) leaves around the cards it holds.
    static var shadowRoom: CGFloat { shadowRadius + shadowOffset }

    /// The width of a notice, the heat and camera notices (their own 640) aside.
    static let cardWidth: CGFloat = 480

    /// The line under a title is the text colour at this share, which is the
    /// text message bar's second rank: the system's secondary colour measured
    /// 2.9-3.5:1 on a light card. Increase Contrast raises the share.
    static let secondaryShare: CGFloat = 0.62
    static let secondaryShareIncreasedContrast: CGFloat = 0.75

    static func bodyShare(contrast: ColorSchemeContrast) -> CGFloat {
        contrast == .increased ? secondaryShareIncreasedContrast : secondaryShare
    }

    /// The words on a bordered button: a deeper shade of the accent than the
    /// system's, which is 3.3:1 (dark) and 3.9:1 (light) on the button's own
    /// tinted fill. Lighter teal in dark mode, deeper in light mode; the
    /// system's fill stays. The colour is the asset catalog's, beside the
    /// accent it is a shade of.
    static let buttonWords = UIColor(named: "NoticeButtonWords") ?? .tintColor

    /// The fill of a prominent button in dark mode, whose words are white:
    /// the accent's light-mode shade. The accent of dark mode is 3.7:1 under
    /// white words (2.4:1 with Increase Contrast); this is 5.0:1 in both.
    /// Light mode keeps the system's fill, which is 5.0:1 (7.0:1 with
    /// Increase Contrast).
    static let prominentFill = UIColor { traits in
        let light = traits.modifyingTraits { $0.userInterfaceStyle = .light }
        return (UIColor(named: "AccentColor") ?? .tintColor).resolvedColor(with: light)
    }

    /// A bordered button's fill on a card, the accent thinned over the card's
    /// colour, as one opaque colour: for the Paste control, which takes colours
    /// and no button style, and which iOS refuses when they are see-through.
    static let borderedFill = UIColor { traits in
        let share: CGFloat = traits.userInterfaceStyle == .dark ? 0.25 : 0.18
        let card = UIColor.secondarySystemGroupedBackground.resolvedColor(with: traits)
        let accent = (UIColor(named: "AccentColor") ?? .tintColor).resolvedColor(with: traits)
        var (cardRed, cardGreen, cardBlue, accentRed, accentGreen, accentBlue) =
            (CGFloat.zero, CGFloat.zero, CGFloat.zero, CGFloat.zero, CGFloat.zero, CGFloat.zero)
        card.getRed(&cardRed, green: &cardGreen, blue: &cardBlue, alpha: nil)
        accent.getRed(&accentRed, green: &accentGreen, blue: &accentBlue, alpha: nil)
        return UIColor(
            red: cardRed + (accentRed - cardRed) * share, green: cardGreen + (accentGreen - cardGreen) * share,
            blue: cardBlue + (accentBlue - cardBlue) * share, alpha: 1)
    }
}

private struct NoticeBackingModifier<S: InsettableShape>: ViewModifier {
    let shape: S
    @Environment(\.colorSchemeContrast) private var contrast

    func body(content: Content) -> some View {
        content
            .background {
                // The shadow is the shape's alone: on the whole view it would
                // shade the words and the buttons too.
                shape.fill(Color(.secondarySystemGroupedBackground))
                    .shadow(
                        color: .black.opacity(NoticeBacking.shadowOpacity),
                        radius: NoticeBacking.shadowRadius, y: NoticeBacking.shadowOffset)
            }
            .overlay {
                shape.strokeBorder(Color(.separator), lineWidth: NoticeBacking.edgeWidth(contrast: contrast))
                    .allowsHitTesting(false)
            }
            // A touch on the card is the card's, not the guest's.
            .contentShape(shape)
    }
}

extension View {
    /// The backing of a notice over Android's screen: an opaque card with a
    /// hairline edge and a soft shadow. Its touches are the card's.
    func noticeBacking() -> some View {
        modifier(NoticeBackingModifier(shape: .rect(cornerRadius: NoticeBacking.cornerRadius)))
            .takesTouchesFromAndroid()
    }

    /// A finger on the view finds the view, not Android's screen, and Android's screen reader leaves it out
    /// (`TouchCovers`). `covered` says what the view takes, of its own frame in the window, where that is more than the
    /// frame; it is called whenever the places are asked for, as long as the view is on screen.
    func takesTouchesFromAndroid(
        _ kind: TouchCovers.Kind = .card, covered: @escaping @MainActor (CGRect) -> [CGRect] = { [$0] }
    ) -> some View {
        modifier(TakesTouchesFromAndroid(kind: kind, covered: covered))
    }

    /// The same backing in another shape (the capsule of a short notice, which lets touches through, and the cards
    /// over the whole session, which `AppModel.touchCovers` counts as covering everything).
    func noticeBacking(_ shape: some InsettableShape) -> some View {
        modifier(NoticeBackingModifier(shape: shape))
    }

    /// A notice's title: the text colour.
    func noticeTitleText() -> some View {
        font(.subheadline.weight(.semibold)).foregroundStyle(.primary).turnedReadingOrder(TurnedReadingRank.title)
    }

    /// The line under a notice's title.
    func noticeBodyText() -> some View {
        font(.footnote).noticeLineColor().turnedReadingOrder(TurnedReadingRank.line)
    }

    /// The colour of the line under a title, for a card whose line has a size
    /// of its own.
    func noticeLineColor() -> some View {
        modifier(NoticeLineColorModifier())
    }

    /// The words of a bordered button on a notice, on the label's text:
    /// `Button(action:) { Text(...).noticeButtonWords() }.buttonStyle(.bordered)`.
    func noticeButtonWords() -> some View {
        foregroundStyle(Color(NoticeBacking.buttonWords)).turnedReadingOrder(TurnedReadingRank.button)
    }

    /// A prominent button on a notice: the system's, with the notice's fill in
    /// dark mode. `first` is for a card whose other buttons come after it, as
    /// the person sees them (the network and location cards): VoiceOver reads
    /// it before them while Android is turned.
    @ViewBuilder
    func noticePrimaryButton(first: Bool = false) -> some View {
        if first {
            modifier(NoticePrimaryButtonModifier()).turnedReadingOrder(TurnedReadingRank.primary)
        } else {
            modifier(NoticePrimaryButtonModifier())
        }
    }
}

private struct NoticePrimaryButtonModifier: ViewModifier {
    @Environment(\.colorScheme) private var colorScheme

    func body(content: Content) -> some View {
        content
            .buttonStyle(.borderedProminent)
            .tint(colorScheme == .dark ? Color(NoticeBacking.prominentFill) : nil)
    }
}

private struct NoticeLineColorModifier: ViewModifier {
    @Environment(\.colorSchemeContrast) private var contrast

    func body(content: Content) -> some View {
        content.foregroundStyle(Color(.label).opacity(NoticeBacking.bodyShare(contrast: contrast)))
    }
}

/// The notices of a session in one column: plain while it fits the room it is
/// given, so a tap beside the notices reaches the guest, and a scroll view
/// when it does not. The scroll view clips, so it holds the notices with
/// `NoticeBacking.shadowRoom` around them and is that much wider than the
/// notices and taller than the room on each side, which keeps the shadow of
/// the widest notice and of the first and last in view. It is no wider than
/// the notices, wherever the room is wider (Android turned on a phone, an
/// iPad): a scroll view takes every touch inside it, and the guest keeps the
/// rest of its picture.
struct NoticeColumn<Content: View>: View {
    /// The side padding every notice draws itself with.
    static var inset: CGFloat { 24 }
    /// The widest the scroll form is: the notices and the room their shadow needs.
    static var scrollWidth: CGFloat { NoticeBacking.cardWidth + 2 * NoticeBacking.shadowRoom }

    private let content: Content

    init(@ViewBuilder content: () -> Content) {
        self.content = content()
    }

    var body: some View {
        let room = NoticeBacking.shadowRoom
        ViewThatFits(in: .vertical) {
            content
            ScrollView(.vertical) {
                content
                    .padding(.horizontal, -Self.inset)
                    .padding(room)
            }
            // The scroll view takes every touch in it, so its frame stands for those of the cards it holds.
            .environment(\.touchCovers, nil)
            .takesTouchesFromAndroid()
            .scrollBounceBehavior(.basedOnSize)
            .frame(maxWidth: Self.scrollWidth)
            .padding(.horizontal, Self.inset - room)
            .padding(.vertical, -room)
            // The scroll view is a box of its own around its notices, in the place of the first of them.
            .turnedSlot(.appOpenPill)
        }
    }
}

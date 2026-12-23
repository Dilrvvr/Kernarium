// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import TipKit

/// What the side keys do. The Simulator preview plays them against mock
/// screens; the device application sends them to Android.
struct SideKeyActions {
    var power: () -> Void
    var powerHold: () -> Void
    var volumeUp: () -> Void
    var volumeDown: () -> Void
    var back: () -> Void
    var home: () -> Void
    var settings: () -> Void
    /// Android's Overview, which only the key bar has.
    var overview: () -> Void = {}
    /// Whether something plays in Android now (`KeyBarSlidePacer.somethingPlays`), which the key bar's slide on
    /// Volume asks; false where that is not known.
    var androidPlays: () -> Bool = { false }
}

/// Where VoiceOver goes as the keys open and close.
enum SideKeyFocus: Hashable {
    case closed, power
}

/// Where the keys are that a person touches to come back to VoiceOver: the screen edge the
/// closed side keys are on, or the bar of keys under Android's screen while VoiceOver runs
/// (`KeyBar`). The words that tell a person where to touch name it (`ScreenReaderWords.wayBack`).
enum KeysEdge: Equatable {
    case left, right, bottom
}

/// The side keys on the screen edge: closed they are a pair of slim glass
/// keys; tapped they swell in place into Power and a volume rocker, with
/// Settings and a Back and Home pair right beside them as one small group.
/// They move up and down the edge with a drag and across to the other edge;
/// VoiceOver moves them with the closed keys' actions.
///
/// Only the keys take touches, and the tip beside the closed keys on its own
/// card. While they are open, a touch anywhere else reaches the guest as it
/// would with them closed, and the guest's display closes the keys when it
/// receives that touch (`SessionState.closeSideKeys`).
struct SideKeysOverlay: View {
    /// How the keys open and close (`SideKeyMotion`, which Deckarium's keys share).
    static let motion = SideKeyMotion.keys

    let mode: StartMode
    /// Whether the guest's screen is on, for Power's light.
    let lit: Bool
    /// Whether the keys are open. The session owns it, so the guest's
    /// display can close them.
    @Binding var open: Bool
    let actions: SideKeyActions

    @State private var leading: Bool
    @State private var fraction = ClosedKeysPlacement.initialFraction
    /// How far below the top of the frame the keys keep (`SessionPlan.keysClearance`).
    private let clearance: CGFloat
    /// The screen's top and bottom in this view's frame, on a display that folds. While VoiceOver runs, the closed
    /// keys are then the whole column at their edge between them, to VoiceOver alone: Android's screen reader's
    /// display leaves that column out, so a finger anywhere in it finds the keys.
    private let column: ClosedRange<CGFloat>?
    /// The keys' place in VoiceOver's order among the pieces of the screen, after Android's screen.
    private let priority: Double
    @State private var dragStart: CGPoint?
    /// Counts key presses for the click felt on each one.
    @State private var keyPresses = 0
    @Namespace private var keysSpace
    private let tip: SideKeysTip
    /// The tip's popover is up: while the closed keys are on screen and the
    /// tip wants to show.
    @State private var tipShown = false
    @Environment(AppModel.self) private var model: AppModel?
    /// The direction text reads in, which the keys' own layout does not take
    /// (`physicalSides()`) but the tip's words do.
    @Environment(\.layoutDirection) private var readingDirection
    @Environment(\.accessibilityVoiceOverEnabled) private var voiceOver
    @Environment(\.accessibilitySwitchControlEnabled) private var switchControl
    @Environment(\.accessibilityReduceTransparency) private var reduceTransparency
    @Environment(\.colorSchemeContrast) private var contrast
    /// How Android has turned: the keys stay where they are and their symbols turn (`TurnedGlyph`).
    @Environment(\.androidTurn) private var turn
    @AccessibilityFocusState private var focus: SideKeyFocus?
    /// The closed keys have been left alone long enough to fade to Settings'
    /// "Side keys opacity when idle".
    @State private var idle = false
    /// Counts the changes of the screen's size (a rotation, a window resized);
    /// each one starts the wait again.
    @State private var wake = 0
    /// A finger is dragging the keys, which the drag takes to be so once it has
    /// moved six points: a finger resting on them does not count. It resets
    /// when the drag ends or is cancelled.
    @GestureState private var touching = false

    /// How long the closed keys stay fully opaque after they appear or are
    /// touched.
    static let idleDelay = SideKeysFade.idleDelay

    /// What keeps the closed keys opaque, as it stands: the person's
    /// accessibility settings, their tip and a finger dragging them.
    private var fade: SideKeysFade {
        SideKeysFade(
            voiceOver: voiceOver, switchControl: switchControl, reduceTransparency: reduceTransparency,
            increasedContrast: contrast == .increased, tipShown: tipShown, touching: touching)
    }

    /// The closed keys' opacity now: faded while idle, never while something
    /// keeps them opaque (`SideKeysFade`).
    private var closedOpacity: Double {
        fade.opacity(idle: idle, idleOpacity: model?.sideKeysIdleOpacity ?? 1)
    }

    /// What starts the wait for the fade again: a change of the screen's size,
    /// and anything that keeps the keys opaque starting or ending (a drag, the
    /// tip, a setting). The wait reads what holds the keys as its task begins,
    /// which a task that sleeps on could not do.
    private struct Wait: Equatable {
        var wake: Int
        var held: Bool
    }

    /// A sheet the application keeps over the screens is up (Send feedback,
    /// opened from the boot screen's notice): the tip waits, because a popover
    /// SwiftUI presents beside it takes the sheet, and what was typed in it,
    /// away.
    private var sheetOverScreens: Bool {
        #if FEEDBACK_MAIL
        model?.feedbackFromBoot ?? false
        #else
        false
        #endif
    }

    /// `tip` is the tip beside the closed keys. It says where Install APK is
    /// where Settings has the row in this session
    /// (`Capabilities.offersApkInstall`).
    init(
        mode: StartMode, lit: Bool, open: Binding<Bool>, leading: Bool = false, clearance: CGFloat = 0,
        column: ClosedRange<CGFloat>? = nil, priority: Double = 0, tip: SideKeysTip, actions: SideKeyActions
    ) {
        self.mode = mode
        self.clearance = clearance
        self.column = column
        self.priority = priority
        self.lit = lit
        _open = open
        self.actions = actions
        self.tip = tip
        _leading = State(initialValue: leading)
    }

    var body: some View {
        GeometryReader { geo in
            keys(in: geo.size)
                // The keys move with the size: they come back whole, and wait again.
                .onChange(of: geo.size) {
                    wake += 1
                    keepFractionInRange(of: geo.size)
                }
        }
        .ignoresSafeArea(.keyboard)
        .interfaceFeedback(.impact(weight: .light), trigger: keyPresses)
        // The keys are Android's: on the screen's own left or right edge in
        // every language, so `leading` here is the left.
        .physicalSides()
        .onAppear { publishEdge() }
        .onChange(of: leading) { publishEdge() }
        // A turn of Android brings the faded keys back, so that the person sees where they are.
        .onChange(of: turn) { wake += 1 }
        // A notice or card that comes up could not be reached from the open keys under VoiceOver: they close.
        .onChange(of: model?.piecesOverAndroid ?? []) { old, new in
            if open, modal, zip(old, new).contains(where: { !$0 && $1 }) { closeUnderVoiceOver() }
        }
        .onChange(of: open) { _, isOpen in
            guard isOpen else { return }
            // The closed keys come back whole whenever they were faded: closing
            // draws no faded frame.
            idle = false
            // VoiceOver goes to the first key once the keys have swollen.
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.4) {
                if open { focus = .power }
            }
        }
    }

    /// The keys close with VoiceOver on one of them: it goes to the closed keys, not to whatever is next on screen, so
    /// that a double tap meant for a key opens them again. A card that takes the focus itself does so later.
    private func closeUnderVoiceOver() {
        setOpen(false)
        focus = .closed
    }

    /// Back and Home lead to a screen of Android's. With VoiceOver and Android's screen reader on, the open
    /// keys hold VoiceOver, which would stay on them: they close, and VoiceOver goes to that screen.
    private func makeWayForAndroid() {
        guard modal, let model, model.session.reader.isOn else { return }
        setOpen(false)
        model.session.displayFocusRequests += 1
    }

    /// VoiceOver runs: its focus stays in the open keys.
    private var modal: Bool { voiceOver || model?.voiceOverIsOn == true }

    /// The height of the element that closes the open keys, and of its room with the gap to them.
    private static let closeHeight: CGFloat = 44
    private static let closeReach = closeHeight + KeyMetrics.rowGap

    /// The element that closes the open keys, which nothing draws: above them, or below where there is no room.
    private func closeElement(above: Bool) -> some View {
        Color.clear
            .frame(width: KeyMetrics.width, height: Self.closeHeight)
            .allowsHitTesting(false)
            .accessibilityElement()
            .accessibilityLabel("Close")
            .accessibilityAddTraits(.isButton)
            .accessibilityIdentifier("side-keys-close")
            .accessibilitySortPriority(-1)
            .accessibilityAction { closeUnderVoiceOver() }
            .offset(y: above ? -Self.closeReach : Self.closeReach)
    }

    /// The place the keys were left in stays within the range their frame has now: a taller frame's (the inner
    /// display's, whose range starts higher than the cover's) would otherwise be a place they are not drawn at, and
    /// the next drag or move would start from it.
    private func keepFractionInRange(of size: CGSize) {
        let range = ClosedKeysPlacement.fractions(inHeight: size.height, clearance: clearance)
        let kept = min(max(range.lowerBound, fraction), range.upperBound)
        if kept != fraction { fraction = kept }
    }

    @ViewBuilder
    private func keys(in size: CGSize) -> some View {
        let edgeX: CGFloat = leading ? 0 : size.width
        let recoveryMode = mode == .recovery
        let closed = ClosedKeysPlacement.frame(in: size, leading: leading, fraction: fraction, clearance: clearance)
        // The group: Power's column (with Settings under the rocker in Recovery), and in Android the column
        // beside it.
        let group = OpenKeysPlacement.frame(
            in: size, leading: leading, recovery: recoveryMode, fraction: fraction, clearance: clearance)

        ZStack {
            if open {
                // A soft shade behind the group keeps it legible over any
                // screen. It takes no touch: one beside the group reaches the
                // guest, which closes the keys.
                RadialGradient(
                    colors: [.black.opacity(0.5), .black.opacity(0.16), .black.opacity(0)],
                    center: .center, startRadius: 20, endRadius: 300
                )
                // Its own square, not the frame the keys keep to: where that
                // frame ends inside the guest (the cover's safe area beside the
                // camera's column) the shade goes on over the guest rather than
                // stopping at a visible edge.
                .frame(width: 600, height: 600)
                .position(x: edgeX, y: group.midY)
                .allowsHitTesting(false)
                .transition(.opacity)

                GlassEffectContainer(spacing: 4) {
                    HStack(alignment: .top, spacing: KeyMetrics.columnGap) {
                        if leading {
                            powerColumn
                            if !recoveryMode { guestColumn }
                        } else {
                            if !recoveryMode { guestColumn }
                            powerColumn
                        }
                    }
                }
                // VoiceOver's focus stays in the open keys. Their escape gesture closes them, and so does an element
                // of theirs that nothing draws, after the keys in VoiceOver's order.
                .overlay(alignment: group.minY >= Self.closeReach ? .top : .bottom) {
                    if modal { closeElement(above: group.minY >= Self.closeReach) }
                }
                .accessibilityElement(children: .contain)
                .accessibilityAction(.escape) { closeUnderVoiceOver() }
                .accessibilityAddTraits(modal ? .isModal : [])
                .accessibilitySortPriority(priority)
                .takesTouchesFromAndroid()
                .position(x: group.midX, y: group.midY)
            } else {
                // The column in the closed keys' own coordinates.
                let reach = modal ? column.map { ($0.lowerBound - closed.minY)...($0.upperBound - closed.minY) } : nil
                ClosedKeys(
                    space: keysSpace, leading: leading, recovery: recoveryMode, opacity: closedOpacity,
                    touchWidth: ClosedKeysPlacement.touchWidth(
                        turn: turn, noticeShowing: model?.noticesShowing ?? false),
                    reach: reach
                )
                .task(id: Wait(wake: wake, held: fade.keepsKeysOpaque)) {
                    if idle { withAnimation(.easeOut(duration: 0.15)) { idle = false } }
                    guard !fade.keepsKeysOpaque else { return }
                    try? await Task.sleep(for: model?.sideKeysIdleDelay ?? Self.idleDelay)
                    guard !Task.isCancelled else { return }
                    withAnimation(.easeOut(duration: 0.6)) { idle = true }
                }
                // SwiftUI's own popover, not `popoverTip`: TipKit leaves
                // its popover on screen when the keys it points at go
                // away (opening, or the session ending), over the open
                // keys or Home, where its card takes their touches.
                // SwiftUI dismisses its popover with the closed keys.
                .popover(
                    // A popover cannot turn: the tip waits while Android is turned. Under VoiceOver it
                    // would be a place to go that nobody asked for, so it is not shown and not counted.
                    isPresented: Binding(
                        get: { tipShown && !sheetOverScreens && turn == .upright && !modal },
                        set: { tipShown = $0 }),
                    arrowEdge: leading ? .leading : .trailing
                ) {
                    SideKeysTipCard(
                        tip: tip, maxHeight: SideKeysTipCard.maxHeight(in: size.height),
                        width: SideKeysTipCard.width(in: size.width)
                    )
                    .readingDirection(readingDirection)
                }
                .task {
                    for await shows in tip.shouldDisplayUpdates { tipShown = shows }
                }
                .onDisappear { tipShown = false }
                .accessibilityFocused($focus, equals: .closed)
                .accessibilityAction { setOpen(true) }
                .accessibilityActions { closedKeysActions(in: size) }
                .accessibilitySortPriority(priority)
                .takesTouchesFromAndroid { frame in
                    guard let reach else { return [frame] }
                    return [
                        CGRect(
                            x: frame.minX, y: frame.minY + reach.lowerBound, width: frame.width,
                            height: reach.upperBound - reach.lowerBound)
                    ]
                }
                .position(x: closed.midX, y: closed.midY)
                .gesture(dragKeys(size: size))
                .onTapGesture { setOpen(true) }
            }
        }
    }

    /// What VoiceOver can do with the closed keys besides opening them: move
    /// them as a drag would.
    @ViewBuilder
    private func closedKeysActions(in size: CGSize) -> some View {
        let fractions = ClosedKeysPlacement.fractions(inHeight: size.height, clearance: clearance)
        Button(leading ? "Move to the right edge" : "Move to the left edge") {
            withAnimation(.snappy) { leading.toggle() }
        }
        if fraction > fractions.lowerBound + 0.05 {
            Button("Move up") { withAnimation(.snappy) { fraction = max(fractions.lowerBound, fraction - 0.15) } }
        }
        if fraction < fractions.upperBound - 0.05 {
            Button("Move down") { withAnimation(.snappy) { fraction = min(fractions.upperBound, fraction + 0.15) } }
        }
    }

    /// Power and the rocker, and in Recovery Settings under them: Power, Up, Down, Settings, one column on
    /// either edge, the order of the cover's rail.
    private var powerColumn: some View {
        VStack(spacing: KeyMetrics.rowGap) {
            OpenKeys(
                space: keysSpace, recovery: mode == .recovery,
                lit: lit, focus: $focus,
                power: { pressed(actions.power) }, powerHold: holdPower, powerMenu: powerMenu,
                volumeUp: { pressed(actions.volumeUp) }, volumeDown: { pressed(actions.volumeDown) }
            )
            if mode == .recovery {
                SettingsKey(recovery: true, action: openSettings)
                    .foregroundStyle(.primary)
                    .transition(guestKeysTransition)
            }
        }
    }

    private var guestColumn: some View {
        GuestKeys(
            settings: openSettings,
            readerSwitched: { closeUnderVoiceOver() },
            back: {
                pressed(actions.back)
                makeWayForAndroid()
            },
            home: {
                pressed(actions.home)
                makeWayForAndroid()
            }
        )
        .transition(guestKeysTransition)
    }

    /// The keys Android has and an iPhone does not swell out from the edge after the rest.
    private var guestKeysTransition: AnyTransition {
        SideKeyMotion.companions(anchor: leading ? .leading : .trailing)
    }

    private func pressed(_ action: () -> Void) {
        keyPresses += 1
        action()
    }

    /// Android's power menu opens over the guest, so the keys step aside.
    private func holdPower() {
        guard mode == .normal else { return }
        actions.powerHold()
        withAnimation(.snappy) { open = false }
    }

    /// VoiceOver's "Power menu": the card that offers Android's screen reader comes over the guest in its place
    /// while that reader is off.
    private func powerMenu() {
        guard model?.offerScreenReaderForPowerMenu() == true else { return holdPower() }
        withAnimation(.snappy) { open = false }
    }

    private func openSettings() {
        setOpen(false)
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.15) { actions.settings() }
    }

    private func dragKeys(size: CGSize) -> some Gesture {
        DragGesture(minimumDistance: 6, coordinateSpace: .local)
            .updating($touching) { _, touching, _ in touching = true }
            .onChanged { value in
                if idle { withAnimation(.easeOut(duration: 0.15)) { idle = false } }
                if dragStart == nil {
                    dragStart = CGPoint(x: leading ? 0 : size.width, y: size.height * fraction)
                }
                guard let start = dragStart else { return }
                let y = start.y + value.translation.height
                let range = ClosedKeysPlacement.fractions(inHeight: size.height, clearance: clearance)
                fraction = min(max(range.lowerBound, y / size.height), range.upperBound)
            }
            .onEnded { value in
                // Dragged across the middle: the keys move to the other edge.
                let x = value.location.x
                if leading && x > size.width * 0.6 {
                    withAnimation(.snappy) { leading = false }
                } else if !leading && x < size.width * 0.4 {
                    withAnimation(.snappy) { leading = true }
                }
                dragStart = nil
            }
    }

    /// The session says which side the keys are on; the words that send a person
    /// back to them are derived from it, the form of the keys and whether they
    /// are open (`SessionState.keysEdge`).
    private func publishEdge() {
        model?.session.keysEdge = leading ? .left : .right
    }

    private func setOpen(_ value: Bool) {
        withAnimation(Self.motion) { open = value }
        if value { tip.invalidate(reason: .actionPerformed) }
    }
}

// MARK: - Closed and open keys

enum KeyMetrics {
    // The open keys' size and gaps are `OpenKeysPlacement`'s, which places
    // them against the display.
    static let width = OpenKeysPlacement.keyWidth
    static let keyHeight = OpenKeysPlacement.keyHeight
    static let rowGap = OpenKeysPlacement.rowGap
    static let columnGap = OpenKeysPlacement.columnGap
    static let edgeGap = OpenKeysPlacement.edgeGap
    /// A key on the deck, which lies flat under the thumbs: wider than tall.
    static let deckKey = CGSize(width: 66, height: 54)
    /// A key in the cover's rail, which shares the strip with the stats.
    static let railKeyHeight: CGFloat = 56
    static let railGap: CGFloat = 8
}

/// The closed keys: Power and a longer volume rocker, each a plain glass key
/// on the screen edge. They show nothing about Android's state.
struct ClosedKeys: View {
    let space: Namespace.ID
    let leading: Bool
    var recovery = false
    /// How much of the keys shows ("Side keys opacity when idle"). Only what
    /// is drawn fades: the keys take their touches where they are.
    var opacity: Double = 1
    /// How much of the frame, from the edge, takes touches (`ClosedKeysPlacement.touchWidth`).
    var touchWidth = ClosedKeysPlacement.size.width
    /// From where to where the keys' element goes down at the edge, in the frame's own coordinates, where that is
    /// more than the frame (the column VoiceOver finds them in).
    var reach: ClosedRange<CGFloat>?
    @Environment(\.layoutDirection) private var layoutDirection

    var body: some View {
        VStack(spacing: 6) {
            key(height: 30)
                .matchedGeometryEffect(id: "power", in: space)
            key(height: 58)
                .matchedGeometryEffect(id: "rocker", in: space)
        }
        .opacity(opacity)
        .padding(leading ? .leading : .trailing, ClosedKeysPlacement.edgeInset)
        .frame(
            width: ClosedKeysPlacement.size.width, height: ClosedKeysPlacement.size.height,
            alignment: leading ? .leading : .trailing
        )
        // The strip is the part of the frame at the glass's edge: a shape's own coordinates do not turn with a
        // right-to-left layout, where the keys' edge does (`leading` is the layout's).
        .contentShape(EdgeStrip(width: touchWidth, onTheLeft: leading == (layoutDirection == .leftToRight)))
        // VoiceOver's element is as wide as the touch frame, so that no card's parts are under it either.
        .contentShape(
            .accessibility,
            EdgeStrip(width: touchWidth, onTheLeft: leading == (layoutDirection == .leftToRight), reach: reach)
        )
        .accessibilityElement()
        .accessibilityLabel("Side keys")
        .accessibilityHint(
            recovery ? "Opens Power, Up, Down and Settings" : "Opens Power, volume, Back, Home and Settings"
        )
        .accessibilityAddTraits(.isButton)
        .accessibilityIdentifier("side-keys")
    }

    private func key(height: CGFloat) -> some View {
        Capsule()
            .fill(.white.opacity(0.9))
            .frame(width: ClosedKeysPlacement.glassWidth, height: height)
            .glassEffect(.regular, in: .capsule)
            .shadow(color: .black.opacity(0.35), radius: 3, x: leading ? 1 : -1)
    }
}

/// The part of a frame that lies within `width` of its left or its right edge, as high as the frame or, with
/// `reach`, from and to where that says, in the frame's coordinates.
private nonisolated struct EdgeStrip: Shape {
    let width: CGFloat
    let onTheLeft: Bool
    var reach: ClosedRange<CGFloat>?

    func path(in rect: CGRect) -> Path {
        let strip = min(width, rect.width)
        let x = onTheLeft ? rect.minX : rect.maxX - strip
        let top = reach.map { rect.minY + $0.lowerBound } ?? rect.minY
        let height = reach.map { $0.upperBound - $0.lowerBound } ?? rect.height
        return Path(CGRect(x: x, y: top, width: strip, height: height))
    }
}

/// The open keys, swollen in place: Power (tap to press, hold for Android's
/// power menu) above the volume rocker.
struct OpenKeys: View {
    let space: Namespace.ID
    let recovery: Bool
    let lit: Bool
    var focus: AccessibilityFocusState<SideKeyFocus?>.Binding
    let power: () -> Void
    let powerHold: () -> Void
    let powerMenu: () -> Void
    let volumeUp: () -> Void
    let volumeDown: () -> Void

    var body: some View {
        VStack(spacing: KeyMetrics.rowGap) {
            PowerKey(recovery: recovery, lit: lit, power: power, powerHold: powerHold, powerMenu: powerMenu)
                .matchedGeometryEffect(id: "power", in: space)
                .accessibilityFocused(focus, equals: .power)

            KeyPair(
                top: (
                    recovery ? "chevron.up" : "plus",
                    recovery ? String(localized: "Up") : String(localized: "Volume up"), volumeUp
                ),
                bottom: (
                    recovery ? "chevron.down" : "minus",
                    recovery ? String(localized: "Down") : String(localized: "Volume down"), volumeDown
                )
            )
            .matchedGeometryEffect(id: "rocker", in: space)
        }
        .foregroundStyle(.primary)
    }
}

/// Power: tap to press, hold for Android's power menu. Its light says
/// whether the guest's screen is on.
struct PowerKey: View {
    let recovery: Bool
    let lit: Bool
    var size = CGSize(width: KeyMetrics.width, height: KeyMetrics.keyHeight)
    let power: () -> Void
    let powerHold: () -> Void
    /// VoiceOver's "Power menu" action.
    let powerMenu: () -> Void

    var body: some View {
        ZStack {
            Capsule().fill(.clear)
            VStack(spacing: 3) {
                Image(systemName: "power")
                    .font(.system(size: 20, weight: .semibold))
                Circle()
                    .fill(lit ? Color.accentColor : Color.gray.opacity(0.5))
                    .frame(width: 5, height: 5)
                    .shadow(color: lit ? Color.accentColor : .clear, radius: 3)
            }
            .turnedGlyph()
        }
        .frame(width: size.width, height: size.height)
        .glassEffect(.regular.interactive(), in: .capsule)
        .contentShape(.capsule)
        .onTapGesture(perform: power)
        .onLongPressGesture(minimumDuration: 0.6, perform: powerHold)
        .accessibilityElement()
        .accessibilityLabel("Power")
        .accessibilityHint(recovery ? "Chooses the highlighted item" : "Hold for the power menu")
        .accessibilityAddTraits(.isButton)
        .accessibilityAction { power() }
        .accessibilityAction(named: "Power menu", powerMenu)
        .accessibilityIdentifier("side-keys-power")
    }
}

/// The keys Android has and an iPhone does not, beside Power and volume:
/// Settings across from Power, and Back above Home across from the rocker.
struct GuestKeys: View {
    let settings: () -> Void
    /// The Settings key switched Android's screen reader by VoiceOver's action.
    var readerSwitched: () -> Void = {}
    let back: () -> Void
    let home: () -> Void

    var body: some View {
        VStack(spacing: KeyMetrics.rowGap) {
            SettingsKey(action: settings, readerSwitched: readerSwitched)

            KeyPair(
                top: ("arrowtriangle.backward.fill", String(localized: "Back"), back),
                bottom: ("circle.fill", String(localized: "Home"), home),
                glyphSize: 16
            )
        }
        .foregroundStyle(.primary)
    }
}

/// Settings: Andarium's own, opened from the keys.
struct SettingsKey: View {
    var recovery = false
    var size = CGSize(width: KeyMetrics.width, height: KeyMetrics.keyHeight)
    let action: () -> Void
    /// Called after VoiceOver's action switched Android's screen reader.
    var readerSwitched: () -> Void = {}

    @Environment(AppModel.self) private var model: AppModel?

    var body: some View {
        Button(action: action) {
            Image(systemName: "gearshape")
                .font(.system(size: 20, weight: .semibold))
                .turnedGlyph()
                .frame(width: size.width, height: size.height)
                .contentShape(.capsule)
        }
        .buttonStyle(.plain)
        .glassEffect(.regular.interactive(), in: .capsule)
        .accessibilityLabel("Settings")
        .accessibilityHint(
            recovery ? "Reboot, ADB, stats and options" : "Install apps, ADB, stats and options"
        )
        .accessibilityActions {
            if let reader = model?.screenReaderAction {
                Button(reader.name) {
                    model?.switchScreenReaderFromAction(reader.turningOn)
                    readerSwitched()
                }
            }
        }
    }
}

/// Two keys in one glass capsule, like a volume rocker: stacked on an edge,
/// side by side on the deck.
struct KeyPair: View {
    let top: (symbol: String, label: String, action: () -> Void)
    let bottom: (symbol: String, label: String, action: () -> Void)
    var glyphSize: CGFloat = 19
    var axis: Axis = .vertical
    /// A key's height on an edge.
    var keyHeight = KeyMetrics.keyHeight

    var body: some View {
        Group {
            if axis == .vertical {
                VStack(spacing: 0) {
                    key(top)
                    Capsule()
                        .fill(.primary.opacity(0.18))
                        .frame(width: 22, height: 1.5)
                    key(bottom)
                }
            } else {
                HStack(spacing: 0) {
                    key(top)
                    Capsule()
                        .fill(.primary.opacity(0.18))
                        .frame(width: 1.5, height: 22)
                    key(bottom)
                }
            }
        }
        .buttonStyle(.plain)
        .glassEffect(.regular.interactive(), in: .capsule)
    }

    private func key(_ key: (symbol: String, label: String, action: () -> Void)) -> some View {
        Button(action: key.action) {
            Image(systemName: key.symbol)
                .font(.system(size: glyphSize, weight: .semibold))
                .turnedGlyph()
                .frame(
                    width: axis == .vertical ? KeyMetrics.width : KeyMetrics.deckKey.width - 0.75,
                    height: axis == .vertical ? keyHeight - 0.75 : KeyMetrics.deckKey.height
                )
                .contentShape(Rectangle())
        }
        .accessibilityLabel(key.label)
    }
}

// MARK: - Rail and deck

/// The side keys in the cover's trailing strip, beside the camera's: always
/// open, one column, so every key is one tap and none covers the guest. Power
/// and the volume rocker on top, as on a phone's side; Settings, then Back
/// and Home nearest the thumb.
struct KeyRail: View {
    let mode: StartMode
    let lit: Bool
    let actions: SideKeyActions
    @State private var keyPresses = 0
    @Environment(AppModel.self) private var model: AppModel?

    var body: some View {
        let recovery = mode == .recovery
        let key = CGSize(width: KeyMetrics.width, height: KeyMetrics.railKeyHeight)
        VStack(spacing: KeyMetrics.railGap) {
            PowerKey(
                recovery: recovery, lit: lit, size: key, power: { pressed(actions.power) }, powerHold: holdPower,
                powerMenu: powerMenu)
            KeyPair(
                top: (
                    recovery ? "chevron.up" : "plus",
                    recovery ? String(localized: "Up") : String(localized: "Volume up"), { pressed(actions.volumeUp) }
                ),
                bottom: (
                    recovery ? "chevron.down" : "minus",
                    recovery ? String(localized: "Down") : String(localized: "Volume down"),
                    { pressed(actions.volumeDown) }
                ),
                keyHeight: key.height
            )
            SettingsKey(recovery: recovery, size: key, action: actions.settings)
            if !recovery {
                KeyPair(
                    top: ("arrowtriangle.backward.fill", String(localized: "Back"), { pressed(actions.back) }),
                    bottom: ("circle.fill", String(localized: "Home"), { pressed(actions.home) }),
                    glyphSize: 16, keyHeight: key.height
                )
            }
        }
        .foregroundStyle(.primary)
        .environment(\.colorScheme, .dark)
        .interfaceFeedback(.impact(weight: .light), trigger: keyPresses)
        .physicalSides()
    }

    private func pressed(_ action: () -> Void) {
        keyPresses += 1
        action()
    }

    private func holdPower() {
        guard mode == .normal else { return }
        actions.powerHold()
    }

    private func powerMenu() {
        if model?.offerScreenReaderForPowerMenu() != true { holdPower() }
    }
}

/// The side keys on the lower half while the device stands turned, its
/// lower half on the table: one row along the near edge, under the thumbs.
/// Back and Home on the left; Settings in the middle; volume and Power on
/// the right, as a phone's side keys lie when the phone is on its side. In
/// Recovery the place of Back and Home stays empty.
struct KeyDeck: View {
    let mode: StartMode
    let lit: Bool
    let actions: SideKeyActions
    @State private var keyPresses = 0
    @Environment(AppModel.self) private var model: AppModel?

    var body: some View {
        let recovery = mode == .recovery
        HStack(spacing: 0) {
            if !recovery {
                KeyPair(
                    top: ("arrowtriangle.backward.fill", String(localized: "Back"), { pressed(actions.back) }),
                    bottom: ("circle.fill", String(localized: "Home"), { pressed(actions.home) }),
                    glyphSize: 16, axis: .horizontal
                )
                Spacer(minLength: 16)
            } else {
                // Back and Home are not here: their room stays empty, so that Settings is where it is in
                // Android.
                Color.clear
                    .frame(width: KeyMetrics.deckKey.width * 2, height: KeyMetrics.deckKey.height)
                    .accessibilityHidden(true)
                Spacer(minLength: 16)
            }
            SettingsKey(recovery: recovery, size: KeyMetrics.deckKey, action: actions.settings)
            Spacer(minLength: 16)
            KeyPair(
                top: (
                    recovery ? "chevron.up" : "minus",
                    recovery ? String(localized: "Up") : String(localized: "Volume down"),
                    { pressed(recovery ? actions.volumeUp : actions.volumeDown) }
                ),
                bottom: (
                    recovery ? "chevron.down" : "plus",
                    recovery ? String(localized: "Down") : String(localized: "Volume up"),
                    { pressed(recovery ? actions.volumeDown : actions.volumeUp) }
                ),
                axis: .horizontal
            )
            .padding(.trailing, 14)
            PowerKey(
                recovery: recovery, lit: lit, size: KeyMetrics.deckKey,
                power: { pressed(actions.power) }, powerHold: holdPower, powerMenu: powerMenu)
        }
        .foregroundStyle(.primary)
        .environment(\.colorScheme, .dark)
        .interfaceFeedback(.impact(weight: .light), trigger: keyPresses)
        .physicalSides()
    }

    private func pressed(_ action: () -> Void) {
        keyPresses += 1
        action()
    }

    private func holdPower() {
        guard mode == .normal else { return }
        actions.powerHold()
    }

    private func powerMenu() {
        if model?.offerScreenReaderForPowerMenu() != true { holdPower() }
    }
}

// MARK: - Tip

/// Shown once Android has booted, pointing at the side keys. It stops once the
/// keys have been opened or the tip closed, and appears at most three times.
nonisolated struct SideKeysTip: Tip {
    /// The tip's words, which say where Install APK is when Settings has the
    /// row in this session. The tip is the same one either way (its identity
    /// and its count of displays do not change), so a person who closed it is
    /// not shown it again for the added line.
    let words: String

    /// `locale` is the language of the words: the person's own, and a
    /// language's table for a test that reads one.
    init(offersInstall: Bool, locale: Locale = .current) {
        words = Self.words(offersInstall: offersInstall, locale: locale)
    }

    var title: Text { Text("Side keys") }
    var message: Text? { Text(words.keepingTogether) }

    /// The tip's words: the keys, and a second line for Install APK.
    static func words(offersInstall: Bool, locale: Locale = .current) -> String {
        let keys = String(
            localized: LocalizedStringResource(
                "Tap for Back, Home and Settings. Hold Power for the power menu. Drag to move.", locale: locale))
        guard offersInstall else { return keys }
        return keys + "\n"
            + String(
                localized: LocalizedStringResource(
                    "Install apps from Settings › Install APK.", locale: locale))
    }

    var image: Image? { Image(systemName: "hand.tap") }
    var options: [any TipOption] { [MaxDisplayCount(3)] }
}

/// The tip in its popover, drawn as TipKit draws a popover tip: the popover's
/// own background, at most 400 points wide. A touch beside it reaches the
/// guest, as a touch beside TipKit's does. The card takes at most
/// `maxHeight`: what does not fit scrolls inside it, so the card, the
/// icon and the close button stay on the screen on the smallest iPhone and
/// in the half of a folding iPhone.
///
/// The popover is as high as the card measures at its ideal width, so that
/// width has to be the one UIKit gives it: UIKit narrows a popover to the room
/// beside the keys, the text then wraps to more lines than were measured, and
/// the card cuts off the first or the last of them. `width` is the card's
/// ideal width, from `width(in:)`.
struct SideKeysTipCard: View {
    let tip: SideKeysTip
    let maxHeight: CGFloat
    let width: CGFloat

    /// The widest the card is.
    static let widest: CGFloat = 400

    /// The most height the card takes where the keys have `height` points: the
    /// popover keeps its own margins from the screen's edges.
    static func maxHeight(in height: CGFloat) -> CGFloat { max(160, height - 120) }

    /// The width of the card where the keys have `available` points across:
    /// the room beside them less what the popover keeps for its margin, its
    /// arrow and the keys (UIKit gives it 41 points less than the screen is
    /// wide), with some to spare so that UIKit never narrows it.
    static func width(in available: CGFloat) -> CGFloat { min(widest, max(240, available - 60)) }

    var body: some View {
        ScrollView {
            TipView(tip)
                .tipBackground(.clear)
        }
        .scrollBounceBehavior(.basedOnSize)
        .frame(maxHeight: maxHeight)
        .frame(idealWidth: width, maxWidth: Self.widest)
        .fixedSize(horizontal: false, vertical: true)
        .presentationCompactAdaptation(.popover)
        .background(PopoverPassthrough())
    }
}

/// Lets a touch beside the tip's card reach the screen under its popover.
/// UIKit's popover takes the first touch outside it to dismiss itself, so
/// the keys the tip points at never see it; with the screen's view among the
/// popover's pass-through views, the popover stays up and the touch goes
/// where it fell. SwiftUI sets that list itself, and sets it empty again at
/// its next update (`presentationBackgroundInteraction` does not reach a
/// popover), so the list is kept as it should be for as long as the popover
/// shows. While the popover is still appearing its card takes no touch, and a
/// touch on the card reaches the screen too.
private struct PopoverPassthrough: UIViewRepresentable {
    func makeUIView(context: Context) -> PassthroughView { PassthroughView() }
    func updateUIView(_ view: PassthroughView, context: Context) {}

    final class PassthroughView: UIView {
        private var watch: NSKeyValueObservation?

        override func didMoveToWindow() {
            super.didMoveToWindow()
            watch = nil
            attach()
        }

        override func layoutSubviews() {
            super.layoutSubviews()
            if watch == nil { attach() }
        }

        /// The popover is the presentation controller of the nearest view
        /// controller up the responder chain: the card's hosting controller.
        private func attach() {
            guard window != nil else { return }
            var responder: UIResponder? = self
            while let current = responder {
                if let controller = current as? UIViewController,
                    let popover = controller.popoverPresentationController
                {
                    watch = popover.observe(\.passthroughViews, options: [.initial, .new]) { popover, _ in
                        // UIKit and SwiftUI set the list on the main thread.
                        MainActor.assumeIsolated {
                            guard let screen = popover.presentingViewController.view,
                                popover.passthroughViews ?? [] != [screen]
                            else { return }
                            popover.passthroughViews = [screen]
                        }
                    }
                    return
                }
                responder = current.next
            }
        }
    }
}

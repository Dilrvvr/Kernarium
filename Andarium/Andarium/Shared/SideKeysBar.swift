// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The key bar: while VoiceOver runs, one row of large keys below Android's screen stands
/// in for the side keys (`KeyBar` has its rule). Android's bar is Back, Home, Overview,
/// Volume, Settings and Power, left to right; Recovery's is Power, Up, Down and Settings.
/// Each key is a VoiceOver button with its name under its symbol; Volume is one adjustable
/// key.
///
/// The view sits at the foot of the session's safe area, as `KeyBar.frame` has it, and
/// follows Android's screen in VoiceOver's order (the session puts it in an overlay of
/// sort priority 0). Only the keys take touches.
struct SideKeysBar: View {
    let recovery: Bool
    let actions: SideKeyActions
    /// Android's media volume, which the Volume key reads and steps; nil where the guest has no
    /// shell to ask (the key then presses the volume keys of the key device).
    var volume: KeyBarVolume?

    @Environment(AppModel.self) private var model: AppModel?
    @State private var keyPresses = 0
    /// Where VoiceOver's focus is asked to go: the Settings key, as Settings closes
    /// (`AppModel.settingsDismissed`), for as long as the request stands (`KeyBarFocusReturn`).
    @AccessibilityFocusState private var focusedKey: KeyBar.Key?

    var body: some View {
        let pad = model?.keyBarPad ?? false
        KeyBarLayout(recovery: recovery) {
            ForEach(KeyBar.keys(recovery: recovery), id: \.self) { key in
                keyView(key)
                    .modifier(HiddenWhileCovered(covers: model?.session.openTextBarCovers ?? []))
            }
        }
        .frame(height: KeyBar.keyHeight(pad: pad))
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("key-bar")
        .padding(.bottom, KeyBar.margin)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
        .ignoresSafeArea(.keyboard)
        .interfaceFeedback(.impact(weight: .light), trigger: keyPresses)
        .onChange(of: model?.session.reader.focusReturn.asking) { _, asking in
            if asking == true { focusSettingsKey() } else { releaseSettingsKey() }
        }
        // A landing is the system's own notice of the element it focused, which it posts for every
        // landing; `@AccessibilityFocusState` did not change for a landing on a key.
        .onReceive(NotificationCenter.default.publisher(for: UIAccessibility.elementFocusedNotification)) { note in
            let element = note.userInfo?[UIAccessibility.focusedElementUserInfoKey]
            model?.voiceOverLanded(on: element)
            if KeyBarFocus.isVolumeKey(element) { volume?.refresh() }
        }
    }

    /// The state is set anew each time, so that a key the state already names is asked for again; it is set
    /// on the next turn of the main loop, after the nil has reached the view, if the request still stands.
    private func focusSettingsKey() {
        focusedKey = nil
        DispatchQueue.main.async {
            if model?.session.reader.focusReturn.asking == true {
                focusedKey = .settings
                model?.settingsKeyAsked()
            }
        }
    }

    /// The request is over, by a landing or by its time: the state names no key, so that nothing it still
    /// holds acts at a later change of the layout.
    private func releaseSettingsKey() {
        if focusedKey == .settings { focusedKey = nil }
    }

    @ViewBuilder
    private func keyView(_ key: KeyBar.Key) -> some View {
        // Without VoiceOver (a sighted person uses the bar the run kept) Power is held for
        // Android's power menu and Volume is slid; with it they are an action and an adjustment.
        let withoutVoiceOver = !(model?.voiceOverIsOn ?? true)
        if key == .volume {
            BarVolumeKey(
                face: BarFace(key: key), volume: volume, slides: withoutVoiceOver,
                plays: actions.androidPlays, shell: { model?.keyBarShell },
                adjust: {
                    keyPresses += 1; adjust(up: $0)
                },
                counted: { keyPresses += 1 },
                press: { pressVolume(up: $0) })
        } else {
            BarKey(
                key: key, face: BarFace(key: key), recovery: recovery, holdsForMenu: withoutVoiceOver,
                focus: $focusedKey, press: { press(key) }, hold: actions.powerHold,
                menu: { if model?.offerScreenReaderForPowerMenu() != true { actions.powerHold() } },
                reader: key == .settings ? model?.screenReaderAction : nil,
                switchReader: { model?.switchScreenReaderFromAction($0) })
        }
    }

    private func press(_ key: KeyBar.Key) {
        keyPresses += 1
        switch key {
        case .back: actions.back()
        case .home: actions.home()
        case .overview: actions.overview()
        case .settings: actions.settings()
        case .power: actions.power()
        case .up: actions.volumeUp()
        case .down: actions.volumeDown()
        case .volume: break
        }
    }

    /// VoiceOver's adjustment: through the channel that says Android's level back, or, where the
    /// guest has no shell to ask, the key device's volume key.
    private func adjust(up: Bool) {
        model?.session.keyBarFocusOnVolume = true
        if let volume {
            volume.step(up: up)
        } else {
            pressVolume(up: up)
        }
    }

    /// The key device's volume key, which Android answers with its own volume panel.
    private func pressVolume(up: Bool) {
        if up { actions.volumeUp() } else { actions.volumeDown() }
    }
}

/// Takes a key out of the accessibility tree while it is covered (`KeyBar.isCovered`): the bar keeps its
/// place under the text message bar and the iOS keyboard, where VoiceOver cannot act on it.
private struct HiddenWhileCovered: ViewModifier {
    let covers: [CGRect]
    @State private var frame = CGRect.zero

    func body(content: Content) -> some View {
        content
            .onGeometryChange(for: CGRect.self) {
                $0.frame(in: .global)
            } action: {
                frame = $0
            }
            .accessibilityHidden(KeyBar.isCovered(frame, by: covers))
    }
}

/// Places the bar's keys where `KeyBar.keyFrames` puts them.
private struct KeyBarLayout: Layout {
    let recovery: Bool

    func sizeThatFits(proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) -> CGSize {
        CGSize(width: proposal.width ?? 0, height: proposal.height ?? 0)
    }

    func placeSubviews(in bounds: CGRect, proposal: ProposedViewSize, subviews: Subviews, cache: inout ()) {
        let frames = KeyBar.keyFrames(in: bounds, recovery: recovery)
        for (subview, placed) in zip(subviews, frames) {
            subview.place(
                at: placed.frame.origin, anchor: .topLeading, proposal: ProposedViewSize(placed.frame.size))
        }
    }
}

/// What a key looks like and says: its symbol over its name. The symbols differ in height, so
/// each stands in a frame of one height and the names share a baseline.
struct BarFace: View {
    let key: KeyBar.Key
    /// The face turns with Android in its key. Sideways the name does not fit the key's width, so only the symbol
    /// shows, and the name stays the key's accessibility label (`BarKey`).
    @Environment(\.androidTurn) private var turn

    /// The most the name grows with the text size, and the least it shrinks to, so that the
    /// longest name (Spanish "Configuración") fits the narrowest key (`KeyBarWordsTests`).
    static let nameSizeLimit = DynamicTypeSize.xLarge
    static let nameMinimumScale: CGFloat = 0.6

    var body: some View {
        VStack(spacing: 3) {
            Image(systemName: key.symbol)
                .font(.system(size: 20, weight: .semibold))
                .frame(height: 24)
            if !turn.sideways {
                Text(key.label)
                    .font(.caption2.weight(.semibold))
                    .dynamicTypeSize(...Self.nameSizeLimit)
                    .lineLimit(1)
                    .minimumScaleFactor(Self.nameMinimumScale)
            }
        }
        .turnedGlyph()
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(Color(white: 0.26), in: RoundedRectangle(cornerRadius: 12))
        .foregroundStyle(Color.white)
        .contentShape(RoundedRectangle(cornerRadius: 12))
    }
}

/// A key that is pressed: a VoiceOver button.
private struct BarKey: View {
    let key: KeyBar.Key
    let face: BarFace
    let recovery: Bool
    /// Without VoiceOver (a sighted person uses the bar the run kept) Power is held for
    /// Android's power menu, as the side keys' Power is; with VoiceOver the menu is an action.
    let holdsForMenu: Bool
    let focus: AccessibilityFocusState<KeyBar.Key?>.Binding
    let press: () -> Void
    let hold: () -> Void
    /// VoiceOver's "Power menu" action.
    let menu: () -> Void
    /// On the Settings key, VoiceOver's action that switches Android's screen
    /// reader (`AppModel.screenReaderAction`).
    let reader: (turningOn: Bool, name: String)?
    let switchReader: (Bool) -> Void

    var body: some View {
        control
            .accessibilityLabel(key.label)
            .power(key, recovery: recovery, menu: menu)
            .accessibilityActions {
                if let reader { Button(reader.name) { switchReader(reader.turningOn) } }
            }
            .accessibilityIdentifier(key.identifier)
            .accessibilityFocused(focus, equals: key)
    }

    @ViewBuilder
    private var control: some View {
        if holdsForMenu, key == .power, !recovery {
            face
                .onTapGesture(perform: press)
                .onLongPressGesture(minimumDuration: 0.6, perform: hold)
                .accessibilityElement()
                .accessibilityAddTraits(.isButton)
                .accessibilityAction { press() }
        } else {
            Button(action: press) { face }
                .buttonStyle(.plain)
        }
    }
}

/// Volume: one adjustable key. With VoiceOver a swipe up is louder and a swipe down softer,
/// through the Volume channel (`KeyBarVolume`), which says the level back; without it (`slides`)
/// a slide up or down on the key presses the key device's volume key, one step for a short
/// flick and one more for each further stretch of the slide (`KeyBarSlide`), at once while
/// something plays and else at a pace Android takes (`KeyBarSlidePacer`), and Android shows its
/// own volume panel. A tap would go one way only, and the slide is the same gesture as the swipe,
/// so one key has one way to be used.
private struct BarVolumeKey: View {
    let face: BarFace
    let volume: KeyBarVolume?
    let slides: Bool
    /// Whether something plays in Android now, asked as a slide counts a step.
    let plays: () -> Bool
    /// The guest's shell, asked for Android's touch and hold delay as a slide begins.
    let shell: () -> (any GuestShell)?
    let adjust: (_ up: Bool) -> Void
    /// A step the slide counted, which is felt as it is counted.
    let counted: () -> Void
    /// The key device's volume key.
    let press: KeyBarSlidePacer.Press
    @State private var touch = KeyBarSlide()
    @State private var pacer = KeyBarSlidePacer()
    /// A slide toward the person's top is louder, whichever glass edge that is.
    @Environment(\.androidTurn) private var turn

    var body: some View {
        face
            .accessibilityElement(children: .ignore)
            .accessibilityLabel(KeyBar.Key.volume.label)
            .accessibilityValue(KeyBarWords.volumeValue(volume?.shown?.fraction))
            // Android's own volume can change meanwhile: it is read as the key appears and
            // as VoiceOver comes to it (`SideKeysBar` sees the landing).
            .onAppear { volume?.refresh() }
            .accessibilityAdjustableAction { direction in
                switch direction {
                case .increment: adjust(true)
                case .decrement: adjust(false)
                @unknown default: break
                }
            }
            // With VoiceOver on the touch is VoiceOver's, and the slide does nothing.
            .gesture(slideGesture, including: slides ? .all : .subviews)
            .onDisappear { pacer.cancel() }
            .accessibilityIdentifier(KeyBar.Key.volume.identifier)
    }

    private var slideGesture: some Gesture {
        DragGesture(minimumDistance: 4)
            .onChanged { value in
                let up = turn.towardPersonTop(dx: value.translation.width, dy: value.translation.height)
                let steps = touch.steps(for: up, from: value.startLocation)
                guard steps != 0 else { return }
                for _ in 0..<abs(steps) { counted() }
                pacer.take(steps, from: value.startLocation, plays: plays(), shell: shell()) { press($0) }
            }
            .onEnded { _ in touch = KeyBarSlide() }
    }
}

private extension View {
    /// Power's hint, and in Android its Power menu as an action; nothing on the other keys.
    @ViewBuilder
    func power(_ key: KeyBar.Key, recovery: Bool, menu: @escaping () -> Void) -> some View {
        if key == .power, recovery {
            accessibilityHint(String(localized: "Chooses the highlighted item"))
        } else if key == .power {
            accessibilityHint(KeyBarWords.powerHint)
                .accessibilityAction(named: String(localized: "Power menu"), menu)
        } else {
            self
        }
    }
}

/// What VoiceOver's focus notice (`UIAccessibility.elementFocusedNotification`) says of where it landed.
enum KeyBarFocus {
    /// Whether `element` is Android's screen, by its name: the one element the display holds, plain or, while
    /// Android's screen reader is on, direct-touch.
    static func isDisplay(_ element: Any?) -> Bool {
        (element as? NSObject)?.accessibilityLabel == ScreenReaderWords.displayLabel
    }

    /// Whether `element`, the one VoiceOver focused, is the Volume key: by the identifier the key
    /// carries, or by its name where the element reports none.
    static func isVolumeKey(_ element: Any?) -> Bool {
        if let identified = element as? UIAccessibilityIdentification,
            let identifier = identified.accessibilityIdentifier, !identifier.isEmpty
        {
            return identifier == KeyBar.Key.volume.identifier
        }
        return (element as? NSObject)?.accessibilityLabel == KeyBar.Key.volume.label
    }
}

/// The words the bar adds to the side keys'.
enum KeyBarWords {
    static var powerHint: String { String(localized: "Turns Android\u{2019}s screen off or on.") }

    /// Volume's value, as a percent in the person's language; nothing while Android has not been read.
    static func volumeValue(_ fraction: Double?) -> String {
        fraction?.formatted(.percent.precision(.fractionLength(0))) ?? ""
    }

    /// Said when the guest did not answer a volume step.
    static var volumeUnanswered: String { String(localized: "Couldn\u{2019}t change Android\u{2019}s volume.") }
}

extension KeyBar.Key {
    /// The key's name, which VoiceOver speaks and the key draws.
    var label: String {
        switch self {
        case .back: String(localized: "Back")
        case .home: String(localized: "Home")
        case .overview: String(localized: "Overview")
        case .volume: String(localized: "Volume")
        case .settings: String(localized: "Settings")
        case .power: String(localized: "Power")
        case .up: String(localized: "Up")
        case .down: String(localized: "Down")
        }
    }

    var symbol: String {
        switch self {
        case .back: "arrowtriangle.backward.fill"
        case .home: "circle.fill"
        case .overview: "square.fill"
        case .volume: "speaker.wave.2.fill"
        case .settings: "gearshape.fill"
        case .power: "power"
        case .up: "chevron.up"
        case .down: "chevron.down"
        }
    }

    var identifier: String { "key-bar-\(rawValue)" }
}

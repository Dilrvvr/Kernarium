// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The key bar: while VoiceOver runs, one row of large keys below Android's screen stands
/// in for the side keys (`KeyBar` has its rule). Android's bar is Back, Home, Overview,
/// Volume, Settings and Power, left to right; Recovery's is Power, Up, Down and Settings.
/// Each key is a VoiceOver button with its name under its symbol; Volume is one adjustable
/// key. At the accessibility text sizes the keys keep their symbols, and the large content
/// viewer names them.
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
    @Environment(\.dynamicTypeSize) private var typeSize
    @State private var keyPresses = 0

    var body: some View {
        let pad = model?.keyBarPad ?? false
        KeyBarLayout(recovery: recovery) {
            ForEach(KeyBar.keys(recovery: recovery), id: \.self) { key in
                keyView(key)
            }
        }
        .frame(height: KeyBar.keyHeight(pad: pad))
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("key-bar")
        .padding(.bottom, KeyBar.margin)
        .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: .bottom)
        .interfaceFeedback(.impact(weight: .light), trigger: keyPresses)
    }

    @ViewBuilder
    private func keyView(_ key: KeyBar.Key) -> some View {
        if key == .volume {
            BarVolumeKey(
                face: face(for: key), volume: volume,
                press: {
                    keyPresses += 1; step(up: $0)
                })
        } else {
            BarKey(
                key: key, face: face(for: key), recovery: recovery, holdsForMenu: !(model?.voiceOverIsOn ?? true),
                press: { press(key) }, hold: actions.powerHold)
        }
    }

    private func face(for key: KeyBar.Key) -> BarFace {
        BarFace(key: key, symbolsOnly: typeSize.isAccessibilitySize)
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

    private func step(up: Bool) {
        if let volume {
            volume.step(up: up)
        } else if up {
            actions.volumeUp()
        } else {
            actions.volumeDown()
        }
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

/// What a key looks like and says.
private struct BarFace: View {
    let key: KeyBar.Key
    let symbolsOnly: Bool

    var body: some View {
        VStack(spacing: 3) {
            Image(systemName: key.symbol)
                .font(.system(size: 20, weight: .semibold))
            if !symbolsOnly {
                Text(key.label)
                    .font(.caption2.weight(.semibold))
                    .dynamicTypeSize(...DynamicTypeSize.xxxLarge)
                    .lineLimit(1)
                    .minimumScaleFactor(0.7)
            }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .background(Color(white: 0.2), in: RoundedRectangle(cornerRadius: 12))
        .foregroundStyle(Color.white)
        .contentShape(RoundedRectangle(cornerRadius: 12))
    }
}

/// A key that is pressed: a VoiceOver button, with the large content viewer for its name.
private struct BarKey: View {
    let key: KeyBar.Key
    let face: BarFace
    let recovery: Bool
    /// Without VoiceOver (a sighted person uses the bar the run kept) Power is held for
    /// Android's power menu, as the side keys' Power is; with VoiceOver the menu is an action.
    let holdsForMenu: Bool
    let press: () -> Void
    let hold: () -> Void

    var body: some View {
        control
            .accessibilityLabel(key.label)
            .power(key, recovery: recovery, hold: hold)
            .accessibilityShowsLargeContentViewer {
                Label(key.label, systemImage: key.symbol)
            }
            .accessibilityIdentifier(key.identifier)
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

/// Volume: one adjustable key. A swipe up is louder, a swipe down softer.
private struct BarVolumeKey: View {
    let face: BarFace
    let volume: KeyBarVolume?
    let press: (_ up: Bool) -> Void
    @AccessibilityFocusState private var focused: Bool

    var body: some View {
        face
            .accessibilityElement(children: .ignore)
            .accessibilityLabel(KeyBar.Key.volume.label)
            .accessibilityValue(KeyBarWords.volumeValue(volume?.shown?.fraction))
            .accessibilityFocused($focused)
            // Android's own volume can change meanwhile: it is read as the key appears and
            // as VoiceOver comes to it.
            .onAppear { volume?.refresh() }
            .onChange(of: focused) { if focused { volume?.refresh() } }
            .accessibilityAdjustableAction { direction in
                switch direction {
                case .increment: press(true)
                case .decrement: press(false)
                @unknown default: break
                }
            }
            .accessibilityShowsLargeContentViewer {
                Label(KeyBar.Key.volume.label, systemImage: KeyBar.Key.volume.symbol)
            }
            .accessibilityIdentifier(KeyBar.Key.volume.identifier)
    }
}

private extension View {
    /// Power's hint, and in Android its Power menu as an action; nothing on the other keys.
    @ViewBuilder
    func power(_ key: KeyBar.Key, recovery: Bool, hold: @escaping () -> Void) -> some View {
        if key == .power, recovery {
            accessibilityHint(String(localized: "Chooses the highlighted item"))
        } else if key == .power {
            accessibilityHint(KeyBarWords.powerHint)
                .accessibilityAction(named: String(localized: "Power menu"), hold)
        } else {
            self
        }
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
    /// The key's name, which VoiceOver speaks and the large content viewer shows.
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

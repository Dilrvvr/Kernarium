// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The control over Android while its sensor asks, and what is said where it
/// was when a scan cannot be answered. iOS's own sheet comes only from the
/// person's tap on it (or ⌘Return, or a game controller's Home button): a
/// request of Android's never raises it. The control sits at the top, away
/// from Android's PIN pad and its prompt sheet at the bottom, and goes when
/// Android stops asking. Three forms are drawn for the owner (`FaceIDDesign`).
struct FaceIDPromptSlot: View {
    @Environment(AppModel.self) private var model
    /// Drawn turned with Android's screen (`FaceIDOverlay`), not in the notices' column.
    var turned = false

    /// Whether the slot draws anything in the notices' column, for it to make room.
    static func showing(_ model: AppModel) -> Bool {
        model.faceID.turn == .upright
            && (model.faceID.failure != nil || (model.faceID.request != nil && FaceIDDesign.moment != .tab))
    }

    var body: some View {
        if model.faceID.turn != .upright && !turned {
            EmptyView()
        } else if let failure = model.faceID.failure {
            FaceIDNotice(failure: failure)
                .transition(.move(edge: .top).combined(with: .opacity))
        } else if let request = model.faceID.request {
            switch FaceIDDesign.moment {
            case .banner:
                FaceIDBanner(request: request)
                    .transition(.move(edge: .top).combined(with: .opacity))
            case .pill:
                FaceIDPill(request: request)
                    .transition(.move(edge: .top).combined(with: .opacity))
            case .tab:
                if turned {
                    FaceIDTab(request: request, leading: false)
                        .frame(maxWidth: .infinity, alignment: .trailing)
                        .transition(.move(edge: .trailing).combined(with: .opacity))
                }
            }
        }
    }
}

/// The control's places outside the notices' column: the tab at the side
/// keys' edge, and everything turned with Android's screen on an iPhone held
/// sideways.
struct FaceIDOverlay: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        let turn = model.faceID.turn
        if turn != .upright {
            if model.faceID.failure != nil || model.faceID.request != nil {
                GeometryReader { geo in
                    FaceIDPromptSlot(turned: true)
                        .padding(.top, keysAtTop(turn) ? ClosedKeysPlacement.size.width + 8 : 12)
                        .padding(.horizontal, 16)
                        .frame(width: geo.size.height, height: geo.size.width, alignment: .top)
                        .rotationEffect(turn.angle)
                        .position(x: geo.size.width / 2, y: geo.size.height / 2)
                }
            }
        } else {
            FaceIDTabOverlay()
        }
    }

    /// The closed side keys are on the edge that is the person's top: the control keeps clear of their
    /// touch frame, which is drawn over it and would take a tap meant for it.
    private func keysAtTop(_ turn: FaceIDTurn) -> Bool {
        guard model.session.keysOnAnEdge, !model.keyBarShown else { return false }
        return model.session.keysSide == (turn == .left ? .right : .left)
    }
}

// MARK: The keys that answer too

/// The key or button that answers as a tap does, shown only while a keyboard
/// or a controller is connected. The symbols are the keys' own.
/// The same keys without caps, inside a button.
private struct FaceIDInlineKeys: View {
    let state: FaceIDState

    var body: some View {
        if state.keyboard || state.controller {
            HStack(spacing: 4) {
                if state.keyboard { FaceIDCommandReturn() }
                if state.controller { Image(systemName: "house.circle") }
            }
            .accessibilityHidden(true)
        }
    }
}

struct FaceIDKeyHints: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if model.faceID.keyboard || model.faceID.controller {
            HStack(spacing: 6) {
                if model.faceID.keyboard { keycap(FaceIDCommandReturn()) }
                if model.faceID.controller { keycap(Image(systemName: "house.circle")) }
            }
            .accessibilityHidden(true)
        }
    }

    private func keycap(_ face: some View) -> some View {
        face
            .font(.caption.weight(.semibold))
            .noticeLineColor()
            .padding(.horizontal, 6)
            .padding(.vertical, 2)
            .overlay(RoundedRectangle(cornerRadius: 5).strokeBorder(Color(.separator), lineWidth: 1))
    }
}

/// ⌘Return as the keys' own symbols: the return arrow as a character is drawn as an emoji.
private struct FaceIDCommandReturn: View {
    var body: some View {
        HStack(spacing: 1) {
            Image(systemName: "command")
            Image(systemName: "return")
        }
    }
}

/// The answer's button: the device's name for it, or Try Again after a miss,
/// and a spinner while iOS's sheet is up. ⌘Return presses it.
private struct FaceIDAnswerLabel: View {
    let request: FaceIDRequest
    let name: String
    let symbol: String
    var showsSymbol = false

    var body: some View {
        switch request.stage {
        case .checking:
            ProgressView()
                .accessibilityLabel(FaceIDWords.use(name))
        case .waiting:
            if showsSymbol {
                Label(FaceIDWords.use(name), systemImage: symbol)
            } else {
                Text(FaceIDWords.use(name))
            }
        case .notRecognized:
            Text(FaceIDWords.tryAgain)
        }
    }
}

/// VoiceOver lands on the control when Android asks, so one double tap answers.
private struct FocusOnArrival: ViewModifier {
    let id: Int
    @Environment(\.accessibilityVoiceOverEnabled) private var voiceOver
    @AccessibilityFocusState private var focused: Bool

    func body(content: Content) -> some View {
        content
            .accessibilityFocused($focused)
            .task(id: id) {
                guard voiceOver else { return }
                try? await Task.sleep(for: .milliseconds(600))
                focused = true
            }
    }
}

// MARK: A: the banner

/// A notice like the others over Android: the glyph, what Android asks, the
/// button and a close that cancels the scan.
struct FaceIDBanner: View {
    @Environment(AppModel.self) private var model
    let request: FaceIDRequest

    var body: some View {
        let state = model.faceID
        HStack(alignment: .center, spacing: 12) {
            Image(systemName: state.symbol)
                .font(.title2)
                .foregroundStyle(Color.accentColor)
                .symbolEffect(.pulse, options: .repeating, isActive: request.stage == .waiting)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 3) {
                Text(request.stage == .notRecognized ? FaceIDWords.notRecognized : title)
                    .noticeTitleText()
                    .fixedSize(horizontal: false, vertical: true)
                FaceIDKeyHints()
            }
            Spacer(minLength: 0)
            Button(action: { model.useFaceID() }) {
                FaceIDAnswerLabel(request: request, name: state.name, symbol: state.symbol)
                    .font(.subheadline.weight(.semibold))
                    .noticeButtonWords()
                    .lineLimit(1)
                    .fixedSize()
            }
            .buttonStyle(.bordered)
            .buttonBorderShape(.capsule)
            .disabled(request.stage == .checking)
            .keyboardShortcut(.return, modifiers: .command)
            .accessibilityHint(FaceIDWords.useHint(state.name))
            .accessibilityIdentifier("faceid-use")
            .modifier(FocusOnArrival(id: request.id))
            Button(action: { model.cancelFaceIDRequest() }) {
                Image(systemName: "xmark")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(.secondary)
                    .frame(width: 44, height: 44)
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .padding(-8)
            .accessibilityLabel(FaceIDWords.notNow)
            .accessibilityIdentifier("faceid-close")
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .noticeBacking()
        .frame(maxWidth: 480)
        .padding(.horizontal, 24)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("faceid-banner")
        .interfaceFeedback(.impact(weight: .light), trigger: request.id)
    }

    private var title: String { request.kind == .scan ? FaceIDWords.scanTitle : FaceIDWords.setupTitle }
}

// MARK: B: the pill

/// One prominent button at the top centre, no sentence: Android's own screen
/// says what it asks.
struct FaceIDPill: View {
    @Environment(AppModel.self) private var model
    let request: FaceIDRequest

    var body: some View {
        let state = model.faceID
        VStack(spacing: 6) {
            Button(action: { model.useFaceID() }) {
                HStack(spacing: 10) {
                    FaceIDAnswerLabel(request: request, name: state.name, symbol: state.symbol, showsSymbol: true)
                        .font(.headline)
                    FaceIDInlineKeys(state: state).font(.caption.weight(.semibold)).opacity(0.75)
                }
                .padding(.horizontal, 10)
                .padding(.vertical, 6)
            }
            .noticePrimaryButton()
            .buttonBorderShape(.capsule)
            .controlSize(.large)
            .shadow(color: .black.opacity(NoticeBacking.shadowOpacity), radius: NoticeBacking.shadowRadius, y: 2)
            .disabled(request.stage == .checking)
            .keyboardShortcut(.return, modifiers: .command)
            .accessibilityLabel(
                request.stage == .notRecognized
                    ? "\(FaceIDWords.notRecognized), \(FaceIDWords.tryAgain)" : FaceIDWords.use(state.name)
            )
            .accessibilityHint(FaceIDWords.useHint(state.name))
            .accessibilityIdentifier("faceid-use")
            .modifier(FocusOnArrival(id: request.id))
            if request.stage == .notRecognized {
                Text(FaceIDWords.notRecognized)
                    .font(.footnote.weight(.semibold))
                    .padding(.horizontal, 12)
                    .padding(.vertical, 5)
                    .noticeBacking(.capsule)
                    .accessibilityHidden(true)
            }
        }
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("faceid-pill")
        .interfaceFeedback(.impact(weight: .light), trigger: request.id)
    }
}

// MARK: C: the tab on the keys' edge

/// A tab on the edge where the side keys are, near the top: Andarium's own
/// edge, with the glyph and the name, breathing while it waits.
struct FaceIDTabOverlay: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if FaceIDDesign.moment == .tab, model.faceID.failure == nil, let request = model.faceID.request {
            let leading = model.session.keysSide == .left
            FaceIDTab(request: request, leading: leading)
                .padding(
                    .top, StatsPlacement.noticeTop(statsShowing: model.session.showStats, lift: model.hudLift) + 36
                )
                .frame(maxWidth: .infinity, maxHeight: .infinity, alignment: leading ? .topLeading : .topTrailing)
                .transition(.move(edge: leading ? .leading : .trailing).combined(with: .opacity))
        }
    }
}

struct FaceIDTab: View {
    @Environment(AppModel.self) private var model
    let request: FaceIDRequest
    let leading: Bool

    var body: some View {
        let state = model.faceID
        Button(action: { model.useFaceID() }) {
            VStack(spacing: 6) {
                if request.stage == .checking {
                    ProgressView().frame(height: 30)
                } else {
                    Image(systemName: request.stage == .notRecognized ? "arrow.clockwise" : state.symbol)
                        .font(.system(size: 28, weight: .regular))
                        .symbolEffect(.pulse, options: .repeating, isActive: request.stage == .waiting)
                }
                Text(request.stage == .notRecognized ? FaceIDWords.tryAgain : state.name)
                    .font(.caption.weight(.semibold))
                    .multilineTextAlignment(.center)
                    .fixedSize(horizontal: false, vertical: true)
                FaceIDInlineKeys(state: state).font(.caption2.weight(.semibold)).opacity(0.7)
            }
            .foregroundStyle(Color(NoticeBacking.buttonWords))
            .frame(width: 76)
            .padding(.vertical, 14)
            .padding(leading ? .trailing : .leading, 4)
            .noticeBacking(
                UnevenRoundedRectangle(
                    topLeadingRadius: leading ? 0 : 20, bottomLeadingRadius: leading ? 0 : 20,
                    bottomTrailingRadius: leading ? 20 : 0, topTrailingRadius: leading ? 20 : 0))
        }
        .buttonStyle(.plain)
        .disabled(request.stage == .checking)
        .keyboardShortcut(.return, modifiers: .command)
        .accessibilityLabel(
            request.stage == .notRecognized
                ? "\(FaceIDWords.notRecognized), \(FaceIDWords.tryAgain)" : FaceIDWords.use(state.name)
        )
        .accessibilityHint(FaceIDWords.useHint(state.name))
        .accessibilityIdentifier("faceid-tab")
        .modifier(FocusOnArrival(id: request.id))
        .interfaceFeedback(.impact(weight: .light), trigger: request.id)
        .overlay(alignment: leading ? .bottomLeading : .bottomTrailing) {
            if request.stage == .notRecognized {
                Text(FaceIDWords.notRecognized)
                    .font(.footnote.weight(.semibold))
                    .padding(.horizontal, 12)
                    .padding(.vertical, 5)
                    .noticeBacking(.capsule)
                    .fixedSize()
                    .offset(x: leading ? 8 : -8, y: 34)
                    .accessibilityHidden(true)
            }
        }
    }
}

// MARK: When it fails

/// What a failure says, and the way out where there is one.
struct FaceIDNotice: View {
    @Environment(AppModel.self) private var model
    let failure: FaceIDFailure

    struct Words: Equatable {
        let symbol: String
        let title: String
        let text: String
        let opensSettings: Bool
    }

    static func words(_ failure: FaceIDFailure, state: FaceIDState, device: String) -> Words {
        let name = state.name
        return switch failure {
        case .lockedOut:
            Words(
                symbol: "lock.fill", title: FaceIDWords.lockedTitle(name), text: FaceIDWords.lockedText(device: device),
                opensSettings: false)
        case .denied:
            Words(
                symbol: "hand.raised.fill", title: FaceIDWords.deniedTitle(name), text: FaceIDWords.deniedText(name),
                opensSettings: true)
        case .notReady:
            Words(
                symbol: state.symbol, title: FaceIDWords.notReadyTitle(name),
                text: FaceIDWords.notReadyText(name, device: device), opensSettings: false)
        case .facesChanged:
            Words(
                symbol: "person.crop.circle.badge.exclamationmark",
                title: FaceIDWords.changedTitle(name, device: device),
                text: FaceIDWords.changedText, opensSettings: false)
        case .linkLost:
            Words(
                symbol: "bolt.horizontal.circle", title: FaceIDWords.lostTitle(name), text: FaceIDWords.lostText,
                opensSettings: false)
        }
    }

    var body: some View {
        let words = Self.words(failure, state: model.faceID, device: model.host.name)
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: words.symbol)
                .font(.title3)
                .foregroundStyle(.orange)
                .frame(width: 28)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 4) {
                Text(words.title)
                    .noticeTitleText()
                    .fixedSize(horizontal: false, vertical: true)
                Text(words.text.keepingTogether)
                    .noticeBodyText()
                    .fixedSize(horizontal: false, vertical: true)
                if words.opensSettings {
                    Button(action: { model.openSettings() }) {
                        Text(FaceIDWords.openSettings)
                            .font(.subheadline.weight(.semibold))
                            .noticeButtonWords()
                    }
                    .buttonStyle(.bordered)
                    .buttonBorderShape(.capsule)
                    .padding(.top, 4)
                    .accessibilityIdentifier("faceid-notice-settings")
                }
            }
            Spacer(minLength: 0)
            Button(action: { model.dismissFaceIDFailure() }) {
                Image(systemName: "xmark")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(.secondary)
                    .frame(width: 44, height: 44)
                    .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .padding(-8)
            .accessibilityLabel(AndroidAppsWords.dismiss)
            .accessibilityIdentifier("faceid-notice-close")
        }
        .padding(.vertical, 12)
        .padding(.horizontal, 14)
        .noticeBacking()
        .frame(maxWidth: 480)
        .padding(.horizontal, 24)
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("faceid-notice")
    }
}

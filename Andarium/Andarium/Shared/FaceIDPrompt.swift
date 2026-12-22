// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The control over Android while its sensor asks, and what is said where it
/// was when a scan cannot be answered. iOS's own sheet comes only from the
/// person's tap on it (or ⌘Return, or a game controller's Home button): a
/// request of Android's never raises it. The control sits at the top, away
/// from Android's PIN pad and its prompt sheet at the bottom, or, while
/// Android is turned sideways, at the side of the top that Android's prompt
/// there leaves free (`TurnedHudPlacement.besidePrompt`). It goes when Android
/// stops asking.
struct FaceIDPromptSlot: View {
    @Environment(AppModel.self) private var model
    @Environment(\.faceIDBesidePrompt) private var besidePrompt
    @Environment(\.layoutDirection) private var layoutDirection

    /// The side the card keeps to beside Android's prompt, which is the person's own whichever way the words run.
    private var besideAlignment: Alignment {
        (besidePrompt?.side == .left) == (layoutDirection == .leftToRight) ? .leading : .trailing
    }

    /// Whether the slot draws anything in the notices' column, for it to make room.
    static func showing(_ model: AppModel) -> Bool {
        model.faceID.failure != nil || model.faceID.request != nil
    }

    var body: some View {
        if let failure = model.faceID.failure {
            FaceIDNotice(failure: failure)
                .frame(maxWidth: besidePrompt == nil ? nil : .infinity, alignment: besideAlignment)
                .transition(.move(edge: .top).combined(with: .opacity))
        } else if let request = model.faceID.request {
            // Another request is another control: a press that began on the one that went does not reach it. A
            // later try of the same request (after a miss) is the same control.
            FaceIDBanner(request: request)
                .id(request.id)
                .frame(maxWidth: besidePrompt == nil ? nil : .infinity, alignment: besideAlignment)
                .transition(.move(edge: .top).combined(with: .opacity))
        }
    }
}

/// The card's size: at most `NoticeBacking.cardWidth` wide in the middle, or `besidePrompt`'s width at its side. A
/// card too narrow for one row stacks its parts.
private struct FaceIDCardFrame: ViewModifier {
    let besidePrompt: BesidePrompt?

    static func stacked(_ besidePrompt: BesidePrompt?) -> Bool { besidePrompt.map { $0.width < 360 } ?? false }

    func body(content: Content) -> some View {
        content
            .noticeBacking()
            .frame(maxWidth: besidePrompt?.width ?? NoticeBacking.cardWidth)
            .padding(.horizontal, besidePrompt == nil ? 24 : ClosedKeysPlacement.neighbourInset)
            .accessibilityElement(children: .contain)
    }
}

extension EnvironmentValues {
    /// The card's place while it stands beside Android's prompt (`TurnedHudPlacement.besidePrompt`).
    @Entry var faceIDBesidePrompt: BesidePrompt?
}

// MARK: The keys that answer too

/// The key or button that answers as a tap does, shown only while a keyboard
/// or a controller is connected. The symbols are the keys' own.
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

    var body: some View {
        switch request.stage {
        case .checking:
            ProgressView()
                .accessibilityLabel(FaceIDWords.use(name))
        case .waiting:
            Text(FaceIDWords.use(name))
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

// MARK: The notice card

/// A notice like the others over Android: the glyph, what Android asks, the
/// button and a close that cancels the scan.
struct FaceIDBanner: View {
    @Environment(AppModel.self) private var model
    @Environment(\.faceIDBesidePrompt) private var besidePrompt
    let request: FaceIDRequest

    var body: some View {
        Group {
            if FaceIDCardFrame.stacked(besidePrompt) {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        symbol
                        Spacer(minLength: 0)
                        closeButton
                    }
                    words
                    answerButton(filling: true)
                }
            } else {
                HStack(alignment: .center, spacing: 12) {
                    symbol
                    words
                    Spacer(minLength: 0)
                    answerButton(filling: false)
                    closeButton
                }
            }
        }
        .padding(.vertical, 10)
        .padding(.horizontal, 14)
        .modifier(FaceIDCardFrame(besidePrompt: besidePrompt))
        .accessibilityIdentifier("faceid-banner")
        .turnedSlot(.faceID)
        .interfaceFeedback(.impact(weight: .light), trigger: request.id)
    }

    private var symbol: some View {
        Image(systemName: model.faceID.symbol)
            .font(.title2)
            .foregroundStyle(Color.accentColor)
            .symbolEffect(.pulse, options: .repeating, isActive: request.stage == .waiting)
            .accessibilityHidden(true)
    }

    private var words: some View {
        VStack(alignment: .leading, spacing: 3) {
            Text(request.stage == .notRecognized ? FaceIDWords.notRecognized : title)
                .noticeTitleText()
                .fixedSize(horizontal: false, vertical: true)
            FaceIDKeyHints()
        }
    }

    private func answerButton(filling: Bool) -> some View {
        let state = model.faceID
        return Button(action: { FaceIDBanner.answer(request, in: model) }) {
            FaceIDAnswerLabel(request: request, name: state.name)
                .font(.subheadline.weight(.semibold))
                .noticeButtonWords()
                .lineLimit(filling ? 2 : 1)
                .fixedSize(horizontal: !filling, vertical: true)
                .frame(maxWidth: filling ? .infinity : nil)
        }
        .buttonStyle(.bordered)
        .buttonBorderShape(.capsule)
        .disabled(request.stage == .checking)
        .keyboardShortcut(.return, modifiers: .command)
        .accessibilityHint(FaceIDWords.useHint(state.name))
        .accessibilityIdentifier("faceid-use")
        .modifier(FocusOnArrival(id: request.id))
    }

    private var closeButton: some View {
        Button(action: { FaceIDBanner.close(request, in: model) }) {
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
        .turnedReadingOrder(TurnedReadingRank.close)
    }

    private var title: String { request.kind == .scan ? FaceIDWords.scanTitle : FaceIDWords.setupTitle }

    /// The button's action: the check of the showing the banner was drawn for, which is the control the person saw
    /// and pressed. Whatever request the model holds when this runs is not looked at.
    static func answer(_ request: FaceIDRequest, in model: AppModel) {
        model.useFaceID(expected: request.shown)
    }

    /// The close's action: the cancel of the showing the banner was drawn for.
    static func close(_ request: FaceIDRequest, in model: AppModel) {
        model.cancelFaceIDRequest(expected: request.shown)
    }
}

// MARK: When it fails

/// What a failure says, and the way out where there is one.
struct FaceIDNotice: View {
    @Environment(AppModel.self) private var model
    @Environment(\.faceIDBesidePrompt) private var besidePrompt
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
        Group {
            if FaceIDCardFrame.stacked(besidePrompt) {
                VStack(alignment: .leading, spacing: 8) {
                    HStack {
                        symbol(words)
                        Spacer(minLength: 0)
                        closeButton
                    }
                    saying(words)
                }
            } else {
                HStack(alignment: .top, spacing: 12) {
                    symbol(words)
                    saying(words)
                    Spacer(minLength: 0)
                    closeButton
                }
            }
        }
        .padding(.vertical, 12)
        .padding(.horizontal, 14)
        .modifier(FaceIDCardFrame(besidePrompt: besidePrompt))
        .accessibilityIdentifier("faceid-notice")
        .turnedSlot(.faceID)
    }

    private func symbol(_ words: Words) -> some View {
        Image(systemName: words.symbol)
            .font(.title3)
            .foregroundStyle(.orange)
            .frame(width: 28)
            .accessibilityHidden(true)
    }

    private func saying(_ words: Words) -> some View {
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
    }

    private var closeButton: some View {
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
        .turnedReadingOrder(TurnedReadingRank.close)
    }
}

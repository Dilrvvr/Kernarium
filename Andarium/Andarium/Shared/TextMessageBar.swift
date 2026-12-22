// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The text message bar, up over the running session while the model says so
/// (`TextMessageState.isOpen`). Android stays in sight above it, so the app
/// that waits for a code can be read while the code is typed.
struct TextMessageBarOverlay: View {
    @Environment(AppModel.self) private var model
    /// Where the iPad's keyboard is while it is undocked, and the window's space for the bar, all in the
    /// window's coordinates.
    @State private var keyboard = UndockedKeyboard()
    @State private var barFrame = CGRect.zero
    /// Whether one of the bar's fields has the keyboard.
    @State private var fieldFocused = false

    var body: some View {
        // What the bar and its keyboard cover is told to the key bar under them (`SessionState.textBarCovers`).
        // A docked keyboard is the safe area's: the bar sits on it, as the system lays it out. An undocked
        // one (floating, split, detached) is not: the system's safe area leaves a band of the keyboard's height
        // at the bottom whether or not the keyboard is there. While one is on screen the bar is placed from the
        // keyboard's own frame alone (`TextBarKeyboard`): at the bottom of the window unless the keyboard
        // covers it there, and then directly above the keyboard if the whole bar fits.
        GeometryReader { proxy in
            let space = proxy.frame(in: .global)
            let lift = keyboardLift(in: space)
            let shift = keyboard.frame == nil ? 0 : keyboard.bottom - lift - space.maxY
            ZStack {
                if model.session.textMessage.isOpen {
                    TextMessageBar(fieldFocused: $fieldFocused)
                        .takesTouchesFromAndroid(.messageBar) { [weak model, keyboard = $keyboard] bar in
                            // A bar that is closed takes none while it leaves.
                            guard model?.session.textMessage.isOpen == true else { return [] }
                            let keyboard = keyboard.wrappedValue
                            return KeyBar.textBarCovers(
                                bar: bar, spaceBottom: proxy.frame(in: .global).maxY,
                                windowBottom: keyboard.bottom, keyboard: keyboard.frame)
                        }
                        .onGeometryChange(for: CGRect.self) {
                            $0.frame(in: .global)
                        } action: {
                            barFrame = $0
                        }
                        // The space the system leaves can be shorter than the bar (a keyboard dragged high on a
                        // short screen): a frame of exactly its size keeps the bar's bottom at its bottom.
                        .frame(width: proxy.size.width, height: proxy.size.height, alignment: .bottom)
                        .offset(y: shift)
                        .transition(.move(edge: .bottom).combined(with: .opacity))
                }
            }
            .animation(.snappy, value: model.session.textMessage.isOpen)
            .animation(.snappy, value: lift)
            .animation(.snappy, value: keyboard.frame == nil)
            .onChange(of: covers(spaceBottom: space.maxY), initial: true) { _, now in
                model.session.textBarCovers = now
            }
        }
        .background {
            // Only the bar's own fields, while it is open, are asked for the keyboard's frame (`UndockedKeyboardView`).
            UndockedKeyboardReader(barFieldFocused: model.session.textMessage.isOpen && fieldFocused) { keyboard = $0 }
        }
        // A line counts as told only while the application is active. The application's own state is
        // read, never SwiftUI's scenePhase: the root is hosted by UIKit (`AndariumHostingController`), where
        // scenePhase stays at .background, so no line would ever have counted as told.
        .onAppear { model.textMessageSceneChanged(active: UIApplication.shared.applicationState == .active) }
        .onReceive(NotificationCenter.default.publisher(for: UIApplication.didBecomeActiveNotification)) { _ in
            model.textMessageSceneChanged(active: true)
        }
        .onReceive(NotificationCenter.default.publisher(for: UIApplication.willResignActiveNotification)) { _ in
            model.textMessageSceneChanged(active: false)
        }
    }
}

private extension TextMessageBarOverlay {
    /// What the bar covers (`KeyBar.textBarCovers`); `spaceBottom` is where the system ends its space.
    func covers(spaceBottom: CGFloat) -> [CGRect] {
        KeyBar.textBarCovers(
            bar: model.session.textMessage.isOpen ? barFrame : nil, spaceBottom: spaceBottom,
            windowBottom: keyboard.bottom, keyboard: keyboard.frame)
    }

    /// How far the bar rises from the bottom of the window's safe area. `space` is the overlay's frame in the
    /// window's coordinates, and the bar is centred in it.
    func keyboardLift(in space: CGRect) -> CGFloat {
        guard let frame = keyboard.frame else { return 0 }
        // The bar's own space: its width, from the window's top safe area to its bottom one.
        let origin = CGPoint(x: space.midX - barFrame.width / 2, y: keyboard.top)
        return TextBarKeyboard.lift(
            container: CGSize(width: barFrame.width, height: keyboard.bottom - keyboard.top), bar: barFrame.height,
            keyboard: frame.offsetBy(dx: -origin.x, dy: -origin.y))
    }
}

private enum TextMessageField: Hashable {
    case sender, text
}

private extension Color {
    /// The bar's second-rank text: a caption, a label, a count, a placeholder. The
    /// system's secondary colour measures 2.9-3.5:1 on the bar's light backing;
    /// this one is at least 4.5:1 on it and on the fields' fill, in both appearances.
    static var barSecondary: Color { Color(.label).opacity(0.62) }

    /// The check beside a good line: the system green in dark, which is 10:1 on the dark
    /// backing, and a deeper green in light, where the system green is 2.2:1 on white.
    static var barGood: Color {
        Color(UIColor { $0.userInterfaceStyle == .dark ? .systemGreen : UIColor(red: 0, green: 0.5, blue: 0.2, alpha: 1) })
    }
}

/// SwiftUI exposes autocorrection separately from the UIKit punctuation traits.
private struct SenderPunctuationTraits: UIViewRepresentable {
    func makeUIView(context: Context) -> Marker {
        let marker = Marker()
        marker.isUserInteractionEnabled = false
        return marker
    }

    func updateUIView(_ view: Marker, context: Context) { view.updateTraits() }

    final class Marker: UIView {
        override func didMoveToWindow() {
            super.didMoveToWindow()
            updateTraits()
        }

        override func layoutSubviews() {
            super.layoutSubviews()
            updateTraits()
        }

        func updateTraits() {
            // The background covers the sender field. Find the UIKit input
            // at its centre once SwiftUI has laid out both views.
            Task { @MainActor [weak self] in
                guard let self, let window, !bounds.isEmpty else { return }
                let centre = convert(CGPoint(x: bounds.midX, y: bounds.midY), to: window)
                var ancestor = superview
                while let view = ancestor, view !== window {
                    if let field = senderField(in: view, at: centre, in: window) {
                        if field.smartQuotesType != .no { field.smartQuotesType = .no }
                        if field.smartDashesType != .no { field.smartDashesType = .no }
                        return
                    }
                    ancestor = view.superview
                }
            }
        }

        private func senderField(in view: UIView, at point: CGPoint, in window: UIWindow) -> UITextField? {
            if let field = view as? UITextField, field.bounds.contains(field.convert(point, from: window)) {
                return field
            }
            for child in view.subviews {
                if let field = senderField(in: child, at: point, in: window) { return field }
            }
            return nil
        }
    }
}

/// The bar's top edge: what the bar is (the Settings row's symbol, "Text
/// message" and a line of who receives it) with Close beside it, and under
/// that who the message is from. It is one view so that the edge can change
/// without the fields under it changing.
private struct TextMessageBarHeader: View {
    @Environment(AppModel.self) private var model
    var focus: FocusState<TextMessageField?>.Binding
    /// VoiceOver starts on the title when the bar comes up.
    var titleFocused: AccessibilityFocusState<Bool>.Binding

    var body: some View {
        let state = model.session.textMessage
        let sending = state.progress == .sending
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 10) {
                IconTile(symbol: "message.fill")
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 1) {
                    Text(SmsMessages.name)
                        .font(.subheadline.weight(.semibold))
                        .accessibilityAddTraits(.isHeader)
                        .accessibilityFocused(titleFocused)
                    Text(SmsMessages.caption)
                        .font(.caption)
                        .foregroundStyle(Color.barSecondary)
                        .lineLimit(1)
                        .minimumScaleFactor(0.85)
                }
                Spacer(minLength: 0)
                Button(SmsMessages.close, systemImage: "xmark") { model.closeTextMessage() }
                    .disabled(sending)
                    .labelStyle(.iconOnly)
                    .font(.footnote.weight(.semibold))
                    .frame(width: 32, height: 32)
                    .background(Color(.tertiarySystemFill), in: Circle())
                    .foregroundStyle(Color.barSecondary)
                    .accessibilityIdentifier("text-message-close")
            }
            HStack(spacing: 6) {
                Text(SmsMessages.fromLabel)
                    .foregroundStyle(Color.barSecondary)
                    .accessibilityHidden(true)
                // No content type: iOS would offer the person's own number.
                // The title is no text: the accessibility label below names the field, and
                // a literal "" would put an empty key into the String Catalog.
                TextField(text: Binding(
                    get: { state.shownSender }, set: { model.setTextMessageSender($0) }),
                    prompt: Text(SmsMessages.senderPlaceholder).foregroundStyle(Color.barSecondary)
                ) { Text(verbatim: "") }
                    .autocorrectionDisabled()
                    .textInputAutocapitalization(.never)
                    .submitLabel(.next)
                    .onSubmit { focus.wrappedValue = .text }
                    .focused(focus, equals: .sender)
                    .opacity(sending ? 0.5 : 1)
                    .accessibilityLabel(SmsMessages.from)
                    .accessibilityHint(SmsMessages.senderHint(rules: state.senderRules))
                    .accessibilityIdentifier("text-message-sender")
                    .background(SenderPunctuationTraits())
                    .frame(maxWidth: 200)
            }
            .font(.subheadline)
            .padding(.horizontal, 14)
            .frame(height: 36)
            .background(Color(.tertiarySystemFill), in: Capsule())
        }
    }
}

/// The sender, the message and Send, with what is wrong or how the last send
/// went between them. What is typed and the send are the run's
/// (`TextMessageState`), so the bar holds nothing of its own but the focus.
struct TextMessageBar: View {
    @Environment(AppModel.self) private var model
    @Environment(\.androidTurn) private var turn
    /// Whether a field of the bar has the keyboard, for what is placed around the keyboard.
    @Binding var fieldFocused: Bool
    @FocusState private var focus: TextMessageField?
    @AccessibilityFocusState private var titleFocused: Bool
    @AccessibilityFocusState private var statusFocused: Bool

    init(fieldFocused: Binding<Bool> = .constant(false)) {
        _fieldFocused = fieldFocused
    }

    var body: some View {
        let state = model.session.textMessage
        let sending = state.progress == .sending
        VStack(alignment: .leading, spacing: 10) {
            TextMessageBarHeader(focus: $focus, titleFocused: $titleFocused)
            if let status = state.status(availability: model.textMessageAvailability) {
                statusLine(status)
                    .accessibilityFocused($statusFocused)
            }
            HStack(alignment: .bottom, spacing: 8) {
                // The one-time code type lets iOS offer a code that has just
                // come to the person's phone.
                TextField(text: Binding(
                    get: { state.shownText }, set: { model.setTextMessageText($0) }),
                    prompt: Text(SmsMessages.name).foregroundStyle(Color.barSecondary),
                    axis: .vertical
                ) { Text(verbatim: "") }
                    .lineLimit(1...4)
                    .textContentType(.oneTimeCode)
                    .focused($focus, equals: .text)
                    .opacity(sending ? 0.5 : 1)
                    .padding(.horizontal, 14)
                    .padding(.vertical, 10)
                    .background(Color(.tertiarySystemFill), in: .rect(cornerRadius: 20))
                    .accessibilityLabel(SmsMessages.message)
                    .accessibilityIdentifier("text-message-text")
                // Send stays where it is while the message goes, disabled and
                // labelled "Sending…", so VoiceOver focus is kept on it and the
                // result follows on the same element.
                Button {
                    model.sendTextMessage()
                } label: {
                    Group {
                        if sending {
                            ProgressView()
                        } else {
                            Image(systemName: "arrow.up")
                                .font(.body.weight(.semibold))
                        }
                    }
                    .frame(width: 30, height: 30)
                }
                .buttonStyle(.glassProminent)
                .buttonBorderShape(.circle)
                .disabled(sending || !model.canSendTextMessage)
                .keyboardShortcut(.return, modifiers: .command)
                .accessibilityLabel(sending ? SmsMessages.sending : SmsMessages.send)
                .accessibilityIdentifier("text-message-send")
            }
        }
        .padding(12)
        // Glass alone shows whatever Android draws behind it, and the words
        // measured under 4.5:1 over some screens. The opaque backing the screen
        // reader card has keeps every word readable over any screen.
        .background(Color(.secondarySystemGroupedBackground), in: .rect(cornerRadius: 28))
        .glassEffect(.regular, in: .rect(cornerRadius: 28))
        .frame(maxWidth: 560)
        .padding(.horizontal, 10)
        .padding(.bottom, 6)
        .accessibilityElement(children: .contain)
        // Upright the bar is read before the pieces without a rank.
        .accessibilitySortPriority(turn == .upright ? 0 : TurnedSlot.barOverPieces)
        // The fields kept the keyboard through the send; once Android has
        // answered, the message box is where the typing goes on.
        .onChange(of: sending) { was, now in
            if was && !now { focus = .text }
        }
        .onChange(of: focus != nil) { _, now in fieldFocused = now }
        .onDisappear { fieldFocused = false }
        // Android is paused for lack of space: the keyboard goes, so that the
        // pause card does not cover the bar's title and Close.
        .onChange(of: model.textMessageAvailability) { _, now in
            if now == .paused { focus = nil }
            // A result that waited for its line while Android was paused is shown now.
            model.presentTextMessageLine()
        }
        // A request to take VoiceOver to the status line: a result that was not
        // told yet, asked about again, or the cut-off line.
        .onChange(of: state.statusFocusRequests) { statusFocused = true }
        .onChange(of: statusFocused) { _, focused in
            if focused { model.textMessageLineFocused() }
        }
        .task {
            guard state.progress != .sending else { return }
            try? await Task.sleep(for: .milliseconds(300))
            // The bar opened with the cut-off line while VoiceOver runs: it is
            // read first, and the keyboard's focus move waits for the person.
            if state.skipsKeyboardFocus {
                statusFocused = true
                return
            }
            // The message box takes the keys once the bar has come up, unless
            // Android is paused and the pause card is over the bar.
            if model.textMessageAvailability != .paused { focus = .text }
            // After the keyboard's focus, which VoiceOver would follow: it
            // starts on the title, then reads the line under it.
            try? await Task.sleep(for: .milliseconds(400))
            titleFocused = true
        }
    }

    private func statusLine(_ status: TextMessageStatus) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 6) {
            // What is wrong, and what went well, is a symbol beside the words:
            // the words themselves stay in the primary colour and VoiceOver
            // reads them once, not the symbol.
            switch status.tone {
            case .good:
                Image(systemName: "checkmark.circle.fill")
                    .foregroundStyle(Color.barGood)
                    .accessibilityHidden(true)
            case .problem:
                Image(systemName: "exclamationmark.triangle.fill")
                    .foregroundStyle(.red)
                    .accessibilityHidden(true)
            case .info:
                EmptyView()
            }
            Text(status.words)
                .foregroundStyle(status.tone == .info ? Color.barSecondary : Color.primary)
                .fixedSize(horizontal: false, vertical: true)
        }
        .font(.footnote)
        .frame(maxWidth: .infinity, alignment: .leading)
        .accessibilityIdentifier("text-message-status")
    }
}

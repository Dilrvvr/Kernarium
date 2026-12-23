// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SafariServices
import SwiftUI

extension View {
    /// The guided setup of the reads, over Home while the model's setup has a screen (`ClipboardSetup.screen`).
    func clipboardSetupSheet() -> some View { modifier(ClipboardSetupPresentation()) }
}

private struct ClipboardSetupPresentation: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        content.sheet(
            isPresented: Binding(
                get: { model.clipboardSetup.screen != nil },
                set: { if !$0 { model.skipClipboardSetup() } })
        ) {
            ClipboardSetupSheet().environment(model)
        }
    }
}

/// The sheet of the guided setup, in the shape of the Face ID question. Its first button is the next step and its
/// second Not now, and closing it loses nothing: the Clipboard switch stays on. The first button waits while a step
/// works; Not now and the swipe never do.
struct ClipboardSetupSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.verticalSizeClass) private var height
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @AccessibilityFocusState private var focus: Focus?
    /// The screen last shown, which stands while the sheet goes.
    @State private var last = ClipboardSetup.Screen.firstPaste

    private enum Focus: Hashable { case title, step }

    private var screen: ClipboardSetup.Screen { model.clipboardSetup.screen ?? last }
    private var busy: Bool { model.clipboardSetup.busy }
    private var ends: Bool { if case .end = screen { true } else { false } }
    /// An iPhone on its side: no picture, and the buttons side by side.
    private var low: Bool { height == .compact }

    var body: some View {
        VStack(spacing: 0) {
            ScrollView {
                VStack(spacing: low ? 14 : 22) {
                    if !low {
                        Image(systemName: ends ? "checkmark.circle" : "doc.on.clipboard")
                            .font(.system(size: 52, weight: .regular))
                            .foregroundStyle(Color.accentColor)
                            .frame(height: 62)
                            .padding(.top, 34)
                            .accessibilityHidden(true)
                    }
                    VStack(spacing: 8) {
                        Text(ends ? ClipboardWords.setupOnTitle : ClipboardWords.accessTitle)
                            .font(.title2.weight(.bold))
                            .accessibilityAddTraits(.isHeader)
                            .accessibilityFocused($focus, equals: .title)
                            .accessibilityIdentifier("clipboard-setup-title")
                        if let reason {
                            Text(reason).foregroundStyle(.secondary)
                        }
                    }
                    .multilineTextAlignment(.center)
                    .fixedSize(horizontal: false, vertical: true)
                    .padding(.top, low ? 24 : 0)
                    VStack(alignment: .leading, spacing: 18) { rows }
                        .padding(.horizontal, 8)
                }
                .padding(.horizontal, 28)
                .padding(.bottom, 16)
                .frame(maxWidth: 520)
                .frame(maxWidth: .infinity)
            }
            .scrollBounceBehavior(.basedOnSize)
            buttons
                .frame(maxWidth: 520)
                .padding(.horizontal, 24)
                .padding(.bottom, low ? 8 : 16)
        }
        .presentationDetents([.large])
        .presentationSizing(.form)
        .animation(reduceMotion ? .easeInOut(duration: 0.2) : .default, value: screen)
        .onChange(of: model.clipboardSetup.screen) { _, next in
            guard let next else { return }
            last = next
            // VoiceOver goes on where the setup goes on.
            if case .end = next { focus = .title } else if case .settings = next { focus = .step }
        }
        .onAppear { if let now = model.clipboardSetup.screen { last = now } }
        .sheet(item: copyPage) { page in
            ClipboardCopyView(
                url: page.url, closed: { model.clipboardCopyPageClosed() },
                loaded: { model.clipboardCopyPageDidLoad($0) }
            )
            .ignoresSafeArea()
        }
    }

    private var copyPage: Binding<ClipboardCopyAddress?> {
        Binding(
            get: { model.clipboardCopyPageURL.map(ClipboardCopyAddress.init) },
            set: { if $0 == nil { model.clipboardCopyPageClosed() } })
    }

    private var reason: String? {
        switch screen {
        case .firstPaste: ClipboardWords.setupAsksEachTime
        case .settings(_, let denied): denied ? ClipboardWords.setupDenied : ClipboardWords.setupAsksEachTime
        case .end: nil
        }
    }

    @ViewBuilder private var rows: some View {
        switch screen {
        case .firstPaste:
            row("1.circle.fill", ClipboardWords.setupPasteStep, now: true)
            row("2.circle", ClipboardWords.accessMessage, now: false)
        case .settings(.none, _):
            row("gear", ClipboardWords.accessMessage, now: true).accessibilityFocused($focus, equals: .step)
        case .settings(let first, _):
            // What is over is not read out again.
            row(first == .done ? "checkmark.circle.fill" : "1.circle", ClipboardWords.setupPasteStep, now: false)
                .accessibilityHidden(true)
            row("2.circle.fill", ClipboardWords.accessMessage, now: true).accessibilityFocused($focus, equals: .step)
        case .end(let end):
            row("doc.on.doc", ClipboardWords.setupWorks, now: true)
            switch end {
            case .allowed: EmptyView()
            case .returned: row("gear", ClipboardWords.setupStillAsks, now: true)
            case .later: row("hand.tap", ClipboardWords.setupPasteStep, now: true)
            }
        }
    }

    private func row(_ symbol: String, _ text: String, now: Bool) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 14) {
            Image(systemName: symbol)
                .font(.title3)
                .foregroundStyle(now || symbol == "checkmark.circle.fill" ? Color.accentColor : .secondary)
                .frame(width: 30)
                .accessibilityHidden(true)
            Text(text.keepingTogether)
                .foregroundStyle(now ? .primary : .secondary)
                .fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 0)
        }
        .accessibilityElement(children: .combine)
    }

    @ViewBuilder private var buttons: some View {
        if low {
            HStack(spacing: 12) {
                second.frame(maxWidth: .infinity)
                first
            }
        } else {
            VStack(spacing: 4) {
                first
                // The first button stays where it is when there is no second one.
                second
            }
        }
    }

    private var first: some View {
        Button {
            switch screen {
            case .firstPaste: model.continueClipboardSetup()
            case .settings: model.openSettingsFromClipboardSetup()
            case .end: model.finishClipboardSetup()
            }
        } label: {
            Text(firstTitle).font(.headline).frame(maxWidth: .infinity, minHeight: 34)
        }
        .buttonStyle(.glassProminent)
        .controlSize(.large)
        .disabled(busy)
        .accessibilityIdentifier("clipboard-setup-first")
    }

    private var firstTitle: String {
        switch screen {
        case .firstPaste: ClipboardWords.setupContinue
        case .settings: NetworkWords.settingsLabel
        case .end: String(localized: "Done")
        }
    }

    @ViewBuilder private var second: some View {
        let title: String? =
            switch screen {
            case .firstPaste, .settings: LocationNoticeWords.notNow
            case .end(.returned): NetworkWords.settingsLabel
            case .end: nil
            }
        if let title {
            Button(title) {
                if ends { model.openSettingsFromClipboardSetup() } else { model.skipClipboardSetup() }
            }
            .font(.body.weight(.semibold))
            .frame(minHeight: 44)
            // Not now stays while a step works: the pasteboard's service may take any length of time.
            .accessibilityIdentifier("clipboard-setup-second")
        } else {
            Color.clear.frame(height: 44).accessibilityHidden(true)
        }
    }
}

private struct ClipboardCopyAddress: Identifiable {
    let url: URL
    var id: URL { url }
}

/// The Copy page (`ClipboardCopyPage`) in Safari's view, whose copy alone counts as another application's.
private struct ClipboardCopyView: UIViewControllerRepresentable {
    let url: URL
    let closed: () -> Void
    let loaded: (Bool) -> Void

    func makeCoordinator() -> Coordinator { Coordinator(closed: closed, loaded: loaded) }

    func makeUIViewController(context: Context) -> SFSafariViewController {
        let page = SFSafariViewController(url: url)
        page.dismissButtonStyle = .cancel
        page.delegate = context.coordinator
        return page
    }

    func updateUIViewController(_ page: SFSafariViewController, context: Context) {}

    final class Coordinator: NSObject, SFSafariViewControllerDelegate {
        private let closed: () -> Void
        private let loaded: (Bool) -> Void

        init(closed: @escaping () -> Void, loaded: @escaping (Bool) -> Void) {
            self.closed = closed
            self.loaded = loaded
        }

        func safariViewControllerDidFinish(_ controller: SFSafariViewController) { closed() }

        func safariViewController(
            _ controller: SFSafariViewController, didCompleteInitialLoad didLoadSuccessfully: Bool
        ) {
            loaded(didLoadSuccessfully)
        }
    }
}

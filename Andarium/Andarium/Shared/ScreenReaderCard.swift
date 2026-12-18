// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// Rises over Android's screen while VoiceOver runs and Android's screen reader
/// is off: it says that VoiceOver cannot read Android's screen, what the
/// screen reader does instead and how to come back to VoiceOver, and asks
/// whether to turn on TalkBack, or the reader the guest last used. Where the
/// system image has no screen reader it says so, once.
struct ScreenReaderCard: View {
    @Environment(AppModel.self) private var model
    @Environment(\.horizontalSizeClass) private var sizeClass
    let card: ScreenReaderSession.Card
    /// VoiceOver's focus on the title: the card is what the person is to deal
    /// with, so it takes the focus as it appears, where a screen change posted
    /// before it was on screen left the cursor on the display.
    @AccessibilityFocusState private var titleFocused: Bool

    var body: some View {
        let reader = model.session.reader
        ZStack {
            Color.black.opacity(0.32).ignoresSafeArea()
            TurnedLayer(alignment: .center) {
                VStack(alignment: .leading, spacing: 14) {
                    switch card {
                    case .ask: ask(reader)
                    case .unavailable: unavailable
                    }
                }
                .padding(20)
                .frame(maxWidth: sizeClass == .regular ? 520 : 380)
                // Glass shows whatever Android draws behind it: over a light screen
                // the body measured 4.05:1 in dark mode. The notices' opaque card
                // keeps the words readable over any screen.
                .noticeBacking(.rect(cornerRadius: 26))
                .padding(24)
                .onCardHalf()
            }
        }
        .transition(.opacity)
        // The card is what the person is to deal with: VoiceOver reaches
        // nothing behind it, and lands on its title.
        .accessibilityElement(children: .contain)
        .accessibilityAddTraits(.isModal)
        // VoiceOver's two-finger scrub answers as the person would by declining.
        .accessibilityAction(.escape) { model.escapeScreenReaderCard() }
        .accessibilityIdentifier("screen-reader-card")
        .task {
            // The focus can move only to an element VoiceOver has been told of.
            try? await Task.sleep(for: .milliseconds(300))
            titleFocused = true
        }
    }

    private func title(_ text: String) -> some View {
        Text(text.keepingTogether)
            .font(.title3.weight(.bold))
            .accessibilityAddTraits(.isHeader)
            .accessibilityFocused($titleFocused)
    }

    /// A button's label across the card where the buttons are stacked.
    @ViewBuilder
    private func fillingWidth(_ label: some View, _ fill: Bool) -> some View {
        if fill { label.frame(maxWidth: .infinity) } else { label }
    }

    /// The card's text is primary: it is read over a screen the person cannot
    /// choose, which secondary text on the glass does not hold against.
    private func body(_ text: String) -> some View {
        Text(text.keepingTogether)
            .font(.subheadline)
            .foregroundStyle(.primary)
            .fixedSize(horizontal: false, vertical: true)
    }

    @ViewBuilder
    private func ask(_ reader: ScreenReaderSession) -> some View {
        title(model.screenReaderCardTitle)
        body(ScreenReaderWords.cantRead)
        body(ScreenReaderWords.canRead)
        body(ScreenReaderWords.wayBack(model.session.keysEdge))
        if let reason = reader.cardFailure {
            // The reason in primary text, with the warning symbol beside it:
            // red text on the glass does not hold its contrast.
            HStack(alignment: .firstTextBaseline, spacing: 8) {
                Image(systemName: "exclamationmark.triangle.fill")
                    .foregroundStyle(.red)
                    .accessibilityHidden(true)
                Text(reason.keepingTogether)
                    .foregroundStyle(.primary)
                    .fixedSize(horizontal: false, vertical: true)
                    .accessibilityIdentifier("screen-reader-card-failure")
            }
            .font(.subheadline)
        }
        // Three answers: Turn On, Not Now (this run) and Don't Ask Again (this
        // guest). Side by side where they fit, with Turn On last; else one
        // under the other, with Turn On first and the permanent answer last,
        // where VoiceOver reads them as they are laid out.
        ViewThatFits(in: .horizontal) {
            HStack(spacing: 10) {
                dontAskAgain(reader)
                Spacer(minLength: 0)
                notNow(reader)
                turnOn(reader)
            }
            VStack(spacing: 10) {
                turnOn(reader, fill: true)
                notNow(reader, fill: true)
                dontAskAgain(reader, fill: true)
            }
        }
    }

    private func notNow(_ reader: ScreenReaderSession, fill: Bool = false) -> some View {
        Button { model.declineScreenReaderCard() } label: { fillingWidth(Text(ScreenReaderWords.notNow), fill) }
            .buttonStyle(.bordered)
            .tint(.primary)
            .disabled(reader.changing != nil)
            .accessibilityIdentifier("screen-reader-card-not-now")
    }

    private func dontAskAgain(_ reader: ScreenReaderSession, fill: Bool = false) -> some View {
        Button { model.declineScreenReaderCard(forGood: true) } label: {
            fillingWidth(Text(ScreenReaderWords.dontAskAgain), fill)
        }
        .buttonStyle(.bordered)
        .tint(.primary)
        .disabled(reader.changing != nil)
        .accessibilityIdentifier("screen-reader-card-dont-ask-again")
    }

    /// Turn On, Try Again after a failure, and "Turning on…" while the change
    /// runs. The button is not disabled for that: a disabled button dims its
    /// label out of reach of the contrast, and a press while it runs says
    /// "Turning on…" and starts nothing (`AppModel.turnOnScreenReaderFromCard`).
    @ViewBuilder
    private func turnOn(_ reader: ScreenReaderSession, fill: Bool = false) -> some View {
        let button = Button {
            model.turnOnScreenReaderFromCard()
        } label: {
            if reader.changing == true {
                fillingWidth(
                    HStack(spacing: 8) {
                        ProgressView()
                        // One line, shrunk where a language runs long (Japanese).
                        Text(ScreenReaderWords.turningOn)
                            .lineLimit(1)
                            .minimumScaleFactor(0.7)
                    }, fill)
            } else {
                fillingWidth(Text(reader.cardFailure != nil ? ScreenReaderWords.tryAgain : ScreenReaderWords.turnOn), fill)
            }
        }
        if reader.changing == true {
            button.buttonStyle(.bordered).tint(.primary).accessibilityIdentifier("screen-reader-card-turn-on")
        } else {
            button.noticePrimaryButton().accessibilityIdentifier("screen-reader-card-turn-on")
        }
    }

    @ViewBuilder
    private var unavailable: some View {
        title(ScreenReaderWords.cantRead)
        body(ScreenReaderWords.noReader)
        HStack {
            Spacer()
            Button(ScreenReaderWords.ok) { model.dismissScreenReaderCard() }
                .noticePrimaryButton()
                .accessibilityIdentifier("screen-reader-card-ok")
        }
    }
}

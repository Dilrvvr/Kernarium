// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_JIT

import GuestHostCore
import SwiftUI

/// The words of the boot screen's JIT question: a person who turned JIT on
/// and whose start cannot use it is asked before it boots without.
enum JitQuestionWords {
    static let title = String(
        localized: "Start without JIT?", table: "JIT",
        comment: "The title of the boot screen's question, asked when the person turned JIT on and this start cannot use it. JIT is a name and stays as it is.")
    static let startWithout = String(
        localized: "Start without JIT", table: "JIT",
        comment: "The button of the boot screen's JIT question that starts Android without JIT. JIT is a name and stays as it is.")
    static let startWithoutHint = String(
        localized: "Runs slower without JIT.", table: "JIT",
        comment: "VoiceOver hint of the button that starts Android without JIT: what the person gives up. JIT is a name and stays as it is.")
    static let disconnected = String(
        localized: "StikDebug disconnected before JIT was ready.", table: "JIT",
        comment: "Why the boot screen asks about JIT: the debugger left before it prepared JIT. StikDebug and JIT are names and stay as they are.")
    static let couldNotPrepare = String(
        localized: "StikDebug could not prepare JIT.", table: "JIT",
        comment: "Why the boot screen asks about JIT: the debugger answered but JIT could not be prepared. StikDebug and JIT are names and stay as they are.")
    static let changed = String(
        localized: "The CPU or memory changed after JIT was prepared.", table: "JIT",
        comment: "Why the boot screen asks about JIT: the virtual machine's CPU or memory no longer fits the prepared JIT. JIT is a name and stays as it is.")

    /// The sentence under the title for a reason. While a preparation goes on
    /// it is the row's own "Preparing JIT", with its spinner.
    static func sentence(for reason: JitQuestion.Reason) -> String {
        switch reason {
        case .noDebugger: disconnected
        case .failed: couldNotPrepare
        case .otherSettings: changed
        case .stillPreparing: JitStatusLook.preparing.title
        case .unsupported: JitStatusLook.unsupportedSentence
        }
    }

    /// What VoiceOver reads for the panel when it shows: the title and the sentence.
    static func spoken(for reason: JitQuestion.Reason) -> String {
        "\(title) \(sentence(for: reason))"
    }
}

/// The question on the boot screen, in the slow notice's place: the same
/// flat panel and button layout. It is a view and not an alert, so that no
/// automation dismisses it. Stop is the cancel button and neither is the
/// default one; Stop comes first in a row and last in a stack.
struct JitQuestionPanel: View {
    let question: JitQuestion
    let dimmed: Bool
    let start: () -> Void
    let stop: () -> Void

    @AccessibilityFocusState private var focused: Bool

    /// Both buttons are the application's ordinary size, as the slow notice's
    /// are: 44 points at the default text size, and no less at any size.
    private static let buttonLabelHeight: CGFloat = 30

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            VStack(alignment: .leading, spacing: 8) {
                Label {
                    Text(JitQuestionWords.title)
                        .font(.headline)
                        .fixedSize(horizontal: false, vertical: true)
                } icon: {
                    Image(systemName: "bolt.slash.fill")
                        .foregroundStyle(Color.accentColor)
                }
                .accessibilityAddTraits(.isHeader)
                HStack(alignment: .firstTextBaseline, spacing: 8) {
                    if question.preparing {
                        ProgressView()
                            .controlSize(.small)
                            .accessibilityHidden(true)
                    }
                    Text(JitQuestionWords.sentence(for: question.reason))
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            // The title and the sentence, read as one, where VoiceOver goes first.
            .accessibilityElement(children: .combine)
            .accessibilityFocused($focused)
            ViewThatFits(in: .horizontal) {
                buttons(lineLimit: 1, axis: .horizontal)
                buttons(lineLimit: nil, axis: .vertical)
            }
        }
        .padding(16)
        .frame(maxWidth: .infinity, alignment: .leading)
        .modifier(BootPanel(dimmed: dimmed, radius: 22))
        .accessibilityElement(children: .contain)
        .accessibilityIdentifier("boot-jit-question")
        .onAppear { focused = true }
        // The sentence changes in place when the reason does (a preparation
        // began, or failed); the new sentence is read.
        .onChange(of: question.reason) { _, reason in
            VoiceOver.announce(JitQuestionWords.sentence(for: reason), queued: true)
        }
    }

    @ViewBuilder
    private func buttons(lineLimit: Int?, axis: Axis) -> some View {
        if axis == .horizontal {
            EqualWidthRow(spacing: 12) {
                stopButton(lineLimit: lineLimit, axis: axis)
                startButton(lineLimit: lineLimit, axis: axis)
            }
        } else {
            VStack(alignment: .leading, spacing: 10) {
                startButton(lineLimit: lineLimit, axis: axis)
                stopButton(lineLimit: lineLimit, axis: axis)
            }
        }
    }

    private func stopButton(lineLimit: Int?, axis: Axis) -> some View {
        Button(role: .cancel, action: stop) {
            label(Text("Stop"), lineLimit: lineLimit, axis: axis)
        }
        .buttonStyle(.bordered)
        .controlSize(.regular)
        .accessibilityIdentifier("boot-jit-stop")
    }

    private func startButton(lineLimit: Int?, axis: Axis) -> some View {
        Button(action: start) {
            label(Text(JitQuestionWords.startWithout), lineLimit: lineLimit, axis: axis)
        }
        .buttonStyle(.bordered)
        .controlSize(.regular)
        .accessibilityHint(JitQuestionWords.startWithoutHint)
        .accessibilityIdentifier("boot-jit-start-without")
    }

    private func label(_ text: Text, lineLimit: Int?, axis: Axis) -> some View {
        text
            .font(.body.weight(.semibold))
            .lineLimit(lineLimit)
            .multilineTextAlignment(.center)
            .fixedSize(horizontal: axis == .horizontal, vertical: true)
            .frame(maxWidth: .infinity, minHeight: Self.buttonLabelHeight)
    }
}

#endif

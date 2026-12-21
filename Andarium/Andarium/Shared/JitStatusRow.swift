// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_JIT

import SwiftUI

// Home's JIT status, the last group of the Performance section, with the note
// beneath it. This file is self-contained: it needs only HomeGroup,
// RowDivider, SectionNote and InfoSheet.projectURL, and the words in the `JIT`
// table. `JitStatus.State` maps to one `JitStatusLook` (`JitStatus.look`); the
// control that calls StikDebug is a second row of the group, beside the look
// and not part of it.

/// One state of Home's JIT status: everything the row draws.
struct JitStatusLook: Equatable, Sendable {
    /// How the state reads at a glance: the colour of the tile.
    enum Tone: Equatable, Sendable {
        /// The next start runs on the JIT.
        case on
        /// The next start runs without it; nothing went wrong.
        case off
        /// The next start runs without it, and something is to be done.
        case attention
        /// Under way, for a few seconds.
        case working
    }

    /// The mark on the tile; a spinner takes its place while `working`.
    let symbol: String
    let tone: Tone
    /// The state, in a few words.
    let title: String
    /// The one thing to do, as one short sentence under the title.
    var step: String?
    /// The row opens the JIT page of the project's wiki.
    var opensGuide = false
}

extension JitStatusLook {
    static let onTitle = String(
        localized: "JIT is on", table: "JIT",
        comment: "Home's JIT status: the next start runs on JIT. JIT is a name and stays as it is.")
    static let offTitle = String(
        localized: "JIT is off", table: "JIT",
        comment: "Home's JIT status: the next start runs without JIT. JIT is a name and stays as it is.")

    /// Not opened from StikDebug (or StikDebug left before it answered):
    /// the common case.
    static let off = JitStatusLook(
        symbol: "bolt.slash.fill", tone: .off, title: offTitle,
        step: String(
            localized: "To use JIT, open Andarium from StikDebug.", table: "JIT",
            comment: "Under JIT is off on Home: no debugger is attached. Opening Andarium from StikDebug works whether or not Andarium is already open. JIT and StikDebug are names and stay as they are."),
        opensGuide: true)

    /// The same state in a process that another application hosts: StikDebug's
    /// list holds the host and not Andarium, so the step starts at the control
    /// beneath and the call it makes (`JitStatus.State.look(hosting:)`).
    static let offHosted = JitStatusLook(
        symbol: off.symbol, tone: off.tone, title: offTitle,
        step: String(
            localized: "Tap Turn on JIT, then confirm in StikDebug.", table: "JIT",
            comment: "Under JIT is off on Home when another app, such as a container app, runs Andarium, so StikDebug's list holds that app and not Andarium: the button Turn on JIT is just below, and StikDebug asks the person to confirm. JIT and StikDebug are names and stay as they are. Turn on JIT is the label of Home's button that calls StikDebug, and is written as that button is in every language."),
        opensGuide: true)

    /// StikDebug is preparing the memory; it takes a few seconds.
    static let preparing = JitStatusLook(
        symbol: "bolt.fill", tone: .working,
        title: String(
            localized: "Preparing JIT", table: "JIT",
            comment: "Home's JIT status, and the detail of the system step on the boot screen, while StikDebug prepares JIT. JIT is a name and stays as it is."))

    /// Prepared for this virtual machine: the next start runs on the JIT.
    /// It stays so when StikDebug goes away.
    static let active = JitStatusLook(symbol: "bolt.fill", tone: .on, title: onTitle)

    /// Prepared, but the CPU or memory changed since in a way it no longer
    /// fits; this process cannot prepare again.
    static let needsReopen = JitStatusLook(
        symbol: "exclamationmark.triangle.fill", tone: .attention, title: offTitle,
        step: String(
            localized: "The CPU or memory changed. Close Andarium, then open it from StikDebug.", table: "JIT",
            comment: "Under JIT is off on Home: the virtual machine's CPU or memory changed after JIT was prepared, and only a new Andarium process can prepare it again. JIT and StikDebug are names and stay as they are."),
        opensGuide: true)

    /// The debugger answered but the memory could not be prepared, or it is
    /// not the script that serves Andarium; this process cannot try again.
    static let failed = JitStatusLook(
        symbol: "exclamationmark.triangle.fill", tone: .attention, title: offTitle,
        step: String(
            localized: "Close Andarium, then open it from StikDebug with the universal script.", table: "JIT",
            comment: "Under JIT is off on Home: a debugger was attached but JIT could not be prepared. StikDebug is another project's name, and \"universal script\" is the name StikDebug gives its script: keep both in English in every language."),
        opensGuide: true)

    /// `needsReopen` in a process that another application hosts: only a new
    /// process of the host prepares the memory again, so the step closes and
    /// reopens the host, opens Andarium in it and calls StikDebug again from
    /// Home. `host` is what the host shows for itself, nil where it gives no
    /// name.
    static func needsReopenHosted(by host: String?) -> JitStatusLook {
        var look = needsReopen
        if let host {
            look.step = String(
                localized: "The CPU or memory changed. Close and reopen \(host), open Andarium inside it, then tap Turn on JIT.", table: "JIT",
                comment: "Under JIT is off on Home when another app, such as a container app, runs Andarium: the virtual machine's CPU or memory changed after JIT was prepared, and only a new process can prepare it again, which here means closing the app that runs Andarium and opening it again. %@ is the name of the app that runs Andarium (for example LiveContainer); it is a name and stays as it is. JIT and StikDebug are names and stay as they are. Turn on JIT is the label of Home's button that calls StikDebug, and is written as that button is in every language.")
        } else {
            look.step = String(
                localized: "The CPU or memory changed. Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT.", table: "JIT",
                comment: "Under JIT is off on Home when another app, such as a container app, runs Andarium: the virtual machine's CPU or memory changed after JIT was prepared, and only a new process can prepare it again, which here means closing the app that runs Andarium and opening it again. Used where the name of the app that runs Andarium cannot be read, so it says the app that runs Andarium. JIT and StikDebug are names and stay as they are. Turn on JIT is the label of Home's button that calls StikDebug, and is written as that button is in every language.")
        }
        return look
    }

    /// `failed` in a process that another application hosts, as
    /// `needsReopenHosted(by:)`: the control that calls StikDebug passes its
    /// own script, so the step does not name one.
    static func failedHosted(by host: String?) -> JitStatusLook {
        var look = failed
        if let host {
            look.step = String(
                localized: "Close and reopen \(host), open Andarium inside it, then tap Turn on JIT.", table: "JIT",
                comment: "Under JIT is off on Home when another app, such as a container app, runs Andarium: a debugger was attached but JIT could not be prepared, and only a new process can try again, which here means closing the app that runs Andarium and opening it again. %@ is the name of the app that runs Andarium (for example LiveContainer); it is a name and stays as it is. JIT and StikDebug are names and stay as they are. Turn on JIT is the label of Home's button that calls StikDebug, and is written as that button is in every language.")
        } else {
            look.step = String(
                localized: "Close and reopen the app that runs Andarium, open Andarium inside it, then tap Turn on JIT.", table: "JIT",
                comment: "Under JIT is off on Home when another app, such as a container app, runs Andarium: a debugger was attached but JIT could not be prepared, and only a new process can try again, which here means closing the app that runs Andarium and opening it again. Used where the name of the app that runs Andarium cannot be read, so it says the app that runs Andarium. JIT and StikDebug are names and stay as they are. Turn on JIT is the label of Home's button that calls StikDebug, and is written as that button is in every language.")
        }
        return look
    }

    /// Home called StikDebug and waits for it to attach and serve; the app
    /// comes back to the front by itself.
    static let waiting = JitStatusLook(
        symbol: "bolt.fill", tone: .working,
        title: String(
            localized: "Waiting for StikDebug", table: "JIT",
            comment: "Home's JIT status after the person tapped Turn on JIT, while StikDebug is opened and attaches. StikDebug is another project's name and stays as it is."))

    /// What VoiceOver says of Start while the call waits: the row's own words.
    static let waitingHint = waiting.title

    /// This copy of the application cannot make executable memory at all, so
    /// the debugger was right and there is nothing to mend: no remedy, and the
    /// row does not open the guide.
    static let unsupportedSentence = String(
        localized: "This copy of Andarium cannot use JIT.", table: "JIT",
        comment: "Under JIT is off on Home, and the reason on the boot screen's question, when this copy of Andarium cannot prepare JIT at all: there is nothing to do about it. JIT is a name and stays as it is.")
    static let unsupported = JitStatusLook(
        symbol: "exclamationmark.triangle.fill", tone: .attention, title: offTitle, step: unsupportedSentence)

    /// The call got no debugger in 90 seconds, or StikDebug could not be
    /// opened: JIT is off, and the control is offered again beneath. The row
    /// still opens the JIT page, for a StikDebug that is not set up.
    static let timedOut = JitStatusLook(
        symbol: "exclamationmark.triangle.fill", tone: .attention, title: offTitle,
        step: String(
            localized: "StikDebug did not respond. Try again.", table: "JIT",
            comment: "Under JIT is off on Home, after Turn on JIT got no answer from StikDebug in time or StikDebug could not be opened. StikDebug is another project's name and stays as it is."),
        opensGuide: true)

    /// The note beneath the status, in every state of it.
    static let experimentalNote = String(
        localized: "JIT is experimental: faster at heavy work, but apps may start more slowly.", table: "JIT",
        comment: "The note beneath the JIT status on Home, in the footer style, shown in every state of the status: JIT is experimental; it is faster at heavy work, but apps may start more slowly with it. JIT is a name and stays as it is.")

    /// The control under the status where Home offers the call.
    static let turnOn = String(
        localized: "Turn on JIT", table: "JIT",
        comment: "The button under JIT is off on Home that opens StikDebug, which then turns JIT on for Andarium. JIT and StikDebug are names and stay as they are.")

    /// The JIT page of the project's wiki, opened as the sideloading page is.
    static let guidePage = "wiki/JIT"
    static let guideURL = InfoSheet.projectURL.appending(path: guidePage)
    static let guideHint = String(
        localized: "Opens the JIT notes on GitHub.", table: "JIT",
        comment: "VoiceOver hint of Home's JIT status while JIT is off: the row opens the project's wiki page about JIT. JIT and GitHub are names.")

    /// What VoiceOver says for the row: the state, then the step.
    var spoken: String {
        guard let step else { return title }
        return "\(title), \(step)"
    }
}

/// The tile: the state's mark on its colour, or a spinner while preparing.
struct JitStatusTile: View {
    let look: JitStatusLook

    var body: some View {
        ZStack {
            if look.tone == .working {
                ProgressView().controlSize(.small).tint(.white)
            } else {
                Image(systemName: look.symbol)
                    .font(.system(size: 15, weight: .semibold))
                    .foregroundStyle(.white)
            }
        }
        .frame(width: 30, height: 30)
        .background(color.gradient, in: .rect(cornerRadius: 8, style: .continuous))
        .accessibilityHidden(true)
    }

    private var color: Color {
        switch look.tone {
        case .on: .green
        case .off: .gray
        case .attention: .orange
        case .working: .accentColor
        }
    }
}

/// Home's JIT status: the tile, the state, and under it the one step, which
/// wraps freely. A row with a step opens the JIT page: the whole row is the
/// target, with the info mark at its trailing edge as a list cell's accessory,
/// and VoiceOver reads it as one link. A row without one is plain text.
struct JitStatusRow: View {
    @Environment(\.openURL) private var openURL
    let look: JitStatusLook
    /// Set to move VoiceOver's focus to the row (after a Stop at the boot
    /// screen's question, which the person leaves to mend JIT here).
    var focused: AccessibilityFocusState<Bool>.Binding?

    var body: some View {
        if look.opensGuide {
            focusing(
                Button { openURL(JitStatusLook.guideURL) } label: { content }
                    .buttonStyle(PressedRowStyle())
                    .accessibilityElement(children: .ignore)
                    .accessibilityLabel(look.spoken)
                    .accessibilityHint(JitStatusLook.guideHint)
                    .accessibilityRemoveTraits(.isButton)
                    .accessibilityAddTraits(.isLink)
                    .accessibilityIdentifier("home-jit-status"))
        } else {
            focusing(
                content
                    .accessibilityElement(children: .ignore)
                    .accessibilityLabel(look.spoken)
                    .accessibilityAddTraits(.isStaticText)
                    .accessibilityIdentifier("home-jit-status"))
        }
    }

    @ViewBuilder
    private func focusing(_ row: some View) -> some View {
        if let focused { row.accessibilityFocused(focused) } else { row }
    }

    private var content: some View {
        HStack(spacing: 12) {
            JitStatusTile(look: look)
            VStack(alignment: .leading, spacing: 2) {
                Text(look.title)
                    .foregroundStyle(.primary)
                    .fixedSize(horizontal: false, vertical: true)
                if let step = look.step {
                    Text(step)
                        .font(.footnote)
                        .foregroundStyle(look.opensGuide ? Color.accentColor : .secondary)
                        .multilineTextAlignment(.leading)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            if look.opensGuide {
                Image(systemName: "info.circle")
                    .font(.body)
                    .foregroundStyle(Color.accentColor)
            }
        }
        .padding(.horizontal, 16)
        .padding(.vertical, look.step == nil ? 0 : 10)
        .frame(minHeight: 54)
        .contentShape(.rect)
    }
}

/// A list cell's press: the row darkens while it is held.
private struct PressedRowStyle: ButtonStyle {
    func makeBody(configuration: Configuration) -> some View {
        configuration.label
            .background(configuration.isPressed ? Color(.systemFill) : .clear, in: .rect(cornerRadius: 26))
    }
}

/// The control under the status where Home offers the call: one action row
/// whose words start where the title's do.
struct JitTurnOnRow: View {
    let action: () -> Void

    var body: some View {
        Button(action: action) {
            Text(JitStatusLook.turnOn)
                .foregroundStyle(Color.accentColor)
                .fixedSize(horizontal: false, vertical: true)
                .frame(maxWidth: .infinity, alignment: .leading)
                .padding(.leading, 42)
                .padding(.horizontal, 16)
                .padding(.vertical, 10)
                .frame(minHeight: 48)
                .contentShape(.rect)
        }
        .buttonStyle(PressedRowStyle())
        .accessibilityIdentifier("home-jit-turn-on")
    }
}

/// The note beneath the JIT group: that JIT is experimental, faster at heavy
/// work and slower to start apps. Drawn in every state of the status, as a
/// loose line that VoiceOver reads right after the group.
struct JitExperimentalNote: View {
    var body: some View {
        SectionNote(JitStatusLook.experimentalNote)
    }
}

/// The JIT group of Home's Performance section, its last: the row in its own
/// panel with the control where Home offers one (`turnOn`), and the note
/// beneath the panel (`JitExperimentalNote`).
struct JitStatusGroup: View {
    let look: JitStatusLook
    /// What "Turn on JIT" does; nil where Home offers no control.
    var turnOn: (() -> Void)?
    var focused: AccessibilityFocusState<Bool>.Binding?

    var body: some View {
        HomeGroup {
            JitStatusRow(look: look, focused: focused)
            if let turnOn {
                RowDivider()
                JitTurnOnRow(action: turnOn)
            }
        } footer: { JitExperimentalNote() }
    }
}

#endif

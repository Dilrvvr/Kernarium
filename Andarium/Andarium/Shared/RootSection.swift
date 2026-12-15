// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

// MARK: Root

/// Root access (Magisk) for the guest: one row with a switch and a note under
/// it, in a section of its own after Capabilities. Under the switch, a row for
/// the Magisk app appears when the last start with root found it absent
/// (`RootState.appAbsentKept`), with Reinstall. It is shown only while the
/// release this copy carries has root (`AppModel.rootAvailable`), so a copy
/// without it has no trace of the feature. The switch applies at the next
/// start; Home is only shown while Android is stopped.
struct RootSection: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if model.guest != nil, model.rootAvailable {
            HomeSection(title: RootWords.sectionTitle) {
                RootRow()
                if model.rootAppReinstallOffered {
                    RowDivider()
                    SystemRow(
                        symbol: "arrow.down.app.fill", title: RootWords.stepTitle, subtitle: RootWords.appAbsent,
                        button: SystemRowButton(
                            title: RootWords.reinstall, identifier: "home-root-reinstall",
                            accessibilityName: RootWords.reinstallName, accessibilityHint: RootWords.reinstallHint,
                            isEnabled: !model.jitCoordinator.startWaitsForStikDebug,
                            action: { model.reinstallMagiskApp() }))
                }
            } footer: {
                SectionNote(RootWords.note)
            }
            .id("root")
        }
    }
}

struct RootRow: View {
    @Environment(AppModel.self) private var model

    /// A key, which is what the person holds to Android as root.
    static let symbol = "key.fill"

    var body: some View {
        OptionRow(
            title: RootWords.rowTitle, symbol: Self.symbol,
            detail: model.rootAttention == .failedStart ? RootWords.paused : nil
        ) {
            Toggle(RootWords.rowTitle, isOn: Binding(
                get: { model.rootOn },
                set: { model.setRoot($0) }
            ))
            .labelsHidden()
            .accessibilityIdentifier("home-root-switch")
        }
    }
}

/// The alert that asks before root is turned on: what a granted app can do.
struct RootWarningAlert: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        content.alert(
            RootWords.warningTitle,
            isPresented: Binding(
                get: { model.rootWarningShowing },
                set: { if !$0 { model.cancelRootWarning() } }
            )
        ) {
            Button("Turn On") { model.confirmRoot() }
                .accessibilityIdentifier("home-root-warning-turn-on")
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(RootWords.warningBody.keepingTogether)
        }
    }
}

/// The alert that asks before a safe start: what the start changes and for how long.
struct RootSafeStartAlert: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        content.alert(
            RootWords.safeStartTitle,
            isPresented: Binding(
                get: { model.rootSafeStartAlertShowing },
                set: { if !$0 { model.cancelSafeStart() } }
            )
        ) {
            Button("Start") { model.startSafely() }
                .accessibilityIdentifier("home-root-safe-start-confirm")
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(RootWords.safeStartMessage.keepingTogether)
        }
    }
}

extension View {
    func rootSafeStartAlert() -> some View { modifier(RootSafeStartAlert()) }
    func rootWarningAlert() -> some View { modifier(RootWarningAlert()) }
}

/// What Home owes the person after a start with root that did not finish
/// (`RootFallbackRule`): paused with the two ways out, turned off, or a start
/// the person stopped. Only where the release carries root.
struct RootNoticeCard: View {
    @Environment(AppModel.self) private var model

    /// "Start in safe mode", which asks first (`RootSafeStartAlert`).
    private var safeStart: NoticeAction {
        NoticeAction(
            label: RootWords.safeStart, identifier: "root-notice-safe-start",
            disabled: model.jitCoordinator.startWaitsForStikDebug, perform: { model.askSafeStart() })
    }

    var body: some View {
        if model.rootAvailable, let attention = model.rootAttention {
            switch attention {
            case .failedStart:
                let tryAgain = NoticeAction(
                    label: RootWords.tryAgain, identifier: "root-notice-try-again",
                    disabled: model.jitCoordinator.startWaitsForStikDebug,
                    perform: { withAnimation { model.tryRootAgain() } })
                let turnOff = NoticeAction(
                    label: RootWords.turnOff, identifier: "root-notice-turn-off",
                    perform: { withAnimation { model.setRoot(false) } })
                if model.rootSafeStartOffered {
                    NoticeCard(
                        symbol: "exclamationmark.triangle.fill", color: .orange,
                        title: RootWords.pausedTitle, text: RootWords.pausedTextSafe,
                        action: safeStart, secondAction: tryAgain, thirdAction: turnOff
                    )
                    .accessibilityIdentifier("home-root-notice")
                } else {
                    NoticeCard(
                        symbol: "exclamationmark.triangle.fill", color: .orange,
                        title: RootWords.pausedTitle, text: RootWords.pausedText,
                        action: tryAgain, secondAction: turnOff
                    )
                    .accessibilityIdentifier("home-root-notice")
                }
            case .turnedOffAfterFailure:
                NoticeCard(
                    symbol: "key.fill", color: .orange,
                    title: RootWords.turnedOffTitle, text: RootWords.turnedOffText,
                    onClose: { withAnimation { model.dismissRootNotice() } }
                )
                .accessibilityIdentifier("home-root-notice")
            case .stoppedStart:
                let without = NoticeAction(
                    label: RootWords.startWithoutRoot, identifier: "root-notice-start-without",
                    disabled: model.jitCoordinator.startWaitsForStikDebug,
                    perform: { model.start(.normal, withoutRoot: true) })
                if model.rootSafeStartOffered {
                    NoticeCard(
                        symbol: "stop.circle.fill", color: .orange,
                        title: RootWords.stoppedTitle, text: RootWords.stoppedTextSafe,
                        action: safeStart, secondAction: without,
                        onClose: { withAnimation { model.dismissRootNotice() } }
                    )
                    .accessibilityIdentifier("home-root-notice")
                } else {
                    NoticeCard(
                        symbol: "stop.circle.fill", color: .orange,
                        title: RootWords.stoppedTitle, text: RootWords.stoppedText,
                        action: without,
                        onClose: { withAnimation { model.dismissRootNotice() } }
                    )
                    .accessibilityIdentifier("home-root-notice")
                }
            }
        }
    }
}

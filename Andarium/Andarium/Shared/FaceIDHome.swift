// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

// MARK: Home

/// Security on Home: the Face ID switch in a panel of its own with its note,
/// and below it the root switch as it was, in its panel with its note. Where
/// the release has no fingerprint sensor or the device neither Face ID nor
/// Touch ID, this is the Root section unchanged. The switch applies at the
/// next start; Home is only shown while Android is stopped.
struct SecuritySection: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if model.faceIDRowShown {
            VStack(alignment: .leading, spacing: 18) {
                VStack(alignment: .leading, spacing: 8) {
                    Text(FaceIDWords.sectionTitle).homeSectionHeading()
                    HomeGroup {
                        FaceIDRow()
                    } footer: {
                        SectionNote(FaceIDRow.note(model.faceID))
                    }
                }
                if model.rootAvailable {
                    HomeGroup {
                        RootRow()
                        if model.rootAppReinstallOffered {
                            RowDivider()
                            SystemRow(
                                symbol: "arrow.down.app.fill", title: RootWords.stepTitle,
                                subtitle: RootWords.appAbsent,
                                button: SystemRowButton(
                                    title: RootWords.reinstall, identifier: "home-root-reinstall",
                                    accessibilityName: RootWords.reinstallName,
                                    accessibilityHint: RootWords.reinstallHint,
                                    isEnabled: !model.jitCoordinator.startWaitsForStikDebug,
                                    action: { model.reinstallMagiskApp() }))
                        }
                    } footer: {
                        SectionNote(RootWords.note)
                    }
                    .id("root")
                }
            }
            .id("security")
        } else {
            RootSection()
        }
    }
}

/// The switch, with the line under it that says why it cannot be turned on.
struct FaceIDRow: View {
    @Environment(AppModel.self) private var model

    /// The note under the switch's panel: what it does, or what to do next.
    static func note(_ state: FaceIDState) -> String {
        state.on && !state.added ? FaceIDWords.nextSteps : FaceIDWords.note(state.name)
    }

    /// The line under the title, if any.
    static func detail(_ state: FaceIDState, device: String) -> String? {
        if state.on { return state.facesChanged ? FaceIDWords.addAgain : nil }
        switch state.availability {
        case .ready: return nil
        case .noPasscode: return FaceIDWords.needsPasscode(device: device)
        case .notEnrolled: return FaceIDWords.notEnrolled(state.name, device: device)
        case .denied: return FaceIDWords.notAllowed
        case .install: return FaceIDWords.notInThisInstall
        }
    }

    var body: some View {
        let state = model.faceID
        let blocked = !state.on && state.availability != .ready
        OptionRow(
            title: FaceIDWords.rowTitle(state.name), symbol: state.symbol,
            detail: Self.detail(state, device: model.host.name), dimmed: blocked,
            detailAsks: state.on && state.facesChanged
        ) {
            Toggle(
                FaceIDWords.rowTitle(state.name),
                isOn: Binding(
                    get: { model.faceID.on },
                    set: { model.setFaceID($0) }
                )
            )
            .labelsHidden()
            .disabled(blocked && state.availability != .denied)
            .accessibilityIdentifier("home-faceid-switch")
        }
    }
}

// MARK: The questions

/// What asks before the switch turns on (a sheet) or off (an alert), and the
/// way to Settings when iOS refuses.
struct FaceIDQuestions: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        let state = model.faceID
        content
            .sheet(isPresented: asking(.turnOn)) {
                FaceIDConsentSheet(model: model)
            }
            .alert(FaceIDWords.turnOffTitle(state.name), isPresented: asking(.turnOff)) {
                Button(FaceIDWords.turnOff, role: .destructive) { model.confirmFaceIDOff() }
                    .accessibilityIdentifier("home-faceid-turn-off")
                Button("Cancel", role: .cancel) {}
            } message: {
                Text(FaceIDWords.turnOffMessage.keepingTogether)
            }
            .alert(FaceIDWords.allowTitle(state.name), isPresented: asking(.allowInSettings)) {
                Button(FaceIDWords.openSettings) {
                    model.cancelFaceIDQuestion()
                    model.openSettings()
                }
                Button(FaceIDWords.notNow, role: .cancel) {}
            } message: {
                Text(FaceIDWords.allowMessage(state.name).keepingTogether)
            }
    }

    private func asking(_ question: FaceIDQuestion) -> Binding<Bool> {
        Binding(
            get: { model.faceID.asking == question },
            set: { if !$0, model.faceID.asking == question { model.cancelFaceIDQuestion() } }
        )
    }
}

extension View {
    func faceIDQuestions() -> some View { modifier(FaceIDQuestions()) }
}

/// The sheet that asks before the switch turns on: what apps see and who can
/// approve, then where the keys are, set apart as a warning. Turn On turns the
/// switch on and closes the sheet; the note under the switch then says what to
/// do next in Android. Not now leaves it off.
struct FaceIDConsentSheet: View {
    /// Where the warning sits, in the two forms drawn for the owner: a card
    /// under the two points, or a stronger one right above Turn On. The
    /// application keeps the recommended card; the other form goes once the
    /// owner has chosen.
    enum WarningForm: String { case card, aboveButton }
    static var warningForm = WarningForm.card

    let model: AppModel

    var body: some View {
        let state = model.faceID
        let biometry = state.biometry ?? .faceID
        let aboveButton = Self.warningForm == .aboveButton
        VStack(spacing: 0) {
            ScrollView {
                VStack(spacing: 22) {
                    Image(systemName: state.symbol)
                        .font(.system(size: 52, weight: .regular))
                        .foregroundStyle(Color.accentColor)
                        .padding(.top, 34)
                        .accessibilityHidden(true)
                    Text(FaceIDWords.rowTitle(state.name))
                        .font(.title2.weight(.bold))
                        .multilineTextAlignment(.center)
                        .accessibilityAddTraits(.isHeader)
                    VStack(alignment: .leading, spacing: 18) {
                        point("checkmark.shield", FaceIDWords.riskStrong)
                        point("person.2", FaceIDWords.riskAnyone(biometry, device: model.host.name))
                        if !aboveButton {
                            // Its sign lines up with the points' symbols.
                            FaceIDRootWarning(strong: false)
                                .padding(.horizontal, -FaceIDRootWarning.inset)
                                .padding(.top, 4)
                        }
                    }
                    .padding(.horizontal, 8)
                }
                .padding(.horizontal, 28)
                .frame(maxWidth: 520)
                .frame(maxWidth: .infinity)
            }
            VStack(spacing: 4) {
                if aboveButton {
                    FaceIDRootWarning(strong: true)
                        .padding(.top, 8)
                        .padding(.bottom, 12)
                }
                Button(action: { model.confirmFaceIDOn() }) {
                    Text(FaceIDWords.turnOn)
                        .font(.headline)
                        .frame(maxWidth: .infinity, minHeight: 34)
                }
                .buttonStyle(.glassProminent)
                .controlSize(.large)
                .accessibilityIdentifier("home-faceid-turn-on")
                Button(FaceIDWords.notNow) { model.cancelFaceIDQuestion() }
                    .font(.body.weight(.semibold))
                    .frame(minHeight: 44)
                    .accessibilityIdentifier("home-faceid-not-now")
            }
            .frame(maxWidth: 520)
            .padding(.horizontal, 24)
            .padding(.bottom, 16)
        }
        .environment(model)
        .presentationDetents([.large])
        .presentationSizing(.form)
        .interactiveDismissDisabled()
    }

    private func point(_ symbol: String, _ text: String) -> some View {
        HStack(alignment: .top, spacing: 14) {
            Image(systemName: symbol)
                .font(.title3)
                .foregroundStyle(Color.accentColor)
                .frame(width: 30)
                .accessibilityHidden(true)
            Text(text)
                .font(.body)
                .fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 0)
        }
        .accessibilityElement(children: .combine)
    }
}

/// Where Android keeps the keys, in the look of the app's warnings: the orange
/// sign of Home's warning cards on an orange tint, and the sentence in the
/// text colour, as orange words are too faint. The stronger form, right above
/// Turn On, has a larger sign, a border and bolder words. VoiceOver reads it
/// as one element: iOS's own name of the sign, in the app's language
/// ("warning"), then the sentence.
private struct FaceIDRootWarning: View {
    /// The space around the sign and the words, the same as the sheet's margin beside its points.
    static let inset: CGFloat = 12
    static let sign = "exclamationmark.triangle.fill"

    let strong: Bool

    var body: some View {
        HStack(alignment: .top, spacing: 14) {
            Image(systemName: Self.sign)
                .font(strong ? .title2 : .title3)
                .foregroundStyle(Color.orange)
                .frame(width: 30)
                .accessibilityHidden(true)
            Text(FaceIDWords.riskSoftware)
                .font(strong ? .body.weight(.semibold) : .body)
                .fixedSize(horizontal: false, vertical: true)
            Spacer(minLength: 0)
        }
        .padding(Self.inset)
        .background(Color.orange.opacity(strong ? 0.2 : 0.13), in: .rect(cornerRadius: 22))
        .overlay {
            if strong {
                RoundedRectangle(cornerRadius: 22).strokeBorder(Color.orange, lineWidth: 1.5)
            }
        }
        .accessibilityElement(children: .combine)
        // A sign joined to words loses its own name, so the name comes from the symbol.
        .accessibilityLabel { label in
            if let name = UIImage(systemName: Self.sign)?.accessibilityLabel { Text(verbatim: name) }
            label
        }
        .accessibilityIdentifier("home-faceid-root-warning")
    }
}

// MARK: Settings while Android runs

/// Settings over a run shows the switch as it stands; it changes only on Home.
struct FaceIDSettingsSection: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if model.faceIDRowShown {
            let state = model.faceID
            Section {
                Toggle(isOn: .constant(state.on)) {
                    HStack(spacing: 12) {
                        IconTile(symbol: state.symbol, color: state.on ? .accentColor : .gray)
                        Text(FaceIDWords.rowTitle(state.name))
                    }
                }
                .disabled(true)
                .accessibilityIdentifier("settings-faceid-switch")
            } header: {
                Text(FaceIDWords.sectionTitle)
            } footer: {
                Text(state.linkLost ? FaceIDWords.lostText : FaceIDWords.stopToChange)
            }
            .id("security")
        }
    }
}

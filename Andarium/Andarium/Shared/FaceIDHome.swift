// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

// MARK: Home

/// Security on Home: the Face ID switch in a panel of its own with its note,
/// and below it the root switch as it was, in its panel with its note. Where
/// the release has no fingerprint sensor or the device neither Face ID nor
/// Touch ID, this is the Root section unchanged. The switch applies at the
/// next start; Home is only shown while Android is stopped.
struct SecuritySection: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if model.faceIDRowShown, FaceIDDesign.place == .security {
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

/// What asks before the switch turns on or off, and the way to Settings when
/// iOS refuses. Turning on asks in an alert or a sheet (`FaceIDDesign.consent`).
struct FaceIDQuestions: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        let state = model.faceID
        let biometry = state.biometry ?? .faceID
        content
            .alert(
                FaceIDWords.turnOnTitle(state.name),
                isPresented: asking(.turnOn, when: FaceIDDesign.consent == .alert)
            ) {
                Button(FaceIDWords.turnOn) { model.confirmFaceIDOn() }
                    .accessibilityIdentifier("home-faceid-turn-on")
                Button("Cancel", role: .cancel) {}
            } message: {
                Text(FaceIDWords.turnOnMessage(biometry, device: model.host.name).keepingTogether)
            }
            .sheet(
                isPresented: Binding(
                    get: {
                        FaceIDDesign.consent == .sheet && (state.asking == .turnOn || state.asking == .nextSteps)
                    },
                    set: { if !$0 { model.cancelFaceIDQuestion() } })
            ) {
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

    private func asking(_ question: FaceIDQuestion, when condition: Bool = true) -> Binding<Bool> {
        Binding(
            get: { condition && model.faceID.asking == question },
            set: { if !$0, model.faceID.asking == question { model.cancelFaceIDQuestion() } }
        )
    }
}

extension View {
    func faceIDQuestions() -> some View { modifier(FaceIDQuestions()) }
}

/// The sheet that asks before the switch turns on: the three things to know,
/// then what to do in Android.
struct FaceIDConsentSheet: View {
    let model: AppModel

    var body: some View {
        let state = model.faceID
        let biometry = state.biometry ?? .faceID
        let next = state.asking == .nextSteps
        VStack(spacing: 0) {
            ScrollView {
                VStack(spacing: 22) {
                    Image(systemName: next ? "checkmark.circle.fill" : state.symbol)
                        .font(.system(size: 52, weight: .regular))
                        .foregroundStyle(next ? Color.green : Color.accentColor)
                        .padding(.top, 34)
                        .accessibilityHidden(true)
                    Text(next ? FaceIDWords.nextTitle : FaceIDWords.rowTitle(state.name))
                        .font(.title2.weight(.bold))
                        .multilineTextAlignment(.center)
                        .accessibilityAddTraits(.isHeader)
                    VStack(alignment: .leading, spacing: 18) {
                        if next {
                            step(1, FaceIDWords.stepPIN)
                            step(2, FaceIDWords.stepAdd)
                            step(3, FaceIDWords.stepTap(state.name))
                        } else {
                            point("checkmark.shield", FaceIDWords.riskStrong)
                            point("person.2", FaceIDWords.riskAnyone(biometry, device: model.host.name))
                            point("key", FaceIDWords.riskSoftware)
                        }
                    }
                    .padding(.horizontal, 8)
                }
                .padding(.horizontal, 28)
                .frame(maxWidth: 520)
                .frame(maxWidth: .infinity)
            }
            VStack(spacing: 4) {
                Button(action: { next ? model.cancelFaceIDQuestion() : model.confirmFaceIDOn() }) {
                    Text(next ? FaceIDWords.done : FaceIDWords.turnOn)
                        .font(.headline)
                        .frame(maxWidth: .infinity, minHeight: 34)
                }
                .buttonStyle(.glassProminent)
                .controlSize(.large)
                .accessibilityIdentifier(next ? "home-faceid-done" : "home-faceid-turn-on")
                if !next {
                    Button(FaceIDWords.notNow) { model.cancelFaceIDQuestion() }
                        .font(.body.weight(.semibold))
                        .frame(minHeight: 44)
                }
            }
            .frame(maxWidth: 520)
            .padding(.horizontal, 24)
            .padding(.bottom, 16)
        }
        .environment(model)
        .presentationDetents([.large])
        .presentationSizing(.form)
        .interactiveDismissDisabled(!next)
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

    private func step(_ number: Int, _ text: String) -> some View {
        HStack(alignment: .top, spacing: 14) {
            Text(number, format: .number)
                .font(.subheadline.weight(.bold))
                .foregroundStyle(.white)
                .frame(width: 28, height: 28)
                .background(Circle().fill(Color.accentColor))
                .accessibilityHidden(true)
            Text(text)
                .font(.body)
                .fixedSize(horizontal: false, vertical: true)
                .padding(.top, 3)
            Spacer(minLength: 0)
        }
        .accessibilityElement(children: .combine)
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

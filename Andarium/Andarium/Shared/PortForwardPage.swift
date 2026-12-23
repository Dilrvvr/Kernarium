// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// The words one forward's page and the add sheet share.
enum PortForwardingWords {
    static let title = String(localized: "Port forwarding")
    static let addTitle = String(localized: "Add Port Forward")
    /// A word the list's menu and swipe share with the page's switch.
    static let turnOff = String(
        localized: "portForwarding.turnOff", defaultValue: "Turn Off",
        comment: "The menu and swipe action of a port forward in the list that switches that forward off.")
    static let on = String(
        localized: "portForwarding.on", defaultValue: "On",
        comment: "The label of a port forward's own switch on its page.")

    static let otherDevicesOnFooter = String(
        localized: "Other devices can reach this port in Android from any network this device is on, including VPN and Personal Hotspot.")
    static let otherDevicesWaitingFooter = String(
        localized: "After you apply, other devices can reach this port in Android from any network this device is on, including VPN and Personal Hotspot.")
}

/// A line in red with its icon: a reason a forward does not work, or why a request was not
/// applied. VoiceOver reads the sentence as one element and skips the icon.
struct PortForwardIssueLabel: View {
    let text: String
    var symbol = "exclamationmark.circle.fill"

    var body: some View {
        HStack(alignment: .firstTextBaseline, spacing: 4) {
            Image(systemName: symbol).accessibilityHidden(true)
            Text(text)
        }
        .foregroundStyle(.red)
        .accessibilityElement(children: .combine)
    }
}

/// The Wi-Fi mark that stands for "Other devices can connect": in the list
/// beside a forward, in a footer in front of the sentence that explains it,
/// and beside the switch of the same name.
struct PortForwardWifiMark: View {
    var body: some View {
        Image(systemName: "wifi")
            .foregroundStyle(Color.accentColor)
            .accessibilityHidden(true)
    }
}

/// A forward's page, pushed from the list: its switch, where it is reached,
/// its fields and "Other devices can connect". The fields and a turn-on of
/// "Other devices can connect" form a draft that only the checkmark (or Apply
/// Changes, when Back asks) turns into a request; the switches act at once.
struct PortForwardPage: View {
    @Environment(AppModel.self) private var model
    let id: UUID

    var body: some View {
        if let stored = model.portForward(id) {
            PortForwardForm(stored: stored)
        }
    }
}

private struct PortForwardForm: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    let stored: PortForward
    @State private var draft: PortForwardDraft
    /// Why the last apply was not applied, until the next edit.
    @State private var problem: PortForwardProblem?
    @State private var asking = false
    @State private var confirmingDelete = false

    init(stored: PortForward) {
        self.stored = stored
        _draft = State(initialValue: PortForwardDraft(stored))
    }

    private var state: PortForwardingState { model.session.portForwarding }
    private var status: PortForwardStatus { model.portForwardStatus(stored) }
    private var differs: Bool { draft.differs(from: stored) }
    private var wifi: String? { state.wifiAddress }

    /// Applying would end the connections of a forward that is served.
    private var wouldRestart: Bool {
        stored.on && model.portForwardingAllOn && status.state.isServed && draft.restarts(stored)
    }

    var body: some View {
        Form {
            statusSection
            PortForwardFields(
                draft: $draft, problem: problem, fallbackPort: stored.devicePort,
                footer: fieldsFooter)
            otherDevicesSection
            Section {
                Button("Delete Port Forward", role: .destructive) {
                    resignKeyboard()
                    confirmingDelete = true
                }
                    .accessibilityIdentifier("portForward-delete")
            }
        }
        .disabled(state.busy)
        .navigationTitle(stored.displayName)
        .navigationBarTitleDisplayMode(.inline)
        .navigationBarBackButtonHidden(differs)
        .toolbar {
            if differs {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Back", systemImage: "chevron.backward") {
                        resignKeyboard()
                        asking = true
                    }
                        .disabled(state.busy)
                        .accessibilityIdentifier("portForward-back")
                        .confirmationDialog("Apply changes?", isPresented: $asking, titleVisibility: .visible) {
                            Button("Apply Changes") { apply(thenLeave: true) }
                            Button("Discard Changes", role: .destructive) { discard() }
                            Button("Keep Editing", role: .cancel) {}
                        }
                }
            }
            ToolbarItem(placement: .confirmationAction) {
                Button("Apply", systemImage: "checkmark") { apply(thenLeave: false) }
                    .disabled(!differs || state.busy)
                    .accessibilityIdentifier("portForward-apply")
            }
        }
        .confirmationDialog("Delete Port Forward", isPresented: $confirmingDelete, titleVisibility: .hidden) {
            Button("Delete Port Forward", role: .destructive) { delete() }
            Button("Cancel", role: .cancel) {}
        }
        .onChange(of: draft) { problem = nil }
        .onChange(of: differs, initial: true) { _, pending in state.draftPending = pending }
        .onDisappear { state.draftPending = false }
        .task { model.portForwardingPageAppeared() }
    }

    /// Takes the keyboard down before a dialog opens. An iPad's floating number
    /// pad cannot stay up under a dialog from the toolbar (UIKit ends the app);
    /// the port fields no longer show it there, and this stays as a guard.
    private func resignKeyboard() {
        UIApplication.shared.sendAction(#selector(UIResponder.resignFirstResponder), to: nil, from: nil, for: nil)
    }

    // MARK: Status

    /// "On", then "Address", or the whole reason in red in its place.
    private var statusSection: some View {
        Section {
            Toggle(
                PortForwardingWords.on,
                isOn: Binding(
                    get: { stored.on },
                    set: { value in Task { await model.setPortForward(stored.id, on: value) } })
            )
            .disabled(!model.portForwardingAllOn)
            .accessibilityIdentifier("portForward-on")
            if let failure = status.failure {
                PortForwardIssueLabel(
                    text: PortForwardWords.reason(failure, devicePort: stored.devicePort),
                    symbol: "exclamationmark.triangle.fill"
                )
                .font(.subheadline)
                .accessibilityIdentifier("portForward-reason")
            } else {
                addressRow
            }
        } footer: {
            if !model.portForwardingAllOn {
                Text("Port forwarding is off. This forward keeps its own setting.")
            }
        }
    }

    private var addressRow: some View {
        let address = PortForwardAddress(stored, wifi: wifi)
        return LabeledContent("Address") {
            VStack(alignment: .trailing, spacing: 2) {
                Text(address.primary)
                    .font(.system(.body, design: .monospaced))
                    .foregroundStyle(.secondary)
                if let local = address.onThisDevice {
                    Text("On this device: \(local)")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }
            }
        }
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(Text("Address"))
        .accessibilityValue(spoken(address))
        .accessibilityIdentifier("portForward-address")
        .contextMenu {
            ForEach(address.copyItems, id: \.self) { item in
                Button("Copy \(item)") { copy(item) }
            }
        }
    }

    private func spoken(_ address: PortForwardAddress) -> String {
        guard let local = address.onThisDevice else { return address.primary }
        return "\(address.primary), " + String(localized: "On this device: \(local)")
    }

    private func copy(_ address: String) {
        PasteboardCopy.write(address) {
            UIAccessibility.post(notification: .announcement, argument: String(localized: "Copied"))
        }
    }

    // MARK: Fields and who can connect

    private var fieldsFooter: PortForwardFields.Footer? {
        if problem != nil { return .notApplied }
        if wouldRestart, draft.fieldsDiffer(from: stored) { return .restarts }
        return nil
    }

    private var otherDevicesSection: some View {
        Section {
            Toggle(
                isOn: Binding(
                    get: { draft.otherDevices },
                    set: { value in setOtherDevices(value) })
            ) {
                HStack(spacing: 6) {
                    Text("Other devices can connect")
                    PortForwardWifiMark()
                }
            }
            .accessibilityIdentifier("portForward-other-devices")
        } footer: {
            otherDevicesFooter
        }
    }

    @ViewBuilder
    private var otherDevicesFooter: some View {
        if let problem, problem.place == .otherDevices {
            PortForwardIssueLabel(text: problem.text)
        } else if draft.otherDevices {
            VStack(alignment: .leading, spacing: 4) {
                Label(
                    draft.turnsOnOtherDevices(from: stored)
                        ? PortForwardingWords.otherDevicesWaitingFooter : PortForwardingWords.otherDevicesOnFooter,
                    systemImage: "exclamationmark.triangle.fill"
                )
                .foregroundStyle(.orange)
                if wouldRestart, !draft.fieldsDiffer(from: stored) {
                    Text("Applying changes ends open connections.")
                }
            }
        } else {
            Text("Only apps on this device can connect.")
        }
    }

    /// Turning it on joins the draft and waits for the checkmark. Turning it off
    /// acts at once on the stored forward, and drops a pending turn-on.
    private func setOtherDevices(_ value: Bool) {
        if value {
            draft.otherDevices = true
            return
        }
        guard stored.otherDevices else {
            draft.otherDevices = false
            return
        }
        Task {
            switch await model.narrowPortForward(stored.id) {
            case .applied?: draft.otherDevices = false
            case .refused(let reason)?: problem = reason
            case nil: break
            }
        }
    }

    // MARK: Applying

    private func apply(thenLeave: Bool) {
        Task {
            guard let result = await model.applyPortForward(draft, to: stored) else { return }
            switch result {
            case .applied:
                problem = nil
                if let current = model.portForward(stored.id) { draft = PortForwardDraft(current) }
                if thenLeave { leave() }
            case .refused(let reason):
                problem = reason
            }
        }
    }

    private func discard() {
        draft = PortForwardDraft(stored)
        leave()
    }

    private func leave() {
        state.draftPending = false
        dismiss()
    }

    private func delete() {
        Task {
            if await model.deletePortForward(stored.id) {
                draft = PortForwardDraft(stored)
                leave()
            }
        }
    }
}

/// Name, Protocol and the two ports, which the page and the add sheet share.
struct PortForwardFields: View {
    /// What the section says under its rows.
    enum Footer {
        /// The change would end open connections.
        case restarts
        /// The last apply was refused.
        case notApplied
    }

    @Binding var draft: PortForwardDraft
    var problem: PortForwardProblem?
    /// The port the name's placeholder names when the draft has none yet.
    var fallbackPort: Int?
    var footer: Footer?

    var body: some View {
        Section {
            LabeledContent("Name") {
                TextField("Name", text: $draft.name, prompt: namePrompt)
                    .labelsHidden()
                    .multilineTextAlignment(.trailing)
                    .accessibilityIdentifier("portForward-name")
            }
            Picker("Protocol", selection: $draft.transport) {
                ForEach(PortForwardTransport.allCases, id: \.self) { transport in
                    Text(PortForwardWords.protocolName(transport)).tag(transport)
                }
            }
            .accessibilityIdentifier("portForward-protocol")
            field(
                "Port in Android", text: $draft.androidPortText, prompt: Text("Port"), place: .androidPort,
                identifier: "portForward-android-port")
            field(
                "Port on this device", text: $draft.devicePortText, prompt: Text("Same"), place: .devicePort,
                identifier: "portForward-device-port")
        } footer: {
            switch footer {
            case .restarts?: Text("Applying changes ends open connections.")
            case .notApplied?: Text("Not applied. The forward keeps its previous settings.")
            case nil: EmptyView()
            }
        }
    }

    private var namePrompt: Text? {
        (draft.devicePort ?? fallbackPort).map { Text(PortForwardWords.unnamed(port: $0)) }
    }

    /// An iPad's number pad is a popover that a tap outside puts away with the
    /// field still focused, and UIKit ends the app when the next tap brings the
    /// floating keyboard back: there a port takes the keyboard's number keys.
    private static var portKeyboard: UIKeyboardType {
        UIDevice.current.userInterfaceIdiom == .pad ? .numbersAndPunctuation : .numberPad
    }

    private func field(
        _ title: LocalizedStringKey, text: Binding<String>, prompt: Text, place: PortForwardProblem.Place, identifier: String
    ) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            LabeledContent(title) {
                TextField(title, text: text, prompt: prompt)
                    .labelsHidden()
                    .keyboardType(Self.portKeyboard)
                    .multilineTextAlignment(.trailing)
                    .font(.system(.body, design: .monospaced))
                    .accessibilityIdentifier(identifier)
            }
            if let problem, problem.place == place {
                PortForwardIssueLabel(text: problem.text)
                    .font(.caption)
                    .accessibilityIdentifier("\(identifier)-problem")
            }
        }
    }
}

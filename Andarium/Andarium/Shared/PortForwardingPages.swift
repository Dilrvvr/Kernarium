// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// Settings > Developer > Port forwarding: the entry's row, with how many
/// forwards are on and, under it, who can reach them.
struct PortForwardingRow: View {
    @Environment(AppModel.self) private var model
    let open: () -> Void

    var body: some View {
        let summary = model.portForwardingSummary
        Button(action: open) {
            HStack(spacing: 12) {
                IconTile(symbol: "arrow.left.arrow.right")
                // The value is the row's, at its end and centred on it like the chevron, or, when
                // the lines leave it no room there whole, under the title.
                ViewThatFits(in: .horizontal) {
                    HStack(spacing: 8) {
                        VStack(alignment: .leading, spacing: 2) {
                            // The priorities keep the reading order: title, value, second line.
                            title.accessibilitySortPriority(2)
                            if let audience = summary.audience { audienceLine(audience) }
                        }
                        Spacer(minLength: 0)
                        valueText(summary.value, singleLine: true)
                            .accessibilitySortPriority(1)
                    }
                    VStack(alignment: .leading, spacing: 2) {
                        title
                        valueText(summary.value, singleLine: false)
                            .font(.subheadline)
                        if let audience = summary.audience { audienceLine(audience) }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                }
                Image(systemName: "chevron.forward")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(Color(.tertiaryLabel))
                    .accessibilityHidden(true)
            }
        }
        .accessibilityIdentifier("settings-port-forwarding")
        .task { model.portForwardingEntryAppeared() }
    }

    private var title: some View {
        Text(PortForwardingWords.title)
            .foregroundStyle(Color.primary)
    }

    private func valueText(_ value: PortForwardSummary.Value, singleLine: Bool) -> some View {
        var isRed = false
        if case .notWorking = value { isRed = true }
        return Text(PortForwardWords.value(value))
            .foregroundStyle(isRed ? Color.red : Color(.secondaryLabel))
            .lineLimit(singleLine ? 1 : nil)
    }

    @ViewBuilder
    private func audienceLine(_ audience: PortForwardSummary.Audience) -> some View {
        switch audience {
        case .openToOthers(let count):
            HStack(alignment: .firstTextBaseline, spacing: 4) {
                PortForwardWifiMark()
                Text("\(count) open to other devices")
            }
            .font(.subheadline)
            .foregroundStyle(Color(.secondaryLabel))
        case .thisDeviceOnly:
            Text("This device only")
                .font(.subheadline)
                .foregroundStyle(Color(.secondaryLabel))
        }
    }
}

/// The page the entry opens: the switch for all and the forwards, or, with
/// none, an example and the way to add one.
struct PortForwardingPage: View {
    @Environment(AppModel.self) private var model
    @State private var adding = false
    @State private var opened: UUID?
    @State private var presetApplied = false

    var body: some View {
        let forwards = model.portForwards
        let state = model.session.portForwarding
        Group {
            if forwards.isEmpty {
                PortForwardingEmpty { adding = true }
            } else {
                PortForwardList(forwards: forwards, open: { opened = $0 })
            }
        }
        .navigationTitle(PortForwardingWords.title)
        .navigationBarTitleDisplayMode(.inline)
        .toolbar {
            ToolbarItem(placement: .primaryAction) {
                Button(PortForwardingWords.addTitle, systemImage: "plus") { adding = true }
                    .disabled(forwards.count >= PortForwardLimits.maximumForwards || state.busy)
                    .accessibilityIdentifier("portForwarding-add")
            }
        }
        .sheet(isPresented: $adding) { PortForwardAddSheet() }
        .navigationDestination(item: $opened) { id in PortForwardPage(id: id) }
        .task {
            model.portForwardingPageAppeared()
            // A launch argument of the preview opens a page or the sheet directly, once.
            let preset = model.sessionPreset
            guard !presetApplied, preset.portForwardAdd || preset.portForwardOpen != nil else { return }
            presetApplied = true
            try? await Task.sleep(for: .milliseconds(400))
            if preset.portForwardAdd {
                adding = true
            } else if let index = preset.portForwardOpen, forwards.indices.contains(index) {
                opened = forwards[index].id
            }
        }
    }
}

private struct PortForwardList: View {
    @Environment(AppModel.self) private var model
    let forwards: [PortForward]
    let open: (UUID) -> Void

    private var allOn: Bool { model.portForwardingAllOn }
    private var busy: Bool { model.session.portForwarding.busy }

    var body: some View {
        List {
            Section {
                Toggle(
                    isOn: Binding(
                        get: { allOn },
                        set: { value in Task { await model.setPortForwardingAll(on: value) } })
                ) {
                    HStack(spacing: 12) {
                        IconTile(symbol: "arrow.left.arrow.right")
                        Text(PortForwardingWords.title)
                    }
                }
                .disabled(busy)
                .accessibilityIdentifier("portForwarding-all")
            }
            Section {
                ForEach(forwards) { forward in row(forward) }
            } footer: {
                footer
            }
        }
    }

    // MARK: Rows

    private func row(_ forward: PortForward) -> some View {
        let status = model.portForwardStatus(forward)
        return HStack(spacing: 12) {
            Button { open(forward.id) } label: {
                VStack(alignment: .leading, spacing: 2) {
                    Text(forward.displayName)
                        .foregroundStyle(forward.on ? Color.primary : Color.secondary)
                    secondLine(status)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
                .contentShape(Rectangle())
            }
            .buttonStyle(.plain)
            .accessibilityIdentifier(identifier(forward))
            if forward.otherDevices {
                PortForwardWifiMark()
                    .accessibilityHidden(false)
                    .accessibilityLabel("Other devices can connect")
            }
            Toggle(
                forward.displayName,
                isOn: Binding(
                    get: { forward.on },
                    set: { value in Task { await model.setPortForward(forward.id, on: value) } })
            )
            .labelsHidden()
            .accessibilityLabel(forward.displayName)
            .accessibilityIdentifier("\(identifier(forward))-switch")
            .disabled(!allOn || busy)
        }
        .opacity(allOn ? 1 : 0.55)
        .contextMenu {
            Button("Copy Address", systemImage: "doc.on.doc") { copyAddress(forward) }
            Button(
                forward.on ? PortForwardingWords.turnOff : String(localized: "Turn On"),
                systemImage: forward.on ? "pause.circle" : "play.circle"
            ) {
                Task { await model.setPortForward(forward.id, on: !forward.on) }
            }
            .disabled(!allOn || busy)
            Button("Delete", systemImage: "trash", role: .destructive) {
                Task { await model.deletePortForward(forward.id) }
            }
            .disabled(busy)
        }
        .swipeActions(edge: .trailing, allowsFullSwipe: !busy) {
            Button("Delete", systemImage: "trash", role: .destructive) {
                Task { await model.deletePortForward(forward.id) }
            }
            .disabled(busy)
            Button(
                forward.on ? PortForwardingWords.turnOff : String(localized: "Turn On"),
                systemImage: forward.on ? "pause.circle" : "play.circle"
            ) {
                Task { await model.setPortForward(forward.id, on: !forward.on) }
            }
            .tint(.gray)
            .disabled(!allOn || busy)
        }
    }

    private func identifier(_ forward: PortForward) -> String {
        "portForward-\(forward.transport.rawValue)-\(forward.devicePort)"
    }

    /// The rule, or, for a forward that is on and does not work, the whole
    /// reason in red.
    @ViewBuilder
    private func secondLine(_ status: PortForwardStatus) -> some View {
        if let failure = status.failure {
            PortForwardIssueLabel(
                text: PortForwardWords.reason(failure, devicePort: status.forward.devicePort),
                symbol: "exclamationmark.triangle.fill"
            )
            .font(.subheadline)
        } else {
            Text(PortForwardWords.rule(status.forward))
                .font(.subheadline)
                .foregroundStyle(.secondary)
                .accessibilityLabel(PortForwardWords.spokenRule(status.forward))
        }
    }

    private func copyAddress(_ forward: PortForward) {
        let address = PortForwardAddress(forward, wifi: model.session.portForwarding.wifiAddress)
        PasteboardCopy.write(address.primary) {
            UIAccessibility.post(notification: .announcement, argument: String(localized: "Copied"))
        }
    }

    // MARK: Footers

    @ViewBuilder
    private var footer: some View {
        let lines = PortForwardListFooter.lines(forwards: forwards, wifi: model.session.portForwarding.wifiAddress)
        VStack(alignment: .leading, spacing: 8) {
            if !allOn {
                Text("Port forwarding is off. Each forward keeps its own setting when you turn it back on.")
            }
            ForEach(Array(lines.enumerated()), id: \.offset) { _, line in
                switch line {
                case .markOnWifi(let address):
                    markLine {
                        Text(
                            "Other devices can connect to forwards with this mark at \(address) on Wi-Fi. They can also connect from any other network this device is on, including VPN and Personal Hotspot.")
                    }
                case .markWithoutWifi:
                    markLine {
                        Text(
                            "Other devices can connect to forwards with this mark from any network this device is on, including VPN and Personal Hotspot.")
                    }
                case .atLimit:
                    Text(PortForwardWords.refusal(.limit))
                }
            }
        }
    }

    /// The mark in front of its explanation; VoiceOver reads the sentence only.
    private func markLine(@ViewBuilder _ sentence: () -> Text) -> some View {
        HStack(alignment: .firstTextBaseline, spacing: 4) {
            PortForwardWifiMark()
            sentence()
        }
    }
}

/// The page while there is no forward: an example that shows which port is
/// which, and the way to add one.
private struct PortForwardingEmpty: View {
    let add: () -> Void

    var body: some View {
        List {
            Section {
                VStack(alignment: .leading, spacing: 6) {
                    step("safari", "Safari on this device", "opens 127.0.0.1:8080")
                    arrow
                    step("arrow.left.arrow.right", "Port 8080 on this device", "is forwarded to port 8080 in Android")
                    arrow
                    step("server.rack", "A web server in Android", "answers on port 8080")
                }
                .padding(.vertical, 4)
            } header: {
                Text("For example")
            } footer: {
                Text("Works while Android stays running. Turn on \u{201C}Other devices can connect\u{201D} to reach it from a computer too.")
            }
            Section {
                Button(action: add) {
                    Label(PortForwardingWords.addTitle, systemImage: "plus")
                }
                .accessibilityIdentifier("portForwarding-empty-add")
            }
        }
    }

    private func step(_ symbol: String, _ title: LocalizedStringKey, _ detail: LocalizedStringKey) -> some View {
        HStack(spacing: 12) {
            IconTile(symbol: symbol)
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                Text(detail)
                    .font(.subheadline)
                    .foregroundStyle(.secondary)
            }
        }
        .accessibilityElement(children: .combine)
    }

    private var arrow: some View {
        Image(systemName: "arrow.down")
            .font(.subheadline)
            .foregroundStyle(.secondary)
            .frame(width: 30)
            .accessibilityHidden(true)
    }
}

/// Add: a short sheet with the same fields as a forward's page, whose Add
/// sends one request. A refusal keeps the sheet and creates nothing.
struct PortForwardAddSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    @State private var draft = PortForwardDraft()
    @State private var problem: PortForwardProblem?

    private var busy: Bool { model.session.portForwarding.busy }

    var body: some View {
        NavigationStack {
            Form {
                PortForwardFields(draft: $draft, problem: problem, fallbackPort: nil, footer: nil)
                Section {
                    Toggle(isOn: $draft.otherDevices) {
                        HStack(spacing: 6) {
                            Text("Other devices can connect")
                            PortForwardWifiMark()
                        }
                    }
                    .accessibilityIdentifier("portForward-other-devices")
                } footer: {
                    if draft.otherDevices {
                        Label(PortForwardingWords.otherDevicesOnFooter, systemImage: "exclamationmark.triangle.fill")
                            .foregroundStyle(.orange)
                    } else {
                        Text("Only apps on this device can connect.")
                    }
                }
            }
            .disabled(busy)
            .navigationTitle(PortForwardingWords.addTitle)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel", systemImage: "xmark") { dismiss() }
                        .disabled(busy)
                        .accessibilityIdentifier("portForwardAdd-cancel")
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Add", systemImage: "checkmark", action: add)
                        .disabled(!draft.canAdd || busy)
                        .accessibilityIdentifier("portForwardAdd-add")
                }
            }
            .onChange(of: draft) { problem = nil }
        }
        // An Add that is out creates its forward whether the sheet is still there or not.
        .interactiveDismissDisabled(busy)
    }

    private func add() {
        Task {
            switch await model.addPortForward(draft) {
            case .applied?: dismiss()
            case .refused(let reason)?: problem = reason
            case nil: break
            }
        }
    }
}

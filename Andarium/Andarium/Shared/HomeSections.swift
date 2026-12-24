// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// A titled section of Home: rows in one glass panel under a small heading,
/// and a note beneath.
struct HomeSection<Content: View, Footer: View>: View {
    private let title: Text
    private let content: Content
    private let footer: Footer

    init(title: LocalizedStringKey, @ViewBuilder content: () -> Content, @ViewBuilder footer: () -> Footer) {
        self.title = Text(title)
        self.content = content()
        self.footer = footer()
    }

    /// A heading that comes from a table of its own.
    init(heading: Text, @ViewBuilder content: () -> Content, @ViewBuilder footer: () -> Footer) {
        self.title = heading
        self.content = content()
        self.footer = footer()
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            title.homeSectionHeading()
            VStack(spacing: 0) { content }
                .glassEffect(.regular, in: .rect(cornerRadius: 26))
            footer
        }
    }
}

extension View {
    /// The small heading above a section's panel.
    func homeSectionHeading() -> some View {
        font(.subheadline.weight(.semibold))
            .foregroundStyle(.secondary)
            .padding(.leading, 18)
            .accessibilityAddTraits(.isHeader)
    }
}

/// A note beneath a group whose switch says it for VoiceOver: drawn, and with
/// VoiceOver running not read a second time as a loose element.
struct SpokenNote: View {
    @Environment(\.accessibilityVoiceOverEnabled) private var voiceOverRunning
    let text: String

    init(_ text: String) { self.text = text }

    var body: some View {
        SectionNote(text).accessibilityHidden(voiceOverRunning)
    }
}

/// One panel of a section that has several, with its note beneath and no
/// heading of its own: the section's heading is above the first group.
struct HomeGroup<Content: View, Footer: View>: View {
    private let content: Content
    private let footer: Footer

    init(@ViewBuilder content: () -> Content, @ViewBuilder footer: () -> Footer) {
        self.content = content()
        self.footer = footer()
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            VStack(spacing: 0) { content }
                .glassEffect(.regular, in: .rect(cornerRadius: 26))
            footer
        }
    }
}

extension HomeSection where Footer == EmptyView {
    init(title: LocalizedStringKey, @ViewBuilder content: () -> Content) {
        self.init(title: title, content: content, footer: { EmptyView() })
    }
}

/// A note beneath a section.
struct SectionNote: View {
    let text: String

    init(_ text: String) { self.text = text }

    var body: some View {
        Text(text)
            .font(.footnote)
            .foregroundStyle(.secondary)
            .fixedSize(horizontal: false, vertical: true)
            .padding(.horizontal, 18)
    }
}

/// One row of a section: the icon tile, the title (and a line under it) and
/// the control on the right. VoiceOver reads the row as its control, which
/// carries the title as its label, preceded by the line under it: "note, title".
struct OptionRow<Control: View>: View {
    let title: String
    /// The tile's glyph: an SF Symbol.
    let symbol: String
    var detail: String?
    /// What the line under the title does when it is touched; the line then
    /// reads as a button. None leaves it plain text.
    var detailAction: (() -> Void)?
    /// The capability is off and unreachable: the tile and the words dim.
    var dimmed = false
    /// The line under the title asks the person to do something: orange, as
    /// Home's other calls to act are.
    var detailAsks = false
    @ViewBuilder var control: Control

    private var tile: IconTile {
        IconTile(symbol: symbol, color: dimmed ? .gray : .accentColor)
    }

    var body: some View {
        HStack(spacing: 12) {
            tile
                .opacity(dimmed ? 0.55 : 1)
            VStack(alignment: .leading, spacing: 1) {
                // A long title (a translation) wraps rather than being cut.
                Text(title)
                    .fixedSize(horizontal: false, vertical: true)
                    .opacity(dimmed ? 0.55 : 1)
                    // The control's own label says it.
                    .accessibilityHidden(true)
                if let detail {
                    if let detailAction {
                        Button(action: detailAction) {
                            HStack(spacing: 4) {
                                Text(detail)
                                Image(systemName: "info.circle")
                            }
                            .font(.footnote)
                            .foregroundStyle(Color.accentColor)
                            .contentShape(.rect)
                        }
                        .buttonStyle(.plain)
                        .accessibilityIdentifier("option-detail-button")
                    } else {
                        // The note is shown whole, however many lines a
                        // translation or a narrow window gives it.
                        Text(detail)
                            .font(.footnote)
                            .foregroundStyle(detailAsks ? AnyShapeStyle(Color.orange) : AnyShapeStyle(.secondary))
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
            }
            Spacer(minLength: 8)
            control
        }
        .padding(.horizontal, 16)
        .padding(.vertical, detail == nil ? 0 : 6)
        .frame(minHeight: 54)
        .accessibilityElement(children: .combine)
        .modifier(SpokenTitleAfterNote(title: title, note: detailAction == nil ? detail : nil))
    }
}

/// iOS 27 reads a row that has a note as "note, title", the title being the
/// control's own label. iOS 26 reads it as the note alone and keeps the title
/// only as a custom action, so there the label says what iOS 27 says: the note,
/// the joint SwiftUI puts between two labels (an ideographic comma in Japanese
/// and Chinese, a right-to-left mark and the Arabic comma in Arabic) and the
/// title. A note that is a button takes the row's node on both versions and
/// stays as it is, as does a row without a note, which iOS 26 reads as its
/// title.
private struct SpokenTitleAfterNote: ViewModifier {
    let title: String
    let note: String?
    @Environment(\.locale) private var locale

    @ViewBuilder func body(content: Content) -> some View {
        if #available(iOS 27, *) {
            content
        } else if let note {
            let joint =
                switch locale.language.languageCode?.identifier {
                case "ja", "zh": "\u{3001}"
                case "ar": "\u{200F}\u{060C} "
                default: ", "
                }
            // A String, so that no catalog key is extracted from it.
            let spoken: String = "\(note)\(joint)\(title)"
            content.accessibilityLabel(spoken)
        } else {
            content
        }
    }
}

/// The rule between two rows of a section.
struct RowDivider: View {
    var body: some View { Divider().padding(.leading, 58) }
}

// MARK: System

/// The guest's system in one section, as rows of one shape: CPU and
/// memory states the vCPUs and RAM, with Edit opening the sheet that changes
/// them; Display states the guest's resolution and how much of the screen it
/// takes, with Change opening their choices (`DisplayRow`); Storage states what
/// the guest holds of its capacity under a bar, with Resize; Snapshots states
/// how many there are and the space they use, with Manage opening them. Where
/// the install has virtual machines to choose from, the Profiles row takes
/// the place of Snapshots (`ProfilesRow`), with its notes beneath the section.
struct SystemSection: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if let guest = model.guest {
            HomeSection(title: "Virtual machine") {
                SystemRow(
                    symbol: "cpu", title: String(localized: "CPU and memory"), subtitle: Self.summary(of: guest),
                    button: SystemRowButton(
                        title: SystemRowButton.edit, identifier: "home-system-edit",
                        accessibilityName: String(localized: "Edit system"),
                        action: { model.sheet = .system }
                    )
                )
                RowDivider()
                DisplayRow()
                RowDivider()
                StorageRow(
                    guest: guest, atLargestSize: model.guestIsAtLargestStorageSize, resize: { model.resizeStorage() })
                RowDivider()
                if let switcher = model.machines {
                    ProfilesRow(switcher: switcher)
                } else {
                    SnapshotsRow()
                }
            } footer: {
                if let switcher = model.machines {
                    ProfileNotes(switcher: switcher)
                }
            }
        }
    }

    /// "6 vCPUs · 2.5 GiB". Where no size of memory fits, the guest has none and the row says the processors
    /// alone: a start then says why on the failure screen.
    static func summary(of guest: Guest) -> String {
        MixedDirectionText.line(
            [CountWords.vcpus(guest.cores)] + (guest.memoryMiB > 0 ? [Formats.size(mib: guest.memoryMiB)] : []))
    }
}

/// The button at the end of a Virtual machine row.
struct SystemRowButton {
    let title: String
    let identifier: String
    /// What VoiceOver says when the title alone is not enough.
    var accessibilityName: String?
    /// What VoiceOver says the button does, when its name does not.
    var accessibilityHint: String?
    /// What Voice Control answers to, when the name VoiceOver says is not what is drawn; empty: that name.
    var inputLabels: [String] = []
    var isEnabled = true
    /// Drawn as `isEnabled: false` is, and still tapped and read as an ordinary
    /// button: the action tells the person why there is nothing more to do.
    var looksDisabled = false
    let action: () -> Void

    static let edit = String(localized: "Edit")
    static let resize = String(localized: "Resize")
    static let manage = SnapshotWords.manage

    /// Every title a button of the section has: each button is as wide as the
    /// widest of them, at any text size, so the buttons of the rows share one
    /// width and one edge in every language.
    static let allTitles = [edit, resize, manage]
}

extension VerticalAlignment {
    private struct HeaderCenterID: AlignmentID {
        static func defaultValue(in context: ViewDimensions) -> CGFloat { context[VerticalAlignment.center] }
    }

    /// The middle of a row's title and the line under it. The icon tile and
    /// the button centre on it, so what hangs below the text (a bar and a
    /// note) never moves them off the words they belong to.
    static let headerCenter = VerticalAlignment(HeaderCenterID.self)
}

/// A second line under a row's line, in the accent colour where it says what
/// the next start does.
struct SystemRowNote {
    let text: String
    var accented = false
}

/// One row of the Virtual machine section: the icon tile, the title with one
/// line under it (or two), anything further under that in the same column (a bar,
/// a note), and the row's button at the end. The text column reads as one
/// accessibility element; the button is the other.
struct SystemRow<Below: View>: View {
    let symbol: String
    let title: String
    let subtitle: String
    let button: SystemRowButton
    /// What VoiceOver reads for the title and the line under it, where
    /// the written line does not read well.
    var spoken: String?
    var note: SystemRowNote?
    @ViewBuilder var below: Below

    var body: some View {
        HStack(alignment: .headerCenter, spacing: 12) {
            tile
            VStack(alignment: .leading, spacing: 8) {
                heading.alignmentGuide(.headerCenter) { $0[VerticalAlignment.center] }
                below
            }
            .fixedSize(horizontal: false, vertical: true)
            .frame(maxWidth: .infinity, alignment: .leading)
            .accessibilityElement(children: .combine)
            capsule
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
    }

    private var tile: some View {
        IconTile(symbol: symbol).accessibilityHidden(true)
    }

    private var heading: some View {
        VStack(alignment: .leading, spacing: 1) {
            Text(title)
            Text(subtitle)
                .font(.footnote)
                .foregroundStyle(.secondary)
            if let note {
                Text(note.text)
                    .font(.footnote)
                    .foregroundStyle(note.accented ? Color.accentColor : Color.secondary)
            }
        }
        .modifier(SpokenLine(text: spoken))
    }

    @ViewBuilder
    private var capsule: some View {
        if button.looksDisabled {
            // Drawn by a disabled button, so that it is the system's own
            // disabled look, and tapped through a clear one over it, which
            // is the one VoiceOver reads.
            Button(action: {}) {
                SystemCapsule(title: button.title, isEnabled: false)
            }
            .buttonStyle(.plain)
            .disabled(true)
            .accessibilityHidden(true)
            .overlay {
                Button(action: button.action) {
                    Color.clear.contentShape(.capsule)
                }
                .buttonStyle(.plain)
                .modifier(RowButtonAccessibility(button: button))
            }
        } else {
            Button(action: button.action) {
                SystemCapsule(title: button.title, isEnabled: button.isEnabled)
            }
            .buttonStyle(.plain)
            .disabled(!button.isEnabled)
            .modifier(RowButtonAccessibility(button: button))
        }
    }
}

/// What a row's button says to VoiceOver, to Voice Control and to a UI test.
private struct RowButtonAccessibility: ViewModifier {
    let button: SystemRowButton

    func body(content: Content) -> some View {
        content
            .accessibilityIdentifier(button.identifier)
            .accessibilityLabel(button.accessibilityName ?? button.title)
            .accessibilityHint(button.accessibilityHint ?? "")
            .modifier(VoiceControlNames(names: button.inputLabels))
    }
}

private struct VoiceControlNames: ViewModifier {
    let names: [String]

    func body(content: Content) -> some View {
        if names.isEmpty {
            content
        } else {
            content.accessibilityInputLabels(names)
        }
    }
}

/// What a control at the end of a Virtual machine row draws: a capsule as wide
/// as the widest title the section's buttons have (`SystemRowButton.allTitles`).
struct SystemCapsule: View {
    let title: String
    var isEnabled = true

    var body: some View {
        ZStack {
            ForEach(SystemRowButton.allTitles, id: \.self) { Text($0).hidden() }
            Text(title)
        }
        .font(.subheadline.weight(.semibold))
        .foregroundStyle(isEnabled ? Color.accentColor : Color(.tertiaryLabel))
        .padding(.horizontal, 16)
        .frame(minHeight: 34)
        .background(
            isEnabled ? Color.accentColor.opacity(0.13) : Color(.quaternarySystemFill),
            in: .capsule
        )
        .contentShape(.capsule)
        .fixedSize()
    }
}

extension SystemRow where Below == EmptyView {
    init(
        symbol: String, title: String, subtitle: String, spoken: String? = nil, note: SystemRowNote? = nil,
        button: SystemRowButton
    ) {
        self.init(
            symbol: symbol, title: title, subtitle: subtitle, button: button, spoken: spoken, note: note,
            below: { EmptyView() })
    }
}

/// A row's title and line as one element that VoiceOver reads as `text`;
/// without `text` the words are read as they are written.
private struct SpokenLine: ViewModifier {
    let text: String?

    func body(content: Content) -> some View {
        if let text {
            content.accessibilityElement(children: .ignore).accessibilityLabel(text)
        } else {
            content
        }
    }
}

/// The third row of Virtual machine: how many snapshots there are and the space
/// all of them use, with Manage opening the Snapshots sheet. Home reads them
/// when none was read, after an operation and when a run ends, not each time
/// it appears (`SnapshotsModel.reload`).
struct SnapshotsRow: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        let store = model.snapshots
        SystemRow(
            symbol: "clock.arrow.circlepath", title: SnapshotWords.title,
            // Not yet read: the line holds its height and says nothing.
            subtitle: store.listing == nil
                ? "\u{00A0}" : SnapshotWords.homeSubtitle(count: store.count, total: store.total),
            button: SystemRowButton(
                title: SnapshotWords.manage, identifier: "home-snapshots-manage",
                accessibilityName: SnapshotWords.manageAccessibility,
                action: { model.sheet = .snapshots }
            )
        )
        .task { await store.reload() }
    }
}

/// The row that stands for Snapshots where the install has virtual machines
/// to choose from: which one is in use with its snapshots, the choice for the
/// next start when it is another, and Manage, which opens the Profiles sheet.
struct ProfilesRow: View {
    @Environment(AppModel.self) private var model
    let switcher: VirtualMachineSwitcher

    var body: some View {
        let store = model.snapshots
        let summary = ProfilesSummary(
            inUse: switcher.inUseName,
            snapshots: store.listing == nil ? nil : ProfileWords.snapshots(store.count, total: store.total),
            next: switcher.isChangePending ? switcher.nextName : nil,
            isReadable: switcher.isReadable)
        SystemRow(
            symbol: "square.stack.3d.up.fill", title: ProfileWords.title, subtitle: summary.line,
            spoken: summary.spoken(), note: summary.note,
            button: SystemRowButton(
                title: SnapshotWords.manage, identifier: "home-profiles-manage",
                accessibilityName: ProfileWords.manage,
                inputLabels: [SnapshotWords.manage, ProfileWords.manage, ProfileWords.title],
                action: { model.sheet = .profiles }
            )
        )
        .task { await store.reload() }
        .onAppear { switcher.refresh() }
    }
}

// MARK: Capabilities

/// What the guest may use of this device: the location, the microphone, the
/// camera, the devices on the local network and the haptics on a device that
/// has them. The motion sensors are
/// always the guest's where the device has them, so there is no row for them.
struct CapabilitiesSection: View {
    @Environment(AppModel.self) private var model

    /// The rows, top to bottom; VoiceOver reads them in this order.
    enum Row: CaseIterable {
        case location, microphone, camera, clipboard, localDiscovery, haptics
    }

    /// The rows a device shows: Haptics only where there is a Taptic Engine
    /// to switch (an iPad, a Mac and the Simulator have none, and a switch
    /// that could do nothing is not shown), and Clipboard only where the
    /// version and the release offer it (`AppModel.clipboardRowShown`).
    static func rows(hapticsAvailable: Bool, clipboardOffered: Bool = false) -> [Row] {
        Row.allCases.filter { row in
            switch row {
            case .haptics: hapticsAvailable
            case .clipboard: clipboardOffered
            case .location, .microphone, .camera, .localDiscovery: true
            }
        }
    }

    var body: some View {
        if model.guest != nil {
            HomeSection(title: "Capabilities") {
                let rows = Self.rows(
                    hapticsAvailable: model.hapticsAvailable, clipboardOffered: model.clipboardRowShown)
                ForEach(Array(rows.enumerated()), id: \.element) { index, row in
                    if index > 0 { RowDivider() }
                    switch row {
                    case .location: LocationRow()
                    case .microphone: MicrophoneRow()
                    case .camera: CameraRow()
                    case .clipboard: ClipboardRow()
                    case .localDiscovery: LocalDiscoveryRow()
                    case .haptics: HapticsRow()
                    }
                }
            } footer: {
                ForEach(CameraWords.notes(access: model.cameraAccess), id: \.self) { SectionNote($0) }
                if model.clipboardRowShown { SectionNote(ClipboardWords.rowNote) }
            }
            .id("capabilities")
        }
    }
}

/// The words under Microphone while iOS refuses access.
enum CapabilityWords {
    static let microphoneDenied = String(localized: "Not allowed in Settings")
}

struct MicrophoneRow: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        let denied = model.microphoneState == .denied
        OptionRow(
            title: String(localized: "Microphone"), symbol: "mic.fill",
            detail: denied ? CapabilityWords.microphoneDenied : nil, dimmed: denied
        ) {
            Toggle("Microphone", isOn: Binding(
                get: { model.microphoneShownOn },
                set: { model.setMicrophone($0) }
            ))
            .labelsHidden()
        }
        .accessibilityHint(denied ? String(localized: "Andarium is not allowed to use the microphone. Turning this on offers to open Settings.") : "")
    }
}

/// What the guest's camera apps see: the device's cameras, from the next
/// start. The switch is read when the guest starts and never during a run, so
/// it is on Home, which shows only while no guest runs.
struct CameraRow: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        let access = model.cameraAccess
        OptionRow(
            title: CameraWords.title, symbol: "camera.fill",
            detail: CameraWords.detail(for: access), dimmed: access.refuses
        ) {
            Toggle(CameraWords.title, isOn: Binding(
                get: { model.cameraShownOn },
                set: { model.setCamera($0) }
            ))
            .labelsHidden()
            .disabled(!access.offered)
            .accessibilityIdentifier("home-camera-switch")
        }
        .accessibilityHint(CameraWords.hint(for: access))
    }
}

/// Text copied in Android and on this device, from the next start. The switch
/// is read when the guest starts and never during a run, so it is on Home,
/// which shows only while no guest runs. Drawn only where automatic sync is
/// offered (`ClipboardFeature`).
struct ClipboardRow: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        let refused = model.clipboardStopped
        let asks = model.clipboardAsksEachTime
        OptionRow(
            title: ClipboardWords.title, symbol: "doc.on.clipboard",
            detail: refused ? ClipboardWords.refused : asks ? ClipboardWords.asksEachTime : nil,
            detailAction: asks ? { model.showClipboardSettingsStep() } : nil, dimmed: refused
        ) {
            Toggle(ClipboardWords.title, isOn: Binding(
                get: { model.clipboardShownOn },
                set: { model.setClipboard($0) }
            ))
            .labelsHidden()
            .accessibilityIdentifier("home-clipboard-switch")
        }
        .accessibilityHint(model.clipboardDenialSeen ? ClipboardWords.refusedHint : "")
    }
}

/// Android's apps finding devices on the Wi-Fi, printers and speakers for
/// instance. Turning it on is where iOS asks for the local network, and iOS
/// tells whether it refuses only to a search, so the row looks while it shows.
/// It is on Home, which shows only while no guest runs.
struct LocalDiscoveryRow: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        let refused = model.session.localNetworkRefused
        OptionRow(
            title: LocalDiscoveryWords.title, symbol: "dot.radiowaves.left.and.right",
            detail: refused ? LocationWords.denied : LocalDiscoveryWords.about, dimmed: refused
        ) {
            Toggle(LocalDiscoveryWords.title, isOn: Binding(
                get: { model.localDiscoveryShownOn },
                set: { model.setLocalDiscovery($0) }
            ))
            .labelsHidden()
            .accessibilityIdentifier("home-local-discovery-switch")
        }
        .accessibilityHint(refused ? String(localized: "Andarium is not allowed to use the local network. Turning this on offers to open Settings.") : "")
        .onAppear { model.localDiscoveryRowAppeared() }
        .onDisappear { model.localDiscoveryRowDisappeared() }
    }
}

/// What the guest plays on this device's Taptic Engine: Android's vibrator
/// and haptic feedback. A game controller's rumble is the controller's and
/// stays as it is.
struct HapticsRow: View {
    @Environment(AppModel.self) private var model

    /// The vibrating phone, which reads as haptics where "waveform" reads as
    /// sound.
    static let symbol = "iphone.radiowaves.left.and.right"

    var body: some View {
        OptionRow(title: String(localized: "Haptics"), symbol: Self.symbol) {
            Toggle("Haptics", isOn: Binding(
                get: { model.hapticsOn },
                set: { model.setHaptics($0) }
            ))
            .labelsHidden()
            .accessibilityIdentifier("home-haptics-switch")
        }
    }
}

struct LocationRow: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        let access = model.locationAuthorization
        let shownOn = model.locationShownOn
        let approximate = access.isApproximate && shownOn
        OptionRow(
            title: LocationWords.title, symbol: "location.fill",
            detail: LocationWords.detail(for: access, shownOn: shownOn),
            detailAction: approximate ? { model.permissionPrompt = .location } : nil,
            dimmed: access.refuses
        ) {
            Toggle(LocationWords.title, isOn: Binding(
                get: { model.locationShownOn },
                set: { model.setLocation($0) }
            ))
            .labelsHidden()
            .accessibilityIdentifier("home-location-switch")
        }
        .accessibilityHint(LocationWords.hint(for: access, shownOn: shownOn))
    }
}

/// When iOS has refused the microphone there is nothing to ask again: say so,
/// and offer Andarium's page in Settings.
struct MicrophoneAccessAlert: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        @Bindable var model = model
        content.alert(
            "Allow microphone access", isPresented: Binding(
                get: { model.permissionPrompt == .microphone },
                set: { if !$0 { model.permissionPrompt = nil } }
            )
        ) {
            Button("Open Settings") { model.openMicrophoneSettings() }
            Button("Not now", role: .cancel) {}
        } message: {
            Text(String(localized: "Turn on Microphone for Andarium in Settings.").keepingTogether)
        }
    }
}

extension View {
    func microphoneAccessAlert() -> some View { modifier(MicrophoneAccessAlert()) }
}

/// When iOS refuses the local network there is nothing to ask again: say so,
/// and offer Andarium's page in Settings.
struct LocalNetworkAccessAlert: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        @Bindable var model = model
        content.alert(
            LocalDiscoveryWords.title, isPresented: Binding(
                get: { model.permissionPrompt == .localNetwork },
                set: { if !$0, model.permissionPrompt == .localNetwork { model.permissionPrompt = nil } }
            )
        ) {
            Button("Open Settings") { model.openSettings() }
            Button("Not now", role: .cancel) {}
        } message: {
            Text(LocationWords.denied)
        }
    }
}

extension View {
    func localNetworkAccessAlert() -> some View { modifier(LocalNetworkAccessAlert()) }
}

/// When iOS refuses the location, or gives only an approximate one, there is
/// nothing to ask: say why, and offer Andarium's page in Settings where it has
/// the way out.
struct LocationAccessAlert: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        @Bindable var model = model
        let words = LocationWords.alert(for: model.locationAuthorization)
        content.alert(
            words?.title ?? "", isPresented: Binding(
                get: { model.permissionPrompt == .location && words != nil },
                set: { if !$0, model.permissionPrompt == .location { model.permissionPrompt = nil } }
            )
        ) {
            if words?.offersSettings == true {
                Button("Open Settings") { model.openLocationSettings() }
                Button("Not now", role: .cancel) {}
            } else {
                Button("OK", role: .cancel) {}
            }
        } message: {
            Text((words?.message ?? "").keepingTogether)
        }
    }
}

extension View {
    func locationAccessAlert() -> some View { modifier(LocationAccessAlert()) }
}

/// When iOS refuses the camera, or the device's settings restrict it, there is
/// nothing to ask: say why, and offer Andarium's page in Settings where it has
/// the way out.
struct CameraAccessAlert: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        @Bindable var model = model
        let words = CameraWords.alert(for: model.cameraAccess)
        content.alert(
            words?.title ?? "", isPresented: Binding(
                get: { model.permissionPrompt == .camera && words != nil },
                set: { if !$0, model.permissionPrompt == .camera { model.permissionPrompt = nil } }
            )
        ) {
            if words?.offersSettings == true {
                Button("Open Settings") { model.openCameraSettings() }
                Button("Not now", role: .cancel) {}
            } else {
                Button("OK", role: .cancel) {}
            }
        } message: {
            Text((words?.message ?? "").keepingTogether)
        }
    }
}

extension View {
    func cameraAccessAlert() -> some View { modifier(CameraAccessAlert()) }
}

// MARK: Performance

/// Performance: what the guest runs with, in one section under one heading,
/// as rows top to bottom, each a panel with its note beneath: JIT's status
/// where a build can have it (`AppModel.jitAvailable`). The heading is drawn
/// once, above the first row (`rows`), and with no row the section draws
/// nothing, heading included, whatever the reason there is none. The rows are
/// closer together than two sections are. JIT is a status, not a switch: it
/// turns on by itself when a debugger the person attached prepares it
/// (`JitStatusGroup`), and where StikDebug can be opened its panel has the
/// control that asks StikDebug to attach (`AppModel.jitTurnOnOffered`); its note
/// says that JIT is experimental, in every state. AOT has no row: the
/// translated libraries are always on. "120 Hz" is in the Display sheet.
struct HomePerformanceSection: View {
    @Environment(AppModel.self) private var model
    #if !NO_JIT
    @AccessibilityFocusState private var jitRowFocused: Bool
    #endif

    /// A row of the section, top to bottom.
    enum Row: CaseIterable {
        case jit
    }

    /// The rows the build and the state draw; the section is these and nothing
    /// else, so a row that is left out here is left out of the section, and no
    /// row leaves no section. The JIT row needs a build that has the JIT
    /// (`AppModel.offersJit`: not the AltStore configuration's) and a runtime
    /// that offers it.
    static func rows(jitAvailable: Bool, offersJit: Bool) -> [Row] {
        Row.allCases.filter { row in
            switch row {
            case .jit: offersJit && jitAvailable
            }
        }
    }

    var body: some View {
        let rows = Self.rows(jitAvailable: model.jitAvailable, offersJit: model.offersJit)
        if model.guest != nil, !rows.isEmpty {
            VStack(alignment: .leading, spacing: 8) {
                Text("Performance").homeSectionHeading()
                VStack(alignment: .leading, spacing: Self.groupSpacing) {
                    #if !NO_JIT
                    if rows.contains(.jit) {
                        JitStatusGroup(
                            look: model.jitLook,
                            turnOn: model.jitTurnOnOffered ? { model.turnOnJit() } : nil,
                            focused: $jitRowFocused)
                            // A debugger attached while Home was away, or from the
                            // computer, is served when Home shows.
                            .task { model.prepareJitIfAttached() }
                            // After a Stop at the boot screen's question: VoiceOver
                            // goes to the row, which says where JIT stands, once the
                            // screen has scrolled to it (`HomeView`).
                            .task(id: model.jitRowFocusPending) {
                                guard model.jitRowFocusPending else { return }
                                try? await Task.sleep(for: .milliseconds(600))
                                jitRowFocused = true
                                model.jitRowFocusPending = false
                            }
                    }
                    #endif
                }
            }
            .id("performance")
        }
    }

    /// The space between two rows of the section: half what Home leaves
    /// between two sections, so that the rows read as one section.
    static let groupSpacing: CGFloat = 14
}

// MARK: Backup

/// Whether iCloud and computer backups of this device take the guest's data.
struct BackupOption: View {
    @Binding var isOn: Bool

    var body: some View {
        OptionRow(title: String(localized: "Include in backups"), symbol: "icloud.fill") {
            Toggle("Include in backups", isOn: $isOn).labelsHidden()
        }
    }
}

/// What the Include in backups row does to iCloud and computer backups.
/// Snapshots are never in a backup, which the note says once there are some.
struct BackupNote: View {
    var hasSnapshots = false

    var body: some View {
        SectionNote(SnapshotWords.backupNote(hasSnapshots: hasSnapshots))
    }
}

struct BackupSection: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if let guest = model.guest {
            HomeSection(title: "Backup") {
                BackupOption(isOn: Binding(
                    get: { guest.includeInBackups },
                    set: { model.guest?.includeInBackups = $0 }
                ))
            } footer: {
                BackupNote(hasSnapshots: model.snapshots.count > 0)
            }
            .id("backup")
        }
    }
}

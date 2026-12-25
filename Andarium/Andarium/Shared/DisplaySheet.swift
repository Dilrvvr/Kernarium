// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// What Home's Display row and its sheet say of their own. The sheet's parts
/// keep their words (`ScreenAreaWords`, `ResolutionWords`, `HighRefreshWords`, `WideColourWords`).
enum DisplayWords {
    static let title = String(localized: "Display")
    static let change = String(localized: "Change")
    static let changeAccessibility = String(localized: "Change display settings")
    static let footer = String(localized: "Takes effect at the next start.")

    /// The row's line under its title: "804 × 1748 · Whole screen · 120 Hz",
    /// the screen area only where the device offers the choice and 120 Hz only
    /// while the next start asks for it (`AppModel.asksForHighRefresh`).
    /// Nothing known: a blank that holds the line's height. A narrow line
    /// breaks after a dot, never inside a name.
    static func summary(layout: GuestDisplayLayout?, area: ScreenArea?, highRefresh: Bool) -> String {
        let name = area.map { ScreenAreaWords.name(of: $0).replacingOccurrences(of: " ", with: "\u{00A0}") }
        let rate = highRefresh ? HighRefreshWords.title.replacingOccurrences(of: " ", with: "\u{00A0}") : nil
        let parts = [layout.map { ResolutionWords.pixels($0) }, name, rate].compactMap { $0 }
        return parts.isEmpty ? "\u{00A0}" : ResolutionWords.joined(parts)
    }

    /// What VoiceOver reads for the row.
    static func spokenSummary(layout: GuestDisplayLayout?, area: ScreenArea?, highRefresh: Bool) -> String {
        let parts = [
            layout.map { ResolutionWords.spokenPixels($0) }, area.map { ScreenAreaWords.name(of: $0) },
            highRefresh ? HighRefreshWords.title : nil,
        ]
        return ([title] + parts.compactMap { $0 }).joined(separator: ", ")
    }
}

/// The guest's display, as a row of Virtual machine in the shape of its others:
/// the pixels the guest will get, where the device offers the choice
/// (`AppModel.offersScreenArea`) how much of the screen it takes, and "120 Hz"
/// while the next start asks for it, with Change opening the sheet that
/// changes them (`DisplaySheet`). Where none has anything to choose, the
/// capsule dims.
struct DisplayRow: View {
    static let symbol = "rectangle.inset.filled"

    @Environment(AppModel.self) private var model

    var body: some View {
        let layout = model.resolutionLayout
        let area = model.offersScreenArea ? model.screenAreaTicked : nil
        let highRefresh = model.asksForHighRefresh
        SystemRow(
            symbol: Self.symbol, title: DisplayWords.title,
            subtitle: DisplayWords.summary(layout: layout, area: area, highRefresh: highRefresh),
            spoken: DisplayWords.spokenSummary(layout: layout, area: area, highRefresh: highRefresh),
            button: SystemRowButton(
                title: DisplayWords.change, identifier: "home-display-change",
                accessibilityName: DisplayWords.changeAccessibility,
                inputLabels: [DisplayWords.change, DisplayWords.changeAccessibility],
                isEnabled: model.resolutionChoices.hasChoice || model.offersScreenArea || model.highRefreshOffered
                    || model.wideColourOffered,
                action: { model.sheet = .display }
            )
        )
        .id("display")
    }
}

/// The Display sheet as Home presents it. It places itself on a folding
/// display. While VoiceOver runs it has the full height alone, as Settings
/// over a session has.
struct PresentedDisplaySheet: View {
    let model: AppModel
    /// Read when the sheet comes up and whenever VoiceOver turns on or off
    /// while it is up.
    @State private var voiceOver: Bool

    init(model: AppModel) {
        self.model = model
        _voiceOver = State(initialValue: model.voiceOverRunning())
    }

    var body: some View {
        DisplaySheet(voiceOver: voiceOver)
            .environment(model)
            .foldSheet(model, fullHeight: voiceOver)
            .onReceive(
                NotificationCenter.default.publisher(
                    for: UIAccessibility.voiceOverStatusDidChangeNotification)
            ) { _ in
                voiceOver = model.voiceOverRunning()
            }
            // A change between reading it in `init` and listening above is not heard.
            .onAppear { voiceOver = model.voiceOverRunning() }
    }
}

/// What the sheet's "120 Hz" row says: the name and the note under it.
enum HighRefreshWords {
    static let title = String(localized: "120 Hz")
    static let note = String(localized: "Smoother motion, more battery use.")
}

/// What the sheet's "Wide color" section says: the heading, the switch's name, the note under it, and the
/// reason it gives when the switch cannot be changed. The reason takes the note's place, so that one short line
/// is read in every state.
enum WideColourWords {
    static let heading = String(localized: "Color")
    static let title = String(localized: "Wide color")
    static let note = String(localized: "Rich colors, smooth gradients.")
    static let screenReason = String(localized: "This screen only shows standard colors.")
    /// The release that cannot do it says what Whole screen says of the same cause.
    static let releaseReason = ScreenAreaWords.unavailable
    static let simulatorReason = String(localized: "Not available in the iOS Simulator.")

    /// The line under the switch: the note, or why it is dimmed.
    static func line(unavailable: WideColour.Unavailable?) -> String {
        switch unavailable {
        case nil: note
        // The sheet draws no section in a version without it or on an iPad app on a Mac, so the line is never read there.
        case .version?, .host?, .screen?: screenReason
        case .release?: releaseReason
        case .simulator?: simulatorReason
        }
    }
}

/// Change on the Display row: the screen area's choices for the display, each
/// with a picture of where Android goes and a line, then every resolution, the
/// sharpest first, with its pixels for the area ticked and its density, then
/// "120 Hz" where the screen can show it at the display those choices give
/// (`AppModel.highRefreshOffered(displaySize:)`), then, in a version that offers it, "Wide color", a switch
/// that is dimmed with its reason where the release, the screen or the host cannot show it
/// (`AppModel.wideColourUnavailable`). One Save keeps what was
/// changed and nothing else; all take effect when the guest next starts (the
/// sheet opens from Home, which shows only while no guest runs).
struct DisplaySheet: View {
    let voiceOver: Bool

    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    /// The screen area picked; nil until a row is.
    @State private var area: ScreenArea?
    /// The tick the display showed when the first screen area was picked. A pick is a change from it, whatever
    /// display the sheet is on by then (a phone that unfolds while the sheet is open ticks another row for the same
    /// stored value, and a pick made before is still a pick).
    @State private var baseline: ScreenArea?
    /// The resolution picked; nil until a row is. A scale and not a row, as the screen's choices can change under
    /// the sheet (a phone that unfolds).
    @State private var resolution: GuestDisplayScale?
    /// The "120 Hz" switch as picked; nil until it is touched.
    @State private var highRefresh: Bool?
    /// The "Wide color" switch as picked; nil until it is touched.
    @State private var wideColour: Bool?
    @State private var detent = PresentationDetent.large
    /// VoiceOver has run with the sheet up.
    @State private var voiceOverRan = false

    /// The screen area ticked in the sheet; nil where the device offers no choice of it. A pick that the display
    /// in use does not list (Extend to bottom, picked on a display with a housing, and the phone unfolds) is shown
    /// as the row that stands for it there.
    private var shownArea: ScreenArea? {
        guard model.offersScreenArea, let display = model.screenAreaDisplay, let current = model.screenAreaTicked
        else { return nil }
        return area.map { $0.ticked(on: display, releaseHasHelper: model.displayEdges >= 1) } ?? current
    }

    /// The resolution ticked in the sheet, an index of the screen's choices.
    private var shownResolution: Int {
        resolution.map { model.resolutionChoices.index(nearest: $0) } ?? model.resolutionIndex
    }

    /// The "120 Hz" switch as the sheet shows it.
    private var shownHighRefresh: Bool { highRefresh ?? model.highRefreshOn }

    private var areaChanged: Bool { area != nil && area != baseline }
    private var resolutionChanged: Bool { shownResolution != model.resolutionIndex }
    /// The size in points of the display the ticked choices give, which the pixels of a row and the offer follow.
    private var shownPoints: CGSize? { shownArea.map { model.displayPoints(for: $0) } ?? model.displayPoints }
    /// Whether the row is drawn: "120 Hz" is on offer for the display the ticked choices give. A 12.9- or 13-inch
    /// iPad Pro has it at 1.5 and not at its native size, so ticking either shows or takes away the row.
    private var highRefreshOffered: Bool {
        let layout = model.resolutionLayout(of: model.resolutionChoices.scale(at: shownResolution), points: shownPoints)
        return model.highRefreshOffered(displaySize: layout.map { ($0.width, $0.height) })
    }
    /// A switch that is not drawn (the ticked choices give a display that cannot show 120 Hz, or the screen changed
    /// under the sheet) keeps what it was: what was switched before the row went is not written.
    private var highRefreshChanged: Bool { highRefreshOffered && shownHighRefresh != model.highRefreshOn }
    /// The "Wide color" switch as the sheet shows it: the pick where it can be changed, else the stored choice.
    /// A touch made before the screen changed comes back when the window returns to a screen that shows it.
    private var shownWideColour: Bool {
        model.wideColourOffered ? wideColour ?? model.wideColourOn : model.wideColourOn
    }
    /// A switch that is dimmed (the screen the window moved to cannot show it) changes nothing: what was picked
    /// before is not written, and the stored choice stays for the screen that can.
    /// Whether the "Color" section is drawn: not in a version that does not offer wide color, and not on an iPad
    /// app on a Mac or a Vision Pro, which has none to offer, as it has no "120 Hz" row.
    private var showsWideColour: Bool { ![.version, .host].contains(model.wideColourUnavailable) }
    private var wideColourChanged: Bool {
        model.wideColourOffered && (wideColour ?? model.wideColourOn) != model.wideColourOn
    }
    private var changed: Bool { areaChanged || resolutionChanged || highRefreshChanged || wideColourChanged }

    var body: some View {
        let isPad = UIDevice.current.userInterfaceIdiom == .pad
        let areas = model.offersScreenArea ? model.screenAreaDisplay.map(ScreenArea.choices(on:)) ?? [] : []
        // An iPad's sheet keeps the whole screen once VoiceOver ran with it up, as a phone's stays at full height.
        let page = voiceOver || (isPad && voiceOverRan)
        let height = Self.height(
            areas: areas.count, resolutions: model.resolutionChoices.count, highRefresh: highRefreshOffered,
            wideColour: showsWideColour)
        NavigationStack {
            ScrollView {
                VStack(alignment: .leading, spacing: 8) {
                    if let display = model.screenAreaDisplay, let shown = shownArea {
                        heading(ScreenAreaWords.title)
                        group { areaRows(areas, on: display, shown: shown) }
                            .padding(.bottom, 14)
                    }
                    heading(ResolutionWords.title)
                    group { resolutionRows() }
                    if highRefreshOffered {
                        group { highRefreshRow() }
                            .padding(.top, 6)
                    }
                    if showsWideColour {
                        heading(WideColourWords.heading)
                            .padding(.top, 14)
                        group { wideColourRow() }
                    }
                    Text(DisplayWords.footer)
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                        .frame(maxWidth: .infinity, alignment: .leading)
                        .padding(.horizontal, 16)
                }
                .padding(.horizontal, 16)
                .padding(.top, 8)
                .padding(.bottom, 24)
            }
            // The sheet goes on below its first screen on a phone: the bar flashes once as it opens.
            .scrollIndicatorsFlash(onAppear: true)
            .background(Color(uiColor: .systemGroupedBackground))
            .navigationTitle(DisplayWords.title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel", role: .cancel) { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Save") {
                        save()
                        dismiss()
                    }
                    .fontWeight(.semibold)
                    .disabled(!changed)
                    .accessibilityIdentifier("display-save")
                }
            }
        }
        // A form sheet of its own height on an iPad. The system applies a new sizing to a sheet that is up only
        // when its detents change too.
        .presentationDetents(page ? [.large] : isPad ? [.height(height)] : [.medium, .large], selection: $detent)
        .presentationSizing(DisplaySheetSizing(page: page, height: height))
        // A stray swipe down loses nothing: Cancel is what drops the picks.
        .interactiveDismissDisabled(changed)
        // VoiceOver runs as the sheet opens or turns on with it up. A phone's sheet stays at the full height when
        // VoiceOver turns off again, until it is dragged down.
        .onChange(of: voiceOver, initial: true) { _, on in
            if on {
                detent = .large
                voiceOverRan = true
            }
        }
    }

    private func save() {
        // Read before any is kept: keeping one changes what is shown.
        let choices = model.resolutionChoices
        let picked = resolutionChanged ? choices.scale(at: shownResolution) : nil
        let refresh = highRefreshChanged ? shownHighRefresh : nil
        let colour = wideColourChanged ? shownWideColour : nil
        if let area, let baseline, let stored = ScreenArea.stored(picked: area, opened: baseline) {
            model.setScreenArea(stored)
        }
        if let picked { model.chooseResolution(picked) }
        if let refresh { model.setHighRefresh(refresh) }
        if let colour { model.setWideColour(colour) }
    }

    /// The bar and the margins are 72 points, a heading 30, a screen area's row 84 and a resolution's 61, the
    /// "120 Hz" row and its gap 66, the "Wide color" section (a heading 30 and its gap 14, and a row with its
    /// note 66) 110, and the footer with the bottom margin 50, at the default text size; the sum grows with the
    /// text size, to the cap.
    private static func height(areas: Int, resolutions: Int, highRefresh: Bool, wideColour: Bool) -> CGFloat {
        let areaPart: CGFloat = areas > 0 ? 30 + CGFloat(areas) * 84 + 14 + 8 : 0
        let refreshPart: CGFloat = highRefresh ? 66 : 0
        let colourPart: CGFloat = wideColour ? 110 : 0
        let content = 72 + areaPart + 30 + CGFloat(resolutions) * 61 + refreshPart + colourPart + 50
        return min(UIFontMetrics.default.scaledValue(for: content), 820)
    }

    private func heading(_ text: String) -> some View {
        Text(text)
            .font(.subheadline.weight(.semibold))
            .foregroundStyle(.secondary)
            .padding(.leading, 16)
            .frame(maxWidth: .infinity, alignment: .leading)
            .accessibilityAddTraits(.isHeader)
    }

    private func group(@ViewBuilder _ content: () -> some View) -> some View {
        VStack(spacing: 0, content: content)
            .background(Color(uiColor: .secondarySystemGroupedBackground), in: .rect(cornerRadius: 26))
    }

    // MARK: The screen area

    private func areaRows(_ choices: [ScreenArea], on display: ScreenAreaDisplay, shown: ScreenArea) -> some View {
        let helper = model.displayEdges >= 1
        return ForEach(choices, id: \.self) { choice in
            if choice != choices.first { Divider().padding(.leading, 76) }
            let available = ScreenArea.isAvailable(choice, on: display, releaseHasHelper: helper)
            Button {
                // The row that is ticked for the display now shown is where the person already is.
                guard choice != shown else { return }
                if baseline == nil { baseline = model.screenAreaTicked }
                area = choice
            } label: {
                areaRow(choice, on: display, available: available, selected: choice == shown)
            }
            .modifier(AreaRowButtonStyle(available: available))
            .disabled(!available)
            .accessibilityLabel(
                "\(ScreenAreaWords.name(of: choice)), "
                    + (available ? ScreenAreaWords.line(of: choice, on: display) : ScreenAreaWords.unavailable)
            )
            // Voice Control matches what is drawn: "Tap Safe area" finds the row.
            .accessibilityInputLabels([ScreenAreaWords.name(of: choice)])
            .accessibilityAddTraits(choice == shown ? .isSelected : [])
            .accessibilityIdentifier("screen-area-choice-\(choice.rawValue)")
        }
    }

    private func areaRow(_ choice: ScreenArea, on display: ScreenAreaDisplay, available: Bool, selected: Bool)
        -> some View
    {
        // A row that cannot be picked has its picture and name dimmed, and not the line that says why.
        let dimmed = available ? 1.0 : 0.25
        return HStack(spacing: 16) {
            ScreenAreaDiagram(device: ScreenAreaDiagram.Device(model: model), area: choice)
                .opacity(dimmed)
            VStack(alignment: .leading, spacing: 2) {
                Text(ScreenAreaWords.name(of: choice)).foregroundStyle(.primary).opacity(dimmed)
                Text(available ? ScreenAreaWords.line(of: choice, on: display) : ScreenAreaWords.unavailable)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
            Spacer(minLength: 8)
            Image(systemName: "checkmark")
                .fontWeight(.semibold)
                .foregroundStyle(Color.accentColor)
                .opacity(selected ? 1 : 0)
                .accessibilityHidden(true)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 12)
        .contentShape(.rect)
    }

    // MARK: 120 Hz

    /// The switch is a pick like the others: Save keeps it, Cancel drops it.
    private func highRefreshRow() -> some View {
        OptionRow(title: HighRefreshWords.title, symbol: "speedometer", detail: HighRefreshWords.note) {
            Toggle(HighRefreshWords.title, isOn: Binding(get: { shownHighRefresh }, set: { highRefresh = $0 }))
                .labelsHidden()
                .accessibilityIdentifier("display-high-refresh-switch")
        }
        // Voice Control matches the name alone, as it is on the screen.
        .accessibilityInputLabels([HighRefreshWords.title])
    }

    // MARK: Wide color

    /// The switch is a pick like the others: Save keeps it, Cancel drops it. Where it cannot be changed it is
    /// dimmed, shows the choice that is kept, and says why in the note's place.
    private func wideColourRow() -> some View {
        let unavailable = model.wideColourUnavailable
        return OptionRow(
            title: WideColourWords.title, symbol: "paintpalette",
            detail: WideColourWords.line(unavailable: unavailable),
            dimmed: unavailable != nil
        ) {
            Toggle(WideColourWords.title, isOn: Binding(get: { shownWideColour }, set: { wideColour = $0 }))
                .labelsHidden()
                .disabled(unavailable != nil)
                .accessibilityIdentifier("display-wide-colour")
        }
        // The row is one accessibility element: dimmed as a whole, it is read as dimmed with its reason.
        .disabled(unavailable != nil)
        // Voice Control matches the name alone, as it is on the screen.
        .accessibilityInputLabels([WideColourWords.title])
    }

    // MARK: The resolution

    private func resolutionRows() -> some View {
        let choices = model.resolutionChoices
        let chosen = shownResolution
        let points = shownPoints
        let order = Array((0..<choices.count).reversed())
        // A row takes everything from `choices`: the screen's list can shrink while a row of the old one is drawn.
        return ForEach(order, id: \.self) { index in
            if index != order.first { Divider().padding(.leading, 54) }
            let layout = model.resolutionLayout(of: choices.scale(at: index), points: points)
            let dotsPerInch = GuestDisplayLayout.dotsPerInch(
                factor: choices.scale(at: index).resolved(nativeScale: choices.nativeScale) ?? 1)
            Button {
                resolution = choices.scale(at: index)
            } label: {
                resolutionRow(
                    layout: layout, dotsPerInch: dotsPerInch, end: choices.end(at: index), selected: index == chosen)
            }
            .buttonStyle(.plain)
            .accessibilityLabel(
                ResolutionWords.spokenChoice(layout: layout, dotsPerInch: dotsPerInch, end: choices.end(at: index))
            )
            .accessibilityAddTraits(index == chosen ? .isSelected : [])
            .accessibilityIdentifier("resolution-choice-\(index)")
        }
    }

    private func resolutionRow(
        layout: GuestDisplayLayout?, dotsPerInch: Int, end: ResolutionChoices.End?, selected: Bool
    ) -> some View {
        HStack(spacing: 12) {
            Image(systemName: selected ? "checkmark.circle.fill" : "circle")
                .font(.title3)
                .foregroundStyle(selected ? AnyShapeStyle(Color.accentColor) : AnyShapeStyle(.tertiary))
                .frame(width: 26)
            VStack(alignment: .leading, spacing: 1) {
                Text(layout.map { ResolutionWords.pixels($0) } ?? "\u{2014}")
                    .monospacedDigit()
                Text(ResolutionWords.caption(dotsPerInch: dotsPerInch, end: end))
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            }
            Spacer(minLength: 0)
        }
        .padding(.horizontal, 16)
        .padding(.vertical, 8)
        .frame(minHeight: 60)
        .contentShape(.rect)
    }
}

/// The plain style for a screen area that can be picked. The plain style dims
/// the whole of a disabled button, so a row that cannot be picked has a style
/// that draws it as it is, and dims its own parts.
private struct AreaRowButtonStyle: ViewModifier {
    let available: Bool

    func body(content: Content) -> some View {
        if available {
            content.buttonStyle(.plain)
        } else {
            content.buttonStyle(AsDrawn())
        }
    }

    private struct AsDrawn: ButtonStyle {
        func makeBody(configuration: Configuration) -> some View { configuration.label }
    }
}

/// A form-width sheet of a set size on an iPad, and a page while VoiceOver
/// runs, where the sheet has the full height. On iPhone the detents decide.
nonisolated private struct DisplaySheetSizing: PresentationSizing {
    let page: Bool
    let height: CGFloat

    func proposedSize(for root: PresentationSizingRoot, context: PresentationSizingContext) -> ProposedViewSize {
        page
            ? PagePresentationSizing.page.proposedSize(for: root, context: context)
            : FixedSheetSizing(width: 540, height: height).proposedSize(for: root, context: context)
    }
}

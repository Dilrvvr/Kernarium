// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// What the screen area row and its sheet say. The names are the same on every
/// display; the lines under them follow the display's housing, and say nothing
/// of a camera where there is none.
enum ScreenAreaWords {
    static let title = String(localized: "Screen area")
    static let changeAccessibility = String(localized: "Change screen area")
    static let footer = String(localized: "Takes effect at the next start.")
    static let unavailable = String(localized: "Needs a newer Android version.")

    static func name(of area: ScreenArea) -> String {
        switch area {
        case .safeArea: String(localized: "Safe area")
        case .bottom: String(localized: "Extend to bottom")
        case .whole: String(localized: "Whole screen")
        }
    }

    /// A choice's line in the sheet.
    static func line(of area: ScreenArea, on display: ScreenAreaDisplay) -> String {
        switch (display, area) {
        case (.withHousing, .safeArea): String(localized: "Android stays clear of the camera and the bar at the bottom.")
        case (.withHousing, .bottom): String(localized: "Android’s status bar stays below the camera.")
        case (.withHousing, .whole): String(localized: "Android takes every edge and is told where the camera is.")
        case (.withoutHousing, .safeArea): String(localized: "Android stays clear of the bar at the bottom.")
        case (.withoutHousing, _): String(localized: "Android reaches every edge of the screen.")
        }
    }

    /// What VoiceOver reads for the row.
    static func spokenSummary(choice: String) -> String { "\(title), \(choice)" }
}

/// Home's "Screen area", in the Virtual machine group after Resolution, on
/// every device that has a housing, a strip or corners to gain from
/// (`AppModel.offersScreenArea`), on any release: a row in the shape of
/// Resolution's, stating the choice the display will get, with Change opening
/// the list of the display's choices (`ScreenAreaSheet`). The guest's display
/// is sized when Android starts and Home shows only while no guest runs, so a
/// change applies at the next start, as a resolution's does.
struct ScreenAreaRow: View {
    static let symbol = "rectangle.inset.filled"

    @Environment(AppModel.self) private var model

    var body: some View {
        let choice = model.screenAreaTicked.map(ScreenAreaWords.name(of:)) ?? "\u{00A0}"
        SystemRow(
            symbol: Self.symbol, title: ScreenAreaWords.title, subtitle: choice,
            spoken: ScreenAreaWords.spokenSummary(choice: choice),
            button: SystemRowButton(
                title: ResolutionWords.change, identifier: "home-screen-area-change",
                accessibilityName: ScreenAreaWords.changeAccessibility,
                action: { model.sheet = .screenArea }
            )
        )
        .id("screen-area")
    }
}

/// Change on the screen area row: the display's choices, each with a picture
/// of where Android goes and a line, the one in force ticked. Save keeps the
/// one picked, and only if it is not the one that was ticked when the picking
/// began, so that a value this display only shows as another (a stored "Extend
/// to bottom" shown as the whole screen on an iPad) stays until another row is
/// saved. A tap on the row that is ticked is no pick. It takes effect when the
/// guest next starts.
struct ScreenAreaSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    @State private var draft: ScreenArea?
    /// The tick the display showed when the first row was picked. A pick is a change from it, whatever display
    /// the sheet is on by then (a phone that unfolds while the sheet is open ticks another row for the same
    /// stored value, and a pick made before is still a pick).
    @State private var baseline: ScreenArea?

    var body: some View {
        if let display = model.screenAreaDisplay, let current = model.screenAreaTicked {
            content(display: display, current: current)
        }
    }

    private func content(display: ScreenAreaDisplay, current: ScreenArea) -> some View {
        let choices = ScreenArea.choices(on: display)
        let helper = model.displayEdges >= 1
        // A pick that the display in use does not list (Extend to bottom, picked on a display with a housing, and
        // the phone unfolds) is shown as the row that stands for it there.
        let chosen = draft.map { $0.ticked(on: display, releaseHasHelper: helper) } ?? current
        return NavigationStack {
            ScrollView {
                VStack(spacing: 0) {
                    ForEach(choices, id: \.self) { area in
                        if area != choices.first { Divider().padding(.leading, 76) }
                        let available = ScreenArea.isAvailable(area, on: display, releaseHasHelper: helper)
                        Button {
                            // The row that is ticked for the display now shown is where the person already is.
                            guard area != chosen else { return }
                            if baseline == nil { baseline = current }
                            draft = area
                        } label: {
                            row(area, display: display, available: available, selected: area == chosen)
                        }
                        .buttonStyle(.plain)
                        .disabled(!available)
                        .accessibilityLabel(
                            "\(ScreenAreaWords.name(of: area)), "
                                + (available ? ScreenAreaWords.line(of: area, on: display) : ScreenAreaWords.unavailable))
                        .accessibilityAddTraits(area == chosen ? .isSelected : [])
                        .accessibilityIdentifier("screen-area-choice-\(area.rawValue)")
                    }
                }
                .background(Color(uiColor: .secondarySystemGroupedBackground), in: .rect(cornerRadius: 26))
                .padding(.horizontal, 16)
                .padding(.top, 8)
                Text(ScreenAreaWords.footer)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .frame(maxWidth: .infinity, alignment: .leading)
                    .padding(.horizontal, 32)
                    .padding(.top, 8)
                    .padding(.bottom, 24)
            }
            .background(Color(uiColor: .systemGroupedBackground))
            .navigationTitle(ScreenAreaWords.title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel", role: .cancel) { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Save") {
                        if let draft, let baseline, let stored = ScreenArea.stored(picked: draft, opened: baseline) {
                            model.setScreenArea(stored)
                        }
                        dismiss()
                    }
                    .fontWeight(.semibold)
                    .disabled(draft == nil || draft == baseline)
                    .accessibilityIdentifier("screen-area-save")
                }
            }
        }
        .presentationDetents([.medium, .large])
    }

    private func row(_ area: ScreenArea, display: ScreenAreaDisplay, available: Bool, selected: Bool) -> some View {
        HStack(spacing: 16) {
            ScreenAreaDiagram(device: ScreenAreaDiagram.Device(model: model), area: area)
            VStack(alignment: .leading, spacing: 2) {
                Text(ScreenAreaWords.name(of: area)).foregroundStyle(.primary)
                Text(available ? ScreenAreaWords.line(of: area, on: display) : ScreenAreaWords.unavailable)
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
        .opacity(available ? 1 : 0.5)
    }
}

/// A drawing of where Android goes for a choice, on the kind of display the
/// person holds: a phone with its island, the folding phone's cover with the
/// camera's column, an iPad, the inner display.
struct ScreenAreaDiagram: View {
    enum Device {
        case phone, pad, cover, inner

        @MainActor
        init(model: AppModel) {
            if model.foldPose == .cover {
                self = .cover
            } else if model.foldPose.isInner {
                self = .inner
            } else {
                self = UIDevice.current.userInterfaceIdiom == .pad ? .pad : .phone
            }
        }
    }

    let device: Device
    let area: ScreenArea

    var body: some View {
        let size: CGSize = switch device {
        case .pad: CGSize(width: 44, height: 60)
        case .inner: CGSize(width: 46, height: 64)
        case .cover: CGSize(width: 36, height: 52)
        case .phone: CGSize(width: 30, height: 62)
        }
        let radius: CGFloat = device == .pad ? 5 : 8
        Canvas { context, canvas in
            let bounds = CGRect(origin: .zero, size: canvas)
            let glass = Path(roundedRect: bounds, cornerRadius: radius, style: .continuous)
            context.fill(glass, with: .color(.black))
            context.clip(to: glass)
            var covered = bounds
            let strip: CGFloat = 3
            switch (device, area) {
            case (.phone, .safeArea): covered = bounds.inset(by: UIEdgeInsets(top: 6, left: 0, bottom: strip, right: 0))
            case (.phone, .bottom): covered = bounds.inset(by: UIEdgeInsets(top: 6, left: 0, bottom: 0, right: 0))
            case (.cover, .safeArea): covered = bounds.inset(by: UIEdgeInsets(top: 0, left: 0, bottom: strip, right: 7))
            case (.cover, .bottom): covered = bounds.inset(by: UIEdgeInsets(top: 0, left: 0, bottom: 0, right: 7))
            case (.pad, .safeArea), (.inner, .safeArea):
                covered = bounds.inset(by: UIEdgeInsets(top: 0, left: 0, bottom: strip, right: 0))
            default: break
            }
            context.fill(Path(covered), with: .color(.accentColor))
            switch device {
            case .phone:
                context.fill(
                    Path(roundedRect: CGRect(x: canvas.width / 2 - 4.5, y: 2, width: 9, height: 3), cornerRadius: 1.5),
                    with: .color(.black))
            case .cover:
                context.fill(
                    Path(ellipseIn: CGRect(x: canvas.width - 5.5, y: 2.5, width: 3, height: 3)), with: .color(.black))
            case .pad, .inner:
                break
            }
            let indicator = CGRect(x: canvas.width * 0.32, y: canvas.height - 2.2, width: canvas.width * 0.36, height: 1)
            context.fill(Path(roundedRect: indicator, cornerRadius: 0.5), with: .color(.white.opacity(0.9)))
        }
        .frame(width: size.width, height: size.height)
        .overlay(
            RoundedRectangle(cornerRadius: radius, style: .continuous).stroke(Color.secondary.opacity(0.6), lineWidth: 1.5)
        )
        .accessibilityHidden(true)
    }
}

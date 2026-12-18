// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import SwiftUI

/// The colours of the stats' bars.
enum StatsTint {
    /// A share at or above this, of the guest's memory or of the graphics
    /// budget, is drawn in `warning`.
    static let warningShare = 0.9
    static let warning = Color.orange

    static func fill(_ share: Double) -> Color {
        share >= warningShare ? warning : .accentColor
    }
}

/// Live guest CPU, memory, graphics memory and frame rate in one glass
/// capsule. Memory and graphics memory show the figure in use over a bar
/// that fills with its share of the guest's memory and of the graphics
/// budget. The application provides the titles, formatted readings and
/// accessibility label, and can put its own mark beside the CPU title.
struct GuestStatsPill<CPUAccessory: View>: View {
    struct Meter {
        let title: String
        let value: String
        let share: Double?
    }

    let cpuTitle: String
    let cpuValue: String
    let history: [Int]
    let memory: Meter?
    let graphics: Meter
    let fpsTitle: String
    let fpsValue: String?
    let spoken: String
    @ViewBuilder let cpuAccessory: () -> CPUAccessory

    var body: some View {
        // The titles and figures line up; the bars hang below them.
        HStack(alignment: .top, spacing: 12) {
            HStack(spacing: 6) {
                Sparkline(values: history)
                    .frame(width: 30, height: 16)
                metric(cpuTitle, cpuValue, accessory: cpuAccessory)
            }
            if let memory { meter(memory) }
            meter(graphics)
            if let fpsValue { metric(fpsTitle, fpsValue) { EmptyView() } }
        }
        .fixedSize()
        .padding(.horizontal, 14)
        .frame(height: HudPlacement.capsuleHeight)
        .glassEffect(.regular, in: .capsule)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(spoken)
    }

    private func metric<Accessory: View>(
        _ title: String, _ value: String, @ViewBuilder accessory: () -> Accessory
    ) -> some View {
        VStack(alignment: .leading, spacing: 0) {
            HStack(spacing: 3) {
                Text(title)
                    .font(.system(size: 9, weight: .semibold))
                    .foregroundStyle(.secondary)
                    .textCase(.uppercase)
                accessory()
            }
            Text(value)
                .font(.system(size: 13, weight: .semibold, design: .rounded))
                .monospacedDigit()
                .lineLimit(1)
        }
    }

    /// A figure over a bar as wide as the figure's column.
    private func meter(_ meter: Meter) -> some View {
        metric(meter.title, meter.value) { EmptyView() }
            .frame(minWidth: 40, alignment: .leading)
            .padding(.bottom, 5)
            .overlay(alignment: .bottom) {
                ShareBar(share: meter.share)
                    .frame(height: 3)
            }
    }
}

/// The last CPU values as bars, 100% filling the frame. It always draws one
/// bar per history slot, newest on the right; a slot with no reading yet is
/// a dimmed bar at the floor, so the bars keep their width as values arrive.
struct Sparkline: View {
    let values: [Int]
    var slots = StatsMeter.historyLength

    /// One entry per slot, oldest first; `nil` where no reading exists yet.
    static func slotValues(_ values: [Int], slots: Int) -> [Int?] {
        let recent = values.suffix(slots).map { Optional($0) }
        return Array(repeating: nil, count: max(0, slots - recent.count)) + recent
    }

    var body: some View {
        GeometryReader { geo in
            HStack(alignment: .bottom, spacing: 1.5) {
                ForEach(Array(Self.slotValues(values, slots: slots).enumerated()), id: \.offset) { _, v in
                    Capsule()
                        .fill(v == nil ? Color.accentColor.opacity(0.25) : Color.accentColor)
                        .frame(height: max(2, geo.size.height * CGFloat(v ?? 0) / 100))
                }
            }
            .frame(maxHeight: .infinity, alignment: .bottom)
        }
        // Time runs from the left to the right in every language: the newest
        // bar is on the right, as the documentation above says.
        .environment(\.layoutDirection, .leftToRight)
        // The figure beside it says the reading.
        .accessibilityHidden(true)
    }
}

/// A share as a bar on a dimmed track, as the sparkline dims its empty
/// slots; from `StatsTint.warningShare` it is orange. Unknown is the track
/// alone.
struct ShareBar: View {
    let share: Double?

    var body: some View {
        GeometryReader { geo in
            ZStack(alignment: .leading) {
                Capsule().fill(Color.accentColor.opacity(0.25))
                if let share {
                    Capsule()
                        .fill(StatsTint.fill(share))
                        .frame(width: max(geo.size.height, geo.size.width * share))
                }
            }
        }
        .accessibilityHidden(true)
    }
}

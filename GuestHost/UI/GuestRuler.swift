// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import SwiftUI

/// A ruler with a cyan needle: the whole range as ticks, the chosen value
/// under the needle. Drag along it or tap a tick. Limits are drawn on the
/// ruler itself: ticks past a recommendation turn orange, ticks past a second,
/// harder limit turn red, and ticks below a floor are hatched and out of reach.
struct GuestRuler: View {
    @Binding var index: Int
    let count: Int
    /// Positions below this one cannot be chosen.
    var floor: Int = 0
    /// Every this many positions a tick is long and labelled.
    var majorEvery: Int = 1
    var majorOffset: Int = 0
    /// Draw a short tick only every this many positions.
    var minorEvery: Int = 1
    /// The whole number a long tick stands for (the gibibytes of a memory
    /// ruler), where the ruler may have more positions than room. Its labels
    /// then thin out to the round numbers (multiples of 1, 2, 5, 10 ...) that
    /// do not touch, and so do its ticks (`RulerThinning`). Without it every
    /// long tick is labelled.
    var majorNumber: ((Int) -> Int)?
    let label: (Int) -> String
    /// What VoiceOver reads for a position, where its label leaves out a unit.
    var valueText: ((Int) -> String)?
    /// Positions at and above this one are past the recommended value.
    var warnFrom: Int?
    /// Positions at and above this one are past a harder limit than `warnFrom`.
    var severeFrom: Int?
    var accessibilityName: String = ""

    /// The language's direction. A ruler mirrors as a slider does: where text reads right to left its positions
    /// rise from right to left, and its drawing, its drag and its taps agree on that.
    @Environment(\.layoutDirection) private var layoutDirection
    @State private var dragging = false
    /// The width the ruler is laid out at, which decides how much of it is
    /// thinned, for the accessibility steps outside the layout pass.
    @State private var width: CGFloat = 0
    /// A drag that starts mostly vertical belongs to the scroll view.
    @State private var horizontal: Bool?

    private let inset: CGFloat = 12
    private let track: CGFloat = 30

    var body: some View {
        let mirrored = layoutDirection == .rightToLeft
        GeometryReader { geo in
            let step = (geo.size.width - inset * 2) / CGFloat(max(count - 1, 1))
            // Everything below is laid out in the screen's own coordinates (the content is set left to right at the
            // end); `place` takes a distance along the ruler, counted from its low end, to its x on the screen.
            let place = { (along: CGFloat) -> CGFloat in mirrored ? geo.size.width - along : along }
            let x = { (i: Int) -> CGFloat in place(inset + CGFloat(i) * step) }
            // The x of the low and high edge of a stretch of the ruler, and its radii as the screen shows them.
            let stretch = { (low: CGFloat, high: CGFloat) -> (offset: CGFloat, width: CGFloat) in
                (mirrored ? geo.size.width - high : low, high - low)
            }
            let zone = { (start: CGFloat, end: CGFloat) -> UnevenRoundedRectangle in
                mirrored
                    ? UnevenRoundedRectangle(
                        topLeadingRadius: end, bottomLeadingRadius: end, bottomTrailingRadius: start,
                        topTrailingRadius: start)
                    : UnevenRoundedRectangle(
                        topLeadingRadius: start, bottomLeadingRadius: start, bottomTrailingRadius: end,
                        topTrailingRadius: end)
            }
            let thinning = makeThinning(positionWidth: step)
            let shortEvery: Int? = if let thinning { thinning.shortEvery } else { minorEvery }
            ZStack(alignment: .topLeading) {
                Capsule()
                    .fill(Color.primary.opacity(0.06))
                    .frame(width: geo.size.width, height: track)
                if let warnFrom, warnFrom < count {
                    let end = severeFrom.map { min($0, count) } ?? count
                    let endsRuler = end >= count
                    let low = inset + CGFloat(warnFrom) * step - step / 2
                    let high = endsRuler ? geo.size.width : inset + CGFloat(end) * step - step / 2
                    let area = stretch(low, high)
                    zone(4, endsRuler ? track / 2 : 4)
                        .fill(Color.orange.opacity(0.14))
                        .frame(width: area.width, height: track)
                        .offset(x: area.offset)
                }
                if let severeFrom, severeFrom < count {
                    let area = stretch(inset + CGFloat(severeFrom) * step - step / 2, geo.size.width)
                    zone(4, track / 2)
                        .fill(Color.red.opacity(0.14))
                        .frame(width: area.width, height: track)
                        .offset(x: area.offset)
                }
                if floor > 0 {
                    let shape = zone(track / 2, 4)
                    let area = stretch(0, inset + CGFloat(floor) * step - step / 2)
                    shape
                        .fill(Color.primary.opacity(0.07))
                        .overlay(
                            HatchPattern()
                                .stroke(Color.primary.opacity(0.14), lineWidth: 1)
                                .scaleEffect(x: mirrored ? -1 : 1)
                                .clipShape(shape)
                        )
                        .frame(width: area.width, height: track)
                        .offset(x: area.offset)
                }
                ForEach(0..<count, id: \.self) { i in
                    let major = (i - majorOffset) % majorEvery == 0
                    // A long tick is drawn and labelled unless the ruler is
                    // crowded and its number is not one of the round ones.
                    let long = major && (thinning.map { $0.drawsLong(number(i)) } ?? true)
                    let labelled = major && (thinning.map { $0.labels(number(i)) } ?? true)
                    let short = !major && (shortEvery.map { (i - majorOffset) % $0 == 0 } ?? false)
                    let warn = warnFrom.map { i >= $0 } ?? false
                    let severe = severeFrom.map { i >= $0 } ?? false
                    let below = i < floor
                    if long || short {
                        Capsule()
                            .fill(tickColor(major: long, warn: warn, severe: severe, below: below))
                            .frame(width: 2, height: long ? 14 : 8)
                            .position(x: x(i), y: track / 2)
                    }
                    if labelled {
                        Text(label(i))
                            .font(.system(size: 12, weight: i == index ? .bold : .medium, design: .rounded).monospacedDigit())
                            .foregroundStyle(labelStyle(selected: i == index, warn: warn, severe: severe, below: below))
                            .fixedSize()
                            .position(x: x(i), y: track + 13)
                    }
                }
                Capsule()
                    .fill(Color.accentColor)
                    .frame(width: 6, height: dragging ? 40 : 36)
                    .overlay(Capsule().strokeBorder(.white.opacity(0.95), lineWidth: 1.5))
                    .shadow(color: Color.accentColor.opacity(0.45), radius: dragging ? 6 : 3, y: 1)
                    .position(x: x(index), y: track / 2)
                    .animation(.snappy(duration: 0.22), value: index)
            }
            .contentShape(Rectangle())
            .onTapGesture(coordinateSpace: .local) { location in
                set(at: place(location.x), step: step)
            }
            .simultaneousGesture(
                DragGesture(minimumDistance: 6, coordinateSpace: .local)
                    .onChanged { value in
                        if horizontal == nil {
                            horizontal = abs(value.translation.width) > abs(value.translation.height)
                        }
                        guard horizontal == true else { return }
                        dragging = true
                        set(at: place(value.location.x), step: step)
                    }
                    .onEnded { _ in
                        dragging = false
                        horizontal = nil
                    }
            )
        }
        .frame(height: 52)
        // The drawing and the drag are in the screen's own coordinates; `place` has already put each place where
        // the language's direction wants it.
        .environment(\.layoutDirection, .leftToRight)
        .onGeometryChange(for: CGFloat.self) { $0.size.width } action: { width = $0 }
        .accessibilityElement()
        .accessibilityIdentifier("ruler")
        .accessibilityLabel(accessibilityName)
        .accessibilityValue((valueText ?? label)(index))
        .accessibilityAdjustableAction { direction in
            switch direction {
            case .increment: index = adjusted(forward: true)
            case .decrement: index = adjusted(forward: false)
            @unknown default: break
            }
        }
    }

    /// Where VoiceOver's increment or decrement goes: one position, or on a
    /// ruler whose labels are thinned the next labelled one.
    private func adjusted(forward: Bool) -> Int {
        let positionWidth = (width - inset * 2) / CGFloat(max(count - 1, 1))
        guard let thinning = makeThinning(positionWidth: positionWidth), thinning.labelEvery > 1 else {
            return forward ? min(count - 1, index + 1) : max(floor, index - 1)
        }
        return thinning.adjusted(from: index, forward: forward, floor: floor, count: count) { position in
            (position - majorOffset) % majorEvery == 0 && thinning.labels(number(position))
        }
    }

    /// How much of a crowded ruler is drawn; nil where the ruler states no
    /// numbers to thin by, and then all of it is. A label is about 7.5 points
    /// to a character.
    private func makeThinning(positionWidth: CGFloat) -> RulerThinning? {
        guard majorNumber != nil, count > 1, positionWidth > 0 else { return nil }
        let longest = stride(from: max(majorOffset, 0), to: count, by: majorEvery)
            .map { label($0).count }.max() ?? 1
        return RulerThinning(
            positionWidth: Double(positionWidth), longEvery: majorEvery, shortEvery: minorEvery,
            labelWidth: Double(longest) * 7.5
        )
    }

    private func number(_ i: Int) -> Int { majorNumber?(i) ?? 0 }

    /// `along` is the distance from the ruler's low end (`place` is its own inverse).
    private func set(at along: CGFloat, step: CGFloat) {
        let raw = Int(((along - inset) / step).rounded())
        let clamped = min(count - 1, max(floor, raw))
        if clamped != index { index = clamped }
    }

    private func tickColor(major: Bool, warn: Bool, severe: Bool, below: Bool) -> Color {
        if below { return Color.primary.opacity(0.14) }
        if severe { return Color.red.opacity(major ? 0.95 : 0.6) }
        if warn { return Color.orange.opacity(major ? 0.95 : 0.6) }
        return Color.primary.opacity(major ? 0.45 : 0.22)
    }

    private func labelStyle(selected: Bool, warn: Bool, severe: Bool, below: Bool) -> AnyShapeStyle {
        if selected { return AnyShapeStyle(.primary) }
        if below { return AnyShapeStyle(Color.primary.opacity(0.25)) }
        if severe { return AnyShapeStyle(Color.red) }
        if warn { return AnyShapeStyle(Color.orange) }
        return AnyShapeStyle(.secondary)
    }
}

/// Diagonal hatching for the part of a ruler that cannot be chosen.
nonisolated struct HatchPattern: Shape {
    func path(in rect: CGRect) -> Path {
        var path = Path()
        var x = rect.minX - rect.height
        while x < rect.maxX {
            path.move(to: CGPoint(x: x, y: rect.maxY))
            path.addLine(to: CGPoint(x: x + rect.height, y: rect.minY))
            x += 7
        }
        return path
    }
}

/// The icon tile, title and value that head every control row.
struct GuestRulerHeader<Icon: View>: View {
    let title: String
    let value: String
    var valueColor: Color = .primary
    let icon: Icon

    var body: some View {
        HStack(spacing: 12) {
            icon
            Text(title)
            Spacer(minLength: 8)
            Text(value)
                .font(.system(size: 20, weight: .semibold, design: .rounded))
                .monospacedDigit()
                .foregroundStyle(valueColor)
                .contentTransition(.numericText())
                .animation(.snappy, value: value)
        }
    }
}

/// A control row: header, ruler, and a line about the limits.
struct GuestRulerRow<Icon: View, Dial: View, Note: View>: View {
    let title: String
    let value: String
    var valueColor: Color = .primary
    let icon: Icon
    @ViewBuilder var dial: Dial
    @ViewBuilder var note: Note

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            GuestRulerHeader(title: title, value: value, valueColor: valueColor, icon: icon)
            dial
                .padding(.top, 2)
            note
                .font(.footnote)
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(.horizontal, 16)
        .padding(.top, 14)
        .padding(.bottom, 12)
    }
}

/// A guest's storage capacity on a ruler, with the host's free space beneath it.
struct GuestStoragePanel<Icon: View, Dial: View>: View {
    @Binding var capacityGiB: Int
    let stops: [Int]
    let title: String
    let freeSpace: Text
    let icon: Icon
    var majorEvery = 4
    var majorOffset = 3
    @ViewBuilder var styleRuler: (GuestRuler, Int) -> Dial

    var body: some View {
        let index = Binding(
            get: { stops.firstIndex { $0 >= capacityGiB } ?? stops.count - 1 },
            set: { capacityGiB = stops[min(max($0, 0), stops.count - 1)] }
        )
        GuestRulerRow(title: title, value: Formats.size(gib: capacityGiB), icon: icon) {
            styleRuler(GuestRuler(
                index: index, count: stops.count, majorEvery: majorEvery, majorOffset: majorOffset,
                label: { "\(stops[$0])" }, valueText: { Formats.size(gib: stops[$0]) },
                accessibilityName: title
            ), index.wrappedValue)
        } note: {
            freeSpace.foregroundStyle(.secondary)
        }
        .glassEffect(.regular, in: .rect(cornerRadius: 30))
    }
}

/// What the guest has written out of its capacity; a pending growth is drawn
/// as a dashed outline to the new size.
struct GuestUsageBar: View {
    let used: Double
    let capacity: Double
    var pending: Double?
    var height: CGFloat = 10

    var body: some View {
        GeometryReader { geo in
            let total = max(capacity, pending ?? 0)
            let usedWidth = max(8, geo.size.width * used / total)
            let capWidth = geo.size.width * capacity / total
            ZStack(alignment: .leading) {
                if pending != nil {
                    Capsule()
                        .strokeBorder(Color.accentColor.opacity(0.6), style: StrokeStyle(lineWidth: 1.5, dash: [4, 3]))
                } else {
                    Capsule().fill(Color(.tertiarySystemFill))
                }
                Capsule().fill(Color(.systemFill)).frame(width: capWidth)
                if used > 0 {
                    Capsule().fill(Color.accentColor).frame(width: usedWidth)
                }
            }
        }
        .frame(height: height)
        .accessibilityHidden(true)
    }
}

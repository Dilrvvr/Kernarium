// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The shared ruler with Andarium's interface feedback.
struct Ruler: View {
    @Binding var index: Int
    let count: Int
    var floor: Int = 0
    var majorEvery: Int = 1
    var majorOffset: Int = 0
    var minorEvery: Int = 1
    var majorNumber: ((Int) -> Int)?
    let label: (Int) -> String
    var valueText: ((Int) -> String)?
    var warnFrom: Int?
    var severeFrom: Int?
    var accessibilityName: String = ""

    var body: some View {
        GuestRuler(
            index: $index, count: count, floor: floor, majorEvery: majorEvery, majorOffset: majorOffset,
            minorEvery: minorEvery, majorNumber: majorNumber, label: label, valueText: valueText,
            warnFrom: warnFrom, severeFrom: severeFrom, accessibilityName: accessibilityName
        )
        .rulerFeedback(index: index)
    }
}

private extension View {
    func rulerFeedback(index: Int) -> some View {
        self.interfaceFeedback(.selection, trigger: index)
    }
}

typealias UsageBar = GuestUsageBar

/// Processor, memory and graphics memory, the three rows of the System sheet.
/// The first two have their value on the right and a ruler beneath, and keep
/// the limits of the host: the processor count stops at the vCPUs the device
/// offers, and memory runs from 1.5 GiB to the bound of the chosen vCPU count,
/// with the bound said beneath it. The third is the estimate of the guest's
/// graphics memory (VRAM) for the chosen memory and vCPUs, which the host
/// reads from the runtime (`MemoryPolicy.graphicsMemoryMiB`); it is left out
/// where the host gives none. While Camera is on (`cameraLive`) it is the pool
/// the GPU is given, less what the camera's host-side memory takes out of it.
struct SystemControls: View {
    @Binding var guest: Guest
    let host: HostDevice
    var cameraLive = false

    var body: some View {
        VStack(spacing: 0) {
            processor
            // Where the process has no room for any virtual machine's window,
            // no memory is offered: the row and the estimate that follows it
            // are left out (`MemoryPolicy.hasRoom`).
            if host.memory.hasRoom(vCPUs: guest.cores) {
                Divider().padding(.leading, 58)
                memory
                if let vram = host.memory.graphicsMemoryMiB(
                    forMemory: guest.memoryMiB, vCPUs: guest.cores, cameraLive: cameraLive)
                {
                    Divider().padding(.leading, 58)
                    GraphicsMemoryRow(
                        estimateMiB: vram,
                        warns: host.memory.risk(guest.memoryMiB, vCPUs: guest.cores, cameraLive: cameraLive) != .none
                    )
                }
            }
        }
        .glassEffect(.regular, in: .rect(cornerRadius: 30))
    }

    private var processor: some View {
        ControlRow(
            title: String(localized: "Processor"), symbol: "cpu",
            value: CountWords.vcpus(guest.cores)
        ) {
            Ruler(
                index: Binding(get: { guest.cores - 1 }, set: { guest.setCores($0 + 1, on: host) }),
                count: host.processorCount,
                label: { "\($0 + 1)" },
                accessibilityName: String(localized: "Processor")
            )
        } note: {
            EmptyView()
        }
    }

    private var memory: some View {
        // The picker follows the vCPU count live: more vCPUs hold more of the
        // process's memory, so the top of the ruler falls as the count rises.
        let stops = host.memory.stops(vCPUs: guest.cores)
        // Whole gibibytes are the long, labelled ticks: the first one is this
        // many steps above the bottom of the ruler.
        let bottom = stops.first ?? Limits.minimumMemoryMiB
        let steps = (1024 - bottom % 1024) % 1024 / Limits.memoryStepMiB
        // Sizes past the graphics line (what a new guest gets, or more where
        // the graphics memory does not fall below 992 MiB above it) turn
        // orange, and past the size where iOS is likely to close Andarium red
        // where that is a higher one; the line beneath says why while the
        // chosen size is one of them, the worse risk alone. Both sizes follow
        // the vCPU count as the top does.
        // While Camera is on (`cameraLive`) the line follows the pool the
        // VRAM row shows, not the budget.
        let graphicsLineMiB = host.memory.graphicsLineMiB(vCPUs: guest.cores, cameraLive: cameraLive)
        let safeMiB = host.memory.safeMemoryMiB(vCPUs: guest.cores)
        let distinct = safeMiB > graphicsLineMiB
        let risk = host.memory.risk(guest.memoryMiB, vCPUs: guest.cores, cameraLive: cameraLive)
        return ControlRow(title: String(localized: "Memory"), symbol: "memorychip", value: Formats.size(mib: guest.memoryMiB)) {
            Ruler(
                index: Binding(
                    get: { stops.lastIndex(where: { $0 <= guest.memoryMiB }) ?? 0 },
                    set: { guest.memoryMiB = stops[min(max($0, 0), stops.count - 1)] }
                ),
                count: stops.count,
                majorEvery: 1024 / Limits.memoryStepMiB,
                majorOffset: steps,
                minorEvery: 256 / Limits.memoryStepMiB,
                majorNumber: { stops[$0] / 1024 },
                label: { Formats.gibibytes(mib: stops[$0]) },
                valueText: { Formats.size(mib: stops[$0]) },
                warnFrom: stops.firstIndex { $0 > graphicsLineMiB },
                severeFrom: distinct ? stops.firstIndex { $0 > safeMiB } : nil,
                accessibilityName: String(localized: "Memory")
            )
        } note: {
            switch risk {
            case .closing:
                Label(MemoryWarning.note(safeMiB: safeMiB), systemImage: "exclamationmark.triangle.fill")
                    .foregroundStyle(distinct ? Color.red : Color.orange)
            case .graphics:
                Label(GraphicsMemoryWarning.note(aboveMiB: graphicsLineMiB), systemImage: "exclamationmark.triangle.fill")
                    .foregroundStyle(.orange)
            case .none:
                EmptyView()
            }
        }
    }
}

/// The third row of the System sheet: the estimate of the guest's graphics
/// memory, orange while the chosen memory leaves it short
/// (`MemoryPolicy.isShortOfGraphicsMemory`), with the note that it is not part
/// of the RAM.
struct GraphicsMemoryRow: View {
    let estimateMiB: Int
    let warns: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            ControlHeader(
                title: GraphicsMemoryWarning.title, symbol: "cube",
                value: String(
                    localized: "\u{2248} \(Formats.size(mib: estimateMiB))",
                    comment: "An estimated size of graphics memory, as in ≈ 1.68 GiB: the sign for about, then the size."),
                valueColor: warns ? .orange : .primary
            )
            Text(GraphicsMemoryWarning.separateNote)
                .font(.footnote)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(.horizontal, 16)
        .padding(.top, 14)
        .padding(.bottom, 12)
    }
}

/// Andarium's storage ruler, with its Home words and interface feedback.
struct StoragePanel: View {
    @Binding var guest: Guest
    let host: HostDevice
    let stops: [Int]

    var body: some View {
        GuestStoragePanel(
            capacityGiB: $guest.capacityGiB, stops: stops, title: String(localized: "Storage"),
            freeSpace: Text("\(Formats.size(bytes: host.freeStorageBytes)) free on this \(host.name)"),
            icon: IconTile(symbol: "internaldrive")
        ) { ruler, index in
            ruler.rulerFeedback(index: index)
        }
    }
}

/// An existing guest's storage, the second row of Home's Virtual machine
/// section: what the guest holds of its capacity, as words and on a bar, a
/// pending growth as a note under the bar, and Resize. At the largest size
/// Resize is drawn dimmed and, tapped, says so instead of opening its sheet
/// (`AppModel.resizeStorage`).
struct StorageRow: View {
    let guest: Guest
    let atLargestSize: Bool
    var resize: () -> Void = {}

    var body: some View {
        SystemRow(
            symbol: "internaldrive", title: String(localized: "Storage"),
            subtitle: MeterWords.storage(Formats.size(bytes: guest.usedBytes), of: Formats.size(gib: guest.capacityGiB)),
            button: SystemRowButton(
                title: SystemRowButton.resize, identifier: "home-storage-resize", looksDisabled: atLargestSize,
                action: resize
            )
        ) {
            UsageBar(
                used: guest.usedGiB, capacity: Double(guest.capacityGiB),
                pending: guest.pendingCapacityGiB.map(Double.init), height: 8
            )
            note
        }
    }

    @ViewBuilder
    private var note: some View {
        if let pending = guest.pendingCapacityGiB {
            Label("Grows to \(Formats.size(gib: pending)) at the next start", systemImage: "arrow.up.circle.fill")
                .font(.footnote)
                .foregroundStyle(Color.accentColor)
        }
    }
}

/// Andarium's icon tile in a shared ruler header.
struct ControlHeader: View {
    let title: String
    let symbol: String
    let value: String
    var valueColor: Color = .primary

    var body: some View {
        GuestRulerHeader(title: title, value: value, valueColor: valueColor, icon: IconTile(symbol: symbol))
    }
}

struct ControlRow<Dial: View, Note: View>: View {
    let title: String
    let symbol: String
    let value: String
    var valueColor: Color = .primary
    @ViewBuilder var dial: Dial
    @ViewBuilder var note: Note

    var body: some View {
        GuestRulerRow(
            title: title, value: value, valueColor: valueColor, icon: IconTile(symbol: symbol)
        ) {
            dial
        } note: {
            note
        }
    }
}

/// Resize opens on the same ruler, from 4 GiB in steps of 4. Storage only
/// grows: the sizes below the current one are hatched and out of reach, and
/// growth applies at the next start.
struct ResizeSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss
    @State private var capacity = 16

    var body: some View {
        let guest = model.guest ?? Guest.fresh(on: model.host)
        let stops = model.capacityStopsGiB
        NavigationStack {
            VStack(spacing: 16) {
                VStack(spacing: 2) {
                    Text(Formats.size(gib: capacity))
                        .font(.system(size: 50, weight: .semibold, design: .rounded))
                        .monospacedDigit()
                        .contentTransition(.numericText(value: Double(capacity)))
                    Text(capacity == guest.capacityGiB ? "Current size" : "From \(Formats.size(gib: guest.capacityGiB))")
                        .font(.subheadline)
                        .foregroundStyle(.secondary)
                }
                .padding(.top, 4)
                Ruler(
                    index: Binding(
                        get: { stops.firstIndex { $0 >= capacity } ?? stops.count - 1 },
                        set: { value in
                            withAnimation(.snappy) { capacity = stops[min(max(value, 0), stops.count - 1)] }
                        }
                    ),
                    count: stops.count,
                    // A size an earlier version allowed, off the 4 GiB steps, has
                    // the next step up as its first choice.
                    floor: stops.firstIndex { $0 >= guest.capacityGiB } ?? stops.count - 1,
                    majorEvery: 4,
                    majorOffset: 3,
                    label: { "\(stops[$0])" },
                    valueText: { Formats.size(gib: stops[$0]) },
                    accessibilityName: String(localized: "Storage")
                )
                .padding(.horizontal, 6)
                UsageBar(used: guest.usedGiB, capacity: Double(capacity))
                    .padding(.horizontal, 18)
                status(guest)
                Spacer(minLength: 0)
            }
            .padding(.horizontal, 18)
            .navigationTitle("Resize storage")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel", systemImage: "xmark", role: .cancel) { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Resize", systemImage: "checkmark") {
                        model.guest?.setCapacity(capacity, maximum: model.releaseMaximumGiB)
                        dismiss()
                    }
                    .disabled(capacity == guest.effectiveCapacityGiB)
                }
            }
        }
        .presentationDetents([.height(470)])
        .presentationSizing(FixedSheetSizing(width: 540, height: 480))
        .onAppear {
            capacity = model.resizePreset ?? guest.effectiveCapacityGiB
        }
    }

    @ViewBuilder
    private func status(_ guest: Guest) -> some View {
        if capacity > guest.capacityGiB {
            line("arrow.up.circle.fill", .accentColor,
                 String(localized: "Grows to \(Formats.size(gib: capacity)) at the next start"), nil)
        } else if let pending = guest.pendingCapacityGiB {
            line("arrow.uturn.backward.circle.fill", .secondary,
                 String(localized: "Stays at \(Formats.size(gib: guest.capacityGiB))"),
                 String(localized: "The growth to \(Formats.size(gib: pending)) is cancelled."))
        } else {
            line("internaldrive", .secondary,
                 String(localized: "\(Formats.size(bytes: guest.usedBytes)) used of \(Formats.size(gib: guest.capacityGiB))"),
                 String(localized: "Storage can only grow. A larger size applies at the next start."))
        }
    }

    private func line(_ symbol: String, _ tint: Color, _ title: String, _ detail: String?) -> some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: symbol)
                .font(.title3)
                .foregroundStyle(tint)
                .frame(width: 28)
            VStack(alignment: .leading, spacing: 2) {
                Text(title).font(.subheadline.weight(.semibold))
                if let detail {
                    Text(detail)
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }
            Spacer(minLength: 0)
        }
        .padding(14)
        .background(Color(.secondarySystemGroupedBackground), in: .rect(cornerRadius: 20, style: .continuous))
    }
}

/// A form-width sheet of a set size on iPad. On iPhone the detents decide.
nonisolated struct FixedSheetSizing: PresentationSizing {
    let width: CGFloat
    let height: CGFloat

    func proposedSize(for root: PresentationSizingRoot, context: PresentationSizingContext) -> ProposedViewSize {
        ProposedViewSize(width: width, height: height)
    }
}

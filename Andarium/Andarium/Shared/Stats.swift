// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

// MARK: - Stats

/// The figures a screen shows. A figure not yet known is `nil` and shows a
/// dash.
struct Readout {
    var cpu: Int?
    /// The guest's own memory in use, in bytes.
    var memoryUsedBytes: UInt64?
    var fps: Int?
    /// The guest's graphics memory in use and the budget the host gives it
    /// for this launch, in bytes. A budget of zero is no budget, and leaves
    /// both figures unknown.
    var vramUsedBytes: UInt64?
    var vramBudgetBytes: UInt64?
    var history: [Int] = []
    private var phase = 0
    /// The preview's capture holds the history as it was given.
    private var holds = false

    init() {}

    /// What the runtime's readings give.
    init(_ meter: StatsMeter) {
        cpu = meter.cpuPercent
        memoryUsedBytes = meter.memoryInUseBytes
        fps = meter.framesPerSecond
        vramUsedBytes = meter.gpuMemoryUsedBytes
        vramBudgetBytes = meter.gpuMemoryBudgetBytes
        history = meter.history
    }

    /// The mock readings a seeded history starts from, oldest first.
    private static let seedHistory = [28, 31, 26, 40, 35, 30, 33, 29, 36, 34]
    /// The mock graphics budget, as Andarium gives it on an iPhone.
    private static let previewVramBudgetMiB: UInt64 = 534

    /// A session that has `count` readings so far, for the preview's stats
    /// captures: 0 is a session before its first reading, every figure
    /// still a dash. The readout then holds still, so a capture shows
    /// exactly that history.
    init(previewReadings count: Int, memoryMiB limit: Int) {
        history = Array(Self.seedHistory.suffix(count))
        holds = true
        guard count > 0 else { return }
        cpu = history.last
        memoryUsedBytes = UInt64(min(limit - 120, 1380)) * Limits.bytesPerMiB
        fps = 60
        vramUsedBytes = 412 * Limits.bytesPerMiB
        vramBudgetBytes = Self.previewVramBudgetMiB * Limits.bytesPerMiB
    }

    /// The preview's mock figures.
    mutating func tick(memoryMiB limit: Int) {
        guard !holds else { return }
        phase += 1
        let wave = [0, 6, -4, 12, 3, -7, 9, -2]
        let load = max(4, min(97, 31 + wave[phase % wave.count]))
        cpu = load
        memoryUsedBytes = UInt64(min(limit - 120, 1380 + (phase * 7) % 160)) * Limits.bytesPerMiB
        fps = phase % 5 == 0 ? 58 : 60
        vramUsedBytes = UInt64(412 + wave[(phase + 3) % wave.count]) * Limits.bytesPerMiB
        vramBudgetBytes = Self.previewVramBudgetMiB * Limits.bytesPerMiB
        history = Array(((history.isEmpty ? Self.seedHistory : history) + [load]).suffix(StatsMeter.historyLength))
    }

    /// What a figure shows before the first reading.
    static let unknown = "\u{2013}"
    /// What VoiceOver says for it.
    static let unknownSpoken = String(localized: "no reading yet")

    var cpuText: String { cpu.map { "\($0)%" } ?? Self.unknown }
    var fpsText: String { fps.map { "\($0) fps" } ?? Self.unknown }
    /// The frame rate under a title that states the unit.
    var fpsNumber: String { fps.map { "\($0)" } ?? Self.unknown }

    /// "818 MiB of 2 GiB", with the guest's size. Every size goes through
    /// the one formatter.
    func memoryText(of memoryMiB: Int) -> String {
        memoryUsedBytes.map { MeterWords.of(Formats.size(bytes: $0), Formats.size(mib: memoryMiB)) } ?? Self.unknown
    }

    /// The memory in use alone, beside a bar that draws its share.
    var memoryUsedText: String { memoryUsedBytes.map { Formats.size(bytes: $0) } ?? Self.unknown }

    /// The share of the guest's memory in use, from 0 to 1.
    func memoryFraction(of memoryMiB: Int) -> Double? {
        memoryUsedBytes.map { Self.fraction($0, of: Self.bytes(mib: memoryMiB)) }
    }

    /// The graphics figures, or nil while either is unknown or there is no
    /// budget.
    private var vram: (used: UInt64, budget: UInt64)? {
        guard let used = vramUsedBytes, let budget = vramBudgetBytes, budget > 0 else { return nil }
        return (used, budget)
    }

    /// "412 MiB of 534 MiB".
    var vramText: String {
        vram.map { MeterWords.of(Formats.size(bytes: $0.used), Formats.size(bytes: $0.budget)) } ?? Self.unknown
    }
    var vramUsedText: String { vram.map { Formats.size(bytes: $0.used) } ?? Self.unknown }
    var vramFraction: Double? { vram.map { Self.fraction($0.used, of: $0.budget) } }

    /// What VoiceOver reads for the whole capsule: every figure in words,
    /// with the whole each share is of. Where the run's engine is known
    /// (`jit`), it is said after the CPU figure, where the mark is drawn:
    /// "CPU 34%, JIT on, memory ...".
    func spoken(memoryMiB: Int, recovery: Bool, jit: Bool? = nil) -> String {
        let none = Self.unknownSpoken
        var parts = [
            String(localized: "CPU \(cpu.map { "\($0)%" } ?? none)"),
            String(localized: "memory \(memoryUsedBytes.map { MeterWords.spoken(Formats.size(bytes: $0), of: Formats.size(mib: memoryMiB)) } ?? none)"),
            String(localized: "graphics memory \(vram.map { MeterWords.spoken(Formats.size(bytes: $0.used), of: Formats.size(bytes: $0.budget)) } ?? none)"),
        ]
        #if !NO_JIT
        if let jit { parts.insert(JitRunMark.spoken(jit), at: 1) }
        #endif
        if !recovery { parts.append(String(localized: "frame rate \(fps.map { "\($0) fps" } ?? none)")) }
        return ListWords.join(parts)
    }

    private static func bytes(mib: Int) -> UInt64 { UInt64(max(mib, 0)) * Limits.bytesPerMiB }

    private static func fraction(_ used: UInt64, of whole: UInt64) -> Double {
        whole == 0 ? 0 : min(1, Double(used) / Double(whole))
    }
}

/// Where the statistics capsule sits over a running session, and the notices
/// that make room for it. Distances are in points from the top safe-area edge,
/// raised by `lift` where the guest has the whole display and the capsule hangs
/// below the sensor housing (`AppModel.hudLift`); the numbers and the rule are
/// `HudPlacement`'s.
enum StatsPlacement {
    /// The capsule's distance below the top safe-area edge.
    static let top = HudPlacement.capsuleTop
    /// The capsule's height.
    static let height = HudPlacement.capsuleHeight
    /// A notice's distance below the capsule, and below another notice.
    static let noticeGap = HudPlacement.noticeGap
    /// The first notice's distance below the top safe-area edge while the
    /// capsule is hidden.
    static let noticeTopAlone = HudPlacement.noticeTopAlone

    /// The capsule's distance below the top safe-area edge.
    static func capsuleTop(lift: CGFloat = 0) -> CGFloat {
        HudPlacement.capsuleTop(lift: lift)
    }

    /// The first notice's distance below the top safe-area edge.
    static func noticeTop(statsShowing: Bool, lift: CGFloat = 0) -> CGFloat {
        HudPlacement.noticeTop(statsShowing: statsShowing, lift: lift)
    }
}

/// Andarium's capsule words and JIT mark.
struct StatsPill: View {
    let readout: Readout
    let memoryMiB: Int
    var recovery = false
    var jit: Bool?

    var body: some View {
        GuestStatsPill(
            cpuTitle: "CPU", cpuValue: readout.cpuText, history: readout.history,
            memory: .init(title: "RAM", value: readout.memoryUsedText, share: readout.memoryFraction(of: memoryMiB)),
            graphics: .init(title: "VRAM", value: readout.vramUsedText, share: readout.vramFraction),
            fpsTitle: "FPS", fpsValue: recovery ? nil : readout.fpsNumber,
            spoken: readout.spoken(memoryMiB: memoryMiB, recovery: recovery, jit: jit)
        ) {
            #if !NO_JIT
            if let jit { JitBolt(jit: jit) }
            #else
            EmptyView()
            #endif
        }
    }
}

/// The pill over the session, and the reason the readings run while it
/// shows: the model reads the statistics only while some view shows them.
struct StatsOverlay: View {
    @Environment(AppModel.self) private var model
    let memoryMiB: Int
    var recovery = false

    var body: some View {
        StatsPill(readout: model.session.readout, memoryMiB: memoryMiB, recovery: recovery, jit: model.runOnJit)
            .onAppear { model.statistics(.pill, visible: true) }
            .onDisappear { model.statistics(.pill, visible: false) }
    }
}

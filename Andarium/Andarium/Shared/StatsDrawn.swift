// SPDX-License-Identifier: GPL-2.0-or-later

extension Readout {
    typealias Drawn = StatsDrawn

    /// The form the capsule and Settings' rows draw this readout in, for a
    /// guest of `memoryMiB`.
    func drawn(memoryMiB: Int) -> Drawn {
        Drawn(
            texts: [
                cpuText, fpsText, fpsNumber, memoryUsedText, memoryText(of: memoryMiB), vramUsedText, vramText,
                spoken(memoryMiB: memoryMiB, recovery: false), spoken(memoryMiB: memoryMiB, recovery: true),
            ],
            memoryShare: memoryFraction(of: memoryMiB), vramShare: vramFraction, history: history
        )
    }
}

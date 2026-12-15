// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore

/// The visible form of a set of readings. A publisher compares this form so
/// changes too small to redraw a bar leave the last published reading intact.
struct StatsDrawn: Equatable {
    /// A share as its bar is drawn: how far it fills in thousandths, which
    /// moves the bar by a fraction of a pixel at most, and whether it
    /// has turned orange (`StatsTint`).
    struct Bar: Equatable {
        static let steps = 1000

        var thousandths: Int
        var warns: Bool

        init(share: Double) {
            thousandths = Int((min(max(share, 0), 1) * Double(Self.steps)).rounded())
            warns = share >= StatsTint.warningShare
        }
    }

    var texts: [String]
    var memoryBar: Bar?
    var vramBar: Bar?
    var sparkline: [Int?]

    init(texts: [String], memoryShare: Double?, vramShare: Double?, history: [Int]) {
        self.texts = texts
        memoryBar = memoryShare.map { Bar(share: $0) }
        vramBar = vramShare.map { Bar(share: $0) }
        sparkline = Sparkline.slotValues(history, slots: StatsMeter.historyLength)
    }
}

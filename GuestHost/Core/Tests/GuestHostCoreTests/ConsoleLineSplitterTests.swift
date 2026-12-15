// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Testing

struct ConsoleLineSplitterTests {
    @Test func chunksAndBothDelimitersKeepTheLinesInOrder() {
        var lines = ConsoleLineSplitter()
        var found: [String] = []
        lines.feed("gam") { found.append($0) }
        #expect(found.isEmpty)
        lines.feed("e disk ready\r\nSteam") { found.append($0) }
        #expect(found == ["game disk ready", ""])
        lines.feed(" ready\n") { found.append($0) }
        #expect(found == ["game disk ready", "", "Steam ready"])
    }

    @Test func anOverlongLineIsDroppedWithoutLosingTheNext() {
        var lines = ConsoleLineSplitter()
        let whole = String(repeating: "é", count: ConsoleLineSplitter.maximumLineBytes / 2)
        var found: [String] = []
        lines.feed(whole + "\n") { found.append($0) }
        #expect(found == [whole])
        lines.feed(whole + "x\nSteam ready\n") { found.append($0) }
        #expect(found == [whole, "Steam ready"])
    }

    @Test func aRestartDropsTheUnfinishedLine() {
        var lines = ConsoleLineSplitter()
        var found: [String] = []
        lines.feed("old") { found.append($0) }
        lines.reset()
        lines.feed("new\n") { found.append($0) }
        #expect(found == ["new"])
    }
}

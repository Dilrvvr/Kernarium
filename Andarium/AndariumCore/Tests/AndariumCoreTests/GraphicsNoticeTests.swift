// SPDX-License-Identifier: GPL-2.0-or-later

import Testing
@testable import AndariumCore

struct GraphicsNoticeWordsTests {
    @Test func theWordsAreShortAndPlain() {
        #expect(GraphicsNotice.title.count <= 40)
        #expect(GraphicsNotice.detail.count <= 100)
        #expect(!GraphicsNotice.dismissLabel.isEmpty)
    }
}

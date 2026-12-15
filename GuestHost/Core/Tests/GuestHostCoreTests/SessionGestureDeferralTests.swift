// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import GuestHostCore

// Which screen edges a run defers.
struct SessionGestureDeferralTests {
    private let screen = CGSize(width: 834, height: 1210)

    private func deferral(isActive: Bool = true, size: CGSize? = nil) -> ScreenEdges? {
        SessionGestureDeferral(isActive: isActive, sceneSize: size ?? screen, screenSize: screen).deferredEdges
    }

    @Test func anActiveFullScreenSessionDefersAllFourEdges() {
        #expect(deferral() == [.top, .left, .bottom, .right])
    }

    @Test func aPhoneSizedScreenDefersAllFourEdgesToo() {
        let phone = CGSize(width: 402, height: 874)
        let edges = SessionGestureDeferral(isActive: true, sceneSize: phone, screenSize: phone)
        #expect(edges.deferredEdges == .all)
    }

    @Test func anInactiveFullScreenSessionKeepsItsOwnPreference() {
        #expect(deferral(isActive: false) == nil)
    }

    @Test func theFullScreenToleranceAppliesToBothDimensions() {
        #expect(deferral(size: CGSize(width: 834.25, height: 1210.25)) == .all)
        #expect(deferral(size: CGSize(width: 834.5, height: 1210)) == nil)
        #expect(deferral(size: CGSize(width: 834, height: 1210.5)) == nil)
    }

    @Test func aWindowKeepsItsOwnPreference() {
        #expect(deferral(size: CGSize(width: 600, height: 900)) == nil)
        #expect(deferral(size: CGSize(width: 834, height: 900)) == nil)
    }

    @Test func edgesShareUIRectEdgeRawValues() {
        // UIRectEdge: top 1, left 2, bottom 4, right 8.
        #expect(ScreenEdges.top.rawValue == 1)
        #expect(ScreenEdges.left.rawValue == 2)
        #expect(ScreenEdges.bottom.rawValue == 4)
        #expect(ScreenEdges.right.rawValue == 8)
        #expect(ScreenEdges.all.rawValue == 15)
    }
}

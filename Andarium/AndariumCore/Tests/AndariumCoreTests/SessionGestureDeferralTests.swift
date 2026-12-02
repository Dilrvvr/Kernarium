// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// Which screen edges a run defers.
struct SessionGestureDeferralTests {
    private let screen = CGSize(width: 834, height: 1210)

    private func deferral(_ phase: Phase = .running(.normal), size: CGSize? = nil) -> ScreenEdges? {
        SessionGestureDeferral(phase: phase, sceneSize: size ?? screen, screenSize: screen).deferredEdges
    }

    @Test func aFullScreenNormalRunDefersAllFourEdges() {
        #expect(deferral() == [.top, .left, .bottom, .right])
    }

    @Test func aPhoneSizedScreenDefersAllFourEdgesToo() {
        let phone = CGSize(width: 402, height: 874)
        let edges = SessionGestureDeferral(phase: .running(.normal), sceneSize: phone, screenSize: phone)
        #expect(edges.deferredEdges == .all)
    }

    @Test func screensOtherThanANormalRunKeepTheirOwnPreference() {
        for phase in [Phase.home, .booting(.normal), .booting(.recovery), .running(.recovery), .failed] {
            #expect(deferral(phase) == nil)
        }
    }

    @Test func aWindowKeepsItsOwnPreference() {
        #expect(deferral(size: CGSize(width: 600, height: 900)) == nil)
        #expect(deferral(size: CGSize(width: 834, height: 900)) == nil)
    }

    // MARK: The bottom edge, for the guest's display

    private func defersBottom(_ phase: Phase, size: CGSize? = nil) -> Bool {
        SessionGestureDeferral.defersBottomEdge(phase: phase, sceneSize: size ?? screen, screenSize: screen)
    }

    @Test func homeAndTheBootSayItForTheNormalRunTheyLeadTo() {
        for phase in [Phase.home, .booting(.normal), .booting(.firstStart), .booting(.upgrade), .booting(.restart),
                      .running(.normal), .failed] {
            #expect(defersBottom(phase), "\(phase)")
        }
    }

    @Test func recoveryDefersNothingSoItsBootAndRunDoNotAskForTheStrip() {
        #expect(!defersBottom(.booting(.recovery)))
        #expect(!defersBottom(.running(.recovery)))
    }

    @Test func aWindowThatDoesNotFillTheScreenDefersNothingInAnyPhase() {
        let window = CGSize(width: 600, height: 900)
        for phase in [Phase.home, .booting(.normal), .running(.normal), .running(.recovery), .failed] {
            #expect(!defersBottom(phase, size: window), "\(phase)")
        }
    }

    /// A run says what its own deferral does, and Home and the boot say the same for the run they lead to.
    @Test func theBottomEdgeIsDeferredExactlyWhereARunDefersIt() {
        let window = CGSize(width: 600, height: 900)
        for size in [screen, window] {
            for mode in [StartMode.normal, .recovery] {
                let edges = SessionGestureDeferral(phase: .running(mode), sceneSize: size, screenSize: screen).deferredEdges
                #expect(defersBottom(.running(mode), size: size) == (edges?.contains(.bottom) ?? false), "\(mode), \(size)")
            }
        }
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

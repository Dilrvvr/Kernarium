// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

extension SessionGestureDeferral {
    public init(phase: Phase, sceneSize: CGSize, screenSize: CGSize) {
        self.init(isActive: phase == .running(.normal), sceneSize: sceneSize, screenSize: screenSize)
    }

    /// Whether a run that `phase` leads to defers the bottom edge's system
    /// gesture in a scene of `sceneSize` on a screen of `screenSize`. Home, the
    /// boot of a start and a failed run say it for the normal run, which
    /// Recovery is not; a run says it for itself. The same answer from Home to
    /// the run, so the guest's display is not resized when the run begins.
    public static func defersBottomEdge(phase: Phase, sceneSize: CGSize, screenSize: CGSize) -> Bool {
        switch phase {
        case .booting(.recovery), .running(.recovery): return false
        case .home, .booting, .running, .failed: break
        }
        let run = SessionGestureDeferral(phase: .running(.normal), sceneSize: sceneSize, screenSize: screenSize)
        return run.deferredEdges?.contains(.bottom) ?? false
    }
}

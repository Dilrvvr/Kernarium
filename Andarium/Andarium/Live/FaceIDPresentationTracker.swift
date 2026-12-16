// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import UIKit

/// Where a person sees Android's screen: the window, the scene and the guest's view. It gives one value for
/// as long as those are the same objects, and another once any of them is another or gone, so that a request
/// shown in one place is never answered in another. Where the view is in no window, the window is hidden or the
/// scene is not on screen, there is none.
@MainActor
final class FaceIDPresentationTracker {
    private struct Seen {
        weak var view: UIView?
        weak var window: UIWindow?
        weak var scene: UIWindowScene?
        let presentation: BiometricPresentation
    }

    private let guestView: () -> UIView?
    private var seen: Seen?

    init(guestView: @escaping () -> UIView?) {
        self.guestView = guestView
    }

    func read() -> BiometricPresentation? {
        guard let view = guestView(), let window = view.window, let scene = window.windowScene, !window.isHidden,
            scene.activationState == .foregroundActive || scene.activationState == .foregroundInactive
        else {
            seen = nil
            return nil
        }
        if let seen, seen.view === view, seen.window === window, seen.scene === scene { return seen.presentation }
        let presentation = BiometricPresentation()
        seen = Seen(view: view, window: window, scene: scene, presentation: presentation)
        return presentation
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import UIKit

/// Where a person sees Android's screen: the window, the scene and the guest's view. It gives one value for
/// as long as those are the same objects, and another once any of them is another or gone, so that a request
/// shown in one place is never answered in another. Where the view is in no window, the window is hidden or the
/// scene is not on screen, there is none. Whether a person can act there is `acts`: the key window of an
/// active scene.
@MainActor
final class FaceIDPresentationTracker {
    /// What the guest's view stands in now. The objects are only compared; the state is what iOS says of them.
    struct Reading {
        var view: AnyObject
        var window: AnyObject
        var scene: AnyObject
        var windowHidden: Bool
        var windowIsKey: Bool
        var sceneState: UIScene.ActivationState
    }

    private struct Seen {
        weak var view: AnyObject?
        weak var window: AnyObject?
        weak var scene: AnyObject?
        let presentation: BiometricPresentation
    }

    private let reading: () -> Reading?
    private var seen: Seen?

    init(reading: @escaping () -> Reading?) {
        self.reading = reading
    }

    convenience init(guestView: @escaping () -> UIView?) {
        self.init {
            guard let view = guestView(), let window = view.window, let scene = window.windowScene else { return nil }
            return Reading(
                view: view, window: window, scene: scene, windowHidden: window.isHidden,
                windowIsKey: window.isKeyWindow, sceneState: scene.activationState)
        }
    }

    /// A person can act in the window and the scene now: it is the key window of an active scene. The scene
    /// that iOS's own Face ID sheet makes inactive is still the place the request was shown (`read`), but not
    /// one a person can act in until the sheet is gone.
    var acts: Bool {
        guard let now = reading(), !now.windowHidden else { return false }
        return now.windowIsKey && now.sceneState == .foregroundActive
    }

    /// Whether `scene` is the one the guest's picture is in now.
    func isTheScene(_ scene: AnyObject?) -> Bool {
        guard let scene, let now = reading() else { return false }
        return now.scene === scene
    }

    func read() -> BiometricPresentation? {
        guard let now = reading(), !now.windowHidden,
            now.sceneState == .foregroundActive || now.sceneState == .foregroundInactive
        else {
            seen = nil
            return nil
        }
        if let seen, seen.view === now.view, seen.window === now.window, seen.scene === now.scene {
            return seen.presentation
        }
        let presentation = BiometricPresentation()
        seen = Seen(view: now.view, window: now.window, scene: now.scene, presentation: presentation)
        return presentation
    }
}

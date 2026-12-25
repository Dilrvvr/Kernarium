// SPDX-License-Identifier: GPL-2.0-or-later

import UIKit

/// A view that takes touches which are Android's, not the person's on Andarium's own controls: the guest's display.
/// A finger on one does not hold the views over Android's picture in the turn they have (`AndroidTurnPresenter`).
@MainActor
protocol OwnTouchExempt: UIView {}

/// Counts the fingers that are down on Andarium's own views, which `AppModel` holds the turn of the views for. It
/// recognizes nothing: it never leaves its first state, takes no touch from anyone, and lets every other recognizer
/// and control work as it did.
@MainActor
final class OwnTouchRecognizer: UIGestureRecognizer, UIGestureRecognizerDelegate {
    private let began: @MainActor () -> Void
    private let ended: @MainActor () -> Void
    private let lost: @MainActor () -> Void

    init(
        began: @escaping @MainActor () -> Void, ended: @escaping @MainActor () -> Void,
        lost: @escaping @MainActor () -> Void
    ) {
        self.began = began
        self.ended = ended
        self.lost = lost
        super.init(target: nil, action: nil)
        cancelsTouchesInView = false
        delaysTouchesBegan = false
        delaysTouchesEnded = false
        delegate = self
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent) {
        for _ in touches { began() }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent) {
        for _ in touches { ended() }
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent) {
        for _ in touches { ended() }
    }

    /// Back to the first state, which every touch being gone brings: a finger the recognizer was not told the end of
    /// does not hold anything on.
    override func reset() {
        lost()
    }

    override func canPrevent(_ preventedGestureRecognizer: UIGestureRecognizer) -> Bool { false }
    override func canBePrevented(by preventingGestureRecognizer: UIGestureRecognizer) -> Bool { false }

    func gestureRecognizer(_ recognizer: UIGestureRecognizer, shouldReceive touch: UITouch) -> Bool {
        Self.isOwn(touch.view)
    }

    func gestureRecognizer(
        _ recognizer: UIGestureRecognizer, shouldRecognizeSimultaneouslyWith other: UIGestureRecognizer
    ) -> Bool {
        true
    }

    /// A touch on Andarium's own views: not on Android's picture, which holds nothing back.
    static func isOwn(_ view: UIView?) -> Bool {
        var view = view
        while let current = view {
            if current is OwnTouchExempt { return false }
            view = current.superview
        }
        return true
    }
}

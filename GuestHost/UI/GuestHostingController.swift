// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Observation
import SwiftUI
import UIKit

/// The scene root supplies per-session preferences and paints behind the guest
/// during rotations and resizes. The application supplies display visibility,
/// the desired pointer lock, and the edges its session defers.
class GuestHostingController<Content: View>: UIHostingController<Content> {
    /// Nil lets SwiftUI or its navigation child supply the preference.
    private var deferredEdges: ScreenEdges?
    private var pointerLockWatcher: PointerLockWatcher?
    private var wantsPointerLock: (@MainActor () -> Bool)?
    /// The backing of the root view and of its window as they were before
    /// the guest's display painted them black, for the screens that follow
    /// the system appearance to get back.
    private var viewPaintedForGuest = false
    private var viewBackingBeforeGuest: UIColor?
    private weak var windowPaintedForGuest: UIWindow?
    private var windowBackingBeforeGuest: UIColor?

    var showsGuestDisplay: Bool { false }

    /// Read a lock request from the application's observable session state.
    final func observePointerLock(
        wanted: @escaping @MainActor () -> Bool, changed: @escaping @MainActor (Bool) -> Void
    ) {
        wantsPointerLock = wanted
        pointerLockWatcher = PointerLockWatcher(controller: self, wantsLock: wanted, changed: changed)
    }

    override var prefersPointerLocked: Bool { wantsPointerLock?() ?? false }

    final func setDeferredScreenEdges(_ edges: ScreenEdges?) {
        guard edges != deferredEdges else { return }
        deferredEdges = edges
        setNeedsUpdateOfScreenEdgesDeferringSystemGestures()
    }

    // SwiftUI defers the left and right edges unless a view says otherwise,
    // and on Home it hands the choice to a navigation child. In a run the
    // root decides alone. A presented sheet supplies its own preference.
    override var preferredScreenEdgesDeferringSystemGestures: UIRectEdge {
        guard let deferredEdges else { return super.preferredScreenEdgesDeferringSystemGestures }
        return UIRectEdge(rawValue: deferredEdges.rawValue)
    }

    override var childForScreenEdgesDeferringSystemGestures: UIViewController? {
        deferredEdges == nil ? super.childForScreenEdgesDeferringSystemGestures : nil
    }

    override func viewWillAppear(_ animated: Bool) {
        super.viewWillAppear(animated)
        updateGuestBacking()
    }

    override func viewDidAppear(_ animated: Bool) {
        super.viewDidAppear(animated)
        updateGuestBacking()
    }

    override func viewDidLayoutSubviews() {
        super.viewDidLayoutSubviews()
        // The window may have come after the phase did.
        updateGuestBacking()
    }

    /// While the guest's display is shown, the root view and its window are
    /// black whatever the appearance. The guest view covers only the area
    /// SwiftUI has laid out, and what shows
    /// beyond it (a rotation, a window resize, the first frame of a phase,
    /// the area outside the safe area before it lays out) is these two, which
    /// follow the system and are white in the light appearance. Home, sheets
    /// and the session's own controls are SwiftUI's and keep following the
    /// system. Every layout pass runs this, so a backing is assigned only when
    /// it is not black already: a layer is not dirtied for nothing.
    final func updateGuestBacking() {
        guard isViewLoaded else { return }
        if showsGuestDisplay {
            if !viewPaintedForGuest {
                viewPaintedForGuest = true
                viewBackingBeforeGuest = view.backgroundColor
            }
            if view.backgroundColor != .black { Self.paintBlack(view) }
            if let window = view.window {
                if windowPaintedForGuest !== window {
                    restoreWindowBacking()
                    windowPaintedForGuest = window
                    windowBackingBeforeGuest = window.backgroundColor
                }
                if window.backgroundColor != .black { Self.paintBlack(window) }
            }
        } else {
            if viewPaintedForGuest {
                viewPaintedForGuest = false
                view.backgroundColor = viewBackingBeforeGuest
                viewBackingBeforeGuest = nil
            }
            restoreWindowBacking()
        }
    }

    /// UIKit keeps the colour a view has where the new one draws the same, so in
    /// the dark appearance black would not replace the system's background,
    /// which would go on following the appearance: it is taken off first.
    private static func paintBlack(_ view: UIView) {
        view.backgroundColor = nil
        view.backgroundColor = .black
    }

    private func restoreWindowBacking() {
        guard let window = windowPaintedForGuest else { return }
        window.backgroundColor = windowBackingBeforeGuest
        windowPaintedForGuest = nil
        windowBackingBeforeGuest = nil
    }
}

/// Asks iOS to lock or release the pointer when the guest's wish changes, and
/// reports when iOS has done it. Observation reports a change on
/// whichever thread made it, so the hop to the main actor does not carry the
/// root's generic type.
@MainActor
private final class PointerLockWatcher {
    private let wantsLock: @MainActor () -> Bool
    private let changed: @MainActor (Bool) -> Void
    private weak var controller: UIViewController?
    /// Read only by `deinit`, which cannot be isolated, after the last use.
    nonisolated(unsafe) private var lockObserver: NSObjectProtocol?

    init(
        controller: UIViewController, wantsLock: @escaping @MainActor () -> Bool,
        changed: @escaping @MainActor (Bool) -> Void
    ) {
        self.wantsLock = wantsLock
        self.changed = changed
        self.controller = controller
        observe()
        lockObserver = NotificationCenter.default.addObserver(
            forName: UIPointerLockState.didChangeNotification, object: nil, queue: .main
        ) { [weak self] note in
            let scene = note.userInfo?[UIPointerLockState.sceneUserInfoKey] as? UIScene
            MainActor.assumeIsolated { self?.lockStateChanged(scene) }
        }
    }

    deinit {
        if let lockObserver { NotificationCenter.default.removeObserver(lockObserver) }
    }

    private func observe() {
        withObservationTracking {
            _ = wantsLock()
        } onChange: { [weak self] in
            Task { @MainActor [weak self] in
                self?.observe()
                self?.controller?.setNeedsUpdateOfPrefersPointerLocked()
            }
        }
    }

    private func lockStateChanged(_ scene: UIScene?) {
        // Only the scene of this controller's window counts.
        guard let controller, scene == nil || scene === controller.view.window?.windowScene else { return }
        let locked = controller.view.window?.windowScene?.pointerLockState?.isLocked ?? false
        changed(locked)
    }
}

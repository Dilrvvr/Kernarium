// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Observation
import SwiftUI
import UIKit

@MainActor
protocol SceneGeometryObserver: AnyObject {
    func sceneGeometryDidChange()
}

extension Phase {
    /// The guest's display is under the phase's screens: the boot and the
    /// run. `GuestLayer` draws it, and the scene's root keeps everything
    /// behind it black.
    var showsGuestDisplay: Bool {
        switch self {
        case .booting, .running: true
        case .home, .failed: false
        }
    }
}

/// The scene's root controller owns the supported orientations and, in a
/// run, the screen edges that defer system gestures. A child of SwiftUI's
/// default root cannot reliably supply these scene-wide preferences. It also
/// owns what shows wherever SwiftUI has not drawn: while the guest's display
/// is shown that is black, in the light appearance too. It never asks iPadOS
/// to lock the interface: an iPad's interface turns with the device in a
/// session as it does at Home, and the guest follows it
/// (`SessionOrientationPolicy`). It also reads the folding display a scene may
/// be on (`FoldSceneReader`) for the layout and for the rotation rule: the
/// inner display of a folding iPhone turns like an iPad's, its cover is an
/// iPhone's.
final class AndariumHostingController<Content: View>: GuestHostingController<Content>, SceneGeometryObserver {
    private let model: AppModel
    private var updateScheduled = false
    /// What the last update found, which a later trigger compares with.
    private var appliedInputs: SceneUpdateInputs?
    /// Where the update reads its inputs when a test supplies them instead of
    /// the scene and the model.
    var inputsSource: (@MainActor () -> SceneUpdateInputs?)?
    private var phaseWatcher: PhaseWatcher?
    let foldReader = FoldSceneReader()
    /// What the window says of its edges, for the whole-screen layout.
    let screenReader = ScreenSceneReader()
    init(rootView: Content, model: AppModel) {
        self.model = model
        super.init(rootView: rootView)
        phaseWatcher = PhaseWatcher(model: model) { [weak self] in self?.phaseDidChange() }
        observePointerLock(
            wanted: { model.pointerLockWanted },
            changed: { model.driver?.pointerLockDidChange($0) })
    }

    @available(*, unavailable)
    required init?(coder: NSCoder) { fatalError("init(coder:) has not been implemented") }

    /// Whether the interface turns with the device: an iPad's does, an
    /// iPhone's is portrait-only, and a folding iPhone's inner display turns
    /// while its cover does not (`FoldPose.interfaceRotates`); a guest that
    /// follows the device's orientation on a device that is no iPhone (a launch
    /// states it) keeps a portrait-only interface as an iPhone does. The one
    /// place that decides it for this scene's display, for the supported
    /// orientations and the guest's policy. A test that supplies the update's
    /// inputs (`inputsSource`) reads it for theirs.
    var interfaceRotates: Bool {
        let phoneLike = UIDevice.current.userInterfaceIdiom == .phone || model.followsDeviceOrientation
        return model.foldPose.interfaceRotates(idiomIsPhone: phoneLike)
    }

    override var supportedInterfaceOrientations: UIInterfaceOrientationMask {
        interfaceRotates ? .all : .portrait
    }

    override var showsGuestDisplay: Bool { model.phase.showsGuestDisplay }

    override func viewDidLoad() {
        super.viewDidLoad()
        foldReader.hingeDidChange = { [weak self] in self?.updateFold() }
        foldReader.attach(to: view)
        screenReader.probeDidLayout = { [weak self] in self?.updateFold() }
        screenReader.attach(to: view)
        // The views over Android's picture keep their turn while a finger is on one of them.
        view.addGestureRecognizer(
            OwnTouchRecognizer(
                began: { [model] in model.ownTouchBegan() }, ended: { [model] in model.ownTouchEnded() },
                lost: { [model] in model.ownTouchesLost() }))
    }

    /// Reads the folding display again and hands it to the model, which the
    /// screens lay out from. A display that does not fold never has a reading,
    /// so nothing here changes anything there. A move between the cover and
    /// the inner display changes whether the interface turns.
    private func updateFold() {
        let reading = foldReader.read(view)
        if reading != model.fold {
            let rotated = interfaceRotates
            model.fold = reading
            if interfaceRotates != rotated { setNeedsUpdateOfSupportedInterfaceOrientations() }
            scheduleUpdate()
        }
        // The window's edges, which the whole-screen layout reads on every
        // device; the folding display's reading is part of it.
        let screen = screenReader.read(view, fold: reading)
        if screen != model.screen { model.screen = screen }
    }

    override func viewWillTransition(to size: CGSize, with coordinator: UIViewControllerTransitionCoordinator) {
        super.viewWillTransition(to: size, with: coordinator)
        // A fold or a turn changes the window and its reserved regions
        // together: the layout must have them when the transition completes,
        // which is when the guest takes its new size.
        coordinator.animate(alongsideTransition: { [weak self] _ in self?.updateFold() }) { [weak self] _ in
            self?.updateFold()
        }
    }

    override func viewDidAppear(_ animated: Bool) {
        super.viewDidAppear(animated)
        scheduleUpdate()
    }

    func sceneGeometryDidChange() {
        scheduleUpdate()
    }

    private func phaseDidChange() {
        updateGuestBacking()
        sceneGeometryDidChange()
    }

    override func viewDidLayoutSubviews() {
        super.viewDidLayoutSubviews()
        updateFold()
        scheduleUpdate()
    }

    /// What the update reads, or nil while the root is not in a scene.
    private func currentInputs() -> SceneUpdateInputs? {
        if let inputsSource { return inputsSource() }
        guard let scene = view.window?.windowScene else { return nil }
        let geometry = scene.effectiveGeometry
        return SceneUpdateInputs(
            scene: ObjectIdentifier(scene), driver: model.driver.map { ObjectIdentifier($0) },
            sceneSize: geometry.coordinateSpace.bounds.size, screenSize: scene.screen.bounds.size,
            interfaceOrientation: geometry.interfaceOrientation.rawValue, phase: model.phase,
            interfaceRotates: interfaceRotates)
    }

    /// Every layout of the root, every geometry change and every phase change
    /// asks for the update, and SwiftUI lays the root out after each redraw. An
    /// update that would find every input where the last one did has nothing
    /// to do, so it is not scheduled: what else the guest follows (the
    /// foreground, its boot, the overlays, the location) reaches it by its own
    /// trigger, not through the root.
    private func scheduleUpdate() {
        guard !updateScheduled else { return }
        if let inputs = currentInputs(), inputs == appliedInputs { return }
        updateScheduled = true
        Task { @MainActor [weak self] in
            guard let self else { return }
            updateScheduled = false
            guard let inputs = currentInputs() else { return }
            appliedInputs = inputs
            model.hostDrivesGuestRotation = SessionOrientationPolicy(
                phase: inputs.phase, interfaceRotates: interfaceRotates).hostDrivesGuestRotation
            let deferral = SessionGestureDeferral(
                phase: inputs.phase, sceneSize: inputs.sceneSize, screenSize: inputs.screenSize)
            setDeferredScreenEdges(deferral.deferredEdges)
            // The guest's display takes the strip the home indicator keeps
            // only where a swipe from the bottom reaches it (`SessionPlan`).
            let defersBottom = SessionGestureDeferral.defersBottomEdge(
                phase: inputs.phase, sceneSize: inputs.sceneSize, screenSize: inputs.screenSize)
            if model.sessionDefersBottomEdge != defersBottom { model.sessionDefersBottomEdge = defersBottom }
            // One call per turn, whatever the number of layouts and geometry
            // updates that scheduled it.
            model.driver?.sceneGeometryDidChange()
        }
    }
}

/// Tells the scene's root when the model's phase changes. Observation
/// reports a change on whichever thread made it, so the hop back to the main
/// actor must not carry the root's generic type: this class is not generic
/// and reaches the root through a closure, on the main actor only.
@MainActor
private final class PhaseWatcher {
    private let model: AppModel
    private let changed: @MainActor () -> Void

    init(model: AppModel, changed: @escaping @MainActor () -> Void) {
        self.model = model
        self.changed = changed
        observe()
    }

    private func observe() {
        withObservationTracking {
            _ = model.phase
        } onChange: { [weak self] in
            Task { @MainActor [weak self] in
                self?.observe()
                self?.changed()
            }
        }
    }
}

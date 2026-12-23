// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// A model whose host has a fixed free space. Home and Welcome state the
/// device's, in a width of its own, and a test that lays a screen out twice
/// to compare the two would otherwise see a layout change where the disk
/// merely filled or emptied in between. It carries the release the test states:
/// the live entry reads the release's `display_edges` from the staged manifest,
/// which differs between releases (r30's names the helper, r29's did not), and
/// what the guest takes of the screen follows it (`EdgesAreaRule`).
@MainActor
private func steadyModel(
    _ entry: AppEntry = .fromArguments(), release: FoldSessionHostingTests.Release = .noHelper
) -> AppModel {
    let model = entry.makeModel()
    model.host.freeStorageBytes = 40_000_000_000
    release.state(on: model)
    return model
}

/// The production root with a run on a display that folds: the guest's
/// display where the plan puts it, Andarium's pieces off the fold, the guest
/// kept through every fold and turn, and the rotation rule of the inner
/// display. The readings are those the iPhone Duo Simulator gives in each pose
/// (`FoldLayoutTests` has the numbers), supplied through the reader's stub into
/// a window of the pose's size, so every pose is tested on every Simulator;
/// `TheRealDisplay` reads the Simulator's own display in the pose the
/// harness put it in (`TEST_RUNNER_ANDARIUM_FOLD_POSE`).
@MainActor
@Suite(.serialized)
struct FoldSessionHostingTests {
    static func rect(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat) -> CGRect {
        CGRect(x: x, y: y, width: w, height: h)
    }

    /// A pose of the Spread design, with the session's safe area (the status
    /// bar hidden).
    enum Pose: CaseIterable, CustomStringConvertible, Sendable {
        case cover, coverTurned, uprightBook, uprightFlat, turnedBook, turnedFlat

        /// The poses most tests run in. The cover turned, with its camera's strip on the leading side, is the
        /// plan's other reading of the cover (the cover's interface is portrait-only, so a device never reads
        /// it); the tests of where the guest goes and of the switch run in it too (`withTheCoverTurned`).
        static var allCases: [Pose] { [.cover, .uprightBook, .uprightFlat, .turnedBook, .turnedFlat] }
        static var withTheCoverTurned: [Pose] { allCases + [.coverTurned] }

        var description: String {
            switch self {
            case .cover: "cover"
            case .coverTurned: "cover, turned"
            case .uprightBook: "upright, book"
            case .uprightFlat: "upright, flat"
            case .turnedBook: "turned, book (standing)"
            case .turnedFlat: "turned, flat"
            }
        }

        /// The poses of `poses` whose sheet height can be tested on this system. The sheet of a system
        /// before iOS 27 ignores a custom detent on the iPad the tests run on, so the turned, bent pose,
        /// the one that asks for one, is left out below it; from iOS 27.0 every pose is tested.
        static func keepingSheetHeights(_ poses: [Pose]) -> [Pose] {
            if #available(iOS 27.0, *) { return poses }
            return poses.filter { $0 != .turnedBook }
        }

        var reading: FoldReading {
            switch self {
            case .cover:
                return FoldReading(
                    window: rect(0, 0, 466, 678), safeArea: rect(0, 0, 382, 644), hinge: .closed,
                    occlusions: [rect(399.7, 29.3, 37, 37), rect(382, 0, 84, 82)])
            case .coverTurned:
                return FoldReading(
                    window: rect(0, 0, 678, 466), safeArea: rect(84, 0, 594, 432), hinge: .closed,
                    occlusions: [rect(29.3, 29.3, 37, 37), rect(0, 0, 84, 82)])
            case .uprightBook, .uprightFlat:
                let bent = self == .uprightBook
                return FoldReading(
                    window: rect(0, 0, 951, 669), safeArea: rect(0, 0, 951, 635),
                    hinge: bent ? .partiallyOpen : .fullyOpen,
                    division: .init(frame: rect(455.5, 0, 40, 669), isActive: bent))
            case .turnedBook, .turnedFlat:
                let bent = self == .turnedBook
                return FoldReading(
                    window: rect(0, 0, 669, 951), safeArea: rect(0, 0, 669, 917),
                    hinge: bent ? .partiallyOpen : .fullyOpen,
                    division: .init(frame: rect(0, 455.5, 669, 40), isActive: bent))
            }
        }

        /// The guest's rectangle in the window, from the design's table. `whole` is whether the guest takes more
        /// than the safe area (Home's "Extend to bottom"): on, the guest takes the whole display, the strip the
        /// home indicator keeps included (on the cover beside the camera's strip); off, it stays in the session's
        /// safe area. The standing pose is the same either way: its upper half does not reach the bottom edge.
        func guest(whole: Bool) -> CGRect {
            switch self {
            case .cover: whole ? rect(0, 0, 382, 678) : rect(0, 0, 382, 644)
            case .coverTurned: whole ? rect(84, 0, 594, 466) : rect(84, 0, 594, 432)
            case .uprightBook, .uprightFlat: whole ? rect(0, 0, 951, 669) : rect(0, 0, 951, 635)
            case .turnedBook: rect(0, 0, 669, 455.5)
            case .turnedFlat: whole ? rect(0, 0, 669, 951) : rect(0, 0, 669, 917)
            }
        }

        /// The guest's rectangle where Home's "Extend to bottom" is on (`whole`) or off, on a model that carries
        /// `release`: with the helper the guest takes the strip only from the boot's first outcome on.
        func guest(whole: Bool, release: Release) -> CGRect {
            guest(whole: whole && release.extendsToBottom)
        }

        var inner: Bool { self != .cover && self != .coverTurned }

        var foldPose: FoldPose {
            switch self {
            case .cover, .coverTurned: .cover
            case .uprightBook: .upright(bent: true)
            case .uprightFlat: .upright(bent: false)
            case .turnedBook: .turned(bent: true)
            case .turnedFlat: .turned(bent: false)
            }
        }
    }

    /// The release the model carries, and how far its boot has come, as far as what the guest takes of the
    /// screen goes (`EdgesAreaRule`). The live application reads the release's `display_edges` from the staged
    /// manifest; the tests of this suite state it instead, so that no result depends on which release is staged.
    enum Release: CaseIterable, CustomStringConvertible, Sendable {
        /// A release whose manifest records no `display_edges`: Android is told nothing, and Extend to bottom takes
        /// its area from the start.
        case noHelper
        /// A release with the helper (`display_edges` 1) before the boot's first exchange has an outcome: nothing
        /// beyond the safe area until Android has answered or the exchange has failed.
        case helperBeforeAnswer
        /// A release with the helper, once Android has answered the boot's first exchange.
        case helperAnswered

        var description: String {
            switch self {
            case .noHelper: "no helper"
            case .helperBeforeAnswer: "helper, before Android's answer"
            case .helperAnswered: "helper, answered"
            }
        }

        var displayEdges: Int { self == .noHelper ? 0 : 1 }

        /// Whether Extend to bottom takes the strip the home indicator keeps, from the table of `EdgesAreaRule`: from
        /// the start without the helper, from the boot's first outcome on with it. The safe area never does.
        var extendsToBottom: Bool { self != .helperBeforeAnswer }

        /// Gives `model` this release and the point of its boot.
        @MainActor
        func state(on model: AppModel) {
            model.system.displayEdges = displayEdges
            model.edgesLink = self == .helperAnswered ? Self.answeredLink() : EdgesLink()
        }

        /// The link of a boot whose first exchange, a request for no cutouts, Android has answered: its outcome is
        /// `told`, and the area stands whatever the scene needs.
        static func answeredLink() -> EdgesLink {
            var link = EdgesLink()
            link.guestStarted()
            guard let ticket = link.androidIsUp(.off) else { return link }
            let answer = EdgesAnswer(
                subject: .request(ticket.request.id), generation: ticket.request.generation, digest: .off, state: .off)
            link.finished(ticket, .shell(status: 0, stdout: Data((answer.line + "\n").utf8)), need: nil)
            return link
        }
    }

    /// Home's "Screen area" on the display, with the release the model carries: Extend to bottom (`whole`) or
    /// Safe area, each on every release.
    struct Setup: CustomStringConvertible, Sendable {
        var whole: Bool
        var release: Release

        static let all = Release.allCases.flatMap { release in [true, false].map { Setup(whole: $0, release: release) }
        }

        var description: String { "\(whole ? "Extend to bottom" : "Safe area"), \(release)" }
    }

    private func eventually(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition(), ContinuousClock.now < deadline {
            try? await Task.sleep(for: .milliseconds(30))
        }
        return condition()
    }

    private func descendants(of view: UIView) -> [UIView] {
        view.subviews + view.subviews.flatMap { descendants(of: $0) }
    }

    /// Ends the session and lets the root lay out once, so that it hands the
    /// window back as the application left it (a running session paints the
    /// window black) before the next test takes it.
    private func endSession(of model: AppModel, _ controller: UIViewController) {
        model.phase = .home
        controller.view.setNeedsLayout()
        controller.view.layoutIfNeeded()
    }

    /// The scene root with a run on screen, in a view the size of the pose that
    /// sits in the application's window. A window cannot take another size, so
    /// the root is a child of the window's controller in a view of its own,
    /// whose hit testing is asked.
    @MainActor
    private final class Rig {
        let model: AppModel
        let lease: HostWindow.Lease
        /// The window as the application left it: a running session paints it
        /// black, and the root puts it back when its phase ends.
        private let windowBacking: UIColor?
        let container = UIViewController()
        let holder: UIView
        let controller: AndariumHostingController<AnyView>
        let driver = StubDriver(plan: nil)
        var pose: Pose
        /// The release the model carries and how far its boot has come, as the test states it.
        let release: Release
        /// The scene reports no hinge, as an iPad does, in the pose's own window.
        let plain: Bool
        /// Whether the scene fills its screen, which decides whether a run defers the bottom edge's gesture
        /// (`SessionGestureDeferral`). Every pose is tested as a scene that does, whatever window the test
        /// runs in (a Mac's is no screen's size); a test turns it off to see a window.
        var fillsScreen = true
        private(set) var guest: GuestMetalView!

        /// `phase` is what the root shows; Home and the boot have no guest's
        /// display to wait for, `withoutGuest` is the screen before a virtual
        /// machine exists, and `withMachine` is Home with one to start. `whole` is whether the guest takes more than
        /// the safe area: Home's "Extend to bottom" or its "Safe area", which the model is given whatever the
        /// install stored. `release` is the release the model carries (it never reads the staged
        /// one's); by default it carries no helper, so nothing is asked of Android.
        init(
            _ pose: Pose, phase: Phase = .running(.normal), withoutGuest: Bool = false, withMachine: Bool = false,
            plain: Bool = false, whole: Bool = true, release: Release = .noHelper, voiceOver: Bool = false,
            test: FoldSessionHostingTests
        ) async throws {
            self.pose = pose
            self.plain = plain
            self.release = release
            let entry = AppEntry.fromArguments()
            let model = steadyModel(entry, release: release)
            model.launchApplied = true
            model.screenArea = whole ? .bottom : .safeArea
            self.model = model
            if voiceOver {
                model.voiceOverRunning = { true }
                model.voiceOverIsOn = true
            }
            lease = try await HostWindow.take()
            windowBacking = lease.window.backgroundColor
            holder = UIView(frame: pose.reading.window)
            controller = AndariumHostingController(
                rootView: AnyView(RootView(entry: entry).environment(model)), model: model)
            model.driver = driver
            controller.foldReader.stub = { [unowned self] in self.plain ? nil : self.pose.reading }
            controller.inputsSource = { [weak self] in self?.sceneInputs() }
            container.view.backgroundColor = .black
            lease.window.rootViewController = container
            container.view.addSubview(holder)
            container.addChild(controller)
            holder.addSubview(controller.view)
            controller.view.frame = holder.bounds
            controller.didMove(toParent: container)
            if withoutGuest { model.guest = nil }
            if withMachine { model.guest = Guest.fresh(on: model.host) }
            model.phase = phase
            controller.view.layoutIfNeeded()
            guard case .running = phase else {
                // The window is the application's own, not the pose's: give the
                // root the pose's safe area, as the screens below it lay out in it.
                let window = pose.reading.window, safe = pose.reading.safeArea
                let have = controller.view.safeAreaInsets, extra = controller.additionalSafeAreaInsets
                controller.additionalSafeAreaInsets = UIEdgeInsets(
                    top: extra.top + safe.minY - window.minY - have.top,
                    left: extra.left + safe.minX - window.minX - have.left,
                    bottom: extra.bottom + window.maxY - safe.maxY - have.bottom,
                    right: extra.right + window.maxX - safe.maxX - have.right)
                _ = await test.eventually { model.fold == (plain ? nil : pose.reading) }
                try? await Task.sleep(for: .milliseconds(700))
                controller.view.layoutIfNeeded()
                return
            }
            var display: GuestMetalView?
            let found = await test.eventually {
                self.controller.view.layoutIfNeeded()
                display = test.descendants(of: self.controller.view).compactMap { $0 as? GuestMetalView }.first
                return display != nil && display!.bounds.width > 0
            }
            guard found, let display else {
                end()
                throw Failure.noDisplay
            }
            guest = display
        }

        enum Failure: Error { case noDisplay }

        /// What the scene root reads of the scene: the pose's window, which fills its screen or does not.
        private func sceneInputs() -> SceneUpdateInputs? {
            guard let scene = controller.view.window?.windowScene else { return nil }
            let size = pose.reading.window.size
            return SceneUpdateInputs(
                scene: ObjectIdentifier(scene), driver: model.driver.map { ObjectIdentifier($0) },
                sceneSize: size,
                screenSize: fillsScreen ? size : CGSize(width: size.width + 120, height: size.height + 120),
                interfaceOrientation: scene.effectiveGeometry.interfaceOrientation.rawValue, phase: model.phase,
                interfaceRotates: controller.interfaceRotates)
        }

        /// Asks the root to read the scene again, as a geometry change of the scene does.
        func sceneDidChange() {
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            controller.sceneGeometryDidChange()
        }

        func end() {
            // A tip's popover left up would hide the next test's screen from VoiceOver's hit test.
            lease.window.rootViewController?.dismiss(animated: false)
            // The session ends first, so that the root hands the window back.
            model.phase = .home
            controller.view.setNeedsLayout()
            controller.view.layoutIfNeeded()
            lease.window.backgroundColor = windowBacking
            controller.willMove(toParent: nil)
            controller.view.removeFromSuperview()
            controller.removeFromParent()
            holder.removeFromSuperview()
            lease.give()
        }

        /// The scene moves to `next`: the view takes its size and the root
        /// reads the pose again, as a fold or a turn does.
        func move(to next: Pose, test: FoldSessionHostingTests) async {
            pose = next
            holder.frame = next.reading.window
            controller.view.frame = holder.bounds
            controller.view.setNeedsLayout()
            holder.layoutIfNeeded()
            _ = await test.eventually { self.model.fold == next.reading }
            controller.view.layoutIfNeeded()
            try? await Task.sleep(for: .milliseconds(250))
            controller.view.layoutIfNeeded()
        }

        var guestFrame: CGRect { guest.convert(guest.bounds, to: holder) }

        /// Whether the guest's display and every view that holds it in the rig are shown in full. The display
        /// fades in as the run's screen replaces Home. iOS 26 fades the alpha of the view that hosts it, and
        /// UIKit's hit test passes over a view whose alpha is next to nothing, so a hit test is asked only
        /// once the display is in.
        var guestIsShownInFull: Bool {
            sequence(first: guest as UIView, next: \.superview).prefix { $0 !== holder }
                .allSatisfy { !$0.isHidden && $0.alpha > 0.99 }
        }

        /// The guest's rectangle in the pose's window, from the design's table, for the model's
        /// "Screen area".
        var guestRect: CGRect { pose.guest(whole: model.areaInForce != .safeArea, release: release) }

        func hit(_ point: CGPoint) -> UIView? { holder.hitTest(point, with: nil) }

        /// What the screen's accessibility tree names, in the order it is read,
        /// with each element's frame in the view's coordinates: Andarium's
        /// keys, statistics and notices are the elements.
        func labelled() -> [(label: String, frame: CGRect)] {
            FoldSessionHostingTests.labelled(in: controller.view, relativeTo: holder)
        }

        /// The guest display's own element, which the display view contains.
        var guestElement: NSObject? { guest.accessibilityElements?.first as? NSObject }

        /// `labelled()` for the application's own elements, and the guest display's own element apart, found by
        /// identity and not by its label or its size. The guest's picture spans the fold by design, and the
        /// element that stands for it is that picture, not one of the application's controls.
        func labelledApartFromDisplay() -> (
            controls: [(label: String, frame: CGRect)], display: [(node: NSObject, label: String, frame: CGRect)]
        ) {
            FoldSessionHostingTests.labelled(in: controller.view, relativeTo: holder, apartFrom: guestElement ?? guest)
        }

        func reachesGuest(_ point: CGPoint) -> Bool {
            guard let view = hit(point) else { return false }
            return view === guest || view.isDescendant(of: guest)
        }

        /// Whether a touch at `point`, on the closed keys over the guest, stays with the keys. Asked on iOS 27.1
        /// and later alone, where a folding display is read (`FoldSceneReader`): iOS 26's SwiftUI answers a hit
        /// test without an event with the guest's view beneath the keys' content shape wherever no glass is
        /// drawn, though a real touch there opens the keys and reaches no guest.
        func closedKeysKeep(_ point: CGPoint) -> Bool {
            guard #available(iOS 27.1, *) else { return true }
            return !reachesGuest(point)
        }

        /// Moves the closed side keys as low as they go, as VoiceOver's "Move down" does, until it is offered no
        /// more. Returns how many moves it took.
        func dragTheKeysToTheLowestPlace() async -> Int {
            var moves = 0
            while moves < 8 {
                controller.view.layoutIfNeeded()
                let keys = FoldSessionHostingTests.labelledNodes(in: controller.view).first {
                    $0.accessibilityLabel == "Side keys"
                }
                guard let down = keys?.accessibilityCustomActions?.first(where: { $0.name == "Move down" }) else {
                    break
                }
                _ = down.actionHandler?(down)
                moves += 1
                try? await Task.sleep(for: .milliseconds(500))
            }
            controller.view.layoutIfNeeded()
            return moves
        }
    }

    /// The accessibility elements under `root`, in reading order, with their
    /// frames in `holder`'s coordinates: those the root's own tree names, then
    /// those of the views inside it (a navigation stack's pages are views of
    /// their own).
    static func labelled(in root: UIView, relativeTo holder: UIView) -> [(label: String, frame: CGRect)] {
        var found: [(String, CGRect)] = []
        var seen: Set<String> = []
        func add(_ node: NSObject) {
            guard !ScreenTree.isUnreadImage(node), let label = node.accessibilityLabel, !label.isEmpty, node !== root,
                let screen = holder.window?.screen
            else { return }
            let frame = holder.convert(node.accessibilityFrame, from: screen.coordinateSpace)
            if seen.insert("\(label)|\(Int(frame.minX))|\(Int(frame.minY))").inserted { found.append((label, frame)) }
        }
        func walk(_ node: NSObject, depth: Int) {
            guard depth < 10 else { return }
            let count = node.accessibilityElementCount()
            if count != NSNotFound, count > 0 {
                for index in 0..<count {
                    if let child = node.accessibilityElement(at: index) as? NSObject { walk(child, depth: depth + 1) }
                }
            }
            add(node)
        }
        func walkViews(_ view: UIView) {
            walk(view, depth: 0)
            for subview in view.subviews { walkViews(subview) }
        }
        walkViews(root)
        return found
    }

    /// The accessibility nodes under `root` that carry a label, found as `labelled(in:relativeTo:)` finds them, for
    /// a test that acts on one.
    static func labelledNodes(in root: UIView) -> [NSObject] {
        var found: [NSObject] = []
        func walk(_ node: NSObject, depth: Int) {
            guard depth < 10 else { return }
            let count = node.accessibilityElementCount()
            if count != NSNotFound, count > 0 {
                for index in 0..<count {
                    if let child = node.accessibilityElement(at: index) as? NSObject { walk(child, depth: depth + 1) }
                }
            }
            if !ScreenTree.isUnreadImage(node), let label = node.accessibilityLabel, !label.isEmpty, node !== root {
                found.append(node)
            }
        }
        func walkViews(_ view: UIView) {
            walk(view, depth: 0)
            for subview in view.subviews { walkViews(subview) }
        }
        walkViews(root)
        return found
    }

    /// `labelled(in:relativeTo:)` with `apart` taken out of the list by identity and returned beside it, with
    /// its frame. The walk and what is left of it are that one's.
    static func labelled(in root: UIView, relativeTo holder: UIView, apartFrom apart: NSObject) -> (
        controls: [(label: String, frame: CGRect)], display: [(node: NSObject, label: String, frame: CGRect)]
    ) {
        var controls: [(String, CGRect)] = []
        var display: [(NSObject, String, CGRect)] = []
        var seen: Set<String> = []
        func add(_ node: NSObject) {
            guard !ScreenTree.isUnreadImage(node), let label = node.accessibilityLabel, !label.isEmpty, node !== root,
                let screen = holder.window?.screen
            else { return }
            let frame = holder.convert(node.accessibilityFrame, from: screen.coordinateSpace)
            if node === apart {
                if !display.contains(where: { $0.0 === node }) { display.append((node, label, frame)) }
            } else if seen.insert("\(label)|\(Int(frame.minX))|\(Int(frame.minY))").inserted {
                controls.append((label, frame))
            }
        }
        func walk(_ node: NSObject, depth: Int) {
            guard depth < 10 else { return }
            let count = node.accessibilityElementCount()
            if count != NSNotFound, count > 0 {
                for index in 0..<count {
                    if let child = node.accessibilityElement(at: index) as? NSObject { walk(child, depth: depth + 1) }
                }
            }
            add(node)
        }
        func walkViews(_ view: UIView) {
            walk(view, depth: 0)
            for subview in view.subviews { walkViews(subview) }
        }
        walkViews(root)
        return (controls, display)
    }

    /// Every label a view tree carries: its accessibility elements, and the
    /// views UIKit draws a toolbar's buttons with.
    static func allLabels(in root: UIView) -> [String] {
        var labels: [String] = []
        func add(_ node: NSObject) {
            guard !ScreenTree.isUnreadImage(node), let label = node.accessibilityLabel, !label.isEmpty else { return }
            labels.append(label)
        }
        func walk(_ view: UIView) {
            add(view)
            for case let element as NSObject in view.accessibilityElements ?? [] {
                add(element)
            }
            for subview in view.subviews { walk(subview) }
        }
        walk(root)
        return labels
    }

    private func near(_ a: CGRect, _ b: CGRect, tolerance: CGFloat = 0.6) -> Bool {
        abs(a.minX - b.minX) < tolerance && abs(a.minY - b.minY) < tolerance
            && abs(a.width - b.width) < tolerance && abs(a.height - b.height) < tolerance
    }

    // MARK: Where the guest is

    @Test(arguments: Pose.withTheCoverTurned, Setup.all)
    func theGuestIsWhereThePlanPutsItInEveryPose(_ pose: Pose, _ setup: Setup) async throws {
        let rig = try await Rig(pose, whole: setup.whole, release: setup.release, test: self)
        defer { rig.end() }
        // The model carries the release the test states, whichever release the application bundle stages.
        #expect(rig.model.displayEdges == setup.release.displayEdges, "\(pose), \(setup): the model's helper version")
        let want = pose.guest(whole: setup.whole, release: setup.release)
        #expect(
            await eventually { near(rig.guestFrame, want) }, "\(pose), \(setup): the guest is at \(rig.guestFrame)")
        #expect(rig.model.sessionPlan?.guest == want, "\(pose), \(setup)")
        #expect(await eventually { rig.guestIsShownInFull }, "\(pose), \(setup): the guest's display is not shown")
        let frame = rig.guestFrame
        // Inside the guest's corners a touch reaches it; beside it, it does not.
        for point in [
            CGPoint(x: frame.minX + 2, y: frame.minY + 2), CGPoint(x: frame.minX + 2, y: frame.maxY - 2),
            CGPoint(x: frame.midX - 100, y: frame.midY),
        ] {
            #expect(rig.reachesGuest(point), "\(pose): \(point)")
        }
        let window = pose.reading.window
        for point in [CGPoint(x: window.maxX - 2, y: frame.midY), CGPoint(x: frame.midX, y: window.maxY - 2)]
        where !frame.contains(point) {
            #expect(!rig.reachesGuest(point), "\(pose): \(point) is beside the guest")
        }
        // Whatever is beside the guest stays black, in the light appearance
        // too: the window and the root carry it.
        #expect(rig.controller.view.backgroundColor == .black, "\(pose)")
        #expect(rig.lease.window.backgroundColor == .black, "\(pose)")
    }

    // MARK: Nothing of Andarium's on the fold while bent

    @Test(arguments: [Pose.uprightBook])
    func nothingOfAndariumsIsOnTheFoldWhenTheGuestSpansItWhileBent(_ pose: Pose) async throws {
        let rig = try await Rig(pose, test: self)
        defer { rig.end() }
        // The pieces that can be on screen: the statistics and the keys.
        rig.model.session.showStats = true
        rig.model.session.sideKeysOpen = false
        try await Task.sleep(for: .milliseconds(600))
        rig.controller.view.layoutIfNeeded()
        let band = try #require(pose.reading.division).frame
        for open in [false, true] {
            rig.model.session.sideKeysOpen = open
            try await Task.sleep(for: .milliseconds(700))
            rig.controller.view.layoutIfNeeded()
            // Along the fold's band, edge to edge and a little in from each
            // margin, every touch is the guest's: no key, no capsule and no
            // notice is there.
            var points: [CGPoint] = []
            if band.height > band.width {
                for y in stride(from: CGFloat(10), to: rig.guestRect.height - 10, by: 25) {
                    points += [
                        CGPoint(x: band.midX, y: y), CGPoint(x: band.minX + 2, y: y), CGPoint(x: band.maxX - 2, y: y),
                    ]
                }
            } else {
                for x in stride(from: CGFloat(10), to: rig.guestRect.width - 10, by: 25) {
                    points += [
                        CGPoint(x: x, y: band.midY), CGPoint(x: x, y: band.minY + 2), CGPoint(x: x, y: band.maxY - 2),
                    ]
                }
            }
            for point in points {
                #expect(rig.reachesGuest(point), "\(pose), keys open \(open): \(point) is on the fold")
            }
            // And none of the application's own elements is there. The guest's picture spans the fold by design,
            // and the element that stands for it is the picture, not a control: it alone is left out, by identity,
            // and it has to be the display's, as big as the guest. A second element that spans the fold, or a
            // control that takes the display's label, is still found.
            let elements = rig.labelledApartFromDisplay()
            #expect(
                elements.display.count == 1 && elements.display.first?.node === rig.guestElement,
                "\(pose), keys open \(open): the display's own element is \(elements.display.map(\.label))")
            if let display = elements.display.first {
                #expect(
                    near(display.frame, rig.guestFrame),
                    "\(pose), keys open \(open): \(display.label) is at \(display.frame), the guest at \(rig.guestFrame)"
                )
            }
            for element in elements.controls {
                #expect(
                    !element.frame.intersects(band), "\(pose), keys open \(open): \(element.label) at \(element.frame)")
            }
            // Open, a touch on a key stays with the key: the keys take their
            // own touches on the inner display as they do on a phone.
            if open {
                let names = ["Power", "Settings", "Back", "Home", "Volume up", "Volume down"]
                let keys = rig.labelled().filter { names.contains($0.label) }
                #expect(Set(keys.map(\.label)) == Set(names), "\(pose): the open keys are \(keys.map(\.label))")
                for key in keys {
                    let centre = CGPoint(x: key.frame.midX, y: key.frame.midY)
                    #expect(!rig.reachesGuest(centre), "\(pose): \(key.label) at \(centre) reached the guest")
                }
            }
        }
    }

    // MARK: The strip the home indicator keeps

    /// The guest takes the whole display, the strip the home indicator keeps included, and Andarium's own
    /// pieces keep to the session's safe area: the side keys closed and open, dragged as low as they go (the
    /// lowest place a person can leave them in), the statistics and a notice. The corners of both displays are
    /// rounded and the indicator is drawn in that strip; on every other device the keys stay clear of both. On
    /// the cover the keys are the rail in the strip beside the camera, always open, and the same holds of it.
    @Test(arguments: Pose.allCases, Setup.all)
    func theKeysTheStatisticsAndTheNoticesKeepToTheSafeAreaWhateverTheGuestTakes(_ pose: Pose, _ setup: Setup)
        async throws
    {
        let rig = try await Rig(pose, whole: setup.whole, release: setup.release, test: self)
        defer { rig.end() }
        let safe = pose.reading.sessionSafeArea
        let rail = pose.foldPose == .cover
        // The cover's rail is beside the guest, outside the safe area by design, and above the strip all the same.
        let window = pose.reading.window
        let kept = rail ? CGRect(x: window.minX, y: safe.minY, width: window.width, height: safe.height) : safe
        let allowed = kept.insetBy(dx: -0.6, dy: -0.6)
        rig.model.session.showStats = true
        rig.model.session.sideKeysOpen = false
        rig.model.cameraAccess = .notDetermined
        rig.model.cameraCaptureChanged(.blockedInUse)
        #expect(
            await eventually { near(rig.guestFrame, pose.guest(whole: setup.whole, release: setup.release)) },
            "\(pose), \(setup): the guest is at \(rig.guestFrame)")
        // The deck's keys and the cover's rail are open all the time and are not dragged.
        let standing = pose.foldPose == .turned(bent: true) || rail
        if !standing {
            // The keys sit on the edge, closed, and go to the lowest place.
            let moves = await rig.dragTheKeysToTheLowestPlace()
            #expect(moves > 0, "\(pose): the closed keys offered no move down")
        }
        try await Task.sleep(for: .milliseconds(500))
        rig.controller.view.layoutIfNeeded()
        func pieces() -> [(label: String, frame: CGRect)] { rig.labelledApartFromDisplay().controls }
        // The loader's camera state handler is the newest model's, so a state an earlier suite's runtime
        // was still delivering reaches this model as `idle` and takes the notice away. Every read raises the
        // notice again until it is on the screen, as the notice test of this suite polls for it.
        func readWithTheNotice() async -> (pieces: [(label: String, frame: CGRect)], noticeShown: Bool) {
            let shown = await eventually {
                rig.model.cameraCaptureChanged(.blockedInUse)
                rig.controller.view.layoutIfNeeded()
                return pieces().contains { $0.label == CameraWords.offTitle }
            }
            return (pieces(), shown)
        }
        let first = await readWithTheNotice()
        var seen = first.pieces
        if !standing {
            let closed = try #require(
                seen.first { $0.label == "Side keys" }, "\(pose): no closed keys in \(seen.map(\.label))")
            #expect(
                closed.frame.maxY > safe.maxY - 140, "\(pose): the keys are at \(closed.frame), not at the lowest place"
            )
        }
        #expect(seen.contains { $0.label.hasPrefix("CPU") }, "\(pose): no statistics in \(seen.map(\.label))")
        #expect(first.noticeShown, "\(pose): no notice in \(seen.map(\.label))")
        for open in standing ? [true] : [false, true] {
            rig.model.session.sideKeysOpen = open
            try await Task.sleep(for: .milliseconds(800))
            rig.controller.view.layoutIfNeeded()
            let read = await readWithTheNotice()
            seen = read.pieces
            #expect(read.noticeShown, "\(pose), keys open \(open): no notice in \(seen.map(\.label))")
            if open {
                let names = ["Power", "Settings", "Back", "Home", "Volume up", "Volume down"]
                #expect(
                    Set(names).isSubset(of: Set(seen.map(\.label))), "\(pose): the open keys are \(seen.map(\.label))")
            }
            for piece in seen {
                #expect(
                    allowed.contains(piece.frame),
                    "\(pose), \(setup), keys open \(open): \(piece.label) at \(piece.frame) leaves the safe area \(safe)"
                )
            }
        }
        // The guest still has the whole display, or the safe area when the switch is off or the helper has not answered.
        #expect(
            near(rig.guestFrame, pose.guest(whole: setup.whole, release: setup.release)),
            "\(pose), \(setup): the guest is at \(rig.guestFrame)")
    }

    /// The link of a boot whose first exchange, for `payload`, Android has answered: the outcome is `told` and
    /// what Android holds covers `payload`, so Whole screen takes the whole display.
    private static func toldLink(covering payload: EdgesPayload) -> EdgesLink {
        var link = EdgesLink()
        link.guestStarted()
        guard let ticket = link.androidIsUp(payload) else { return link }
        let answer = EdgesAnswer(
            subject: .request(ticket.request.id), generation: ticket.request.generation,
            digest: payload == .off ? .off : .value(payload.digest), state: payload == .off ? .off : .applied)
        link.finished(ticket, .shell(status: 0, stdout: Data((answer.line + "\n").utf8)), need: payload)
        return link
    }

    /// The link of a boot whose first exchange, for `payload`, has failed: Android could not be reached, and the
    /// failure is announced, so Whole screen is kept to the safe area.
    private static func failedLink(for payload: EdgesPayload) -> EdgesLink {
        var link = EdgesLink()
        link.guestStarted()
        guard let ticket = link.androidIsUp(payload) else { return link }
        link.finished(ticket, .unreachable, need: payload)
        return link
    }

    /// Whole screen on the cover. From the start of a run the keys are the closed ones of an edge: on the
    /// display's own right edge, in the strip below the camera and clear of it, with the statistics and the
    /// notices in the safe area. Before Android has been told the camera the guest is beside the strip and the
    /// strip holds the keys' handle alone; once it has, the guest takes the camera's column too and the handle
    /// stays where it was. They open on a tap into the keys of an iPhone from that edge, move along it and to the
    /// left edge, and a fall back to Extend to bottom's area changes nothing of them. Only a failed exchange
    /// brings the column back, beside the guest, until the next answer. The statistics keep being read through
    /// each change of form.
    @Test func onTheCoverUnderWholeScreenTheKeysAreTheClosedOnesFromTheStart() async throws {
        let rig = try await Rig(.cover, whole: true, release: .helperBeforeAnswer, test: self)
        defer { rig.end() }
        let model = rig.model
        let read = Pose.cover.reading
        let safe = read.sessionSafeArea
        let allowed = safe.insetBy(dx: -0.6, dy: -0.6)
        let onDisplay = read.window.insetBy(dx: -0.6, dy: -0.6)
        let strip = CGRect(
            x: safe.maxX, y: read.window.minY, width: read.window.maxX - safe.maxX, height: read.window.height)
        rig.controller.screenReader.stub = { ScreenFixtures.cover() }
        model.screenArea = .whole
        model.session.showStats = true
        model.session.sideKeysOpen = false
        model.statisticsSleep = { _ in try? await Task.sleep(for: .milliseconds(40)) }
        /// The readings go on: the driver is asked again after each change of form has settled.
        func reads(_ why: String) async {
            let before = rig.driver.statisticsAsked
            #expect(
                await eventually { rig.driver.statisticsAsked >= before + 3 },
                "\(why): the readings stopped at \(rig.driver.statisticsAsked), viewers \(model.statisticsViewers)")
        }
        model.cameraAccess = .notDetermined
        model.cameraCaptureChanged(.blockedInUse)
        rig.sceneDidChange()
        #expect(
            await eventually { model.edgesNeed != nil },
            "the scene's reading gives no need: \(String(describing: model.screen))")
        /// Android answers for the shape the scene needs as it stands; the need moves with a settle of the scene's
        /// readings, so a link that no longer covers it is made again.
        func tell() {
            guard let need = model.edgesNeed?.payload else { return }
            model.edgesLink = Self.toldLink(covering: need)
        }
        func told() async -> Bool {
            tell()
            return await eventually {
                if model.guestAreaKind != .whole { tell() }
                return near(rig.guestFrame, read.window)
            }
        }
        func why() -> String {
            "area \(model.guestAreaKind), link \(model.edgesLink.outcome), covered \(model.edgesLink.covered(model.edgesNeed?.payload)), "
                + "held \(String(describing: model.edgesLink.held)), need \(String(describing: model.edgesNeed?.payload)), "
                + "plan \(String(describing: model.sessionPlan))"
        }
        func pieces() -> [(label: String, frame: CGRect)] { rig.labelledApartFromDisplay().controls }
        func settle() async throws {
            try await Task.sleep(for: .milliseconds(800))
            rig.controller.view.layoutIfNeeded()
        }
        let openKeys = ["Power", "Settings", "Back", "Home", "Volume up", "Volume down"]

        // Before the answer: the guest beside the strip, and the closed keys of an edge from the start, their
        // handle alone in the strip.
        #expect(
            await eventually { near(rig.guestFrame, Pose.cover.guest(whole: false)) },
            "before the answer the guest is at \(rig.guestFrame)")
        try await settle()
        let waiting = try #require(model.sessionPlan)
        #expect(waiting.keys == .edge, "before the answer the keys are \(waiting.keys)")
        #expect(waiting.guest.maxX == safe.maxX)
        // `takesStrip`: whether the guest has the camera's column, so that a touch there is Android's.
        func checkClosed(_ why: String, takesStrip: Bool) async throws {
            let seen = pieces()
            let closed = try #require(
                seen.first { $0.label == "Side keys" }, "\(why): no closed keys in \(seen.map(\.label))")
            #expect(!seen.contains { $0.label == "Power" }, "\(why): the keys are open: \(seen.map(\.label))")
            // On the display's own right edge, not the safe area's, and clear of the camera and its block.
            #expect(
                onDisplay.contains(closed.frame) && abs(closed.frame.maxX - read.window.maxX) < 0.6,
                "\(why): the keys at \(closed.frame)")
            for occlusion in read.occlusions {
                #expect(
                    !closed.frame.intersects(occlusion), "\(why): the keys at \(closed.frame) are under \(occlusion)")
            }
            let stats = try #require(
                seen.first { $0.label.hasPrefix("CPU") }, "\(why): no statistics in \(seen.map(\.label))")
            #expect(
                allowed.contains(stats.frame) && !stats.frame.intersects(closed.frame),
                "\(why): the statistics at \(stats.frame)")
            for piece in seen where piece.label != "Side keys" {
                #expect(
                    !piece.frame.intersects(strip) || piece.frame.width == 0,
                    "\(why): \(piece.label) at \(piece.frame) is in the camera's column")
            }
            // A touch in the camera's column, beside the keys, reaches Android once the guest has the column, and
            // one on the keys stays with them.
            #expect(
                rig.reachesGuest(CGPoint(x: strip.minX + 10, y: strip.midY)) == takesStrip,
                "\(why): the camera's column is \(takesStrip ? "Android's" : "empty")")
            #expect(
                rig.closedKeysKeep(CGPoint(x: closed.frame.midX, y: closed.frame.midY)),
                "\(why): the keys let a touch through")
        }
        try await checkClosed("before the answer", takesStrip: false)
        let beforeAnswer = try #require(pieces().first { $0.label == "Side keys" }).frame
        // The strip holds nothing of ours but the handle.
        #expect(
            pieces().allSatisfy { $0.label == "Side keys" || !$0.frame.intersects(strip) || $0.frame.width == 0 },
            "the strip holds more than the handle: \(pieces().map { "\($0.label) \($0.frame)" })")
        #expect(model.statisticsViewers == [.pill], "the strip's figures: \(model.statisticsViewers)")
        await reads("before the answer")
        #expect(
            model.session.keysEdge == .right,
            "closed keys on the right edge: \(String(describing: model.session.keysEdge))")

        // Android answers: the whole cover, and the handle has not moved.
        #expect(await told(), "once told the guest is at \(rig.guestFrame): \(why())")
        try await settle()
        #expect(model.sessionPlan?.keys == .edge)
        try await checkClosed("told", takesStrip: true)
        let afterAnswer = try #require(pieces().first { $0.label == "Side keys" }).frame
        #expect(near(afterAnswer, beforeAnswer), "the handle moved with the answer: \(beforeAnswer) to \(afterAnswer)")
        #expect(
            await eventually { model.statisticsViewers == [.pill] },
            "the capsule's readings: \(model.statisticsViewers)")
        await reads("told")
        // The way back to VoiceOver names the right edge, and a touch there, at the keys' height, is the keys'.
        #expect(
            model.session.keysEdge == .right,
            "the edge the way back names: \(String(describing: model.session.keysEdge))")
        let atTheEdge = try #require(pieces().first { $0.label == "Side keys" })
        let touch = CGPoint(x: read.window.maxX - 1, y: atTheEdge.frame.midY)
        #expect(
            rig.closedKeysKeep(touch),
            "a touch at the display's right edge at the keys' height reaches Android: \(touch)")
        #expect(
            rig.reachesGuest(CGPoint(x: touch.x, y: atTheEdge.frame.maxY + 40)), "the edge below the keys is Android's")

        // A tap opens them into the keys of an iPhone, all in the safe area.
        model.session.sideKeysOpen = true
        try await settle()
        let open = pieces()
        #expect(Set(openKeys).isSubset(of: Set(open.map(\.label))), "the open keys: \(open.map(\.label))")
        for piece in open where openKeys.contains(piece.label) {
            #expect(onDisplay.contains(piece.frame), "open keys: \(piece.label) at \(piece.frame) leaves the display")
            for occlusion in read.occlusions {
                #expect(
                    !piece.frame.intersects(occlusion),
                    "open keys: \(piece.label) at \(piece.frame) is under \(occlusion)")
            }
        }
        // Open, the group stands beside the edge and a touch on the display's border reaches Android, which
        // closes them: the way back names no edge, and speaks the words that name none.
        let power = try #require(open.first { $0.label == "Power" })
        #expect(model.session.keysEdge == nil, "open, the way back names \(String(describing: model.session.keysEdge))")
        #expect(ScreenReaderWords.wayBack(model.session.keysEdge) == ScreenReaderWords.wayBack(nil))
        #expect(
            rig.reachesGuest(CGPoint(x: read.window.maxX - 1, y: power.frame.midY)),
            "the display's border at Power's height is Android's")
        #expect(!rig.reachesGuest(CGPoint(x: power.frame.midX, y: power.frame.midY)), "Power is the keys'")
        // They open from the edge the closed keys were on, as the group the plan places there.
        let group = open.filter { openKeys.contains($0.label) }.map(\.frame).reduce(CGRect.null) { $0.union($1) }
        let planned = try #require(model.sessionPlan)
        let wanted = OpenKeysPlacement.frame(
            in: planned.keysFrame.size, leading: false, recovery: false, fraction: ClosedKeysPlacement.initialFraction,
            clearance: planned.keysClearance
        ).offsetBy(dx: planned.keysFrame.minX, dy: planned.keysFrame.minY)
        #expect(
            abs(group.minX - wanted.minX) < 1.5 && abs(group.maxX - wanted.maxX) < 1.5
                && abs(group.minY - wanted.minY) < 1.5
                && abs(group.maxY - wanted.maxY) < 1.5,
            "the open keys are at \(group), not at \(wanted) beside the right edge")
        model.session.closeSideKeys()
        try await settle()
        try await checkClosed("closed again", takesStrip: true)
        #expect(
            model.session.keysEdge == .right,
            "closed again, the way back names \(String(describing: model.session.keysEdge))")

        // The closed keys move along the display's edge and to its other edge as VoiceOver's actions move them,
        // and stay on its edges, clear of the camera and the corners.
        func act(_ name: String) async throws {
            rig.controller.view.layoutIfNeeded()
            let keys = try #require(
                FoldSessionHostingTests.labelledNodes(in: rig.controller.view).first {
                    $0.accessibilityLabel == "Side keys"
                })
            let action = try #require(keys.accessibilityCustomActions?.first { $0.name == name }, "no \(name) action")
            _ = action.actionHandler?(action)
            try await settle()
        }
        _ = await rig.dragTheKeysToTheLowestPlace()
        try await settle()
        let lowest = try #require(pieces().first { $0.label == "Side keys" })
        #expect(
            abs(lowest.frame.maxX - read.window.maxX) < 0.6 && lowest.frame.maxY <= safe.maxY + 0.6,
            "lowest: the keys at \(lowest.frame)")
        try await act("Move to the left edge")
        let left = try #require(pieces().first { $0.label == "Side keys" })
        #expect(
            abs(left.frame.minX - read.window.minX) < 0.6 && onDisplay.contains(left.frame),
            "on the left edge: the keys at \(left.frame)")
        try await act("Move to the right edge")
        let right = try #require(pieces().first { $0.label == "Side keys" })
        #expect(abs(right.frame.maxX - read.window.maxX) < 0.6, "back on the right edge: the keys at \(right.frame)")

        // A fall back to Extend to bottom's area (Android holds another shape): the guest gives the camera's
        // column back and the closed keys stay as they are, at the place a person left them, and the statistics
        // keep being read.
        let leftThere = try #require(pieces().first { $0.label == "Side keys" }).frame
        Release.helperAnswered.state(on: model)
        #expect(
            await eventually { near(rig.guestFrame, Pose.cover.guest(whole: true)) },
            "fallen back the guest is at \(rig.guestFrame)")
        try await settle()
        #expect(
            model.sessionPlan?.keys == .edge, "fallen back the keys are \(String(describing: model.sessionPlan?.keys))")
        try await checkClosed("fallen back", takesStrip: false)
        let fallen = try #require(pieces().first { $0.label == "Side keys" }).frame
        #expect(near(fallen, leftThere), "the keys moved with the fall back: \(leftThere) to \(fallen)")
        #expect(
            await eventually { model.statisticsViewers == [.pill] }, "the strip's readings: \(model.statisticsViewers)")
        await reads("fallen back")

        // An exchange that fails: Whole screen is kept to the safe area and the keys are the column beside it.
        model.edgesLink = Self.failedLink(for: try #require(model.edgesNeed?.payload))
        #expect(
            await eventually { near(rig.guestFrame, Pose.cover.guest(whole: false)) },
            "failed the guest is at \(rig.guestFrame)")
        try await settle()
        let failed = try #require(model.sessionPlan)
        if case .rail = failed.keys {} else { Issue.record("after a failed exchange the keys are \(failed.keys)") }
        #expect(Set(openKeys).isSubset(of: Set(pieces().map(\.label))), "the column: \(pieces().map(\.label))")
        #expect(!pieces().contains { $0.label == "Side keys" }, "closed keys beside the column")
        #expect(
            await eventually { model.statisticsViewers == [.pill] }, "the strip's readings: \(model.statisticsViewers)")
        await reads("failed")
        #expect(
            model.session.keysEdge == nil, "the column names no edge: \(String(describing: model.session.keysEdge))")

        // And told again: the closed keys, the capsule read.
        #expect(await told(), "told again the guest is at \(rig.guestFrame): \(why())")
        try await settle()
        try await checkClosed("told again", takesStrip: true)
        #expect(
            await eventually { model.statisticsViewers == [.pill] },
            "the capsule's readings: \(model.statisticsViewers)")
        await reads("told again")
    }

    /// The statistics go on being read, and the way back to VoiceOver names no edge where the keys are not on
    /// one, through every change between the keys on an edge and the deck of the standing inner display: the
    /// view that comes appears before the one that goes disappears.
    @Test func theReadingsAndTheWayBackFollowTheKeysFromTheEdgeToTheDeckAndBack() async throws {
        let rig = try await Rig(.turnedFlat, whole: true, release: .noHelper, test: self)
        defer { rig.end() }
        let model = rig.model
        model.statisticsSleep = { _ in try? await Task.sleep(for: .milliseconds(40)) }
        model.session.showStats = true
        model.session.sideKeysOpen = false
        func reads(_ why: String) async {
            let before = rig.driver.statisticsAsked
            #expect(
                await eventually { rig.driver.statisticsAsked >= before + 3 },
                "\(why): the readings stopped at \(rig.driver.statisticsAsked), viewers \(model.statisticsViewers)")
        }
        func settle() async throws {
            try await Task.sleep(for: .milliseconds(800))
            rig.controller.view.layoutIfNeeded()
        }
        func labels() -> Set<String> { Set(rig.labelledApartFromDisplay().controls.map(\.label)) }
        #expect(await eventually { labels().contains("Side keys") }, "flat, the closed keys: \(labels())")
        try await settle()
        #expect(model.statisticsViewers == [.pill])
        await reads("flat")
        #expect(model.session.keysEdge == .right)
        for pose in [Pose.turnedBook, .turnedFlat, .turnedBook, .turnedFlat] {
            rig.pose = pose
            rig.sceneDidChange()
            #expect(
                await eventually { pose == .turnedBook ? labels().contains("Power") : labels().contains("Side keys") },
                "\(pose): \(labels())")
            try await settle()
            #expect(model.statisticsViewers == [.pill], "\(pose): the viewers are \(model.statisticsViewers)")
            await reads("\(pose)")
            let onAnEdge = pose != .turnedBook
            #expect(
                (model.session.keysEdge != nil) == onAnEdge,
                "\(pose): the way back names \(String(describing: model.session.keysEdge)) where the keys are \(onAnEdge ? "on an edge" : "a deck")"
            )
        }
    }

    /// A fold that reverses before the keys' view has gone: bent to the deck and back to flat within the
    /// transition, the keys' view survives and gets no callback, and the way back still names the right edge,
    /// where a click on the display's border is the keys'.
    @Test(arguments: [0.08, 0.15, 0.25])
    func aFoldThatReversesBeforeTheDeckHasSettledLeavesTheWayBackNamingTheEdge(_ pause: Double) async throws {
        let rig = try await Rig(.turnedFlat, whole: true, release: .noHelper, test: self)
        defer { rig.end() }
        let model = rig.model
        model.session.sideKeysOpen = false
        func labels() -> Set<String> { Set(rig.labelledApartFromDisplay().controls.map(\.label)) }
        func isDeck() -> Bool {
            if case .deck = model.sessionPlan?.keys { return true }
            return false
        }
        #expect(await eventually { labels().contains("Side keys") }, "flat, the closed keys: \(labels())")
        try await Task.sleep(for: .milliseconds(800))
        #expect(model.session.keysEdge == .right)
        rig.pose = .turnedBook
        rig.sceneDidChange()
        try await Task.sleep(for: .seconds(pause))
        #expect(isDeck(), "\(pause) s into the bend the plan is \(String(describing: model.sessionPlan?.keys))")
        rig.pose = .turnedFlat
        rig.sceneDidChange()
        try await Task.sleep(for: .milliseconds(1200))
        rig.controller.view.layoutIfNeeded()
        #expect(!isDeck())
        let keys = try #require(
            rig.labelledApartFromDisplay().controls.first { $0.label == "Side keys" }, "back flat: \(labels())")
        #expect(
            model.session.keysEdge == .right,
            "\(pause) s: the way back names \(String(describing: model.session.keysEdge))")
        let border = CGPoint(x: Pose.turnedFlat.reading.window.maxX - 1, y: keys.frame.midY)
        #expect(
            rig.closedKeysKeep(border), "\(pause) s: a click on the right border at the keys' height reaches Android")
    }

    /// The keys' place left as high as it goes on the inner display (whose range starts higher than the cover's) is
    /// kept to the range of the cover's frame when the phone folds: the keys' view survives the fold, and the first
    /// move on the cover has to start from where they are drawn, not from the place that was left.
    @Test func aPlaceLeftHighOnTheInnerDisplayIsKeptToTheCoversRangeWhenThePhoneFolds() async throws {
        let rig = try await Rig(.turnedFlat, whole: true, release: .helperBeforeAnswer, test: self)
        defer { rig.end() }
        let model = rig.model
        model.screenArea = .whole
        model.session.sideKeysOpen = false
        func keys() -> (label: String, frame: CGRect)? {
            rig.labelledApartFromDisplay().controls.first { $0.label == "Side keys" }
        }
        func act(_ name: String) async throws -> Bool {
            rig.controller.view.layoutIfNeeded()
            let node = FoldSessionHostingTests.labelledNodes(in: rig.controller.view).first {
                $0.accessibilityLabel == "Side keys"
            }
            guard let action = node?.accessibilityCustomActions?.first(where: { $0.name == name }) else { return false }
            _ = action.actionHandler?(action)
            try await Task.sleep(for: .milliseconds(600))
            rig.controller.view.layoutIfNeeded()
            return true
        }
        #expect(await eventually { keys() != nil }, "the closed keys on the inner display")
        var moves = 0
        while moves < 8, try await act("Move up") { moves += 1 }
        #expect(moves > 0, "the keys offered no move up")
        rig.pose = .cover
        // The row stubs only the fold reading: on an iPad host the real screen reader reports no cover camera,
        // so the cover's need would stay unsettled and the closed keys never appear.
        rig.controller.screenReader.stub = { ScreenFixtures.cover() }
        rig.sceneDidChange()
        #expect(
            await eventually { model.foldPose == .cover && keys() != nil },
            "folded, the keys are \(String(describing: keys()))")
        try await Task.sleep(for: .milliseconds(800))
        rig.controller.view.layoutIfNeeded()
        let top = try #require(keys()).frame
        let plan = try #require(model.sessionPlan)
        #expect(plan.keys == .edge)
        // Drawn at the highest place the cover's frame gives the keys.
        let range = ClosedKeysPlacement.fractions(inHeight: plan.keysFrame.height, clearance: plan.keysClearance)
        let drawn = ClosedKeysPlacement.frame(
            in: plan.keysFrame.size, leading: false, fraction: range.lowerBound, clearance: plan.keysClearance
        )
        .offsetBy(dx: plan.keysFrame.minX, dy: plan.keysFrame.minY)
        #expect(abs(top.minY - drawn.minY) < 1.5, "the keys at \(top), not at the highest place \(drawn)")
        // The first move down goes a whole step from there, not the few points left of a step from the old place.
        #expect(try await act("Move down"), "the keys offered no move down")
        let moved = try #require(keys()).frame
        let step = 0.15 * plan.keysFrame.height
        #expect(
            moved.minY - top.minY > step - 4, "the first move down went \(moved.minY - top.minY) pt, not about \(step)")
    }

    /// The guest takes the strip the home indicator keeps only where a swipe from the bottom reaches it: a run in
    /// a scene that does not fill its screen defers no edge, and nor does Recovery. The switch stays on, and the
    /// guest is above the strip until the run defers the edge again.
    @Test(arguments: [Pose.cover, .coverTurned, .uprightFlat, .turnedFlat], Release.allCases)
    func aSceneThatDoesNotFillItsScreenKeepsTheGuestAboveTheStrip(_ pose: Pose, _ release: Release) async throws {
        let rig = try await Rig(pose, whole: true, release: release, test: self)
        defer { rig.end() }
        let strip = pose.guest(whole: true, release: release)
        #expect(
            await eventually { near(rig.guestFrame, strip) }, "\(pose), \(release): the guest is at \(rig.guestFrame)")
        rig.fillsScreen = false
        rig.sceneDidChange()
        // The root says the run defers nothing; where the guest is above the strip already (the helper has not
        // answered), the frame alone does not wait for it.
        #expect(await eventually { !rig.model.sessionDefersBottomEdge }, "\(pose), \(release): in a window")
        #expect(
            await eventually {
                rig.controller.view.layoutIfNeeded(); return near(rig.guestFrame, pose.guest(whole: false))
            },
            "\(pose), \(release): in a window the guest is at \(rig.guestFrame)")
        #expect(rig.model.screenArea == .bottom, "\(pose), \(release): the person's choice is untouched")
        #expect(rig.model.sessionPlan?.guest == pose.guest(whole: false), "\(pose), \(release)")
        rig.fillsScreen = true
        rig.sceneDidChange()
        #expect(await eventually { rig.model.sessionDefersBottomEdge }, "\(pose), \(release): full screen again")
        #expect(
            await eventually {
                rig.controller.view.layoutIfNeeded(); return near(rig.guestFrame, strip)
            },
            "\(pose), \(release): full screen again the guest is at \(rig.guestFrame)")
    }

    @Test(arguments: [Pose.cover, .coverTurned, .uprightFlat, .turnedFlat], Release.allCases)
    func recoveryKeepsTheGuestAboveTheStrip(_ pose: Pose, _ release: Release) async throws {
        let rig = try await Rig(pose, phase: .running(.recovery), whole: true, release: release, test: self)
        defer { rig.end() }
        // The root says Recovery defers nothing; where the guest is above the strip already (the helper has not
        // answered), the frame alone does not wait for it.
        #expect(await eventually { !rig.model.sessionDefersBottomEdge }, "\(pose), \(release): Recovery defers no edge")
        #expect(
            await eventually {
                rig.controller.view.layoutIfNeeded(); return near(rig.guestFrame, pose.guest(whole: false))
            },
            "\(pose), \(release): in Recovery the guest is at \(rig.guestFrame)")
        #expect(rig.model.screenArea == .bottom && !rig.model.sessionDefersBottomEdge, "\(pose), \(release)")
    }

    /// A change of "Screen area" during a run resizes the guest once, to the size the choice
    /// gives, through the same view-driven resize as a turn of the display: the guest's display is the one
    /// view throughout and takes no size in between, whatever the animation of the change does. Home's row, the
    /// only place the person sets it, shows while no guest runs; the plan reads the model's value live all the
    /// same, as it does the scene's, so this is the resize of every change that reaches a run.
    @Test(arguments: [Pose.cover, .coverTurned, .uprightBook, .uprightFlat, .turnedFlat], Release.allCases)
    func theSwitchChangedDuringARunResizesTheGuestOnce(_ pose: Pose, _ release: Release) async throws {
        let rig = try await Rig(pose, whole: true, release: release, test: self)
        defer { rig.end() }
        let display = rig.guest!
        #expect(await eventually { near(rig.guestFrame, pose.guest(whole: true, release: release)) })
        var sizes: [CGSize] = [display.bounds.size]
        let observation = display.layer.observe(\.bounds, options: [.new]) { layer, _ in
            MainActor.assumeIsolated {
                if layer.bounds.size != sizes.last { sizes.append(layer.bounds.size) }
            }
        }
        defer { observation.invalidate() }
        var stands = pose.guest(whole: true, release: release)
        for whole in [false, true, false] {
            let before = sizes.count
            rig.model.setScreenArea(whole ? .bottom : .safeArea)
            let want = pose.guest(whole: whole, release: release)
            #expect(
                await eventually { near(rig.guestFrame, want) },
                "\(pose), \(release), whole \(whole): at \(rig.guestFrame)")
            // Long enough for the animation of the change to have ended.
            try await Task.sleep(for: .milliseconds(700))
            rig.controller.view.layoutIfNeeded()
            let took = sizes.suffix(sizes.count - before)
            // A choice that gives the guest the same area (the helper has not answered yet, so Extend to bottom
            // takes the safe area too) resizes nothing.
            let resizes = want.size != stands.size
            #expect(
                took.count == (resizes ? 1 : 0),
                "\(pose), \(release), whole \(whole): the display took the sizes \(Array(took))")
            if let size = took.last {
                #expect(
                    abs(size.width - want.width) < 0.34 && abs(size.height - want.height) < 0.34,
                    "\(size) is not \(want.size)")
            }
            stands = want
            #expect(rig.guest === display, "\(pose), \(release), whole \(whole): the guest's display was replaced")
            #expect(rig.model.phase == .running(.normal))
        }
    }

    /// On a release with the helper the guest keeps to the safe area until the boot's first exchange has an
    /// outcome (`EdgesAreaRule`: Extend to bottom takes nothing beyond it before), then takes the area the choice
    /// gives, in one resize; a new boot begins again from the safe area.
    @Test(arguments: [Pose.cover, .coverTurned, .uprightBook, .uprightFlat, .turnedFlat])
    func withTheHelperTheGuestTakesTheStripOnceAndroidHasAnswered(_ pose: Pose) async throws {
        let rig = try await Rig(pose, whole: true, release: .helperBeforeAnswer, test: self)
        defer { rig.end() }
        let display = rig.guest!
        #expect(
            rig.model.displayEdges == 1 && rig.model.edgesLink.outcome == .none,
            "\(pose): the release states the helper")
        #expect(
            await eventually { near(rig.guestFrame, pose.guest(whole: false)) },
            "\(pose): before the answer the guest is at \(rig.guestFrame)")
        var sizes: [CGSize] = [display.bounds.size]
        let observation = display.layer.observe(\.bounds, options: [.new]) { layer, _ in
            MainActor.assumeIsolated {
                if layer.bounds.size != sizes.last { sizes.append(layer.bounds.size) }
            }
        }
        defer { observation.invalidate() }
        // Android answers the boot's first exchange: the guest takes the strip, once.
        Release.helperAnswered.state(on: rig.model)
        #expect(rig.model.edgesLink.outcome == .told, "\(pose)")
        #expect(
            await eventually { near(rig.guestFrame, pose.guest(whole: true)) },
            "\(pose): after the answer the guest is at \(rig.guestFrame)")
        try await Task.sleep(for: .milliseconds(700))
        rig.controller.view.layoutIfNeeded()
        #expect(sizes.count == 2, "\(pose): the display took the sizes \(sizes)")
        // The guest starts again: nothing of the earlier boot stands.
        rig.model.edgesRunBegan()
        #expect(
            await eventually { near(rig.guestFrame, pose.guest(whole: false)) },
            "\(pose): a new boot, the guest is at \(rig.guestFrame)")
        try await Task.sleep(for: .milliseconds(700))
        rig.controller.view.layoutIfNeeded()
        #expect(sizes.count == 3, "\(pose): the display took the sizes \(sizes)")
        #expect(rig.guest === display, "\(pose): the guest's display was replaced")
    }

    /// Home states the guest's resolution from the display the next start gives, and that follows the screen area:
    /// the Display row's words and the pixels the model reads. The sheet's own wiring is `DisplaySheetTests`'.
    @Test(arguments: [Pose.cover, .coverTurned, .uprightFlat, .turnedFlat], Release.allCases)
    func homesResolutionFollowsTheScreenArea(_ pose: Pose, _ release: Release) async throws {
        // Home states the size the guest has once Android has been told (`statedSessionPlan`), so the release's
        // point in its boot changes nothing here: the helper's or not, the choice alone decides.
        let rig = try await Rig(pose, phase: .home, withMachine: true, whole: true, release: release, test: self)
        defer { rig.end() }
        // A choice that is a point of the display to a pixel states the display's own size.
        rig.model.chooseResolution(.points)
        func stated() -> String? {
            rig.controller.view.layoutIfNeeded()
            return rig.labelled().first { $0.label.hasPrefix("Display, ") }?.label
        }
        #expect(await eventually { stated() != nil }, "\(pose), \(release): Home has no Display row")
        for whole in [true, false, true] {
            rig.model.setScreenArea(whole ? .bottom : .safeArea)
            let size = pose.guest(whole: whole).size
            // The row names the choice the display will get: the whole screen on a display without a housing, which
            // is the inner display and an iPad's own, whatever pose the test plays on it.
            let withoutHousing = pose.inner || UIDevice.current.userInterfaceIdiom == .pad
            let name = !whole ? "Safe area" : (withoutHousing ? "Whole screen" : "Extend to bottom")
            let words = "Display, \(Int(size.width)) by \(Int(size.height)), \(name)"
            #expect(
                await eventually { rig.model.displayPoints == size },
                "\(pose), \(release), whole \(whole): points \(String(describing: rig.model.displayPoints))")
            #expect(
                await eventually { stated() == words },
                "\(pose), \(release), whole \(whole): Home says \(String(describing: stated())), not \(words)")
        }
    }

    /// Flat, the session is the iPad's and nothing is placed by the fold: the
    /// statistics hang centred from the top of the display, across the fold.
    @Test(arguments: [Pose.uprightFlat, .turnedFlat])
    func flatTheStatisticsHangCentredFromTheTopOfTheDisplayAsOnAnIPad(_ pose: Pose) async throws {
        let rig = try await Rig(pose, test: self)
        defer { rig.end() }
        rig.model.session.showStats = true
        rig.model.session.sideKeysOpen = false
        try await Task.sleep(for: .milliseconds(700))
        rig.controller.view.layoutIfNeeded()
        let stats = try #require(
            rig.labelled().first { $0.label.hasPrefix("CPU") }, "no statistics in \(rig.labelled())"
        ).frame
        let guest = rig.guestRect
        #expect(abs(stats.midX - guest.midX) < 1.5, "\(pose): the statistics \(stats) are not centred on \(guest)")
        #expect(stats.minY < guest.minY + 80, "\(pose): the statistics \(stats) are not at the top")
        if pose == .uprightFlat {
            // Upright, the top centre is where the fold runs: nothing avoids it.
            let band = try #require(pose.reading.division).frame
            #expect(stats.intersects(band), "\(pose): the statistics \(stats) avoid the fold \(band)")
        }
    }

    @Test func standingTheLowerHalfHoldsTheKeysAndTheFoldHoldsNothing() async throws {
        let rig = try await Rig(.turnedBook, test: self)
        defer { rig.end() }
        rig.model.session.showStats = true
        try await Task.sleep(for: .milliseconds(700))
        rig.controller.view.layoutIfNeeded()
        let window = Pose.turnedBook.reading.window
        let band = try #require(Pose.turnedBook.reading.division).frame
        // The guest is the upper half alone: nothing from the fold down
        // reaches Android, and the upper half does.
        for y in stride(from: band.minY + 2, to: window.maxY - 2, by: 40) {
            #expect(!rig.reachesGuest(CGPoint(x: 330, y: y)), "y \(y) is below the guest")
        }
        #expect(rig.reachesGuest(CGPoint(x: 330, y: 400)))
        // Andarium's keys are in the lower half, none on the fold: the deck.
        let deck = CGRect(x: 0, y: band.maxY, width: window.width, height: window.height - band.maxY)
        let names = ["Back", "Home", "Settings", "Volume down", "Volume up", "Power"]
        let elements = rig.labelled()
        for name in names {
            let frames = elements.filter { $0.label == name }.map(\.frame)
            #expect(!frames.isEmpty, "no \(name) key on the deck: \(elements.map(\.label))")
            for frame in frames {
                #expect(deck.contains(frame.insetBy(dx: 1, dy: 1)), "\(name) is at \(frame)")
            }
        }
        // Nothing of Andarium's is in the band between the halves, and the
        // guest does not reach into it. The guest's picture is the display's
        // own element, set apart by identity: it ends where the upper half
        // does, to the pixel grid (the display lays out on the screen's
        // pixels, so the half point of its lower edge may round to the next
        // pixel, a third of a point on a 3x screen).
        let apart = rig.labelledApartFromDisplay()
        for element in apart.controls {
            #expect(!element.frame.intersects(band), "\(element.label) is on the fold at \(element.frame)")
        }
        let display = try #require(apart.display.first, "the display's own element is not there")
        #expect(display.frame.maxY <= band.minY + 0.34, "the guest reaches into the fold at \(display.frame)")
        for x in stride(from: CGFloat(10), to: window.width - 10, by: 25) {
            for y in [band.minY + 2, band.midY, band.maxY - 2] {
                #expect(!rig.reachesGuest(CGPoint(x: x, y: y)), "\(x), \(y)")
            }
        }
    }

    /// A session that began on the cover is unfolded: the keys come up on the
    /// inner display, closed, with their tip over them, as at the start of a
    /// session there. The tip's popover must not take a touch meant for the
    /// keys it points at (UIKit's popover dismisses itself on the first touch
    /// outside its card), whichever inner pose the device is unfolded to.
    @Test(arguments: [Pose.uprightBook, .uprightFlat, .turnedFlat])
    func theTipAtAnUnfoldLetsATouchOnTheKeysThrough(_ pose: Pose) async throws {
        let rig = try await Rig(.cover, test: self)
        defer { rig.end() }
        await rig.move(to: pose, test: self)
        let found = await eventually { rig.lease.window.rootViewController?.presentedViewController != nil }
        try #require(found, "\(pose): the tip did not show at the unfold")
        let popover = try #require(
            rig.lease.window.rootViewController?.presentedViewController?.popoverPresentationController)
        let screen = try #require(popover.presentingViewController.view)
        #expect(
            await eventually { popover.passthroughViews?.contains { $0 === screen } ?? false },
            "\(pose): the popover takes the touch on the keys: \(String(describing: popover.passthroughViews))")
    }

    // MARK: Folding, turning and bending

    /// Every change the walk makes, with the size the guest's display takes
    /// by it: only a change of the guest's shape gives a new one, with "Whole
    /// screen" on or off.
    @Test(arguments: Setup.all)
    func theGuestIsNeverReplacedAndIsResizedOnlyWhereItsShapeChanges(_ setup: Setup) async throws {
        let rig = try await Rig(.cover, whole: setup.whole, release: setup.release, test: self)
        defer { rig.end() }
        // Whether the guest takes more than the safe area: Extend to bottom, once the helper has answered if there
        // is one.
        let whole = setup.whole && setup.release.extendsToBottom
        let display = rig.guest!
        #expect(await eventually { near(rig.guestFrame, Pose.cover.guest(whole: whole)) }, "\(setup)")
        var sizes: [CGSize] = [display.bounds.size]
        let observation = display.layer.observe(\.bounds, options: [.new]) { layer, _ in
            MainActor.assumeIsolated {
                if layer.bounds.size != sizes.last { sizes.append(layer.bounds.size) }
            }
        }
        defer { observation.invalidate() }
        let walk: [(Pose, resizes: Bool)] = [
            (.uprightBook, true),  // the unfold
            (.uprightFlat, false),  // the hinge moves, held upright: nothing
            (.uprightBook, false),
            (.turnedFlat, true),  // the turn
            (.turnedBook, true),  // stand the device like a laptop
            (.turnedFlat, true),
            (.uprightFlat, true),
            (.cover, true),  // the fold
            (.cover, false),
        ]
        var previous = Pose.cover
        for (next, resizes) in walk {
            let before = sizes.count
            await rig.move(to: next, test: self)
            #expect(
                await eventually { near(rig.guestFrame, next.guest(whole: whole)) },
                "\(previous) to \(next), \(setup): at \(rig.guestFrame)")
            #expect(
                sizes.count - before == (resizes ? 1 : 0),
                "\(previous) to \(next), \(setup): sizes \(sizes.suffix(sizes.count - before))")
            #expect(rig.guest === display, "\(previous) to \(next), \(setup): the guest's display was replaced")
            #expect(rig.model.phase == .running(.normal), "\(previous) to \(next), \(setup)")
            #expect(
                SessionPlan.resizesGuest(
                    from: SessionPlan(previous.reading, area: whole ? .bottom : .safeArea),
                    to: SessionPlan(next.reading, area: whole ? .bottom : .safeArea)) == resizes)
            previous = next
        }
        // The sizes the guest took, one for each change of its shape, to the
        // pixel grid (the display lays out on the screen's pixels).
        let cover = whole ? CGSize(width: 382, height: 678) : CGSize(width: 382, height: 644)
        let upright = whole ? CGSize(width: 951, height: 669) : CGSize(width: 951, height: 635)
        let turned = whole ? CGSize(width: 669, height: 951) : CGSize(width: 669, height: 917)
        let expected = [cover, upright, turned, CGSize(width: 669, height: 455.5), turned, upright, cover]
        #expect(sizes.count == expected.count)
        for (got, want) in zip(sizes, expected) {
            #expect(abs(got.width - want.width) < 0.34 && abs(got.height - want.height) < 0.34, "\(got) is not \(want)")
        }
    }

    // MARK: Rotation

    @Test(arguments: Pose.allCases)
    func theInnerDisplayTurnsTheGuestAsAnIPadDoesAndTheCoverAsAnIPhoneDoes(_ pose: Pose) async throws {
        let rig = try await Rig(pose, test: self)
        defer { rig.end() }
        let phone = UIDevice.current.userInterfaceIdiom == .phone
        // An iPad's interface turns on every display; a phone's only on the
        // inner display of a folding one.
        let rotates = !phone || pose.inner
        #expect(await eventually { rig.model.hostDrivesGuestRotation == rotates }, "\(pose)")
        #expect(rig.controller.supportedInterfaceOrientations == (rotates ? .all : .portrait), "\(pose)")
        #expect(!rig.controller.prefersInterfaceOrientationLocked, "\(pose)")
        // A move to the other display changes the policy once the scene
        // root has read it, the session going on.
        let other: Pose = pose.inner ? .cover : .uprightBook
        await rig.move(to: other, test: self)
        let otherRotates = !phone || other.inner
        #expect(await eventually { rig.model.hostDrivesGuestRotation == otherRotates }, "\(pose) to \(other)")
        #expect(
            rig.controller.supportedInterfaceOrientations == (otherRotates ? .all : .portrait), "\(pose) to \(other)")
        #expect(rig.model.phase == .running(.normal))
    }

    /// Only the iPhone Duo folds: every other Simulator, device and Mac reports
    /// no hinge, and the scene reads as one that does not fold. It is asserted
    /// there, after the interaction has had the time to report one.
    @Test func aDisplayThatDoesNotFoldHasNoPoseAndKeepsItsLayout() async throws {
        var info = utsname()
        uname(&info)
        let machine =
            ProcessInfo.processInfo.environment["SIMULATOR_MODEL_IDENTIFIER"]
            ?? withUnsafeBytes(of: &info.machine) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
        guard machine != "iPhone19,4" else { return }
        let entry = AppEntry.fromArguments()
        let model = steadyModel(entry)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(rootView: Color.black, model: model)
        lease.window.rootViewController = controller
        defer { endSession(of: model, controller) }
        model.phase = .running(.normal)
        try await Task.sleep(for: .milliseconds(500))
        controller.view.layoutIfNeeded()
        #expect(!controller.foldReader.reportsHinge, "\(machine) reports a hinge")
        #expect(model.fold == nil, "\(machine)")
        #expect(model.sessionPlan == nil, "\(machine)")
        #expect(model.foldPose == .plain, "\(machine)")
    }

    // MARK: VoiceOver

    /// The run's accessibility elements, in the order VoiceOver reads them.
    private func read(_ rig: Rig) -> [NSObject] {
        ScreenTree.distinctNodes(in: rig.controller.view).filter(\.isAccessibilityElement)
    }

    /// VoiceOver reads Android's screen first, then the keys, then the statistics and the cards, in every pose and in
    /// each form the keys take: closed on the display's edge, the cover's column and the deck under the fold. A phone
    /// reads them in that order too. The statistics and the cards are one container in each form, so that their reading
    /// ranks order them among themselves (`TurnedSlot`): the statistics, a card's title, its button.
    @Test(arguments: Pose.allCases)
    func androidsScreenTheKeysThenTheCardsAreReadInEveryPose(_ pose: Pose) async throws {
        let rig = try await Rig(pose, voiceOver: true, test: self)
        defer { rig.end() }
        rig.model.session.showStats = true
        rig.model.previewGraphicsNotice()
        try await Task.sleep(for: .milliseconds(1500))
        rig.controller.view.layoutIfNeeded()
        let memoryMiB = rig.model.guest?.memoryMiB ?? Limits.defaultMemoryRangeMiB.lowerBound
        let spoken = rig.model.session.readout.spoken(memoryMiB: memoryMiB, recovery: false)
        let order = read(rig).map { $0 === rig.guestElement ? "Android's screen" : $0.accessibilityLabel ?? "" }
        let android = try #require(order.firstIndex(of: "Android's screen"), "\(pose): no display in \(order)")
        let names = ["Side keys", "Power", "Settings", "Back", "Home", "Volume up", "Volume down", "Close"]
        let keys = order.indices.filter { names.contains(order[$0]) }
        let statistics = try #require(order.firstIndex(of: spoken), "\(pose): no statistics in \(order)")
        let title = try #require(
            order.firstIndex { $0.contains(GraphicsNotice.title) }, "\(pose): no card in \(order)")
        let button = try #require(
            order.firstIndex(of: GraphicsNotice.dismissLabel), "\(pose): no button in \(order)")
        let first = try #require(keys.first, "\(pose): no keys in \(order)")
        let last = try #require(keys.last)
        #expect(android < first, "\(pose): the keys come before Android's screen in \(order)")
        // The cover's statistics are its strip's, a column beside the keys, and not a capsule over the cards.
        #expect(last < statistics && last < title, "\(pose): the keys are not read before the pieces in \(order)")
        #expect(statistics < title && title < button, "\(pose): the order is \(order)")
    }

    /// Turns Android's screen reader on in `rig`'s run.
    private func turnOnTheReader(_ rig: Rig) async throws {
        rig.driver.screenReaderState = ScreenReaderState(
            installedService: ScreenReader.services[0], enabledServices: [ScreenReader.services[0]])
        await rig.model.refreshScreenReader()
        try #require(rig.model.session.reader.isOn)
    }

    /// Activates the key `name` of the open keys, once it is on screen.
    private func press(_ name: String, in rig: Rig) async throws {
        var key: NSObject?
        _ = await eventually {
            key = Self.labelledNodes(in: rig.controller.view).first { $0.accessibilityLabel == name }
            return key != nil
        }
        #expect(try #require(key, "no \(name) key").accessibilityActivate())
    }

    /// What the guest's display asked VoiceOver to move to, and whether a modal container was still up
    /// as it asked (the open keys are one, and VoiceOver goes nowhere outside it).
    @MainActor private final class Moves {
        var elements: [Any] = []
        var underModal: [Bool] = []
    }

    /// On a folding iPhone the side keys are what a person has under VoiceOver too. With Android's screen
    /// reader on, Back and Home put them back on Android's screen, as they did before: the keys close, the
    /// display takes VoiceOver's focus once, and nothing more is said.
    @Test(arguments: [(Pose.uprightBook, "Back"), (Pose.uprightFlat, "Home"), (Pose.turnedFlat, "Back")])
    func backAndHomeCloseTheKeysAndSendVoiceOverToAndroid(_ pose: Pose, _ name: String) async throws {
        let rig = try await Rig(pose, voiceOver: true, test: self)
        defer { rig.end() }
        let moves = Moves()
        var said: [String] = []
        rig.model.announcer = { text, _, _ in said.append(text) }
        rig.guest.voiceOverRunning = { true }
        rig.guest.postsScreenChange = { [weak rig] element in
            moves.elements.append(element)
            moves.underModal.append(
                rig.map { ScreenTree.nodes(in: $0.controller.view).contains { $0.accessibilityViewIsModal } } ?? true)
        }
        try await turnOnTheReader(rig)
        // The display takes VoiceOver's focus as it first appears.
        #expect(await eventually { moves.elements.count == 1 })
        rig.model.session.sideKeysOpen = true
        try await Task.sleep(for: .milliseconds(900))
        moves.elements.removeAll()
        moves.underModal.removeAll()
        said.removeAll()

        try await press(name, in: rig)
        #expect(await eventually { !rig.model.session.sideKeysOpen }, "\(pose): the keys stayed open")
        #expect(await eventually { !moves.elements.isEmpty }, "\(pose): VoiceOver was not moved")
        try await Task.sleep(for: .milliseconds(900))
        #expect(moves.elements.count == 1, "\(pose): VoiceOver was moved \(moves.elements.count) times")
        #expect((moves.elements.first as? NSObject)?.accessibilityLabel == ScreenReaderWords.displayLabel)
        #expect(moves.underModal == [false], "\(pose): the open keys still held VoiceOver")
        #expect(said.isEmpty, "\(pose): \(said)")
    }

    /// Without VoiceOver, or with Android's screen reader off, Back and Home leave the keys open.
    @Test(arguments: [(false, true), (true, false)])
    func backAndHomeLeaveTheKeysOpenWithoutBothReaders(voiceOver: Bool, readerOn: Bool) async throws {
        let rig = try await Rig(.uprightFlat, voiceOver: voiceOver, test: self)
        defer { rig.end() }
        if readerOn {
            try await turnOnTheReader(rig)
        } else {
            await rig.model.refreshScreenReader()
            rig.model.declineScreenReaderCard()
        }
        rig.model.session.sideKeysOpen = true
        try await Task.sleep(for: .milliseconds(900))
        for name in ["Back", "Home"] {
            try await press(name, in: rig)
            try await Task.sleep(for: .milliseconds(600))
            #expect(rig.model.session.sideKeysOpen, "\(name) closed the keys")
        }
    }

    /// No tip beside the closed keys while VoiceOver runs: its popover is a place VoiceOver would go to
    /// without being asked, and a `TipView` that appears counts as one of the tip's three showings. A
    /// folding iPhone keeps the edge keys under VoiceOver (a plain one has the key bar in their place).
    @Test(arguments: [Pose.uprightBook, .uprightFlat, .turnedFlat])
    func noTipShowsBesideTheClosedKeysWhileVoiceOverRuns(_ pose: Pose) async throws {
        let rig = try await Rig(pose, voiceOver: true, test: self)
        defer { rig.end() }
        try await turnOnTheReader(rig)
        let shown = { rig.lease.window.rootViewController?.presentedViewController != nil }
        // Longer than the tip takes to show where it does (`theTipAtAnUnfoldLetsATouchOnTheKeysThrough`).
        try await Task.sleep(for: .seconds(2))
        rig.controller.view.layoutIfNeeded()
        #expect(!shown(), "\(pose): the tip showed")
        #expect(rig.labelled().contains { $0.label == "Side keys" }, "\(pose): no closed keys")
        // Once VoiceOver goes off the tip may show again.
        rig.model.voiceOverRunning = { false }
        rig.model.voiceOverIsOn = false
        #expect(await eventually(shown), "\(pose): the tip did not come with VoiceOver off")
    }

    /// The closed side keys' element and where it is in the pose's window.
    private func closedKeys(_ rig: Rig) throws -> (node: NSObject, frame: CGRect) {
        rig.controller.view.layoutIfNeeded()
        let node = try #require(read(rig).first { $0.accessibilityLabel == "Side keys" }, "no closed keys")
        let screen = try #require(rig.holder.window?.screen)
        return (node, rig.holder.convert(node.accessibilityFrame, from: screen.coordinateSpace))
    }

    /// What VoiceOver finds under a finger at `point` of the pose's window.
    private func found(at point: CGPoint, in rig: Rig) -> NSObject? {
        rig.holder.accessibilityHitTest(point, event: nil) as? NSObject
    }

    /// While VoiceOver runs, the closed side keys of a folding display are the whole column at their edge, from the
    /// top of the screen to its bottom, so that a finger anywhere in it finds them, on whichever edge they are. With
    /// Android's screen reader on, its display has the room beside that column, which is all it had beside the keys'
    /// handle; without VoiceOver the keys are their handle alone.
    @Test(arguments: [Pose.uprightBook, .uprightFlat, .turnedFlat], [false, true])
    func underVoiceOverTheClosedKeysAreTheColumnAtTheirEdge(_ pose: Pose, readerOn: Bool) async throws {
        let rig = try await Rig(pose, voiceOver: true, test: self)
        defer { rig.end() }
        rig.guest.voiceOverRunning = { true }
        if readerOn { try await turnOnTheReader(rig) }
        try await Task.sleep(for: .milliseconds(900))
        let window = pose.reading.window
        let width = ClosedKeysPlacement.size.width
        // The display's hit test asks the window's own, which answers only inside the window the test runs in: the
        // points beside the column are asked where it has them.
        var besideAsked = 0

        func expectTheColumn(onTheLeft: Bool) throws {
            let column = CGRect(
                x: onTheLeft ? window.minX : window.maxX - width, y: window.minY, width: width, height: window.height)
            let keys = try closedKeys(rig)
            #expect(near(keys.frame, column), "\(pose): the keys are at \(keys.frame), not \(column)")
            for y in [window.minY + 4, window.midY, window.maxY - 4] {
                let here = CGPoint(x: column.midX, y: y)
                let touched = found(at: here, in: rig)
                #expect(
                    touched?.accessibilityLabel == "Side keys",
                    "\(pose): at \(here): \(touched?.accessibilityLabel ?? "nothing")")
                let beside = CGPoint(x: onTheLeft ? column.maxX + 4 : column.minX - 4, y: y)
                guard rig.lease.window.bounds.contains(rig.holder.convert(beside, to: nil)) else { continue }
                besideAsked += 1
                #expect(found(at: beside, in: rig) === rig.guestElement, "\(pose): at \(beside), beside the column")
            }
            let display = try #require(rig.labelledApartFromDisplay().display.first, "\(pose): no display").frame
            let room =
                readerOn
                ? CGRect(
                    x: onTheLeft ? width : window.minX, y: window.minY, width: window.width - width,
                    height: window.height)
                : window
            #expect(near(display, room), "\(pose): the display is at \(display), not \(room)")
        }
        try expectTheColumn(onTheLeft: false)

        let move = try #require(
            try closedKeys(rig).node.accessibilityCustomActions?.first { $0.name == "Move to the left edge" })
        _ = move.actionHandler?(move)
        try await Task.sleep(for: .milliseconds(900))
        try expectTheColumn(onTheLeft: true)

        // Without VoiceOver the keys are their handle, and the column is back with it.
        rig.model.voiceOverRunning = { false }
        rig.model.voiceOverIsOn = false
        rig.guest.voiceOverRunning = { false }
        try await Task.sleep(for: .milliseconds(900))
        let handle = try closedKeys(rig)
        #expect(
            abs(handle.frame.height - ClosedKeysPlacement.size.height) < 0.6 && abs(handle.frame.width - width) < 0.6,
            "\(pose): without VoiceOver the keys are at \(handle.frame)")
        rig.model.voiceOverRunning = { true }
        rig.model.voiceOverIsOn = true
        rig.guest.voiceOverRunning = { true }
        try await Task.sleep(for: .milliseconds(900))
        try expectTheColumn(onTheLeft: true)
        #expect(besideAsked > 0, "\(pose): no point beside the column was in the window")

        if readerOn {
            // A card over the column's height is still found where it is.
            rig.model.previewGraphicsNotice()
            try await Task.sleep(for: .milliseconds(900))
            let button = try #require(
                read(rig).first { $0.accessibilityLabel == GraphicsNotice.dismissLabel }, "\(pose): no button")
            let screen = try #require(rig.holder.window?.screen)
            let frame = rig.holder.convert(button.accessibilityFrame, from: screen.coordinateSpace)
            let touched = found(at: CGPoint(x: frame.midX, y: frame.midY), in: rig)
            #expect(
                touched?.accessibilityLabel == GraphicsNotice.dismissLabel,
                "\(pose): \(touched?.accessibilityLabel ?? "nothing")")
        }
    }

    // MARK: The other screens

    /// Welcome as `pose` lays it out, or as a display with no hinge does in
    /// the same window when `plain`: its column and its footer, and whether it
    /// is in a scroll view. Welcome is the view alone in a view the size of the
    /// pose, with the pose's safe area: the navigation stack Home puts it in
    /// lays out by the window the system has, which is not the pose's here, and
    /// its bar and strip are the captures'.
    private func welcome(
        on pose: Pose, plain: Bool = false, withProfiles: Bool = false
    ) async throws -> (column: CGRect, footer: CGRect, scrolls: Bool) {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let model = steadyModel()
        model.guest = nil
        if withProfiles {
            let folder = FileManager.default.temporaryDirectory
                .appendingPathComponent("welcome-\(UUID().uuidString)", isDirectory: true)
            let defaults = try #require(UserDefaults(suiteName: "welcome-\(UUID().uuidString)"))
            model.machines = VirtualMachineSwitcher(
                store: VirtualMachineStore(root: folder.appendingPathComponent("Guests", isDirectory: true)),
                choice: VirtualMachineChoice(defaults: defaults), inUse: nil, forget: { _ in true })
        }
        model.fold = plain ? nil : pose.reading
        let container = UIViewController()
        lease.window.rootViewController = container
        let holder = UIView(frame: pose.reading.window)
        container.view.addSubview(holder)
        let host = UIHostingController(rootView: WelcomeView().environment(model))
        container.addChild(host)
        host.view.frame = holder.bounds
        holder.addSubview(host.view)
        host.didMove(toParent: container)
        defer {
            host.willMove(toParent: nil)
            host.view.removeFromSuperview()
            host.removeFromParent()
            holder.removeFromSuperview()
        }
        // The window is the application's own, not the pose's: give the view
        // the pose's safe area, as the screen lays out in it.
        host.view.layoutIfNeeded()
        let window = pose.reading.window, safe = pose.reading.safeArea
        let have = host.view.safeAreaInsets, extra = host.additionalSafeAreaInsets
        host.additionalSafeAreaInsets = UIEdgeInsets(
            top: extra.top + safe.minY - window.minY - have.top,
            left: extra.left + safe.minX - window.minX - have.left,
            bottom: extra.bottom + window.maxY - safe.maxY - have.bottom,
            right: extra.right + window.maxX - safe.maxX - have.right)
        try await Task.sleep(for: .milliseconds(800))
        host.view.layoutIfNeeded()
        let elements = Self.labelled(in: host.view, relativeTo: holder)
        let shown = elements.filter {
            $0.label.contains("No virtual machine yet") || $0.label.contains("Set up virtual machine")
        }
        let column = try #require(shown.map(\.frame).reduce(nil as CGRect?) { $0?.union($1) ?? $1 }, "no Welcome")
        let footer = try #require(elements.first { $0.label.contains("free on this") }?.frame, "no footer")
        // An iPad app on a Mac has no accessibility element for a scroll indicator: there Welcome scrolls when a
        // scroll view holds it.
        func holdsScrollView(_ view: UIView) -> Bool {
            view is UIScrollView || view.subviews.contains(where: holdsScrollView)
        }
        let scrolls =
            ProcessInfo.processInfo.isiOSAppOnMac
            ? holdsScrollView(host.view) : elements.contains { $0.label.hasPrefix("Vertical scroll bar") }
        return (column, footer, scrolls)
    }

    /// Flat, Welcome is where it is on a display that does not fold, as on an
    /// iPad, in the same window; bent, it is on the half where the system puts
    /// its alerts, off the fold.
    @Test(arguments: Pose.allCases.filter(\.inner))
    func welcomeIsTheIPadsWhenFlatAndOnAHalfWhenBent(_ pose: Pose) async throws {
        let shown = try await welcome(on: pose)
        let band = try #require(pose.reading.division).frame
        if pose == .uprightFlat || pose == .turnedFlat {
            let expected = try await welcome(on: pose, plain: true)
            #expect(
                near(shown.column, expected.column),
                "\(pose): Welcome is at \(shown.column), not as with no hinge at \(expected.column)")
            #expect(
                near(shown.footer, expected.footer),
                "\(pose): the footer is at \(shown.footer), not as with no hinge at \(expected.footer)")
        } else {
            let card = try #require(FoldHalves(pose.reading)).card
            #expect(!shown.column.intersects(band), "\(pose): Welcome is on the fold at \(shown.column)")
            #expect(
                card.insetBy(dx: -1, dy: -1).contains(shown.column),
                "\(pose): Welcome \(shown.column) is not on \(card)")
        }
    }

    /// Welcome scrolls when taller than its place only while the device is
    /// bent, where a half can be shorter than the column (the end screen has
    /// the same modifier); flat and on the cover it is what a display with no
    /// hinge shows.
    @Test(arguments: Pose.allCases)
    func welcomeIsInAScrollViewOnlyWhileBent(_ pose: Pose) async throws {
        let shown = try await welcome(on: pose)
        #expect(shown.scrolls == pose.reading.pose.spreads, "\(pose): Welcome scrolls: \(shown.scrolls)")
        if pose == .uprightFlat {
            let plain = try await welcome(on: pose, plain: true)
            #expect(!plain.scrolls, "with no hinge Welcome scrolls")
        }
    }

    /// With profiles Welcome is in a scroll view in every pose, flat included: on the smallest iPhone
    /// their capsule and a card can make it taller than its place.
    @Test(arguments: Pose.allCases)
    func welcomeWithProfilesIsInAScrollViewInEveryPose(_ pose: Pose) async throws {
        let shown = try await welcome(on: pose, withProfiles: true)
        #expect(shown.scrolls, "\(pose): Welcome with the section does not scroll")
    }

    /// Home's Start, as a screen reads it: the bar's button (not Start in
    /// recovery), on `pose` or, when `plain`, on a display with no hinge. The
    /// rig is ended before it returns, for the window has one holder at a time.
    private func homeStart(on pose: Pose, plain: Bool = false) async throws -> CGRect {
        let rig = try await Rig(pose, phase: .home, withMachine: true, plain: plain, test: self)
        defer { rig.end() }
        return try #require(
            rig.labelled().first { $0.label == "Start" || $0.label.hasPrefix("Start and") },
            "no Start in \(rig.labelled())"
        ).frame
    }

    /// Flat, Home is the iPad's: no pages, so Start is the same bar it is
    /// with no hinge, at the foot of the display across the fold; bent, Start
    /// is at the foot of the first page and clear of the fold.
    @Test(arguments: Pose.allCases.filter(\.inner))
    func homeIsTheIPadsListWhenFlatAndTwoPagesWhenBent(_ pose: Pose) async throws {
        let start = try await homeStart(on: pose)
        let band = try #require(pose.reading.division).frame
        if pose == .uprightFlat || pose == .turnedFlat {
            let expected = try await homeStart(on: pose, plain: true)
            #expect(near(start, expected), "\(pose): Start is at \(start), not as with no hinge at \(expected)")
        } else {
            #expect(!start.intersects(band), "\(pose): Start is on the fold at \(start)")
            if pose == .uprightBook {
                #expect(start.maxX <= band.minX + 1, "\(pose): Start \(start) is not on the leading page")
            } else {
                #expect(start.maxY <= band.minY + 1, "\(pose): Start \(start) is not above the fold")
            }
        }
    }

    /// A popup of the app: what sits over a screen, and the screen it sits on.
    enum Popup: CaseIterable, CustomStringConvertible, Sendable {
        case boot, slowBoot, busy, lowSpace, end, stopped

        var description: String {
            switch self {
            case .boot: "boot"
            case .slowBoot: "boot with the slow-start notice"
            case .busy: "busy card"
            case .lowSpace: "low-space card"
            case .end: "end card"
            case .stopped: "stopped end card"
            }
        }

        var phase: Phase {
            switch self {
            case .boot, .slowBoot: .booting(.normal)
            case .end, .stopped: .failed
            case .busy, .lowSpace: .home
            }
        }

        /// What the model shows over `phase`.
        @MainActor func show(on model: AppModel) {
            switch self {
            case .busy:
                model.busy = BusyState(title: "Erasing virtual machine", detail: "Deleting everything.", progress: 0.65)
            case .lowSpace:
                model.spacePause = SpacePause(freeBytes: 820 * Limits.bytesPerMiB, stage: .notPaused)
            case .slowBoot:
                // A start that has run 3 minutes 17 seconds, by the model's own clock.
                let now = model.clock()
                model.slowStart.begin(at: now - 197)
                _ = model.slowStart.update(at: now)
            case .stopped:
                model.runEnd = RunEnd(result: -5, stoppedByUser: true)
            case .boot, .end:
                break
            }
        }

        /// Words of the popup, whose frames stand for it.
        var words: [String] {
            switch self {
            case .boot: ["Linux kernel", "System image", "Storage", "Startup"]
            // The notice itself: the steps beneath it may need scrolling in a half shorter than the
            // card, as in the standing pose's upper half, and a scrolled-off step is still a frame.
            case .slowBoot: ["Starting is taking longer than usual", "Stop"]
            case .busy: ["Erasing virtual machine", "65%", "Deleting everything."]
            case .lowSpace: [SpacePauseWords.title(SpacePause(freeBytes: 820 * Limits.bytesPerMiB, stage: .notPaused))]
            case .end: ["The virtual machine stopped unexpectedly"]
            case .stopped: ["You stopped the virtual machine"]
            }
        }
    }

    /// The frame of `popup` on `pose`, or on a display that reports no hinge
    /// when `plain`: the union of what its words name, and the space the root
    /// is given. The space is the pose's safe area on a display as large as
    /// the pose; a smaller window cannot give the root less than its own safe
    /// area.
    private func frame(of popup: Popup, on pose: Pose, plain: Bool = false) async throws -> (
        frame: CGRect, space: CGRect
    ) {
        let rig = try await Rig(pose, phase: popup.phase, plain: plain, test: self)
        defer { rig.end() }
        popup.show(on: rig.model)
        try await Task.sleep(for: .milliseconds(900))
        rig.controller.view.layoutIfNeeded()
        let shown = rig.labelled().filter { element in popup.words.contains { element.label.contains($0) } }
        let frame = try #require(
            shown.map(\.frame).reduce(nil as CGRect?) { $0?.union($1) ?? $1 },
            "\(pose): no \(popup) in \(rig.labelled())")
        return (frame, rig.controller.view.bounds.inset(by: rig.controller.view.safeAreaInsets))
    }

    /// Flat, every popup is where it is on a display that does not fold, as on
    /// an iPad, in the same window; bent, it keeps to a half, the boot of a
    /// standing device to the upper one.
    @Test(arguments: Pose.allCases.filter(\.inner), Popup.allCases)
    func everyPopupIsTheIPadsWhenFlatAndKeepsToAHalfWhenBent(_ pose: Pose, _ popup: Popup) async throws {
        let band = try #require(pose.reading.division).frame
        let (shown, _) = try await frame(of: popup, on: pose)
        if pose == .uprightFlat || pose == .turnedFlat {
            let (plain, _) = try await frame(of: popup, on: pose, plain: true)
            #expect(near(shown, plain), "\(pose): the \(popup) is at \(shown), not as with no hinge at \(plain)")
        } else {
            let halves = try #require(FoldHalves(pose.reading))
            let place = (popup == .boot || popup == .slowBoot) && pose == .turnedBook ? halves.first : halves.card
            #expect(!shown.intersects(band), "\(pose): the \(popup) is on the fold at \(shown)")
            #expect(place.insetBy(dx: -1, dy: -1).contains(shown), "\(pose): the \(popup) \(shown) is not on \(place)")
        }
    }

    /// A card is kept to its place by the space it is given, not by the
    /// window: in a sheet that is only the leading half wide, the Send
    /// feedback's busy card must not be padded away, and in a sheet the
    /// system centres on a flat display it is centred in the sheet.
    @Test(arguments: [
        (pose: Pose.uprightBook, sheet: CGRect(x: 0, y: 0, width: 455.5, height: 500)),
        (pose: Pose.uprightFlat, sheet: CGRect(x: 150, y: 0, width: 651, height: 500)),
        (pose: Pose.turnedFlat, sheet: CGRect(x: 60, y: 200, width: 549, height: 600)),
    ])
    func aCardInASheetsOwnFrameIsNotPaddedAwayByTheWindowsHalves(_ test: (pose: Pose, sheet: CGRect)) async throws {
        let model = steadyModel()
        model.fold = test.pose.reading
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let host = UIHostingController(rootView: Text("Sending").onCardHalf().environment(model))
        // The window is the application's own, and its safe area is not the
        // sheet's: the sheet takes none.
        host.safeAreaRegions = []
        container.addChild(host)
        let holder = UIView(frame: test.pose.reading.window)
        container.view.addSubview(holder)
        host.view.frame = test.sheet
        holder.addSubview(host.view)
        host.didMove(toParent: container)
        try await Task.sleep(for: .milliseconds(700))
        host.view.layoutIfNeeded()
        let text = try #require(
            Self.labelled(in: host.view, relativeTo: holder).first { $0.label == "Sending" }, "no card")
        #expect(text.frame.width > 40, "the card collapsed to \(text.frame)")
        #expect(host.view.frame.insetBy(dx: -1, dy: -1).contains(text.frame), "the card is at \(text.frame)")
        if test.pose != .uprightBook {
            #expect(
                abs(text.frame.midX - test.sheet.midX) < 1,
                "\(test.pose): the card \(text.frame) is not centred in the sheet")
        }
        host.willMove(toParent: nil)
        host.view.removeFromSuperview()
        host.removeFromParent()
        holder.removeFromSuperview()
    }

    /// A card taller than its place is centred on it where nothing places it
    /// by a hinge (a display with none, the cover and a flat inner display),
    /// as it always was, and overflows from the top of the half it keeps to
    /// only while the device is bent, where it is the first thing read.
    @Test(arguments: [Pose?.none, .cover, .uprightFlat, .turnedFlat, .turnedBook])
    func aCardTallerThanItsPlaceIsCentredOnItExceptOnABentHalf(_ pose: Pose?) async throws {
        final class Frame: @unchecked Sendable { var rect = CGRect.zero }
        let seen = Frame()
        let model = steadyModel()
        model.fold = pose?.reading
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let tall = Color.red.frame(width: 200, height: 900)
            .onGeometryChange(for: CGRect.self) {
                $0.frame(in: .global)
            } action: {
                seen.rect = $0
            }
        let host = UIHostingController(rootView: tall.onCardHalf().environment(model))
        host.safeAreaRegions = []
        container.addChild(host)
        let holder = UIView(frame: CGRect(x: 0, y: 0, width: 400, height: 500))
        container.view.addSubview(holder)
        host.view.frame = holder.bounds
        holder.addSubview(host.view)
        host.didMove(toParent: container)
        defer {
            host.willMove(toParent: nil)
            host.view.removeFromSuperview()
            host.removeFromParent()
            holder.removeFromSuperview()
        }
        try await Task.sleep(for: .milliseconds(700))
        host.view.layoutIfNeeded()
        let card = seen.rect
        let name = pose.map(String.init(describing:)) ?? "no hinge"
        #expect(card.height > 880, "\(name): the card is \(card)")
        if let pose, pose == .turnedBook {
            // A bent half: the overflow goes off the bottom, the top stays at
            // the half's.
            let top = try #require(FoldHalves(pose.reading)).insets(for: .card, in: holder.bounds).top
            #expect(abs(card.minY - top) < 1, "\(name): the card \(card) does not start at the half's top, \(top)")
        } else {
            // Centred on the space: with no hinge, on the cover and flat.
            #expect(
                abs(card.midY - holder.bounds.midY) < 1, "\(name): the card \(card) is not centred on \(holder.bounds)")
        }
    }

    /// Turning the display with a sheet open leaves the sheet's content as it
    /// is: a sheet decides its presentation once, when it is presented.
    @Test(arguments: [(from: Pose.uprightBook, to: Pose.turnedFlat), (from: Pose.turnedBook, to: Pose.uprightFlat)])
    func turningTheDisplayWithASheetOpenKeepsItsContent(_ turn: (from: Pose, to: Pose)) async throws {
        let model = steadyModel()
        model.fold = turn.from.reading
        let counter = SheetProbe.Counter()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let host = UIHostingController(rootView: SheetProbe(model: model, counter: counter))
        lease.window.rootViewController = host
        #expect(await eventually { counter.appeared == 1 }, "the sheet did not appear")
        let token = counter.tokens.first
        model.fold = turn.to.reading
        try await Task.sleep(for: .milliseconds(900))
        model.fold = turn.from.reading
        try await Task.sleep(for: .milliseconds(900))
        #expect(counter.appeared == 1, "\(turn): the sheet's content was built \(counter.appeared) times")
        #expect(counter.disappeared == 0, "\(turn): the sheet's content went away")
        #expect(counter.tokens.count == 1 && counter.tokens.first == token, "\(turn): the sheet's state was lost")
        host.dismiss(animated: false)
        #expect(await eventually { host.presentedViewController == nil })
        lease.window.rootViewController = nil
    }

    /// A sheet is kept below the fold only while the device stands bent; flat,
    /// it is the system's, as on an iPad.
    @Test(arguments: Pose.keepingSheetHeights([.turnedBook, .turnedFlat, .uprightFlat]))
    func aSheetRisesToTheFoldOnlyWhileTheDeviceStandsBent(_ pose: Pose) async throws {
        let model = steadyModel()
        model.fold = pose.reading
        let counter = SheetProbe.Counter()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let host = UIHostingController(rootView: SheetProbe(model: model, counter: counter))
        lease.window.rootViewController = host
        #expect(await eventually { counter.appeared == 1 }, "the sheet did not appear")
        let detents = host.presentedViewController?.sheetPresentationController?.detents ?? []
        if pose == .turnedBook {
            #expect(
                !detents.isEmpty && !detents.contains { $0.identifier == .large }, "\(pose): the detents are \(detents)"
            )
        } else {
            #expect(detents.allSatisfy { $0.identifier == .large }, "\(pose): the detents are \(detents)")
        }
        host.dismiss(animated: false)
        #expect(await eventually { host.presentedViewController == nil })
        lease.window.rootViewController = nil
    }

    /// A sheet with a counter of how many times its content was built and a
    /// piece of state that stands for what the person typed.
    struct SheetProbe: View {
        @MainActor final class Counter {
            var appeared = 0
            var disappeared = 0
            var tokens: Set<UUID> = []
        }

        let model: AppModel
        let counter: Counter
        @State private var presented = true

        var body: some View {
            Color.clear.sheet(isPresented: $presented) {
                Content(counter: counter).foldSheet(model)
            }
        }

        struct Content: View {
            let counter: Counter
            @State private var typed = UUID()

            var body: some View {
                Text("typed")
                    .onAppear {
                        counter.appeared += 1
                        counter.tokens.insert(typed)
                    }
                    .onDisappear { counter.disappeared += 1 }
            }
        }
    }

    // MARK: The file browser

    private static let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 40_000_000_000)

    /// A model whose guest is running with its storage up, and a browser in
    /// `Download`.
    private func browsing() async -> (AppModel, FileBrowserModel) {
        let host = Self.host
        let system = SystemInfo(
            version: "17", release: "r2", kernel: "Linux 6.18", architecture: "arm64, 4 KiB pages", appVersion: "1")
        let model = AppModel(
            guest: Guest.fresh(on: host), host: host, system: system, capabilities: .device, createRequirementBytes: 1)
        let driver = StubDriver(plan: .normal)
        driver.storage = true
        model.driver = driver
        model.refreshPlan()
        let download = GuestPath.child("Download", of: GuestPath.root)
        let backend = FileBrowserModelTests.ScriptedBackend()
        backend.folders[download] = [
            GuestFile(path: GuestPath.child("Trip.jpg", of: download), isFolder: false, size: 4_000_000, modified: .now)
        ]
        let browser = FileBrowserModel(backend: backend, center: NotificationCenter())
        model.fileBrowser = browser
        model.start(.normal)
        model.finishBoot(.normal)
        await model.refreshStorage()
        browser.route = [FolderRoute(path: GuestPath.root), FolderRoute(path: download)]
        await browser.load(download)
        return (model, browser)
    }

    /// On the cover Import is a round button of the toolbar, and the bar at
    /// the foot has the trail alone until something is selected; in every
    /// other pose, and on a display that does not fold, it is the labelled
    /// button in the bar and the toolbar has none.
    /// A nil pose is a display that reports no hinge.
    @Test(arguments: [Pose?.none] + Pose.allCases.map { Pose?.some($0) })
    func importIsARoundToolbarButtonOnTheCoverAndLabelledInTheBarElsewhere(_ pose: Pose?) async throws {
        let (model, browser) = await browsing()
        model.fold = pose?.reading
        let window = (pose ?? .uprightFlat).reading.window
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let container = UIViewController()
        lease.window.rootViewController = container
        let download = GuestPath.child("Download", of: GuestPath.root)
        func present<Root: View>(_ root: Root) async throws -> ([String], () -> Void) {
            let host = UIHostingController(rootView: root.environment(model))
            container.addChild(host)
            host.view.frame = window
            container.view.addSubview(host.view)
            host.didMove(toParent: container)
            try await Task.sleep(for: .milliseconds(900))
            host.view.layoutIfNeeded()
            return (
                Self.allLabels(in: host.view),
                {
                    host.willMove(toParent: nil)
                    host.view.removeFromSuperview()
                    host.removeFromParent()
                }
            )
        }
        let importLabel = "Import"
        let cover = pose == .cover
        let pose = pose.map { "\($0)" } ?? "no hinge"
        // The toolbar.
        let (page, removePage) = try await present(
            NavigationStack {
                FolderPage(browser: browser, route: FolderRoute(path: download), close: {})
            })
        #expect(page.contains(importLabel) == cover, "\(pose): the page's labels are \(page)")
        removePage()
        // The bar.
        let (bar, removeBar) = try await present(FilesBar(browser: browser, usable: true, bottomInset: 0))
        #expect(bar.contains(importLabel) == !cover, "\(pose): the bar's labels are \(bar)")
        #expect(!bar.contains("Export"), "\(pose): nothing is selected: \(bar)")
        removeBar()
        // Something selected: Export replaces Import, and stays in the bar.
        let file = try #require(
            browser.entries(in: download).first(where: { !$0.isFolder }), "the folder has no file to select")
        browser.selection = [file]
        let (selected, removeSelected) = try await present(FilesBar(browser: browser, usable: true, bottomInset: 0))
        #expect(selected.contains("Export"), "\(pose): with a selection the bar's labels are \(selected)")
        #expect(!selected.contains(importLabel), "\(pose): with a selection the bar's labels are \(selected)")
        removeSelected()
        browser.selection = []
    }

    // MARK: The notices

    /// The notices hang from the top of the pose's HUD: the camera notice's
    /// words and its button inside the HUD, inside the window, and clear of the
    /// fold while the screen is bent.
    @Test(arguments: Pose.allCases)
    func aNoticeIsInTheHudOfEveryPose(_ pose: Pose) async throws {
        let rig = try await Rig(pose, test: self)
        defer { rig.end() }
        let plan = try #require(rig.model.sessionPlan, "\(pose): no plan")
        rig.model.cameraAccess = .notDetermined
        var parts: (title: CGRect, detail: CGRect, dismiss: CGRect)?
        _ = await eventually {
            // The loader keeps one camera state handler, the newest model's, so run after the camera
            // suites in one process a state an earlier suite's runtime is still delivering reaches
            // this model as `idle` and takes the notice away. Every read raises it again (one model
            // serves the application's process: only a run of many models meets this).
            rig.model.cameraCaptureChanged(.blockedInUse)
            rig.controller.view.layoutIfNeeded()
            let labelled = rig.labelled()
            guard let title = labelled.first(where: { $0.label == CameraWords.offTitle })?.frame,
                let detail = labelled.first(where: { $0.label == CameraWords.offDetail })?.frame,
                let dismiss = labelled.first(where: { $0.label == NetworkWords.dismissLabel })?.frame
            else { return false }
            parts = (title, detail, dismiss)
            return true
        }
        let found = try #require(
            parts, "\(pose): the notice was not found: is application accessibility on in this Simulator?")
        let frame = found.title.union(found.detail).union(found.dismiss)
        #expect(
            plan.hud.insetBy(dx: -0.5, dy: -0.5).contains(frame), "\(pose): \(frame) is not in the HUD \(plan.hud)")
        #expect(pose.reading.window.contains(frame), "\(pose): \(frame) is not in the window")
        if let division = pose.reading.division, division.isActive {
            #expect(!frame.intersects(division.frame), "\(pose): \(frame) is on the fold \(division.frame)")
        }
    }

    // MARK: A start at launch on the folding display

    /// Whether the hinge has reported, which the scene's readers are asked for.
    @MainActor
    private final class Hinge {
        var reported = false
        /// The screen reader's reading agrees with itself once the hinge has reported (the corner probe has measured
        /// the window's size); before, a reading with the fold in it does not.
        var settled = true
    }

    /// The scene as a start at launch finds it on the turned inner display under Whole screen, a release that takes
    /// the shape at boot, the scene's first reading made and the hinge not yet reported: until it has, the fold
    /// reader gives none and the screen reader the plain phone's reading at launch, after it the pose's own.
    private func launchRig(hinge: Hinge, hingeReportBound: Duration) async throws -> Rig {
        let rig = try await Rig(
            .turnedFlat, phase: .home, withMachine: true, plain: true, whole: true, release: .helperBeforeAnswer,
            test: self)
        let model = rig.model
        rig.controller.foldReader.stub = { hinge.reported ? Pose.turnedFlat.reading : nil }
        rig.controller.screenReader.stub = {
            guard hinge.reported else { return ScreenFixtures.innerTurnedBeforeTheHinge() }
            return hinge.settled ? ScreenFixtures.innerTurned() : ScreenFixtures.innerTurnedUnsettled()
        }
        rig.driver.plan = .normal
        model.refreshPlan()
        model.screenArea = .whole
        model.releaseTakesEdgesAtBoot = true
        model.sceneReadingBound = .milliseconds(100)
        model.hingeReportBound = hingeReportBound
        rig.sceneDidChange()
        _ = await eventually { model.screen == ScreenFixtures.innerTurnedBeforeTheHinge() }
        return rig
    }

    /// A start made as the app launches decides the boot's shape before the hinge has reported on a folding iPhone,
    /// from a reading whose pose is plain. It waits for the hinge, so that the shape Android is told at boot is the
    /// one the display needs at the launch, and the guest is whole from its first frame.
    @Test func aStartAtLaunchOnTheTurnedInnerDisplayWaitsForTheHingeAndBootsToldItsShape() async throws {
        let hinge = Hinge()
        let rig = try await launchRig(hinge: hinge, hingeReportBound: .seconds(10))
        defer { rig.end() }
        let model = rig.model
        #expect(model.fold == nil && model.edgesNeed != nil, "the scene is read and the hinge has not reported")
        #expect(model.edgesBootAwaitsScene(for: .normal), "the reading is of a folding phone with no hinge")
        let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
        // The hinge reports 200 ms into the start.
        let reports = Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(200))
            hinge.reported = true
            rig.controller.foldReader.hingeDidChange?()
        }
        try await Task.sleep(for: .milliseconds(100))
        #expect(
            rig.driver.begun.isEmpty && model.edgesLink.held == nil,
            "the start holds its shape until the hinge has reported")
        await started.value
        await reports.value
        #expect(hinge.reported && model.fold == Pose.turnedFlat.reading, "the start began with the hinge's reading")
        #expect(rig.driver.begun.count == 1)
        let need = try #require(model.edgesNeed)
        #expect(
            model.edgesLink.outcome == .boot && model.edgesLink.held == need.payload, "the shape held is the fold body")
        // Under Whole screen the inner display takes Extend to bottom's area: it has no housing to tell.
        #expect(model.edgesBootToldAtStart && model.guestAreaKind == .bottom)
        // The launch makes the kernel argument from it, for the display the guest is laid out at.
        let layout = try #require(need.layout)
        let size = try #require(
            GuestDisplayLayout(scale: model.resolution, points: layout.guest.size, nativeScale: model.screenNativeScale)
        )
        let told = try #require(
            model.edgesBootTelling(width: size.width, height: size.height), "the boot is told the shape")
        #expect(told.payload == need.payload)
        // The guest is the whole display from its first frame.
        model.phase = .running(.normal)
        var first: CGRect?
        let end = ContinuousClock.now + .seconds(10)
        while first == nil, ContinuousClock.now < end {
            rig.controller.view.layoutIfNeeded()
            if let display = descendants(of: rig.controller.view).compactMap({ $0 as? GuestMetalView }).first,
                display.bounds.width > 0
            {
                first = display.convert(display.bounds, to: rig.holder)
            }
            try await Task.sleep(for: .milliseconds(5))
        }
        let frame = try #require(first, "the guest's display did not appear")
        #expect(near(frame, Pose.turnedFlat.guest(whole: true)), "the guest's first frame is at \(frame)")
    }

    /// A hinge that reports late, past the scene's bound, with a reading that has not settled yet (the corner probe
    /// still has the old window's size) is waited for: the start goes on under the hinge's bound and is made from the
    /// settled reading, so Android is told the shape the display needs.
    @Test func aHingeThatReportsLateWithAnUnsettledReadingStillBootsToldTheSettledShape() async throws {
        let hinge = Hinge()
        let rig = try await launchRig(hinge: hinge, hingeReportBound: .seconds(10))
        defer { rig.end() }
        let model = rig.model
        let started = Task { @MainActor in await model.startAfterSceneReading(.normal) }
        let reports = Task { @MainActor in
            try? await Task.sleep(for: .milliseconds(600))
            hinge.settled = false
            hinge.reported = true
            rig.controller.foldReader.hingeDidChange?()
            try? await Task.sleep(for: .milliseconds(100))
            hinge.settled = true
            rig.controller.foldReader.hingeDidChange?()
        }
        try await Task.sleep(for: .milliseconds(650))
        #expect(rig.driver.begun.isEmpty && model.edgesLink.held == nil, "the start waits for the settled reading")
        await started.value
        await reports.value
        #expect(rig.driver.begun.count == 1)
        let need = try #require(model.edgesNeed, "the reading settled")
        #expect(
            model.edgesLink.outcome == .boot && model.edgesLink.held == need.payload,
            "the shape held is the settled one")
        let layout = try #require(need.layout)
        let size = try #require(
            GuestDisplayLayout(scale: model.resolution, points: layout.guest.size, nativeScale: model.screenNativeScale)
        )
        #expect(model.edgesBootTelling(width: size.width, height: size.height) != nil, "the boot is told the shape")
    }

    /// A hinge that never reports holds a start at launch no longer than the bound: it then begins as it did
    /// before, from the reading it has.
    @Test func aStartAtLaunchWhoseHingeNeverReportsStartsAsBeforeWhenTheBoundPasses() async throws {
        let hinge = Hinge()
        let bound = Duration.milliseconds(400)
        let rig = try await launchRig(hinge: hinge, hingeReportBound: bound)
        defer { rig.end() }
        let model = rig.model
        let reading = try #require(model.edgesNeed)
        let began = ContinuousClock.now
        await model.startAfterSceneReading(.normal)
        let waited = ContinuousClock.now - began
        #expect(waited >= bound, "the start waited \(waited) for a hinge that was not coming")
        #expect(waited < bound + .seconds(2), "the start is not held beyond the bound: \(waited)")
        #expect(rig.driver.begun.count == 1)
        #expect(!hinge.reported && model.fold == nil)
        #expect(
            model.edgesLink.outcome == .boot && model.edgesLink.held == reading.payload,
            "the start is made from the reading it has, as it was before the wait")
    }
}

/// The Simulator's own display, in the pose the harness put it in
/// (`TEST_RUNNER_ANDARIUM_FOLD_POSE`: `cover`, `upright-book`, `upright-flat`,
/// `turned-book`, `turned-flat`). Without the variable the suite checks
/// nothing, so the ordinary runs on other devices pass.
@MainActor
@Suite(.serialized)
struct TheRealDisplay {
    private var expected: FoldSessionHostingTests.Pose? {
        switch ProcessInfo.processInfo.environment["ANDARIUM_FOLD_POSE"] {
        case "cover": .cover
        case "upright-book": .uprightBook
        case "upright-flat": .uprightFlat
        case "turned-book": .turnedBook
        case "turned-flat": .turnedFlat
        default: nil
        }
    }

    private func descendants(of view: UIView) -> [UIView] {
        view.subviews + view.subviews.flatMap { descendants(of: $0) }
    }

    /// Ends the session and lets the root lay out once, so that it hands the
    /// window back as the application left it (a running session paints the
    /// window black) before the next test takes it.
    private func endSession(of model: AppModel, _ controller: UIViewController) {
        model.phase = .home
        controller.view.setNeedsLayout()
        controller.view.layoutIfNeeded()
    }

    @Test func theSceneReadsAsTheExpectedPoseAndTheGuestFollowsThePlan() async throws {
        guard let pose = expected else { return }
        let entry = AppEntry.fromArguments()
        let model = steadyModel(entry)
        model.launchApplied = true
        model.screenArea = .bottom
        model.driver = StubDriver(plan: nil)
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = AndariumHostingController(rootView: RootView(entry: entry).environment(model), model: model)
        lease.window.rootViewController = controller
        defer { endSession(of: model, controller) }
        model.phase = .running(.normal)
        let deadline = ContinuousClock.now + .seconds(20)
        while model.sessionPlan == nil, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(50)) }
        try await Task.sleep(for: .milliseconds(600))
        controller.view.layoutIfNeeded()
        // The pose the system reports, and the plan the design gives it.
        #expect(model.foldPose == pose.foldPose, "the scene reads as \(model.foldPose)")
        let plan = try #require(model.sessionPlan)
        #expect(plan.guest == pose.guest(whole: true), "the plan's guest is \(plan.guest)")
        // The guest's display is there.
        var display: GuestMetalView?
        let end = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < end {
            controller.view.layoutIfNeeded()
            display = descendants(of: controller.view).compactMap { $0 as? GuestMetalView }.first
            if let display, display.bounds.width > 0 { break }
            try await Task.sleep(for: .milliseconds(50))
        }
        let shown = try #require(display)
        // The guest's display is where the plan puts it, with the switch on and then off.
        for whole in [true, false] {
            model.screenArea = whole ? .bottom : .safeArea
            let want = pose.guest(whole: whole)
            var frame = CGRect.zero
            let arrived = ContinuousClock.now + .seconds(10)
            while ContinuousClock.now < arrived {
                controller.view.layoutIfNeeded()
                frame = shown.convert(shown.bounds, to: lease.window)
                if abs(frame.width - want.width) < 0.6 && abs(frame.height - want.height) < 0.6 { break }
                try await Task.sleep(for: .milliseconds(50))
            }
            #expect(
                model.sessionPlan?.guest == want,
                "whole \(whole): the plan's guest is \(String(describing: model.sessionPlan?.guest))")
            #expect(
                abs(frame.minX - want.minX) < 0.6 && abs(frame.minY - want.minY) < 0.6
                    && abs(frame.width - want.width) < 0.6 && abs(frame.height - want.height) < 0.6,
                "whole \(whole): the display is at \(frame)")
        }
        // The rotation rule.
        let phone = UIDevice.current.userInterfaceIdiom == .phone
        let rotates = !phone || pose.inner
        #expect(model.hostDrivesGuestRotation == rotates)
        #expect(controller.supportedInterfaceOrientations == (rotates ? .all : .portrait))
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// The guest's display takes more than the safe area, and Android is told the
// parts of it the screen does not show: the strip the home indicator keeps and
// the rounded corners the guest meets (option 2, "Extend to bottom"), and with
// them the sensor housing (option 3, "Whole screen"). Every decision here is a
// pure function of what the system reports (`ScreenReading`) and the option in
// force (`ScreenArea.inForce`); the application reads it and hands the shape to
// the helper in the image (`EdgesProtocol`, `EdgesLink`).

/// What the system says of the scene's window, in the window's own coordinates,
/// in points.
public struct ScreenReading: Equatable, Sendable {
    /// The kind of device the scene is on. A Mac and a Vision Pro run the
    /// application as an iPad app, with neither a housing nor an indicator
    /// to gain from.
    public enum Device: Equatable, Sendable {
        case phone, pad, mac, vision
    }

    /// The radii of the window's four corners.
    public struct Corners: Equatable, Sendable {
        public var topLeft: CGFloat
        public var topRight: CGFloat
        public var bottomLeft: CGFloat
        public var bottomRight: CGFloat

        public init(topLeft: CGFloat = 0, topRight: CGFloat = 0, bottomLeft: CGFloat = 0, bottomRight: CGFloat = 0) {
            self.topLeft = topLeft
            self.topRight = topRight
            self.bottomLeft = bottomLeft
            self.bottomRight = bottomRight
        }

        public static func uniform(_ radius: CGFloat) -> Corners {
            Corners(topLeft: radius, topRight: radius, bottomLeft: radius, bottomRight: radius)
        }
    }

    public var device: Device
    /// The scene's window.
    public var window: CGRect
    /// The safe area the session has: the status bar hidden, the home
    /// indicator's strip and the sensor housing kept.
    public var safeArea: CGRect
    /// The active occlusion regions (`reservedRegions(kind: .occlusion)`),
    /// where the system reports them (iOS 27.1 and later); empty elsewhere.
    public var occlusions: [CGRect]
    /// The radii a probe view of the window's size reports
    /// (`effectiveRadius`), and the size it laid out at; nil until it has
    /// laid out.
    public var corners: Corners?
    public var cornersWindow: CGSize?
    /// The model identifier (`HousingTable.model()`), nil where unknown.
    public var model: String?
    /// `UIScreen.nativeScale`, which keeps the housing table right under
    /// Display Zoom.
    public var nativeScale: Double
    /// The scene covers the whole screen, not a window of it.
    public var fillsScreen: Bool
    /// What the system says of a folding display, nil elsewhere.
    public var fold: FoldReading?

    public init(
        device: Device, window: CGRect, safeArea: CGRect, occlusions: [CGRect] = [], corners: Corners? = nil,
        cornersWindow: CGSize? = nil, model: String? = nil, nativeScale: Double = 3, fillsScreen: Bool = true,
        fold: FoldReading? = nil
    ) {
        self.device = device
        self.window = window
        self.safeArea = safeArea
        self.occlusions = occlusions
        self.corners = corners
        self.cornersWindow = cornersWindow
        self.model = model
        self.nativeScale = nativeScale
        self.fillsScreen = fillsScreen
        self.fold = fold
    }

    /// The readings agree: the corner probe has laid out at the window's size
    /// and a folding display's reading is of the same window. Across a fold
    /// or a turn of the inner display the window changes first and the rest
    /// follows, each moment giving another shape; only an agreeing reading
    /// is one.
    public var isSettled: Bool {
        guard corners != nil, let cornersWindow, cornersWindow == window.size else { return false }
        if let fold { return fold.window == window }
        return true
    }

    public var pose: FoldPose { fold?.pose ?? .plain }

    /// What the display has to show of the choices of Home's "Screen area":
    /// an iPhone and the folding phone's cover have a housing; an iPad and the
    /// folding phone's inner display have none. A display that is not offered
    /// the option (a Mac, a Vision Pro, an iPhone with a home button) counts as
    /// having none, so that the whole screen, which needs a housing to tell,
    /// never becomes the option in force there.
    public var areaDisplay: ScreenAreaDisplay {
        device == .phone && !pose.isInner && GuestEdges.isOffered(self) ? .withHousing : .withoutHousing
    }
}

/// A shape Android is told, in points of the guest's display at its rotation
/// 0, which are Android's dp (the guest's density is 160 dpi to a point of
/// scale).
public struct EdgesShape: Equatable, Sendable {
    public struct Top: Equatable, Sendable {
        public var anchor: EdgesBody.Anchor
        public var x: CGFloat
        public var y: CGFloat
        public var width: CGFloat
        public var height: CGFloat

        public init(anchor: EdgesBody.Anchor = .centre, x: CGFloat, y: CGFloat, width: CGFloat, height: CGFloat) {
            self.anchor = anchor
            self.x = x
            self.y = y
            self.width = width
            self.height = height
        }

        /// The piece as a rectangle in the coordinates of `window`: a centred
        /// piece from the window's centre, an anchored one from the edge it
        /// names, its near side `x` from it and the piece running to it.
        public func frame(in window: CGRect) -> CGRect {
            let minX: CGFloat
            switch anchor {
            case .centre: minX = window.midX + x - width / 2
            case .left: minX = window.minX + x
            case .right: minX = window.maxX - x - width
            }
            return CGRect(x: minX, y: window.minY + y, width: width, height: height)
        }
    }

    public struct Band: Equatable, Sendable {
        public var width: CGFloat
        public var height: CGFloat

        public init(width: CGFloat, height: CGFloat) {
            self.width = width
            self.height = height
        }
    }

    public var top: Top?
    public var band: Band?
    public var topRadius: CGFloat
    public var bottomRadius: CGFloat
    /// The status bar's padding comes from the larger of the two radii, not the
    /// top one: option 2 tells no piece, and held sideways the status bar ends
    /// at the strip's corner.
    public var paddedByLargerRadius: Bool

    public init(
        top: Top? = nil, band: Band? = nil, topRadius: CGFloat = 0, bottomRadius: CGFloat = 0,
        paddedByLargerRadius: Bool = false
    ) {
        self.top = top
        self.band = band
        self.topRadius = topRadius
        self.bottomRadius = bottomRadius
        self.paddedByLargerRadius = paddedByLargerRadius
    }

    /// The body for a guest display of `pixelsPerPoint` guest pixels to a
    /// point: each length rounded to the nearest whole pixel, a piece or a
    /// band at least a pixel, and the padding in pixels: from the top radius,
    /// or from the larger radius where `paddedByLargerRadius`. A length that
    /// is not a finite number is nothing.
    public func body(pixelsPerPoint scale: Double) -> EdgesBody {
        func pixels(_ value: CGFloat) -> Int {
            let scaled = (Double(value) * scale).rounded()
            return scaled.isFinite && abs(scaled) < 1e9 ? Int(scaled) : 0
        }
        func atLeastOne(_ value: CGFloat) -> Int { max(1, pixels(value)) }
        let top = top.map {
            EdgesBody.Top(
                anchor: $0.anchor, x: pixels($0.x), y: pixels($0.y), width: atLeastOne($0.width), height: atLeastOne($0.height))
        }
        let band = band.map { EdgesBody.Band(width: atLeastOne($0.width), height: atLeastOne($0.height)) }
        let rt = pixels(topRadius)
        let rb = pixels(bottomRadius)
        return EdgesBody(
            top: top, band: band, topRadius: rt, bottomRadius: rb,
            padding: EdgesBody.padding(forTopRadius: paddedByLargerRadius ? max(rt, rb) : rt))
    }

    /// This shape, with each radius that differs from `previous` by less than
    /// `GuestEdges.minimumRadiusChange` kept as it was: a probe's reading
    /// that moves by a point sends nothing.
    public func settled(from previous: EdgesShape?) -> EdgesShape {
        guard let previous else { return self }
        var shape = self
        if abs(topRadius - previous.topRadius) < GuestEdges.minimumRadiusChange { shape.topRadius = previous.topRadius }
        if abs(bottomRadius - previous.bottomRadius) < GuestEdges.minimumRadiusChange {
            shape.bottomRadius = previous.bottomRadius
        }
        return shape
    }
}

/// What option 2 or 3 gives a scene: the guest's rectangle and the shape
/// Android is told.
public struct WholeScreenLayout: Equatable, Sendable {
    /// Where the guest goes where the option's area is granted (`EdgesAreaRule`).
    public var guest: CGRect
    /// Where it stays until then: the safe area. On a folding display the
    /// session's plan decides this, and the fold's cover waits for the helper
    /// only for its housing.
    public var safeGuest: CGRect
    /// Where Andarium's own pieces go: always the session's safe area.
    public var controls: CGRect
    /// What the statistics capsule and the notices hang from the top of
    /// (`HudPlacement`), where the guest has the whole display: `controls`
    /// raised until the capsule sits below the housing Android is told. In
    /// every other layout (an option that tells no housing, a bottom edge that
    /// is not deferred, a guest beside the cover's camera, a landscape
    /// window) it is `controls`. It applies once the guest takes the option's
    /// area (`guest(covered:)`).
    public var hud: CGRect
    public var shape: EdgesShape

    /// The guest's rectangle for the option's area, or for the safe area.
    public func guest(covered: Bool) -> CGRect { covered ? guest : safeGuest }

    /// How far above the safe area's top edge `hud` hangs: what a view laid
    /// out in the safe area takes off the capsule's margin. Zero when the hud
    /// is `controls`.
    public var hudLift: CGFloat { HudPlacement.lift(of: hud, from: controls) }
}

/// The kind of display the area is laid out on, as far as the shape Android is
/// told goes: it changes with a fold between the cover and the inner display,
/// with a window the system draws, with the session's deferral of the bottom
/// edge and with the option in force. The shape changes only with it; within a
/// class a turn or a resize needs the same shape again.
public struct EdgesClass: Equatable, Sendable {
    public enum Display: Equatable, Sendable {
        case plain, cover, inner
    }

    public var device: ScreenReading.Device
    public var display: Display
    public var fillsScreen: Bool
    public var bottomDeferred: Bool
    /// The option in force (`ScreenArea.inForce`).
    public var area: ScreenArea

    public init(
        device: ScreenReading.Device, display: Display, fillsScreen: Bool, bottomDeferred: Bool, area: ScreenArea
    ) {
        self.device = device
        self.display = display
        self.fillsScreen = fillsScreen
        self.bottomDeferred = bottomDeferred
        self.area = area
    }
}

extension ScreenReading {
    public func edgesClass(bottomDeferred: Bool, area: ScreenArea) -> EdgesClass {
        let display: EdgesClass.Display = switch pose {
        case .plain: .plain
        case .cover: .cover
        case .upright, .turned: .inner
        }
        return EdgesClass(
            device: device, display: display, fillsScreen: fillsScreen, bottomDeferred: bottomDeferred, area: area)
    }
}

/// A reading's meaning to the whole-screen option.
public enum GuestEdges {
    /// The shares and the sizes the rules use.
    public static let bandShare: CGFloat = 0.4
    /// The housing the system reports is grown by this on every side.
    public static let reportedHousingMargin: CGFloat = 1
    /// A region narrower than this share of the window is a housing, not the
    /// band the system keeps along a whole edge.
    public static let narrowRegionShare: CGFloat = 0.8
    /// The smallest width in points of a large screen: corners only.
    public static let largeScreenWidth: CGFloat = 600
    /// A radius that moves by less than this sends nothing.
    public static let minimumRadiusChange: CGFloat = 4
    /// A guest meets a corner when it comes nearer to both edges than the
    /// corner's radius less this: one that starts at the radius, give or take
    /// the system's rounding, meets nothing of it.
    public static let cornerReachTolerance: CGFloat = 1
    /// A phone whose top inset is at least this has an island.
    public static let islandTopInset: CGFloat = 51
    /// A phone whose top inset is at least this has a notch or an island.
    public static let housingTopInset: CGFloat = 40
    /// An island the table does not know is a capsule this size
    /// (376 by 110 native pixels at 3x), its bottom this far above the
    /// reserved band's depth.
    public static let estimatedIsland = CGSize(width: 376.0 / 3, height: 110.0 / 3)
    public static let estimatedIslandAboveBand: CGFloat = 6
    /// How long the readings must stay unchanged before a shape is sent.
    public static let settleDelay = Duration.milliseconds(300)

    public enum Outcome: Equatable, Sendable {
        /// Nothing to gain: a Mac, a Vision Pro, or a phone with neither a
        /// housing nor a strip nor rounded corners.
        case notOffered
        /// The readings disagree (`ScreenReading.isSettled`); compute
        /// nothing yet.
        case unsettled
        case layout(WholeScreenLayout)
    }

    /// Whether the option has anything to give on this device. It needs no
    /// settled reading, so Home can show the row.
    public static func isOffered(_ reading: ScreenReading) -> Bool {
        switch reading.device {
        case .mac, .vision:
            return false
        case .pad:
            return true
        case .phone:
            if reading.pose.folds { return true }
            if housing(reading) != nil { return true }
            let topInset = reading.safeArea.minY - reading.window.minY
            let strip = reading.window.maxY - reading.safeArea.maxY
            return topInset >= housingTopInset || strip > 0
        }
    }

    /// The layout and the shape for a scene whose bottom edge is deferred
    /// (`bottomDeferred`) or not: a swipe from the bottom reaches the guest
    /// only where it is, and only then does the guest take the strip the home
    /// indicator keeps. `area` is the option in force: option 2 carries the
    /// safe area down to the window's bottom edge and tells Android the strip
    /// and the corners the guest meets, never a housing; option 3 takes the
    /// window, with the housing, the strip and the corners. Option 1 takes
    /// nothing.
    ///
    /// `keyBar` is the key bar's room (`KeyBar`): the guest gives way to it, so the
    /// rectangle ends above the bar and the shape Android is told has no strip and no
    /// corner at the bottom edge the guest no longer meets. A folding display's plan
    /// places its own pieces and is left alone.
    public static func outcome(
        for reading: ScreenReading, bottomDeferred: Bool, area: ScreenArea, keyBar: Bool = false
    ) -> Outcome {
        guard area != .safeArea, isOffered(reading) else { return .notOffered }
        guard reading.isSettled, let corners = reading.corners else { return .unsettled }
        let window = reading.window
        let pose = reading.pose
        let top: EdgesShape.Top?
        var whole: CGRect
        var safe: CGRect
        var controls = reading.safeArea
        var hud = controls
        if let fold = reading.fold, pose.folds {
            let planned: ScreenArea = bottomDeferred ? area : .safeArea
            let covered = SessionPlan(fold, area: planned, housingCovered: true)
            let kept = SessionPlan(fold, area: planned, housingCovered: false)
            guard let covered, let kept else { return .notOffered }
            whole = covered.guest
            safe = kept.guest
            controls = covered.controls
            hud = covered.hud
            top = pose == .cover && area == .whole ? coverHousing(reading) : nil
            // The camera is not known: the guest keeps clear of its column.
            if pose == .cover, area == .whole, top == nil { return .unsettled }
        } else if area == .whole {
            top = reading.fillsScreen ? housing(reading) : nil
            safe = reading.safeArea
            if reading.fillsScreen {
                whole = window
                if !bottomDeferred { whole.size.height = max(0, reading.safeArea.maxY - window.minY) }
                // A phone whose housing is unknown keeps its top inset.
                if reading.device == .phone, top == nil {
                    let inset = max(0, reading.safeArea.minY - window.minY)
                    whole.origin.y += inset
                    whole.size.height = max(0, whole.size.height - inset)
                }
            } else {
                // A window the system draws: the guest stays in its safe
                // area, and Android is told the window's corners.
                whole = reading.safeArea
            }
        } else {
            // Option 2: the safe area, carried down to the bottom edge where
            // the scene fills the screen and defers it. In a window the
            // system draws, and in Recovery, it is the safe area.
            top = nil
            safe = reading.safeArea
            whole = bottomArea(for: reading, bottomDeferred: bottomDeferred)
        }
        if keyBar, !pose.folds {
            let pad = reading.device == .pad
            whole = KeyBar.guest(whole, safeArea: reading.safeArea, pad: pad)
            safe = KeyBar.guest(safe, safeArea: reading.safeArea, pad: pad)
        }
        let shape = shape(reading, corners: corners, guest: whole, top: top, bottomDeferred: bottomDeferred, area: area)
        // A phone that is not folding, whose guest has the whole display and is told its housing: the capsule hangs
        // below the housing. The cover's plan decides its own (`SessionPlan.hud`).
        if !pose.folds, area == .whole, bottomDeferred, let told = shape.top {
            hud = HudPlacement.frame(hangingFrom: controls, window: window, housing: told.frame(in: window))
        }
        return .layout(WholeScreenLayout(guest: whole, safeGuest: safe, controls: controls, hud: hud, shape: shape))
    }

    /// Option 2's rectangle on a scene that does not fold: the safe area, carried
    /// down to the window's bottom edge where the scene fills the screen and
    /// defers it. In a window the system draws, and in Recovery, it is the safe
    /// area.
    public static func bottomArea(for reading: ScreenReading, bottomDeferred: Bool) -> CGRect {
        var area = reading.safeArea
        if reading.fillsScreen, bottomDeferred { area.size.height = max(0, reading.window.maxY - area.minY) }
        return area
    }

    private static func shape(
        _ reading: ScreenReading, corners: ScreenReading.Corners, guest: CGRect, top housing: EdgesShape.Top?,
        bottomDeferred: Bool, area: ScreenArea
    ) -> EdgesShape {
        let window = reading.window
        // Pieces only on the short edges of a portrait-shaped guest of a
        // phone's size: no long edge has a cutout (CTS), and a large screen
        // gets corners only.
        let phoneShaped = guest.height > guest.width && min(guest.width, guest.height) < largeScreenWidth
        let piecesAllowed = phoneShaped && !reading.pose.isInner
        // A guest that does not reach both side edges (the cover's, beside
        // its camera's column) has no top piece.
        let fullWidth = guest.minX <= window.minX + 0.5 && guest.maxX >= window.maxX - 0.5
        var shape = EdgesShape(paddedByLargerRadius: area == .bottom)
        if area == .whole, piecesAllowed, fullWidth, guest.minY <= window.minY + 0.5 { shape.top = housing }
        // The band under the home indicator. Beside the cover's camera column
        // it is the guest's full width: the indicator is centred on the
        // cover, not on the guest.
        let strip = window.maxY - reading.safeArea.maxY
        let besideColumn = area == .bottom && reading.pose == .cover && !fullWidth
        if piecesAllowed, bottomDeferred, strip > 0, guest.maxY >= window.maxY - 0.5, fullWidth || besideColumn {
            let share = besideColumn ? 1 : bandShare
            shape.band = EdgesShape.Band(width: (guest.width * share).rounded(), height: strip)
        }
        // Android takes one radius for both corners of an edge, the larger,
        // of the corners the guest meets.
        func meets(_ radius: CGFloat, _ across: CGFloat, _ down: CGFloat) -> Bool {
            across < radius - cornerReachTolerance && down < radius - cornerReachTolerance
        }
        let left = guest.minX - window.minX
        let right = window.maxX - guest.maxX
        let above = guest.minY - window.minY
        let below = window.maxY - guest.maxY
        if meets(corners.topLeft, left, above) { shape.topRadius = corners.topLeft }
        if meets(corners.topRight, right, above) { shape.topRadius = max(shape.topRadius, corners.topRight) }
        if meets(corners.bottomLeft, left, below) { shape.bottomRadius = corners.bottomLeft }
        if meets(corners.bottomRight, right, below) { shape.bottomRadius = max(shape.bottomRadius, corners.bottomRight) }
        return shape
    }

    // MARK: Housing

    /// The housing of a phone with no fold: from the table by model, else the
    /// narrow region the system reports, else an island estimated from the
    /// reserved band. Nil where none is known.
    static func housing(_ reading: ScreenReading) -> EdgesShape.Top? {
        guard reading.device == .phone, !reading.pose.folds else { return coverHousing(reading) }
        let window = reading.window
        let scale = CGFloat(reading.nativeScale)
        if let model = reading.model, let known = HousingTable.housing(forModel: model), scale > 0 {
            switch known {
            case .notch(let width, let depth):
                return EdgesShape.Top(x: 0, y: 0, width: CGFloat(width) / scale, height: CGFloat(depth) / scale)
            case .island(let x, let y, let width, let height):
                let centre = (CGFloat(x) + CGFloat(width) / 2) / scale
                return EdgesShape.Top(
                    x: centre - window.width / 2, y: CGFloat(y) / scale, width: CGFloat(width) / scale,
                    height: CGFloat(height) / scale)
            }
        }
        if let region = narrowRegion(reading) { return reported(region, in: window) }
        // An island the table does not know: from the reserved band where the
        // system offers one, with its known error.
        let topInset = reading.safeArea.minY - window.minY
        if topInset >= islandTopInset, let depth = bandDepth(reading) {
            let size = estimatedIsland
            return EdgesShape.Top(
                x: 0, y: depth - estimatedIslandAboveBand - size.height, width: size.width, height: size.height)
        }
        return nil
    }

    /// The folding phone's cover camera: the narrow region the system
    /// reports.
    static func coverHousing(_ reading: ScreenReading) -> EdgesShape.Top? {
        guard reading.pose == .cover else { return nil }
        return coverHousing(window: reading.window, occlusions: reading.occlusions)
    }

    /// The camera of the cover whose window and active occlusion regions are
    /// these, as the piece Android is told.
    static func coverHousing(window: CGRect, occlusions: [CGRect]) -> EdgesShape.Top? {
        narrowRegion(window: window, occlusions: occlusions).map { reported($0, in: window) }
    }

    /// The smallest active occlusion region narrower than `narrowRegionShare`
    /// of the window: the camera, inside the block the system keeps around it.
    private static func narrowRegion(_ reading: ScreenReading) -> CGRect? {
        narrowRegion(window: reading.window, occlusions: reading.occlusions)
    }

    private static func narrowRegion(window: CGRect, occlusions: [CGRect]) -> CGRect? {
        occlusions
            .filter {
                $0.isUsable && window.intersects($0) && $0.width < window.width * narrowRegionShare
                    && $0.height < window.height / 2 && !$0.isEmpty
            }
            .min { $0.width * $0.height < $1.width * $1.height }
    }

    /// The depth of the band the system reserves along the top, which is as
    /// wide as the window.
    private static func bandDepth(_ reading: ScreenReading) -> CGFloat? {
        reading.occlusions
            .filter { $0.isUsable && $0.width >= reading.window.width * narrowRegionShare && $0.minY <= reading.window.minY + 0.5 }
            .map(\.maxY).max()
    }

    /// A reported region as the piece Android is told: grown by a point on
    /// every side. One near the middle is a capsule of its own; one off to a
    /// side is anchored to the nearer edge and extended to it, so that the
    /// status bar treats it as a corner cutout and keeps its content on the
    /// other side.
    private static func reported(_ region: CGRect, in window: CGRect) -> EdgesShape.Top {
        let grown = region.insetBy(dx: -reportedHousingMargin, dy: -reportedHousingMargin).intersection(window)
        let top = max(0, grown.minY - window.minY)
        let height = grown.height - (top - (grown.minY - window.minY))
        if abs(grown.midX - window.midX) <= window.width * 0.1 {
            return EdgesShape.Top(x: grown.midX - window.midX, y: top, width: grown.width, height: height)
        }
        if grown.midX > window.midX {
            return EdgesShape.Top(anchor: .right, x: 0, y: top, width: window.maxX - grown.minX, height: height)
        }
        return EdgesShape.Top(anchor: .left, x: 0, y: top, width: grown.maxX - window.minX, height: height)
    }
}

extension CGRect {
    /// A rectangle the layout can compute with: not null or infinite, and every
    /// number in it finite (a system reading that meets no window is none).
    fileprivate var isUsable: Bool {
        !isNull && !isInfinite && origin.x.isFinite && origin.y.isFinite && size.width.isFinite && size.height.isFinite
    }
}

/// What the layout of a scene asks of Android and where it puts the guest.
public struct EdgesNeed: Equatable, Sendable {
    /// What the helper is asked to tell Android: a shape, or `off` where the
    /// scene has nothing to tell.
    public var payload: EdgesPayload
    public var displayClass: EdgesClass
    /// The layout; nil where the option is off or the scene is not offered.
    public var layout: WholeScreenLayout?
}

extension GuestEdges {
    /// What a settled reading asks of Android and of the guest's rectangle,
    /// for a guest display of `pixelsPerPoint` pixels to a point. `previous`
    /// is the shape asked for last, which a probe's reading that moves by a
    /// point leaves as it was. Nil while the readings disagree. A shape that
    /// tells nothing is `off`.
    public static func need(
        for reading: ScreenReading, bottomDeferred: Bool, area: ScreenArea, pixelsPerPoint: Double,
        previous: EdgesShape? = nil, keyBar: Bool = false
    ) -> EdgesNeed? {
        let displayClass = reading.edgesClass(bottomDeferred: bottomDeferred, area: area)
        guard area != .safeArea else { return EdgesNeed(payload: .off, displayClass: displayClass, layout: nil) }
        switch outcome(for: reading, bottomDeferred: bottomDeferred, area: area, keyBar: keyBar) {
        case .notOffered:
            return EdgesNeed(payload: .off, displayClass: displayClass, layout: nil)
        case .unsettled:
            return nil
        case .layout(var layout):
            layout.shape = layout.shape.settled(from: previous)
            let body = layout.shape.body(pixelsPerPoint: pixelsPerPoint)
            let tellsNothing = body.top == nil && body.band == nil && body.topRadius == 0 && body.bottomRadius == 0
            return EdgesNeed(payload: tellsNothing ? .off : .shape(body), displayClass: displayClass, layout: layout)
        }
    }
}

extension EdgesPayload {
    /// Whether telling Android this tells it at least what `needed` does. An
    /// `off` tells nothing, and needs nothing.
    public func covers(_ needed: EdgesPayload) -> Bool {
        guard let needed = needed.body else { return true }
        guard let have = body else { return false }
        return have.covers(needed)
    }
}

extension EdgesBody {
    /// Whether this body tells Android at least what `wanted` does: every
    /// piece `wanted` has, each containing it in the same frame, and radii at
    /// least as large. A piece in another anchor never covers. A body that
    /// tells more than `wanted` covers it.
    public func covers(_ wanted: EdgesBody) -> Bool {
        if let need = wanted.top {
            guard let have = top, have.anchor == need.anchor else { return false }
            // Doubled coordinates, so that a centred piece's half pixels are
            // whole numbers.
            func span(_ piece: Top) -> (Int, Int) {
                piece.anchor == .centre
                    ? (2 * piece.x - piece.width, 2 * piece.x + piece.width) : (2 * piece.x, 2 * (piece.x + piece.width))
            }
            let (haveStart, haveEnd) = span(have)
            let (needStart, needEnd) = span(need)
            guard haveStart <= needStart, haveEnd >= needEnd, have.y <= need.y, have.y + have.height >= need.y + need.height
            else { return false }
        }
        if let need = wanted.band {
            guard let have = band, have.width >= need.width, have.height >= need.height else { return false }
        }
        return topRadius >= wanted.topRadius && bottomRadius >= wanted.bottomRadius
    }
}

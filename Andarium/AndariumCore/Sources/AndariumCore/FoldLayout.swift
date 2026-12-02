// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// Where Andarium puts its pieces on a display that folds (the iPhone Duo).
// Every decision here is a pure function of what the system reports: the
// window, its safe area, the hinge and the regions the system reserves; the
// session's plan also takes the option in force of the person's "Screen area"
// and whether the session defers the bottom edge's system gesture
// (`SessionPlan`). The application only reads those and draws the answers; a
// display that does not fold reports no hinge, has no pose here, and keeps the
// layouts it always had.

/// What the system says about the display a scene is on. All rectangles are in
/// the window's own coordinates, in points.
public struct FoldReading: Equatable, Sendable {
    /// The hinge's status (`UIHinge.Status`). Nil where the system reports no
    /// hinge, which is every device that does not fold.
    public enum Hinge: Equatable, Sendable {
        case closed
        case partiallyOpen
        case fullyOpen
    }

    /// A region the system reserves: the fold's band, with the margins it
    /// keeps around it.
    public struct Region: Equatable, Sendable {
        public var frame: CGRect
        /// The device is bent at the fold, not flat: the region the system
        /// asks content to divide at is active only then.
        public var isActive: Bool

        public init(frame: CGRect, isActive: Bool) {
            self.frame = frame
            self.isActive = isActive
        }
    }

    /// The scene's bounds.
    public var window: CGRect
    /// The safe area as it is now.
    public var safeArea: CGRect
    public var hinge: Hinge?
    /// The fold's band (`UIViewReservedRegionKind.divisionRegionKind`, inactive
    /// ones included). The inner display reports one in every pose, the cover
    /// none.
    public var division: Region?
    /// The active occlusion regions: what the system keeps for the camera and
    /// the status bar's block.
    public var occlusions: [CGRect]

    public init(
        window: CGRect, safeArea: CGRect, hinge: Hinge?, division: Region? = nil, occlusions: [CGRect] = []
    ) {
        self.window = window
        self.safeArea = safeArea
        self.hinge = hinge
        self.division = division
        self.occlusions = occlusions
    }

    /// A display that does not fold.
    public static func plain(window: CGRect, safeArea: CGRect) -> FoldReading {
        FoldReading(window: window, safeArea: safeArea, hinge: nil)
    }

    public var pose: FoldPose {
        guard hinge != nil || division != nil else { return .plain }
        guard let division else { return .cover }
        let band = division.frame
        return band.height > band.width
            ? .upright(bent: division.isActive) : .turned(bent: division.isActive)
    }

    /// The safe area a session has. The session hides the status bar, and the
    /// inner display's status bar and the safe area it takes go with it; the
    /// home indicator stays. The cover keeps the strip beside its camera
    /// whatever the application asks. It is the same whichever screen the
    /// reading was made on, so Home can state the display the next start
    /// gives; Andarium's own pieces in a session are laid out in it, and the
    /// guest's display in `sessionGuestArea`.
    public var sessionSafeArea: CGRect {
        guard pose.isInner else { return safeArea }
        var area = window
        area.size.height = max(0, safeArea.maxY - window.minY)
        return area
    }

    /// The area the guest's display may take in a session, on either display:
    /// the strip the home indicator keeps at the foot of the safe area goes to
    /// the guest too. On the inner display it is the whole display, the status
    /// bar being hidden. On the cover it is the safe area carried down to the
    /// window's bottom edge, so the strip the camera keeps stays beside the
    /// guest. The plan gives the guest the strip only where the session defers
    /// the bottom edge's system gesture
    /// (`SessionGestureDeferral.defersBottomEdge`), so that a swipe from the
    /// bottom reaches the guest; Andarium's own pieces stay in
    /// `sessionSafeArea`. The plan's guest is smaller where the device stands
    /// bent turned: the upper half does not reach the bottom edge.
    public var sessionGuestArea: CGRect {
        switch pose {
        case .plain:
            return sessionSafeArea
        case .upright, .turned:
            return window
        case .cover:
            var area = sessionSafeArea
            area.size.height = max(0, window.maxY - area.minY)
            return area
        }
    }
}

/// Where the scene is on a display that may fold.
public enum FoldPose: Equatable, Sendable {
    /// The system reports no hinge: an iPhone, an iPad or a Mac.
    case plain
    /// The outer display of a folding iPhone, shut.
    case cover
    /// The inner display held upright (the fold runs down the screen), bent
    /// at the fold (book) or flat.
    case upright(bent: Bool)
    /// The inner display turned (the fold runs across the screen), bent so the
    /// device stands on its lower half like a laptop, or flat.
    case turned(bent: Bool)

    public var folds: Bool { self != .plain }

    /// The one decision that places a screen around the hinge: the inner
    /// display bent at it, a book upright or standing turned. Flat, upright or
    /// turned, every screen outside the cover is laid out as on an iPad of the
    /// same size and shape: nothing is placed relative to the hinge, nothing
    /// avoids it, nothing is split around it. Home's pages, the session's
    /// statistics and notices and keys, a sheet's detent and the halves the
    /// popups keep to all ask it.
    public var spreads: Bool {
        switch self {
        case .upright(let bent), .turned(let bent): bent
        case .plain, .cover: false
        }
    }

    /// Whether the file browser's Import is a round button of its own in the
    /// toolbar, in the column the strip beside the cover's camera gives the
    /// toolbar's buttons, and not a labelled button in the bar at the foot.
    public var importIsInToolbar: Bool { self == .cover }

    public var isInner: Bool {
        switch self {
        case .upright, .turned: true
        case .plain, .cover: false
        }
    }

    /// Whether the interface of this display turns with the device. An iPad's
    /// does; an iPhone's, and the folding iPhone's cover, are portrait-only.
    /// The inner display turns whatever the application declares, so the
    /// application follows it as an iPad's does.
    public func interfaceRotates(idiomIsPhone: Bool) -> Bool {
        !idiomIsPhone || isInner
    }
}

/// The session on a display that folds: where the guest, the side keys and the
/// statistics go, each as a rectangle in window coordinates.
///
/// With option 2 or 3 in force and the bottom edge deferred, the guest takes
/// the whole of each display (`FoldReading.sessionGuestArea`), the strip the
/// home indicator keeps included; with option 1, or where the bottom edge is
/// not deferred, it stays in the session's safe area. Andarium's own pieces stay
/// in the safe area either way.
///
/// - Cover: the guest is today's phone, 382 points wide, the strip beside it
///   kept for the camera; under option 3, until Android has been told the
///   camera, and the whole cover from then on. Under option 3 the keys are
///   the closed ones, on the display's own edge below the camera's block, as
///   on an iPhone (`keysFrame`), from the start of a run: the strip holds
///   only their handle until the guest takes the camera's column too, and
///   the statistics and the notices hang from the safe area's top, or below
///   the camera where the camera is over them (`HudPlacement`). Under the
///   other options, and after a failed exchange
///   (`EdgesAreaRule.coverKeysOnTheEdge`), the strip holds the side keys,
///   always open in one column, and the statistics above them; notices hang
///   from the safe area's top.
/// - Inner, upright, bent or flat: the guest is one display across both
///   halves, so the hinge never resizes Android. The keys stay on the edge of
///   the session's safe area, closed until tapped. Bent, the statistics and the
///   notices hang from the top of the trailing half; flat, from the top of the
///   safe area.
/// - Inner, turned, flat: the guest is the whole display, with the keys on the
///   edge of the safe area and the statistics and notices at its top.
/// - Inner, turned, bent (standing like a laptop): the guest takes the upper
///   half, which does not reach the bottom edge, so the option changes nothing
///   here; the lower half, on the table, is a deck with the keys in one row
///   and the statistics and notices above them, clear of the home indicator.
public struct SessionPlan: Equatable, Sendable {
    public enum Keys: Equatable, Sendable {
        /// On the guest's edge, closed until tapped, draggable.
        case edge
        /// A column in the cover's strip, beside the guest.
        case rail(CGRect)
        /// A row on the lower half.
        case deck(CGRect)
    }

    /// The guest's display.
    public var guest: CGRect
    public var keys: Keys
    /// Where Andarium's own pieces are laid out: the edge the side keys keep
    /// to, and the deck's half while the device stands. It stays inside the
    /// session's safe area (`FoldReading.sessionSafeArea`) whatever the guest
    /// takes, so the keys, the statistics and the notices never reach the
    /// rounded corners or the strip the home indicator keeps.
    public var controls: CGRect
    /// The frame the side keys on an edge (`Keys.edge`) keep to: their edge is
    /// the frame's, and they travel along it. It is `controls` wherever the
    /// guest does not take the camera's column and the keys are not on the
    /// display's edge from the start (`keysOnTheDisplayEdge`). Once either
    /// holds, it is as high as the safe area and as wide as the display, so
    /// that the closed keys touch the edge the display ends in and not the
    /// safe area's, which is inside the guest.
    public var keysFrame: CGRect
    /// How far below the top of `keysFrame` the keys keep: the camera's block
    /// at the top of the strip, which the keys on the display's edge would
    /// otherwise reach. Zero wherever `keysFrame` is `controls`.
    public var keysClearance: CGFloat
    /// What the statistics and the notices hang from the top of: `controls`,
    /// or where the guest has the cover's camera too (Whole screen, once
    /// Android is told) and the camera is over `controls`, `controls` raised
    /// until the capsule is clear below it (`HudPlacement.frame`).
    public var hud: CGRect

    /// A strip narrower than this is the sensor housing's alone and holds
    /// nothing.
    public static let minimumRailWidth: CGFloat = 60
    /// The gap between the system's block at the top of the strip and the
    /// first key.
    public static let railTopGap: CGFloat = 4
    /// The distance a sheet keeps below the fold.
    public static let sheetClearance: CGFloat = 12

    /// Nil where the display does not fold: the session is then laid out as
    /// it always was. `area` is the option in force of Home's "Screen area",
    /// given only where the session defers the bottom edge's system gesture
    /// (the caller passes option 1 where it does not): options 2 and 3 take
    /// the whole display, the home indicator's strip included, on the cover and
    /// on the inner display; option 1 stays above the strip, in the session's
    /// safe area, as it does on an iPhone.
    ///
    /// `housingCovered` is whether Android has been told the cover's camera
    /// (`EdgesAreaRule`), and counts only under option 3: the
    /// guest then takes the camera's column beside the safe area too, the
    /// whole cover, and the side keys leave the column for the display's edge
    /// (`Keys.edge`, in `keysFrame`), so that no always-open column sits over
    /// Android's content. Until then, under option 2 always, and on an image that does
    /// not tell Android anything, the column stays clear and holds the keys.
    /// `keysOnTheDisplayEdge` (`EdgesAreaRule.coverKeysOnTheEdge`) puts the
    /// cover's keys on the display's edge whatever the guest takes: from the
    /// start of a run under Whole screen the strip holds only their handle,
    /// until the guest takes it, and the column comes back only once an
    /// exchange has failed. The inner display has no housing, so it never waits.
    public init?(
        _ reading: FoldReading, area: ScreenArea = ScreenAreaPreference.defaultArea, housingCovered: Bool = false,
        keysOnTheDisplayEdge: Bool = false
    ) {
        let pose = reading.pose
        guard pose.folds else { return nil }
        let safe = reading.sessionSafeArea
        let whole = area == .safeArea ? safe : reading.sessionGuestArea
        switch pose {
        case .plain:
            return nil
        case .cover:
            let takesColumn = area == .whole && housingCovered
            let edgeKeys = takesColumn || keysOnTheDisplayEdge
            guest = takesColumn ? reading.window : whole
            controls = safe
            hud = takesColumn ? Self.coverHud(reading, safe: safe) : safe
            keys = .edge
            (keysFrame, keysClearance) = edgeKeys ? Self.displayEdges(reading, safe: safe) : (safe, 0)
            // The column holds the keys only where they are not the closed ones
            // of an edge: beside the guest, until the guest takes the column too
            // or the keys were on the edge from the start.
            if !edgeKeys, let rail = Self.rail(reading, safe: safe) { keys = .rail(rail) }
        case .upright:
            guest = whole
            controls = safe
            keysFrame = safe
            keysClearance = 0
            keys = .edge
            hud = pose.spreads ? Self.halves(of: safe, reading: reading)?.second ?? safe : safe
        case .turned:
            if pose.spreads, let halves = Self.halves(of: safe, reading: reading) {
                // The upper half ends at the fold's band, so the guest is the
                // same whichever area it is cut from.
                guest = halves.first
                controls = halves.second
                keysFrame = halves.second
                keysClearance = 0
                keys = .deck(halves.second)
                hud = halves.second
            } else {
                guest = whole
                controls = safe
                keysFrame = safe
                keysClearance = 0
                keys = .edge
                hud = safe
            }
        }
    }

    /// Where the statistics hang when the guest has the whole cover: the safe
    /// area, whose strip beside it holds the camera, so the capsule is nowhere
    /// near the camera and keeps the ordinary margin below the display's top
    /// edge; a camera that is over the safe area (a strip too narrow to hold
    /// it) has the capsule hang below it.
    private static func coverHud(_ reading: FoldReading, safe: CGRect) -> CGRect {
        let camera = GuestEdges.coverHousing(window: reading.window, occlusions: reading.occlusions)
        return HudPlacement.frame(hangingFrom: safe, window: reading.window, housing: camera?.frame(in: reading.window))
    }

    /// The cover's strip beside the safe area, the camera's: nil where it is
    /// narrower than a column.
    private static func strip(_ reading: FoldReading, safe: CGRect) -> CGRect? {
        let window = reading.window
        let trailing = window.maxX - safe.maxX
        let leading = safe.minX - window.minX
        if trailing >= minimumRailWidth {
            return CGRect(x: safe.maxX, y: window.minY, width: trailing, height: window.height)
        } else if leading >= minimumRailWidth {
            return CGRect(x: window.minX, y: window.minY, width: leading, height: window.height)
        }
        return nil
    }

    /// Where the system's block at the top of `strip` ends, and the first
    /// thing of ours may start.
    private static func clearOfTheBlock(_ strip: CGRect, in reading: FoldReading) -> CGFloat {
        let top = reading.occlusions.filter { $0.intersects(strip) }.map(\.maxY).max() ?? reading.window.minY
        return top + railTopGap
    }

    /// The cover's strip beside the guest, from below the system's block.
    private static func rail(_ reading: FoldReading, safe: CGRect) -> CGRect? {
        guard let strip = strip(reading, safe: safe) else { return nil }
        let start = clearOfTheBlock(strip, in: reading)
        return CGRect(x: strip.minX, y: start, width: strip.width, height: max(0, safe.maxY - start))
    }

    /// The frame of the keys once the guest has the strip too: the whole width
    /// of the display, so that they touch the edge it ends in, and the safe
    /// area's height, with the clearance the camera's block asks of them. With
    /// no strip there is no camera's column, and the safe area is the frame.
    private static func displayEdges(_ reading: FoldReading, safe: CGRect) -> (frame: CGRect, clearance: CGFloat) {
        guard let strip = strip(reading, safe: safe) else { return (safe, 0) }
        let window = reading.window
        let clear = min(clearOfTheBlock(strip, in: reading), safe.maxY)
        return (CGRect(x: window.minX, y: safe.minY, width: window.width, height: safe.height), max(0, clear - safe.minY))
    }

    /// The halves of `area` on either side of the fold's band, with the band
    /// between them left out. Nil where the display has no band.
    static func halves(of area: CGRect, reading: FoldReading) -> (first: CGRect, second: CGRect)? {
        let pose = reading.pose
        guard let band = reading.division?.frame, pose.isInner else { return nil }
        var first = area
        var second = area
        if case .upright = pose {
            first.size.width = max(0, band.minX - area.minX)
            second.origin.x = band.maxX
            second.size.width = max(0, area.maxX - band.maxX)
        } else {
            first.size.height = max(0, band.minY - area.minY)
            second.origin.y = band.maxY
            second.size.height = max(0, area.maxY - band.maxY)
        }
        return (first, second)
    }

    /// Whether going from one plan to the other changes the guest's size, and
    /// so asks Android to draw again: between the cover and the inner display,
    /// between standing and the other turned poses, and where the guest takes
    /// or leaves the home indicator's strip (the option, or a session that
    /// stops deferring the bottom edge); in no other change, a bend of the
    /// hinge held upright included. A plan that is nil is a display that does
    /// not fold.
    public static func resizesGuest(from old: SessionPlan?, to new: SessionPlan?) -> Bool {
        guard let old, let new else { return old?.guest.size != new?.guest.size }
        return old.guest.size != new.guest.size
    }
}

/// A screen outside the session that sits on one half of the inner display of
/// a folding iPhone while the device is bent, so never across the fold.
public enum FoldScreen: Equatable, Sendable {
    /// A card, an overlay or a step that has no rule of its own: it sits where
    /// the system puts its alerts.
    case card
    /// The screen before a virtual machine exists.
    case welcome
    /// The boot's steps.
    case boot
}

/// The halves of the safe area on either side of the fold, for the screens that
/// sit on one of them while the device is bent. Flat there are none: every
/// screen lays out as it does with no hinge.
public struct FoldHalves: Equatable, Sendable {
    public var first: CGRect
    public var second: CGRect
    public var upright: Bool
    /// The safe area the halves divide.
    public var safe: CGRect
    /// The fold band between the halves.
    public var band: CGRect

    /// Nil unless the device is bent at the fold (`FoldPose.spreads`): flat,
    /// on the cover and on a display with no hinge nothing sits on a half.
    public init?(_ reading: FoldReading) {
        guard reading.pose.spreads, let halves = SessionPlan.halves(of: reading.safeArea, reading: reading) else {
            return nil
        }
        first = halves.first
        second = halves.second
        if case .upright = reading.pose { upright = true } else { upright = false }
        safe = reading.safeArea
        band = reading.division?.frame ?? .zero
    }

    /// Where Andarium's cards, the boot's steps and its overlays go: the half
    /// where the system puts its own alerts, the leading one upright and the
    /// lower one turned.
    public var card: CGRect { upright ? first : second }

    /// Where `screen` goes, so that the fold never crosses it:
    /// - Welcome and a card: on the half where the system puts its own alerts.
    /// - Boot: on the upper half when the device stands turned, the half that
    ///   faces the person; on the alerts' half upright.
    public func area(for screen: FoldScreen) -> CGRect {
        switch screen {
        case .card, .welcome: return card
        case .boot: return upright ? card : first
        }
    }

    /// How far in from each edge of `space`, the space a view is given, the
    /// view is kept to the area of `screen`. A half is never padded outward.
    public func insets(for screen: FoldScreen, in space: CGRect) -> FoldInsets {
        let area = area(for: screen)
        return FoldInsets(
            top: max(0, area.minY - space.minY), leading: max(0, area.minX - space.minX),
            bottom: max(0, space.maxY - area.maxY), trailing: max(0, space.maxX - area.maxX))
    }
}

/// Distances from the edges of a space, in points.
public struct FoldInsets: Equatable, Sendable {
    public var top: CGFloat
    public var leading: CGFloat
    public var bottom: CGFloat
    public var trailing: CGFloat

    public init(top: CGFloat = 0, leading: CGFloat = 0, bottom: CGFloat = 0, trailing: CGFloat = 0) {
        self.top = top
        self.leading = leading
        self.bottom = bottom
        self.trailing = trailing
    }
}

/// Home's two pages on the inner display: one each side of the fold, each
/// scrolling on its own, as lengths along the axis the fold crosses, in the
/// layout's own space.
public struct HomePages: Equatable, Sendable {
    public var upright: Bool
    /// Before the fold, the fold with its margins, after it.
    public var first: CGFloat
    public var gap: CGFloat
    public var second: CGFloat

    /// A page shorter or narrower than this is not worth a page of its own.
    public static let minimumPage: CGFloat = 120

    /// `frame` is the space Home lays out in, in window coordinates. Nil while
    /// the display is not bent at the fold (flat, Home is laid out as on an
    /// iPad), and where a page would be too small.
    public init?(_ reading: FoldReading, frame: CGRect) {
        guard reading.pose.spreads, let band = reading.division?.frame, frame.width > 0, frame.height > 0 else {
            return nil
        }
        if case .upright = reading.pose {
            upright = true
            first = band.minX - frame.minX
            gap = band.width
            second = frame.maxX - band.maxX
        } else {
            upright = false
            first = band.minY - frame.minY
            gap = band.height
            second = frame.maxY - band.maxY
        }
        guard first > Self.minimumPage, second > Self.minimumPage else { return nil }
    }
}

/// A sheet on the turned inner display while the device stands bent, which
/// rises to a little below the fold band and stops, so the upper half stays in
/// sight. Flat, a sheet is placed as on an iPad, by the system.
public enum FoldSheet {
    /// The detent's height; nil where the system's own placement stands (the
    /// cover, the upright inner display, the turned one while it is flat and
    /// every other screen).
    public static func detentHeight(_ reading: FoldReading) -> CGFloat? {
        guard case .turned = reading.pose, reading.pose.spreads, let band = reading.division?.frame else { return nil }
        // A detent leaves out the home indicator's inset and the sheet's own
        // top margin, so the height is measured from the bottom of the safe
        // area.
        return max(200, reading.safeArea.maxY - band.maxY - SessionPlan.sheetClearance)
    }
}

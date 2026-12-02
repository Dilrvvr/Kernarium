// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// Where the statistics capsule and the notices below it hang (`HudPlacement`):
// below the housing by a gap where the guest has the whole display, and where
// they always hung in every other state. The readings are the Simulator's, as
// in `GuestEdgesTests` and `FoldLayoutTests`.

private func rect(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat) -> CGRect {
    CGRect(x: x, y: y, width: w, height: h)
}

/// A phone that does not fold, in portrait, its status bar hidden as in a
/// session.
private func phone(
    _ model: String, width: CGFloat, height: CGFloat, top: CGFloat, radius: CGFloat = 62, scale: Double = 3,
    fills: Bool = true
) -> ScreenReading {
    let size = CGSize(width: width, height: height)
    return ScreenReading(
        device: .phone, window: CGRect(origin: .zero, size: size),
        safeArea: rect(0, top, width, height - top - 34), occlusions: [], corners: .uniform(radius), cornersWindow: size,
        model: model, nativeScale: scale, fillsScreen: fills)
}

private let iPhone18Pro = phone("iPhone19,2", width: 402, height: 874, top: 62)
private let iPhone13 = phone("iPhone14,5", width: 390, height: 844, top: 47, radius: 47.33)

private func layout(
    _ reading: ScreenReading, deferred: Bool = true, area: ScreenArea = .whole
) throws -> WholeScreenLayout {
    guard case .layout(let layout) = GuestEdges.outcome(for: reading, bottomDeferred: deferred, area: area) else {
        throw NoLayout()
    }
    return layout
}

private struct NoLayout: Error {}

/// The capsule `width` wide hung from `frame`, centred on it: the one the view
/// lays out (`StatsPill`, `capsuleHeight` tall, ends as round as it is tall).
private func capsule(in frame: CGRect, width: CGFloat) -> CGRect {
    CGRect(x: frame.midX - width / 2, y: frame.minY + HudPlacement.capsuleTop, width: width, height: HudPlacement.capsuleHeight)
}

/// Whether `capsule`, ends rounded, lies inside a display of `window` whose
/// top corners have `radius`, with `clearance` to spare: each end's circle must
/// fit inside the display's corner where it reaches one.
private func clearOfTheCorners(_ capsule: CGRect, in window: CGRect, radius: CGFloat, clearance: CGFloat = 4) -> Bool {
    let end = capsule.height / 2
    func fits(centreX: CGFloat, fromLeft: Bool) -> Bool {
        let across = fromLeft ? centreX - window.minX : window.maxX - centreX
        let down = capsule.minY - window.minY + end
        if across < radius, down < radius {
            let dx = radius - across, dy = radius - down
            return (dx * dx + dy * dy).squareRoot() + end + clearance <= radius
        }
        return across - end >= clearance && down - end >= clearance
    }
    return fits(centreX: capsule.minX + end, fromLeft: true) && fits(centreX: capsule.maxX - end, fromLeft: false)
}

/// The width of the capsule at its widest: the figures at their longest, a wide margin over what the readings show
/// (about 235 points in the picture).
private let widestCapsule: CGFloat = 300

struct HudPlacementRuleTests {
    private let window = rect(0, 0, 402, 874)
    private let safe = rect(0, 62, 402, 778)
    private let island = rect(131.5, 14, 139, 36.67)

    @Test func theCapsuleHangsFromTheHousingAsANoticeHangsFromTheCapsule() {
        #expect(HudPlacement.housingGap == HudPlacement.noticeGap)
        #expect(HudPlacement.housingGap == 8)
        #expect(HudPlacement.capsuleTop == 24 && HudPlacement.capsuleHeight == 40 && HudPlacement.noticeTopAlone == 36)
    }

    @Test func aHousingOverTheFrameRaisesTheFrameSoTheCapsuleSitsAGapBelowIt() {
        let hud = HudPlacement.frame(hangingFrom: safe, window: window, housing: island)
        #expect(capsule(in: hud, width: 234).minY == island.maxY + HudPlacement.housingGap)
        #expect(hud.minX == safe.minX && hud.width == safe.width, "the capsule stays centred on the frame")
        #expect(hud.maxY == safe.maxY, "the frame ends where the safe area ends")
        #expect(hud.minY < safe.minY, "the safe area keeps clear of the housing, so the frame rises")
        #expect(HudPlacement.lift(of: hud, from: safe) == safe.minY - hud.minY)
    }

    @Test func noHousingKeepsTheFrame() {
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: nil) == safe)
        #expect(HudPlacement.lift(of: safe, from: safe) == 0)
    }

    @Test func aWindowHeldSidewaysKeepsTheFrameForTheHousingIsAtTheSide() {
        let sideways = rect(0, 0, 874, 402)
        let frame = rect(62, 0, 750, 368)
        // The island of the same phone turned: at the leading side, in the safe area's inset.
        let housing = rect(14, 182.7, 36.67, 139)
        #expect(HudPlacement.frame(hangingFrom: frame, window: sideways, housing: housing) == frame)
        // Even a housing that reaches over the frame leaves it: the capsule hangs from the top edge.
        #expect(HudPlacement.frame(hangingFrom: frame, window: sideways, housing: rect(380, 0, 100, 40)) == frame)
    }

    @Test func aHousingBesideTheFrameIsNotInTheCapsulesWayAndKeepsTheFrame() {
        // The cover: the camera is in the strip beside the safe area, which it is told to run to the edge.
        let cover = rect(0, 0, 466, 678)
        let frame = rect(0, 0, 382, 644)
        #expect(HudPlacement.frame(hangingFrom: frame, window: cover, housing: rect(398.7, 28.3, 67.3, 39)) == frame)
        // One that touches the frame's edge only does not reach over it either.
        #expect(HudPlacement.frame(hangingFrom: frame, window: cover, housing: rect(382, 28.3, 84, 39)) == frame)
    }

    @Test func aHousingThatReachesOverTheFrameAtAnyPlaceRaisesIt() {
        let cover = rect(0, 0, 466, 678)
        let frame = rect(0, 0, 466, 644)
        let hud = HudPlacement.frame(hangingFrom: frame, window: cover, housing: rect(398.7, 28.3, 67.3, 39))
        #expect(capsule(in: hud, width: 234).minY == 67.3 + HudPlacement.housingGap)
    }

    @Test func aHousingThatIsNotARectangleChangesNothing() {
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: .null) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: .infinite) == safe)
        // Nor one with no room in it, or a number that is not finite: no housing.
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, 0, 0, 0)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, 0, 40, 0)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, 10, -40, 30)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(200, .nan, 40, 30)) == safe)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(.infinity, 0, 40, 30)) == safe)
    }

    @Test func aHousingTheCapsuleCannotClearAboveTheFramesEndLeavesTheFrame() {
        // Below the housing there is no room for the capsule and its margin: the ordinary place stands.
        let low = rect(131.5, 800, 139, 66)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: low) == safe)
        // Just enough room: the capsule's bottom edge is the frame's.
        let room = safe.maxY - HudPlacement.capsuleHeight - HudPlacement.housingGap
        let fits = HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(131.5, room - 30, 139, 30))
        #expect(fits.minY == room + HudPlacement.housingGap - HudPlacement.capsuleTop && fits.maxY == safe.maxY)
        #expect(HudPlacement.frame(hangingFrom: safe, window: window, housing: rect(131.5, room - 29, 139, 30)) == safe)
        // A frame with no height of its own is not hung from.
        #expect(HudPlacement.frame(hangingFrom: rect(0, 62, 402, -25), window: window, housing: island) == rect(0, 62, 402, -25))
    }

    @Test func theCornerCheckFailsForACapsuleThatReachesAnIslandPhonesCorner() {
        let window = rect(0, 0, 402, 874)
        // Too wide for a corner of 62 points at this height, and too high.
        #expect(!clearOfTheCorners(rect(0, 20, 402, 40), in: window, radius: 62))
        #expect(!clearOfTheCorners(rect(30, 4, 342, 40), in: window, radius: 62))
        #expect(clearOfTheCorners(rect(84, 58.7, 234, 40), in: window, radius: 62))
    }

    @Test func theNoticesFollowTheCapsuleByTheSameLift() {
        let lift: CGFloat = 27
        #expect(HudPlacement.capsuleTop(lift: 0) == 24)
        #expect(HudPlacement.capsuleTop(lift: lift) == -3, "rises above the safe area's top edge")
        #expect(HudPlacement.noticeTop(statsShowing: true) == 72)
        #expect(HudPlacement.noticeTop(statsShowing: false) == 36)
        // Below the capsule by its height and the gap, wherever the capsule is.
        #expect(
            HudPlacement.noticeTop(statsShowing: true, lift: lift)
                == HudPlacement.capsuleTop(lift: lift) + HudPlacement.capsuleHeight + HudPlacement.noticeGap)
        #expect(HudPlacement.noticeTop(statsShowing: false, lift: lift) == 9)
        // A lift larger than the room above the notices does not push them off the top.
        #expect(HudPlacement.noticeTop(statsShowing: false, lift: 80) == 0)
    }
}

struct HudPlacementLayoutTests {
    @Test func anIslandPhoneHangsTheCapsuleBelowTheIsland() throws {
        let layout = try layout(iPhone18Pro)
        let island = try #require(layout.shape.top).frame(in: iPhone18Pro.window)
        // 17 Pro, 18 Pro: the island's bottom edge at 50.67 points.
        #expect(abs(island.maxY - 152.0 / 3) < 0.001)
        let pill = capsule(in: layout.hud, width: 234)
        #expect(abs(pill.minY - (island.maxY + 8)) < 0.001)
        #expect(abs(pill.midX - island.midX) <= 1, "centred on the island")
        #expect(!pill.intersects(island) && pill.minY - island.maxY >= 8 - 0.001)
        #expect(layout.controls == iPhone18Pro.safeArea && layout.hud.maxY == layout.controls.maxY)
        #expect(abs(layout.hudLift - (62 + 24 - (152.0 / 3 + 8))) < 0.001)
        #expect(clearOfTheCorners(pill, in: iPhone18Pro.window, radius: 62))
    }

    @Test func aNotchPhoneHangsTheCapsuleBelowTheNotch() throws {
        let layout = try layout(iPhone13)
        let notch = try #require(layout.shape.top).frame(in: iPhone13.window)
        #expect(notch.minY == 0 && abs(notch.maxY - 101.0 / 3) < 0.001)
        let pill = capsule(in: layout.hud, width: 234)
        #expect(abs(pill.minY - (101.0 / 3 + 8)) < 0.001)
        #expect(abs(pill.midX - notch.midX) <= 1 && !pill.intersects(notch))
        #expect(abs(layout.hudLift - (47 + 24 - (101.0 / 3 + 8))) < 0.001)
        #expect(clearOfTheCorners(pill, in: iPhone13.window, radius: 47.33))
    }

    /// Every phone of the housing table, on its own window.
    private static let notchWidths: [String: (CGFloat, CGFloat)] = [
        "iPhone12,1": (414, 896), "iPhone12,3": (375, 812), "iPhone12,5": (414, 896), "iPhone13,1": (375, 812),
        "iPhone13,2": (390, 844), "iPhone13,3": (390, 844), "iPhone13,4": (428, 926), "iPhone14,4": (375, 812),
        "iPhone14,5": (390, 844), "iPhone14,2": (390, 844), "iPhone14,3": (428, 926), "iPhone14,7": (390, 844),
        "iPhone14,8": (428, 926), "iPhone17,5": (390, 844), "iPhone18,5": (390, 844),
    ]

    private static func table() -> [(model: String, reading: ScreenReading)] {
        var phones: [(String, ScreenReading)] = []
        for (model, housing) in HousingTable.notches {
            guard case .notch(_, let depth) = housing, let (width, height) = notchWidths[model] else { continue }
            let scale = model == "iPhone12,1" ? 2.0 : 3.0
            phones.append((model, phone(model, width: width, height: height, top: (CGFloat(depth) / CGFloat(scale)).rounded(.up) + 6, scale: scale)))
        }
        for (model, housing) in HousingTable.islands {
            guard case .island(let x, let y, let width, let height) = housing else { continue }
            let windowWidth = ((2 * CGFloat(x) + CGFloat(width)) / 3).rounded()
            let bottom = (CGFloat(y) + CGFloat(height)) / 3
            phones.append((model, phone(model, width: windowWidth, height: (windowWidth * 2.17).rounded(), top: bottom.rounded(.up) + 6)))
        }
        return phones
    }

    @Test func everyPhoneOfTheTableHangsTheCapsuleAGapBelowItsHousingCentredAndClearOfTheCorners() throws {
        let phones = Self.table()
        #expect(phones.count == HousingTable.notches.count + HousingTable.islands.count, "a window for every model")
        for (model, reading) in phones {
            let layout = try layout(reading)
            let housing = try #require(layout.shape.top, "\(model)").frame(in: reading.window)
            let pill = capsule(in: layout.hud, width: widestCapsule)
            #expect(abs(pill.minY - (housing.maxY + 8)) < 0.001, "\(model): a gap below the housing")
            #expect(!pill.intersects(housing), "\(model): never under the housing")
            #expect(abs(layout.hud.midX - housing.midX) <= 1, "\(model): centred on the housing")
            #expect(reading.window.contains(pill), "\(model): inside the display")
            #expect(clearOfTheCorners(pill, in: reading.window, radius: 62), "\(model): clear of the corners")
            #expect(layout.hudLift > 0, "\(model): closer to the housing than the safe area's margin")
            #expect(layout.hud.maxY == layout.controls.maxY && layout.hud.width == layout.controls.width, "\(model)")
        }
    }

    @Test func everyOtherStateKeepsTheFrameItAlwaysHad() throws {
        // Safe area and Extend to bottom: the guest tells no housing.
        for area in [ScreenArea.bottom] {
            let layout = try layout(iPhone18Pro, area: area)
            #expect(layout.hud == layout.controls && layout.hudLift == 0, "\(area)")
        }
        // Whole screen where the bottom edge is not deferred (Recovery): the guest does not have the whole display.
        let recovery = try layout(iPhone18Pro, deferred: false)
        #expect(recovery.hud == recovery.controls && recovery.hudLift == 0)
        // A window the system draws (Picture in Picture, a window of the screen).
        let window = try layout(phone("iPhone19,2", width: 402, height: 874, top: 62, fills: false))
        #expect(window.hud == window.controls)
        // A phone whose housing is unknown keeps its top inset, and the capsule its place.
        let unknown = try layout(phone("iPhone99,9", width: 402, height: 874, top: 62))
        #expect(unknown.shape.top == nil && unknown.hud == unknown.controls)
        // A phone held sideways is not offered a piece at the top.
        let turned = phone("iPhone19,2", width: 874, height: 402, top: 0)
        #expect(try layout(turned).hud == turned.safeArea)
    }

    @Test func anIPadAndTheInnerDisplayHaveNoHousingToHangFrom() throws {
        let pad = ScreenReading(
            device: .pad, window: rect(0, 0, 834, 1210), safeArea: rect(0, 0, 834, 1190), occlusions: [rect(0, 0, 834, 32)],
            corners: .uniform(32), cornersWindow: CGSize(width: 834, height: 1210), model: "iPad17,2", nativeScale: 2)
        let layout = try layout(pad)
        #expect(layout.hud == layout.controls)
        #expect(layout.hudLift == 0)
    }
}

struct HudPlacementCoverTests {
    private let window = rect(0, 0, 466, 678)
    private let camera = rect(399.7, 29.3, 37, 37)

    private func cover(safe: CGRect = rect(0, 0, 382, 644), occlusions: [CGRect]? = nil) -> FoldReading {
        FoldReading(
            window: window, safeArea: safe, hinge: .closed, occlusions: occlusions ?? [camera, rect(382, 0, 84, 82)])
    }

    @Test func theCoversCapsuleKeepsItsMarginForItsCameraIsInTheStripBesideTheSafeArea() throws {
        let reading = cover()
        let whole = try #require(SessionPlan(reading, area: .whole, housingCovered: true))
        #expect(whole.guest == window, "the guest has the whole cover")
        #expect(whole.hud == whole.controls && whole.controls == reading.safeArea)
        let pill = capsule(in: whole.hud, width: widestCapsule)
        #expect(pill.minY == HudPlacement.capsuleTop, "the ordinary margin below the display's top edge")
        let told = try #require(GuestEdges.coverHousing(window: window, occlusions: reading.occlusions)).frame(in: window)
        #expect(!pill.intersects(told), "never under the camera, nor in the column Android is told it runs along")
        #expect(clearOfTheCorners(pill, in: window, radius: 59), "clear of the cover's corners")
        #expect(clearOfTheCorners(pill, in: window, radius: 8))
    }

    @Test func theCoverWithTheCameraOnTheLeadingSideAndTurnedKeepsItsFrameToo() throws {
        let leading = FoldReading(
            window: rect(0, 0, 678, 466), safeArea: rect(84, 0, 594, 432), hinge: .closed,
            occlusions: [rect(29.3, 29.3, 37, 37), rect(0, 0, 84, 82)])
        let plan = try #require(SessionPlan(leading, area: .whole, housingCovered: true))
        #expect(plan.hud == leading.safeArea)
        let upright = FoldReading(
            window: window, safeArea: rect(84, 0, 382, 644), hinge: .closed,
            occlusions: [rect(29.3, 29.3, 37, 37), rect(0, 0, 84, 82)])
        #expect(try #require(SessionPlan(upright, area: .whole, housingCovered: true)).hud == upright.safeArea)
    }

    @Test func aCameraOverTheSafeAreaHasTheCapsuleHangBelowIt() throws {
        // A strip too narrow to hold the camera: the safe area runs under it.
        let reading = cover(safe: rect(0, 0, 466, 644), occlusions: [camera])
        let plan = try #require(SessionPlan(reading, area: .whole, housingCovered: true))
        let told = try #require(GuestEdges.coverHousing(window: window, occlusions: reading.occlusions)).frame(in: window)
        let pill = capsule(in: plan.hud, width: 234)
        #expect(abs(pill.minY - (told.maxY + HudPlacement.housingGap)) < 0.001)
        #expect(plan.hud.minY > plan.controls.minY, "the camera is deeper than the ordinary margin here")
        #expect(plan.hud.maxY == plan.controls.maxY && plan.controls == reading.safeArea)
    }

    @Test func untilAndroidIsToldTheCameraTheCoverKeepsItsStripAndItsFrame() throws {
        let reading = cover()
        for area in [ScreenArea.safeArea, .bottom] {
            let plan = try #require(SessionPlan(reading, area: area, housingCovered: true))
            #expect(plan.hud == reading.safeArea, "\(area)")
        }
        let waiting = try #require(SessionPlan(reading, area: .whole, housingCovered: false))
        #expect(waiting.hud == reading.safeArea)
        // Even with a camera over the safe area, before the guest has the column nothing moves.
        let over = cover(safe: rect(0, 0, 466, 644), occlusions: [camera])
        #expect(try #require(SessionPlan(over, area: .whole, housingCovered: false)).hud == over.safeArea)
        #expect(try #require(SessionPlan(over, area: .bottom, housingCovered: true)).hud == over.safeArea)
    }

    @Test func theStatedLayoutOfTheCoverIsThePlansAndEveryOtherPoseKeepsItsFrame() throws {
        let reading = ScreenReading(
            device: .phone, window: window, safeArea: rect(0, 0, 382, 644), occlusions: [camera, rect(382, 0, 84, 82)],
            corners: ScreenReading.Corners(topLeft: 8, topRight: 59, bottomLeft: 8, bottomRight: 59),
            cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3,
            fold: cover())
        let whole = try layout(reading)
        #expect(whole.hud == whole.controls)
        // Over the camera the layout agrees with the plan.
        var over = reading
        over.safeArea = rect(0, 0, 466, 644)
        over.fold = cover(safe: over.safeArea, occlusions: [camera])
        over.occlusions = [camera]
        let overLayout = try layout(over)
        #expect(overLayout.hud == SessionPlan(over.fold!, area: .whole, housingCovered: true)?.hud)
        #expect(overLayout.hud.minY > overLayout.controls.minY)
        // The inner display has no camera, whatever the option.
        for turned in [false, true] {
            let size = turned ? CGSize(width: 669, height: 951) : CGSize(width: 951, height: 669)
            let inner = CGRect(origin: .zero, size: size)
            let safe = turned ? rect(0, 0, 669, 917) : rect(0, 0, 951, 635)
            let fold = FoldReading(
                window: inner, safeArea: safe, hinge: .fullyOpen,
                division: .init(frame: turned ? rect(0, 455.5, 669, 40) : rect(455.5, 0, 40, 669), isActive: false))
            let plan = try #require(SessionPlan(fold, area: .whole, housingCovered: true))
            #expect(plan.hud == plan.controls)
        }
    }
}

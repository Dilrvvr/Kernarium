// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// The layout on the folding iPhone's displays (`FoldLayout.swift`), one test per
// pose and rotation of the Spread design. The readings are what the iPhone Duo
// Simulator reports in each pose (iOS 27.2): the cover 466 x 678 with the
// strip its camera keeps, the inner display 951 x 669 held upright (the fold
// down its middle) and 669 x 951 turned (the fold across it), the system's
// fold band 40 points wide with its margins, active while the device is bent
// and inactive flat.

/// The display and its pose, as the system reports them.
private enum Pose {
    case cover
    case coverLeadingStrip
    case upright(bent: Bool)
    case turned(bent: Bool)
}

private func rect(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat) -> CGRect {
    CGRect(x: x, y: y, width: w, height: h)
}

/// A reading in a pose, with the status bar shown (Home) or hidden (the
/// session). The cover keeps its strip either way.
private func reading(_ pose: Pose, statusBarHidden: Bool = true) -> FoldReading {
    switch pose {
    case .cover:
        // The camera, and the system's block at the strip's top once the status
        // bar is hidden; shown, the block is taller.
        return FoldReading(
            window: rect(0, 0, 466, 678), safeArea: rect(0, 0, 382, 644), hinge: .closed,
            occlusions: [rect(399.7, 29.3, 37, 37), statusBarHidden ? rect(382, 0, 84, 82) : rect(382, 0, 84, 174)])
    case .coverLeadingStrip:
        // The cover turned to landscape, where the camera is on the leading side.
        return FoldReading(
            window: rect(0, 0, 678, 466), safeArea: rect(84, 0, 594, 432), hinge: .closed,
            occlusions: [rect(29.3, 29.3, 37, 37), rect(0, 0, 84, 82)])
    case .upright(let bent):
        return FoldReading(
            window: rect(0, 0, 951, 669), safeArea: statusBarHidden ? rect(0, 0, 951, 635) : rect(0, 0, 867, 635),
            hinge: bent ? .partiallyOpen : .fullyOpen,
            division: .init(frame: rect(455.5, 0, 40, 669), isActive: bent),
            occlusions: statusBarHidden ? [] : [rect(867, 0, 84, 124)])
    case .turned(let bent):
        return FoldReading(
            window: rect(0, 0, 669, 951), safeArea: statusBarHidden ? rect(0, 0, 669, 917) : rect(0, 82, 669, 835),
            hinge: bent ? .partiallyOpen : .fullyOpen,
            division: .init(frame: rect(0, 455.5, 669, 40), isActive: bent),
            occlusions: statusBarHidden ? [] : [rect(525, 0, 144, 82)])
    }
}

private let plainPhone = FoldReading.plain(window: rect(0, 0, 402, 874), safeArea: rect(0, 62, 402, 778))
private let plainPad = FoldReading.plain(window: rect(0, 0, 834, 1194), safeArea: rect(0, 24, 834, 1146))

struct FoldPoseTests {
    @Test func aDisplayThatReportsNoHingeIsPlain() {
        #expect(plainPhone.pose == .plain)
        #expect(plainPad.pose == .plain)
        #expect(!plainPhone.pose.folds)
        #expect(SessionPlan(plainPhone) == nil)
        #expect(SessionPlan(plainPad) == nil)
        #expect(FoldHalves(plainPhone) == nil)
        #expect(HomePages(plainPhone, frame: plainPhone.safeArea) == nil)
        #expect(FoldSheet.detentHeight(plainPhone) == nil)
    }

    @Test func onlyTheInnerDisplayBentAtTheFoldIsPlacedAroundTheHinge() {
        // The one decision: flat, upright or turned, every screen is laid out
        // as on an iPad; the cover and a display with no hinge have no spread.
        #expect(reading(.upright(bent: true)).pose.spreads)
        #expect(reading(.turned(bent: true)).pose.spreads)
        #expect(!reading(.upright(bent: false)).pose.spreads)
        #expect(!reading(.turned(bent: false)).pose.spreads)
        #expect(!reading(.cover).pose.spreads)
        #expect(!reading(.coverLeadingStrip).pose.spreads)
        #expect(!plainPhone.pose.spreads)
        #expect(!plainPad.pose.spreads)
    }

    @Test func flatTheInnerDisplayHasNoHingeAwareLayoutAtAllAsOnAnIPad() throws {
        // Every layout that is decided from the hinge answers as it does on a
        // display with no hinge, in both holding directions.
        for pose in [Pose.upright(bent: false), .turned(bent: false)] {
            let read = reading(pose, statusBarHidden: false)
            #expect(HomePages(read, frame: read.safeArea) == nil, "\(pose)")
            #expect(FoldSheet.detentHeight(read) == nil, "\(pose)")
            let plan = try #require(SessionPlan(reading(pose), area: .bottom))
            #expect(plan.keys == .edge && plan.hud == read.sessionSafeArea, "\(pose)")
            #expect(FoldHalves(read) == nil, "\(pose)")
        }
        // Bent, the same asks answer with the fold.
        for pose in [Pose.upright(bent: true), .turned(bent: true)] {
            let read = reading(pose, statusBarHidden: false)
            #expect(HomePages(read, frame: read.safeArea) != nil, "\(pose)")
            #expect(FoldHalves(read) != nil, "\(pose)")
        }
        #expect(FoldSheet.detentHeight(reading(.turned(bent: true))) != nil)
        // The cover and a display with no hinge have no halves either.
        #expect(FoldHalves(reading(.cover)) == nil)
        #expect(FoldHalves(plainPad) == nil)
    }

    @Test func theCoverIsAHingeWithNoFoldBand() {
        #expect(reading(.cover).pose == .cover)
        #expect(reading(.coverLeadingStrip).pose == .cover)
        #expect(!reading(.cover).pose.isInner)
    }

    @Test func theInnerDisplayIsToldByItsFoldBandWhateverTheHingeStatusSays() {
        #expect(reading(.upright(bent: true)).pose == .upright(bent: true))
        #expect(reading(.upright(bent: false)).pose == .upright(bent: false))
        #expect(reading(.turned(bent: true)).pose == .turned(bent: true))
        #expect(reading(.turned(bent: false)).pose == .turned(bent: false))
        var odd = reading(.upright(bent: true))
        odd.hinge = .closed
        #expect(odd.pose == .upright(bent: true))
        for pose in [FoldPose.upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false)] {
            #expect(pose.isInner && pose.folds)
        }
    }

    @Test func aBandWiderThanTallRunsAcrossAndOneTallerThanWideDown() {
        #expect(reading(.upright(bent: true)).division!.frame.height > reading(.upright(bent: true)).division!.frame.width)
        #expect(reading(.turned(bent: true)).division!.frame.width > reading(.turned(bent: true)).division!.frame.height)
    }

    @Test func theSessionsSafeAreaKeepsTheHomeIndicatorAndLosesTheStatusBar() {
        // Home and the session read different safe areas in the same pose, and
        // the next start's display must be the session's.
        for pose in [Pose.upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false)] {
            let home = reading(pose, statusBarHidden: false)
            let session = reading(pose, statusBarHidden: true)
            #expect(home.safeArea != session.safeArea)
            #expect(home.sessionSafeArea == session.safeArea)
            #expect(session.sessionSafeArea == session.safeArea)
        }
        #expect(reading(.upright(bent: true)).sessionSafeArea == rect(0, 0, 951, 635))
        #expect(reading(.turned(bent: true)).sessionSafeArea == rect(0, 0, 669, 917))
    }

    @Test func theCoversSessionSafeAreaKeepsTheCamerasStrip() {
        #expect(reading(.cover).sessionSafeArea == rect(0, 0, 382, 644))
        #expect(reading(.cover, statusBarHidden: false).sessionSafeArea == rect(0, 0, 382, 644))
    }

    @Test func onTheInnerDisplayTheGuestMayTakeTheWholeDisplayHomeIndicatorStripIncluded() {
        // Home and the session agree, whatever the status bar does.
        for pose in [Pose.upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false)] {
            #expect(reading(pose).sessionGuestArea == reading(pose).window)
            #expect(reading(pose, statusBarHidden: false).sessionGuestArea == reading(pose).window)
        }
    }

    @Test func onTheCoverTheGuestMayTakeTheSafeAreaDownToTheBottomEdgeAndNoFurtherAside() {
        // The strip the home indicator keeps, and nothing of the camera's: the
        // strip beside the camera stays beside the guest, in either turn.
        #expect(reading(.cover).sessionGuestArea == rect(0, 0, 382, 678))
        #expect(reading(.cover, statusBarHidden: false).sessionGuestArea == rect(0, 0, 382, 678))
        #expect(reading(.coverLeadingStrip).sessionGuestArea == rect(84, 0, 594, 466))
        for pose in [Pose.cover, .coverLeadingStrip] {
            let read = reading(pose)
            let safe = read.sessionSafeArea
            let area = read.sessionGuestArea
            #expect(area.minX == safe.minX && area.maxX == safe.maxX && area.minY == safe.minY, "\(pose)")
            #expect(area.maxY == read.window.maxY, "\(pose)")
        }
    }
}

struct SessionPlanTests {
    /// The plan with "Extend to bottom" (option 2): the tests of this suite state the option they run with, so
    /// that the default (`ScreenAreaPreference.defaultArea`) is one line to change.
    private func plan(_ pose: Pose, statusBarHidden: Bool = true) throws -> SessionPlan {
        try #require(SessionPlan(reading(pose, statusBarHidden: statusBarHidden), area: .bottom))
    }

    @Test func theDefaultAreaIsTheOneNamedConstant() throws {
        #expect(ScreenAreaPreference.defaultArea == .whole)
        for pose in [Pose.cover, .upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false)] {
            #expect(
                SessionPlan(reading(pose)) == SessionPlan(reading(pose), area: ScreenAreaPreference.defaultArea),
                "\(pose)")
        }
    }

    // MARK: Cover

    @Test func theCoverKeepsTodaysPhoneAndPutsTheKeysInTheStrip() throws {
        let plan = try plan(.cover)
        // The guest takes the home indicator's strip too, 382 x 678 points.
        #expect(plan.guest == rect(0, 0, 382, 678))
        // The strip below the system's block at its top, to the home
        // indicator's edge: 84 x 558 points, as the design draws it.
        #expect(plan.keys == .rail(rect(382, 86, 84, 558)))
        // Notices hang from the safe area's top, which is the guest's.
        #expect(plan.hud == rect(0, 0, 382, 644))
        #expect(plan.hud.minY == plan.guest.minY)
        #expect(plan.controls == rect(0, 0, 382, 644))
    }

    @Test func theCoverInTheSafeAreaIsTodaysPhoneAboveTheHomeIndicator() throws {
        let off = try #require(SessionPlan(reading(.cover), area: .safeArea))
        #expect(off.guest == rect(0, 0, 382, 644))
        #expect(off.keys == .rail(rect(382, 86, 84, 558)))
        #expect(off.hud == off.guest)
    }

    @Test func theRailStartsBelowWhateverTheSystemKeepsAtTheStripsTop() throws {
        // With the status bar shown the system's block is 174 points tall.
        let plan = try plan(.cover, statusBarHidden: false)
        #expect(plan.keys == .rail(rect(382, 178, 84, 466)))
        #expect(plan.guest == rect(0, 0, 382, 678))
    }

    @Test func aStripOnTheLeadingSideHoldsTheRailThere() throws {
        let plan = try plan(.coverLeadingStrip)
        #expect(plan.guest == rect(84, 0, 594, 466))
        #expect(plan.keys == .rail(rect(0, 86, 84, 346)))
        #expect(plan.controls == rect(84, 0, 594, 432))
    }

    @Test func theCoverTakesTheBottomStripInEachTurnAndOnlyBeyondTheSafeArea() throws {
        for pose in [Pose.cover, .coverLeadingStrip] {
            let read = reading(pose)
            let safe = read.sessionSafeArea
            let on = try #require(SessionPlan(read, area: .bottom))
            let off = try #require(SessionPlan(read, area: .safeArea))
            // On, the guest reaches the display's bottom edge and no strip beside the camera.
            #expect(on.guest.maxY == read.window.maxY, "\(pose)")
            #expect(on.guest.minX == safe.minX && on.guest.maxX == safe.maxX, "\(pose)")
            // Off, the guest is the safe area, as on an iPhone.
            #expect(off.guest == safe, "\(pose)")
            // The switch resizes the guest, once, whichever way it goes.
            #expect(SessionPlan.resizesGuest(from: off, to: on), "\(pose)")
            #expect(SessionPlan.resizesGuest(from: on, to: off), "\(pose)")
            // The keys' rail ends where the safe area does, above the strip.
            if case .rail(let rail) = on.keys { #expect(rail.maxY == safe.maxY, "\(pose)") }
        }
    }

    @Test func aCoverWithNoStripHasNoRail() throws {
        var bare = reading(.cover)
        bare.safeArea = bare.window
        bare.occlusions = []
        let plan = try #require(SessionPlan(bare))
        #expect(plan.guest == bare.window)
        #expect(plan.keys == .edge)
    }

    // MARK: Inner, upright

    @Test(arguments: [true, false])
    func heldUprightTheGuestSpansBothHalvesBentOrFlat(bent: Bool) throws {
        let plan = try plan(.upright(bent: bent))
        #expect(plan.guest == rect(0, 0, 951, 669))
        #expect(plan.keys == .edge)
    }

    @Test func heldUprightTheStatisticsHangFromTheTrailingHalfWhileBentAndFromTheTopWhenFlat() throws {
        // Bent, beside the keys and clear of the fold's band and its margins;
        // flat, from the top of the display as on an iPad.
        #expect(try plan(.upright(bent: true)).hud == rect(495.5, 0, 455.5, 635))
        #expect(try plan(.upright(bent: false)).hud == rect(0, 0, 951, 635))
    }

    @Test func bendingTheHingeHeldUprightNeverResizesTheGuest() throws {
        #expect(try plan(.upright(bent: true)).guest == plan(.upright(bent: false)).guest)
        #expect(!SessionPlan.resizesGuest(from: try plan(.upright(bent: true)), to: try plan(.upright(bent: false))))
    }

    @Test func theUprightPlanIsTheSameWhenHomeReadItWithTheStatusBarShown() throws {
        #expect(try plan(.upright(bent: true), statusBarHidden: false) == plan(.upright(bent: true)))
    }

    // MARK: Inner, turned

    @Test func turnedAndFlatTheSessionIsLaidOutAsOnAnIPad() throws {
        let plan = try plan(.turned(bent: false))
        #expect(plan.guest == rect(0, 0, 669, 951))
        #expect(plan.keys == .edge)
        // The keys and the statistics keep to the safe area, whatever the
        // guest takes.
        #expect(plan.controls == rect(0, 0, 669, 917))
        #expect(plan.hud == plan.controls)
    }

    @Test func standingTheGuestIsTheUpperHalfAndTheLowerHalfIsTheDeck() throws {
        let plan = try plan(.turned(bent: true))
        #expect(plan.guest == rect(0, 0, 669, 455.5))
        #expect(plan.keys == .deck(rect(0, 495.5, 669, 421.5)))
        #expect(plan.hud == rect(0, 495.5, 669, 421.5))
    }

    // MARK: What stays clear of the fold

    @Test func whileBentNothingOfAndariumsOnTheInnerDisplayTouchesTheFoldBand() throws {
        for pose in [Pose.upright(bent: true), .turned(bent: true)] {
            let reading = reading(pose)
            let band = try #require(reading.division).frame
            let plan = try #require(SessionPlan(reading))
            // The statistics and the notices.
            #expect(!plan.hud.intersects(band), "\(pose)")
            // The deck, and the guest above it when standing.
            if case .deck(let deck) = plan.keys {
                #expect(!deck.intersects(band), "\(pose)")
                #expect(!plan.guest.intersects(band), "\(pose)")
            }
        }
    }

    @Test func flatNothingOfTheSessionIsPlacedByTheFoldAsOnAnIPad() throws {
        for pose in [Pose.upright(bent: false), .turned(bent: false)] {
            let plan = try #require(SessionPlan(reading(pose), area: .bottom))
            #expect(plan.keys == .edge, "\(pose)")
            #expect(plan.hud == plan.controls, "\(pose)")
        }
    }

    // MARK: What stays in the safe area

    private let allPoses: [Pose] = [
        .cover, .coverLeadingStrip, .upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false),
    ]

    /// Whatever the guest takes, Andarium's own pieces keep to the session's safe area: the strip the home
    /// indicator keeps and the rounded corners are the guest's alone, on the inner display. Only the cover's
    /// rail, beside the guest in the strip its camera keeps, is outside it by design.
    @Test(arguments: ScreenArea.allCases, [false, true])
    func theControlsKeepToTheSessionsSafeAreaWhateverTheGuestTakes(area: ScreenArea, housingCovered: Bool) throws {
        for pose in allPoses {
            for statusBarHidden in [true, false] {
                let read = reading(pose, statusBarHidden: statusBarHidden)
                let plan = try #require(SessionPlan(read, area: area, housingCovered: housingCovered))
                let safe = read.sessionSafeArea
                let why = "\(pose), \(area), housing covered \(housingCovered), status bar hidden \(statusBarHidden)"
                #expect(safe.contains(plan.controls), "\(why): the controls \(plan.controls) are not in \(safe)")
                #expect(plan.controls.contains(plan.hud), "\(why): the hud \(plan.hud) is not in the controls")
                if case .deck(let deck) = plan.keys {
                    #expect(plan.controls.contains(deck), "\(why): the deck \(deck) is not in the controls")
                }
                // The guest takes at least what the controls do on an edge, never less.
                if plan.keys == .edge { #expect(plan.guest.contains(plan.controls), "\(why)") }
                // An always-open column is never over the guest: it is beside it, in the strip.
                if case .rail(let rail) = plan.keys {
                    #expect(plan.guest.intersection(rail).isEmpty, "\(why): the rail \(rail) is over the guest \(plan.guest)")
                }
            }
        }
    }

    /// The area moves the guest and nothing of Andarium's.
    @Test func theAreaMovesTheGuestAndNothingOfAndariums() throws {
        for pose in allPoses {
            let read = reading(pose)
            let on = try #require(SessionPlan(read, area: .bottom))
            let off = try #require(SessionPlan(read, area: .safeArea))
            #expect(on.controls == off.controls, "\(pose)")
            #expect(on.hud == off.hud, "\(pose)")
            #expect(on.keys == off.keys, "\(pose)")
            // Off, the guest is no more than the safe area.
            #expect(read.sessionSafeArea.contains(off.guest), "\(pose)")
        }
    }

    // MARK: Which changes resize Android

    @Test func theGuestIsResizedWhereItsShapeChangesAndNowhereElse() throws {
        let cover = try plan(.cover)
        let upBook = try plan(.upright(bent: true))
        let upFlat = try plan(.upright(bent: false))
        let turnedFlat = try plan(.turned(bent: false))
        let standing = try plan(.turned(bent: true))
        // The fold and the unfold.
        #expect(SessionPlan.resizesGuest(from: cover, to: upBook))
        #expect(SessionPlan.resizesGuest(from: upFlat, to: cover))
        #expect(SessionPlan.resizesGuest(from: cover, to: turnedFlat))
        #expect(SessionPlan.resizesGuest(from: standing, to: cover))
        // Held upright the hinge moves nothing.
        #expect(!SessionPlan.resizesGuest(from: upBook, to: upFlat))
        #expect(!SessionPlan.resizesGuest(from: upFlat, to: upBook))
        // The turn.
        #expect(SessionPlan.resizesGuest(from: upBook, to: standing))
        #expect(SessionPlan.resizesGuest(from: upFlat, to: turnedFlat))
        // Standing and flat, turned: the one hinge move that resizes Android.
        #expect(SessionPlan.resizesGuest(from: turnedFlat, to: standing))
        #expect(SessionPlan.resizesGuest(from: standing, to: turnedFlat))
        // The same shape again.
        #expect(!SessionPlan.resizesGuest(from: cover, to: cover))
        #expect(!SessionPlan.resizesGuest(from: standing, to: standing))
        // A display that does not fold is not part of a transition.
        #expect(!SessionPlan.resizesGuest(from: nil, to: nil))
        #expect(SessionPlan.resizesGuest(from: nil, to: cover))
    }

    @Test func inTheSafeAreaTheGuestStaysAboveTheHomeIndicator() throws {
        // Home's "Safe area": the layout before the options.
        func plan(_ pose: Pose) throws -> SessionPlan {
            try #require(SessionPlan(reading(pose), area: .safeArea))
        }
        #expect(try plan(.upright(bent: false)).guest == rect(0, 0, 951, 635))
        #expect(try plan(.upright(bent: true)).guest == rect(0, 0, 951, 635))
        #expect(try plan(.turned(bent: false)).guest == rect(0, 0, 669, 917))
        #expect(try plan(.turned(bent: false)).hud == rect(0, 0, 669, 917))
        #expect(try plan(.cover).guest == rect(0, 0, 382, 644))
        #expect(try plan(.coverLeadingStrip).guest == rect(84, 0, 594, 432))
        // Standing nothing changes either way: the upper half does not reach the bottom edge.
        #expect(try plan(.turned(bent: true)) == self.plan(.turned(bent: true)))
        // Turning it on or off resizes Android.
        #expect(SessionPlan.resizesGuest(from: try plan(.upright(bent: false)), to: try self.plan(.upright(bent: false))))
        #expect(SessionPlan.resizesGuest(from: try plan(.cover), to: try self.plan(.cover)))
    }

    @Test func theAreaChangesTheGuestInEveryPoseButStanding() throws {
        for pose in allPoses {
            let read = reading(pose)
            let on = try #require(SessionPlan(read, area: .bottom))
            let off = try #require(SessionPlan(read, area: .safeArea))
            if case .turned(bent: true) = pose {
                #expect(on == off, "\(pose)")
            } else {
                #expect(on.guest != off.guest, "\(pose)")
                #expect(on.guest.maxY == read.window.maxY, "\(pose)")
            }
        }
    }

    @Test func theGuestsSizeInEachPoseIsWhatAndroidIsToldAt160DotsAPoint() throws {
        // Android sees sw382, sw951 (669 tall) and sw669 (951 or 455.5 tall):
        // on either display the whole display, the home indicator's strip
        // included, and on the cover beside the camera's strip.
        #expect(try plan(.cover).guest.size == CGSize(width: 382, height: 678))
        #expect(try plan(.upright(bent: true)).guest.size == CGSize(width: 951, height: 669))
        #expect(try plan(.turned(bent: false)).guest.size == CGSize(width: 669, height: 951))
        #expect(try plan(.turned(bent: true)).guest.size == CGSize(width: 669, height: 455.5))
    }
}

struct FoldScreensTests {
    @Test func homeHasOnePageEachSideOfTheFoldUprightWhileBent() throws {
        // Home lays out in the window less the status bar's safe area.
        let reading = reading(.upright(bent: true), statusBarHidden: false)
        let pages = try #require(HomePages(reading, frame: reading.safeArea))
        #expect(pages.upright)
        #expect(pages.first == 455.5)
        #expect(pages.gap == 40)
        #expect(pages.second == 371.5)
        #expect(pages == HomePages(reading, frame: reading.safeArea))
    }

    @Test func homeHasAnUpperAndALowerPageTurnedWhileBent() throws {
        let reading = reading(.turned(bent: true), statusBarHidden: false)
        let pages = try #require(HomePages(reading, frame: reading.safeArea))
        #expect(!pages.upright)
        #expect(pages.first == 373.5)
        #expect(pages.gap == 40)
        #expect(pages.second == 421.5)
    }

    @Test func flatHomeIsLaidOutAsOnAnIPadInBothDirections() {
        for pose in [Pose.upright(bent: false), .turned(bent: false)] {
            let reading = reading(pose, statusBarHidden: false)
            #expect(HomePages(reading, frame: reading.safeArea) == nil, "\(pose)")
        }
    }

    @Test func homeKeepsItsColumnOnTheCoverAndOnADisplayThatDoesNotFold() {
        let cover = reading(.cover, statusBarHidden: false)
        #expect(HomePages(cover, frame: cover.safeArea) == nil)
        #expect(HomePages(plainPad, frame: plainPad.safeArea) == nil)
    }

    @Test func aPageTooSmallIsNoPage() {
        let reading = reading(.upright(bent: true), statusBarHidden: false)
        #expect(HomePages(reading, frame: rect(0, 0, 560, 635)) == nil)
    }

    @Test func overlaysSitOnTheHalfWhereTheSystemPutsItsAlertsWhileBent() throws {
        // Leading when upright, lower when turned.
        let upright = try #require(FoldHalves(reading(.upright(bent: true), statusBarHidden: false)))
        #expect(upright.card == rect(0, 0, 455.5, 635))
        #expect(upright.second == rect(495.5, 0, 371.5, 635))
        let turned = try #require(FoldHalves(reading(.turned(bent: true), statusBarHidden: false)))
        #expect(turned.card == rect(0, 495.5, 669, 421.5))
        #expect(turned.first == rect(0, 82, 669, 373.5))
    }

    @Test func bentWelcomeSitsOnAHalfAndACardIsNeverPaddedOutward() throws {
        let book = try #require(FoldHalves(reading(.upright(bent: true), statusBarHidden: false)))
        #expect(book.area(for: .welcome) == book.card)
        let standing = try #require(FoldHalves(reading(.turned(bent: true), statusBarHidden: false)))
        #expect(standing.area(for: .welcome) == standing.card)
        // A navigation bar takes the top 60 points of the space: a view keeps
        // to its area, and is never padded outward.
        let space = CGRect(x: 0, y: 60, width: 867, height: 575)
        #expect(book.insets(for: .card, in: space).trailing == space.maxX - book.card.maxX)
        let around = book.insets(for: .welcome, in: space)
        #expect(around.top >= 0 && around.leading >= 0 && around.bottom >= 0 && around.trailing >= 0)
        // A space of the half's own leaves no padding.
        #expect(book.insets(for: .card, in: book.card) == FoldInsets())
    }

    @Test func theBootSitsOnTheUpperHalfWhenStandingAndOnTheAlertsHalfWhileBentUpright() throws {
        let standing = try #require(FoldHalves(reading(.turned(bent: true), statusBarHidden: false)))
        #expect(standing.area(for: .boot) == rect(0, 82, 669, 373.5))
        #expect(standing.area(for: .boot) == standing.first)
        let book = try #require(FoldHalves(reading(.upright(bent: true), statusBarHidden: false)))
        #expect(book.area(for: .boot) == book.card)
    }

    @Test func aCardKeepsTheHalfWhereTheSystemPutsItsAlertsWhileBent() throws {
        for pose in [Pose.upright(bent: true), .turned(bent: true)] {
            let halves = try #require(FoldHalves(reading(pose, statusBarHidden: false)))
            #expect(halves.area(for: .card) == halves.card)
            #expect(halves.area(for: .welcome) == halves.card)
        }
    }

    @Test func noPlaceOfAScreenCrossesTheFoldBandWhileBent() throws {
        for pose in [Pose.upright(bent: true), .turned(bent: true)] {
            let read = reading(pose, statusBarHidden: false)
            let band = try #require(read.division?.frame)
            let halves = try #require(FoldHalves(read))
            for screen in [FoldScreen.card, .boot, .welcome] {
                #expect(!halves.area(for: screen).intersects(band), "\(screen) bent \(pose)")
            }
        }
    }

    @Test func theFileBrowsersImportIsInTheToolbarOnTheCoverAlone() {
        #expect(FoldPose.cover.importIsInToolbar)
        for pose in [FoldPose.plain, .upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false)] {
            #expect(!pose.importIsInToolbar)
        }
    }

    @Test func aSheetTurnedAndBentRisesToTwelvePointsBelowTheFoldAndStops() {
        for hidden in [true, false] {
            let reading = reading(.turned(bent: true), statusBarHidden: hidden)
            // The safe area ends at 917 whether or not the status bar shows.
            #expect(FoldSheet.detentHeight(reading) == 917 - 495.5 - 12)
        }
    }

    @Test func aSheetKeepsTheSystemsPlacementOnTheCoverUprightAndWhileFlat() {
        #expect(FoldSheet.detentHeight(reading(.cover)) == nil)
        #expect(FoldSheet.detentHeight(reading(.upright(bent: true))) == nil)
        #expect(FoldSheet.detentHeight(reading(.upright(bent: false))) == nil)
        #expect(FoldSheet.detentHeight(reading(.turned(bent: false))) == nil)
    }

    @Test func aSheetNeverShrinksBelowTwoHundredPoints() {
        var small = reading(.turned(bent: true))
        small.safeArea = rect(0, 0, 669, 600)
        #expect(FoldSheet.detentHeight(small) == 200)
    }
}

struct FoldRotationTests {
    @Test func theInnerDisplayTurnsAsAnIPadDoesAndTheCoverAsAnIPhoneDoes() {
        // An iPad turns.
        #expect(FoldPose.plain.interfaceRotates(idiomIsPhone: false))
        // An iPhone does not, and neither does the cover.
        #expect(!FoldPose.plain.interfaceRotates(idiomIsPhone: true))
        #expect(!FoldPose.cover.interfaceRotates(idiomIsPhone: true))
        // The inner display turns in every pose, though the device is a phone.
        for pose in [FoldPose.upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false)] {
            #expect(pose.interfaceRotates(idiomIsPhone: true), "\(pose)")
        }
    }

    @Test func theHostDrivesTheGuestInASessionOnTheInnerDisplayAndNotOnTheCover() {
        let sessionPhases: [Phase] = [.booting(.normal), .running(.normal), .running(.recovery)]
        for phase in sessionPhases {
            let inner = SessionOrientationPolicy(
                phase: phase, interfaceRotates: FoldPose.upright(bent: true).interfaceRotates(idiomIsPhone: true))
            #expect(inner.hostDrivesGuestRotation, "\(phase)")
            let cover = SessionOrientationPolicy(
                phase: phase, interfaceRotates: FoldPose.cover.interfaceRotates(idiomIsPhone: true))
            #expect(!cover.hostDrivesGuestRotation, "\(phase)")
        }
        for phase in [Phase.home, .failed] {
            let inner = SessionOrientationPolicy(
                phase: phase, interfaceRotates: FoldPose.turned(bent: false).interfaceRotates(idiomIsPhone: true))
            #expect(!inner.hostDrivesGuestRotation, "\(phase)")
        }
    }

    @Test func movingBetweenTheCoverAndTheInnerDisplayIsAChangeTheSceneRootActsOn() {
        final class Token {}
        let scene = Token(), driver = Token()
        func inputs(rotates: Bool) -> SceneUpdateInputs {
            SceneUpdateInputs(
                scene: ObjectIdentifier(scene), driver: ObjectIdentifier(driver),
                sceneSize: CGSize(width: 466, height: 678), screenSize: CGSize(width: 466, height: 678),
                interfaceOrientation: 1, phase: .running(.normal), interfaceRotates: rotates)
        }
        #expect(inputs(rotates: true) != inputs(rotates: false))
        #expect(inputs(rotates: true) == inputs(rotates: true))
    }
}

/// The cover's guest once Android has been told the camera (`EdgesAreaRule`): the whole cover, the camera's
/// column included, with the side keys closed on the display's own edge below the camera and not an open
/// column over Android's content. Nothing else of the plan, and nothing on the inner display, moves.
struct SessionPlanHousingTests {
    private let poses: [Pose] = [
        .cover, .coverLeadingStrip, .upright(bent: true), .upright(bent: false), .turned(bent: true), .turned(bent: false),
    ]

    @Test func theCoverTakesItsWholeWindowOnceTheCameraIsToldAndOnlyUnderTheWholeScreen() throws {
        let read = reading(.cover)
        let told = try #require(SessionPlan(read, area: .whole, housingCovered: true))
        #expect(told.guest == rect(0, 0, 466, 678))
        #expect(told.guest == read.window)
        let waiting = try #require(SessionPlan(read, area: .whole, housingCovered: false))
        #expect(waiting.guest == rect(0, 0, 382, 678))
        // The default is to wait, as on an image that tells Android nothing.
        #expect(SessionPlan(read, area: .bottom) == waiting)
        let off = try #require(SessionPlan(read, area: .safeArea, housingCovered: true))
        #expect(off.guest == rect(0, 0, 382, 644), "the switch off is the safe area whatever Android was told")
    }

    @Test func theLeadingStripCoverTakesItsWholeWindowToo() throws {
        let read = reading(.coverLeadingStrip)
        let told = try #require(SessionPlan(read, area: .whole, housingCovered: true))
        #expect(told.guest == read.window)
        #expect(try #require(SessionPlan(read, area: .bottom)).guest == rect(84, 0, 594, 466))
    }

    /// What the camera being told moves of Andarium's own pieces: the keys alone, from the strip's column to
    /// the closed keys of an edge. The place the keys, the statistics and the notices keep to, the safe
    /// area's, stays where it was.
    @Test func onlyTheFormOfTheKeysChangesWhenTheCameraIsTold() throws {
        for pose in [Pose.cover, .coverLeadingStrip] {
            for statusBarHidden in [true, false] {
                let read = reading(pose, statusBarHidden: statusBarHidden)
                let told = try #require(SessionPlan(read, area: .whole, housingCovered: true))
                let waiting = try #require(SessionPlan(read, area: .whole, housingCovered: false))
                #expect(told.controls == waiting.controls && told.hud == waiting.hud, "\(pose)")
                #expect(told.guest.contains(waiting.guest) && told.guest.contains(told.controls), "\(pose)")
                #expect(read.sessionSafeArea.contains(told.controls), "\(pose): the controls stay in the safe area")
                guard case .rail = waiting.keys else { Issue.record("\(pose): waiting, the keys are \(waiting.keys)"); continue }
                #expect(told.keys == .edge, "\(pose): told, the keys are \(told.keys)")
            }
        }
    }

    /// The cover in each state of Home's "Screen area": the keys are the strip's column wherever the guest is
    /// beside the strip (Safe area, Extend to bottom, Whole screen before Android has been told the camera,
    /// and after a fall back to Extend to bottom's area), and the closed keys of an edge once the guest takes
    /// the camera's column too (Whole screen, told).
    @Test func theCoversKeysAreTheColumnBesideTheGuestAndTheClosedKeysOnceTheGuestTakesTheColumn() throws {
        let states: [(area: ScreenArea, told: Bool, column: Bool)] = [
            (.safeArea, false, true), (.safeArea, true, true),
            (.bottom, false, true), (.bottom, true, true),
            (.whole, false, true), (.whole, true, false),
        ]
        for pose in [Pose.cover, .coverLeadingStrip] {
            for statusBarHidden in [true, false] {
                let read = reading(pose, statusBarHidden: statusBarHidden)
                for state in states {
                    let plan = try #require(SessionPlan(read, area: state.area, housingCovered: state.told))
                    let why = "\(pose), \(state.area), told \(state.told), status bar hidden \(statusBarHidden)"
                    if state.column {
                        guard case .rail(let rail) = plan.keys else {
                            Issue.record("\(why): the keys are \(plan.keys)")
                            continue
                        }
                        // Beside the guest, in the strip, below what the system keeps at its top.
                        #expect(plan.guest.intersection(rail).isEmpty, "\(why)")
                        #expect(!read.sessionSafeArea.intersects(rail), "\(why)")
                    } else {
                        #expect(plan.keys == .edge, "\(why): the keys are \(plan.keys)")
                        #expect(plan.guest == read.window, "\(why): the guest is the whole cover")
                    }
                }
            }
        }
    }

    /// Once the camera is told, the statistics and the notices are laid out as the inner display and an iPhone
    /// lay them out for a guest that fills the display: on the safe area, which keeps the camera's strip, the
    /// rounded corners and the home indicator's strip out of them. The keys keep to a frame of their own
    /// (`SessionPlan.keysFrame`, below).
    @Test func onceToldTheKeysTheStatisticsAndTheNoticesKeepClearOfTheCameraAndTheStrip() throws {
        for pose in [Pose.cover, .coverLeadingStrip] {
            for statusBarHidden in [true, false] {
                let read = reading(pose, statusBarHidden: statusBarHidden)
                let plan = try #require(SessionPlan(read, area: .whole, housingCovered: true))
                let why = "\(pose), status bar hidden \(statusBarHidden)"
                #expect(plan.keys == .edge, "\(why)")
                let safe = read.sessionSafeArea
                #expect(plan.controls == safe && plan.hud == safe, "\(why)")
                #expect(plan.guest.contains(plan.controls), "\(why)")
                for piece in [plan.controls, plan.hud] {
                    #expect(safe.contains(piece), "\(why): \(piece) is not in the safe area \(safe)")
                    for occlusion in read.occlusions {
                        #expect(!piece.intersects(occlusion), "\(why): \(piece) meets what the system keeps at \(occlusion)")
                    }
                }
                // The statistics hang from the same top the notices did in the column's form.
                let waiting = try #require(SessionPlan(read, area: .whole, housingCovered: false))
                #expect(plan.hud == waiting.hud, "\(why)")
            }
        }
    }

    /// The display's rounded shape: whether `point` is on the display and not cut off by a corner.
    private func isOnTheDisplay(_ point: CGPoint, window: CGRect, radii: (tl: CGFloat, tr: CGFloat, bl: CGFloat, br: CGFloat)) -> Bool {
        guard point.x >= window.minX, point.x <= window.maxX, point.y >= window.minY, point.y <= window.maxY else { return false }
        // Each corner: the centre of its arc, and which way is outward from it.
        let corners: [(centre: CGPoint, radius: CGFloat, outward: CGPoint)] = [
            (CGPoint(x: window.minX + radii.tl, y: window.minY + radii.tl), radii.tl, CGPoint(x: -1, y: -1)),
            (CGPoint(x: window.maxX - radii.tr, y: window.minY + radii.tr), radii.tr, CGPoint(x: 1, y: -1)),
            (CGPoint(x: window.minX + radii.bl, y: window.maxY - radii.bl), radii.bl, CGPoint(x: -1, y: 1)),
            (CGPoint(x: window.maxX - radii.br, y: window.maxY - radii.br), radii.br, CGPoint(x: 1, y: 1)),
        ]
        for corner in corners {
            let beyondTheCentre = (point.x - corner.centre.x) * corner.outward.x > 0 && (point.y - corner.centre.y) * corner.outward.y > 0
            if beyondTheCentre, hypot(point.x - corner.centre.x, point.y - corner.centre.y) > corner.radius { return false }
        }
        return true
    }

    /// What the Simulator reports of the cover's corners (`GuestEdgesTests`).
    private let coverRadii = (tl: CGFloat(8), tr: CGFloat(59), bl: CGFloat(8), br: CGFloat(59))

    /// The closed keys of the cover once the guest has the camera's column too sit on the edge the display
    /// ends in, as an iPhone's do, and not on the safe area's, which is inside the guest, in the middle of what
    /// is seen: the touch frame touches the display's edge at every place along it, on either edge, clear of
    /// the camera and the block the system keeps beside it, and of the rounded corners (the glass, which is
    /// inset from the edge by `ClosedKeysPlacement.edgeInset`), and is the size it is everywhere else. By
    /// default they are as far down as an iPhone's, 0.32 of the safe area.
    @Test func theClosedKeysTouchTheEdgeTheDisplayEndsInOnceTheGuestTakesTheCamerasColumn() throws {
        for statusBarHidden in [true, false] {
            let read = reading(.cover, statusBarHidden: statusBarHidden)
            let plan = try #require(SessionPlan(read, area: .whole, housingCovered: true))
            let safe = read.sessionSafeArea
            #expect(plan.keys == .edge)
            #expect(read.window.contains(plan.keysFrame) && plan.guest.contains(plan.keysFrame))
            #expect(plan.keysFrame.minX == read.window.minX && plan.keysFrame.maxX == read.window.maxX, "the whole width")
            #expect(plan.keysFrame.minY == safe.minY && plan.keysFrame.maxY == safe.maxY, "the safe area's height")
            // The camera's block is cleared, with the gap the strip's column keeps below it.
            let block = read.occlusions.map(\.maxY).max() ?? 0
            #expect(plan.keysClearance == block + SessionPlan.railTopGap - safe.minY, "status bar hidden \(statusBarHidden)")
            let height = plan.keysFrame.height
            let fractions = ClosedKeysPlacement.fractions(inHeight: height, clearance: plan.keysClearance)
            let swept = Array(stride(from: CGFloat(0), through: 1, by: 0.05)) + [fractions.lowerBound, fractions.upperBound]
            for leading in [false, true] {
                for fraction in swept {
                    let local = ClosedKeysPlacement.frame(
                        in: plan.keysFrame.size, leading: leading, fraction: fraction, clearance: plan.keysClearance)
                    let frame = local.offsetBy(dx: plan.keysFrame.minX, dy: plan.keysFrame.minY)
                    let why = "\(leading ? "leading" : "trailing") edge, \(fraction) of the way down, status bar hidden \(statusBarHidden): \(frame)"
                    #expect(leading ? frame.minX == read.window.minX : frame.maxX == read.window.maxX, "not on the display's edge: \(why)")
                    #expect(frame.size == ClosedKeysPlacement.size, "\(why)")
                    #expect(plan.keysFrame.contains(frame), "\(why)")
                    for occlusion in read.occlusions {
                        #expect(!frame.intersects(occlusion), "under what the system keeps at \(occlusion): \(why)")
                    }
                    let glassX = leading ? frame.minX + ClosedKeysPlacement.edgeInset : frame.maxX - ClosedKeysPlacement.edgeInset
                    for y in [frame.minY, frame.maxY] {
                        #expect(isOnTheDisplay(CGPoint(x: glassX, y: y), window: read.window, radii: coverRadii), "in a rounded corner: \(why)")
                    }
                }
                // Where a drag or a move leaves the keys they are where the finger is: nothing of the range is clamped away.
                for fraction in [fractions.lowerBound, 0.5, 0.8] {
                    let frame = ClosedKeysPlacement.frame(
                        in: plan.keysFrame.size, leading: leading, fraction: fraction, clearance: plan.keysClearance)
                    #expect(abs(frame.midY - height * fraction) < 0.001, "\(leading), \(fraction): the keys are at \(frame.midY)")
                }
            }
            let initial = ClosedKeysPlacement.frame(
                in: plan.keysFrame.size, leading: false, fraction: ClosedKeysPlacement.initialFraction, clearance: plan.keysClearance)
            // In a session the block is the strip's own and the default is clear of it; with the status bar shown
            // (Home) the keys would start under the taller block and stay below it.
            let defaultY = max(plan.keysClearance + ClosedKeysPlacement.verticalKeep, height * 0.32)
            #expect(abs(initial.midY - defaultY) < 0.001, "the default height is an iPhone's: \(initial)")
            if statusBarHidden { #expect(abs(initial.midY - height * 0.32) < 0.001) }
        }
    }

    /// The open keys come out of the same edge, a group 112 points wide in Android (Settings, Back and Home
    /// beside Power and volume) and one column 52 points wide in Recovery (Power, Up, Down, Settings), and never
    /// rest on the camera or the block the system keeps beside it, or in a rounded corner, wherever a drag or
    /// VoiceOver's moves took the closed keys they came from. The camera and its block are the reading's own.
    @Test func theOpenKeysStayClearOfTheCameraAndTheCornersWhereverTheyComeFrom() throws {
        for statusBarHidden in [true, false] {
            let read = reading(.cover, statusBarHidden: statusBarHidden)
            let plan = try #require(SessionPlan(read, area: .whole, housingCovered: true))
            let fractions = ClosedKeysPlacement.fractions(inHeight: plan.keysFrame.height, clearance: plan.keysClearance)
            let swept = Array(stride(from: CGFloat(0), through: 1, by: 0.02)) + [fractions.lowerBound, fractions.upperBound]
            for leading in [false, true] {
                for recovery in [false, true] {
                    for fraction in swept {
                        let local = OpenKeysPlacement.frame(
                            in: plan.keysFrame.size, leading: leading, recovery: recovery, fraction: fraction,
                            clearance: plan.keysClearance)
                        let frame = local.offsetBy(dx: plan.keysFrame.minX, dy: plan.keysFrame.minY)
                        let why = "\(leading ? "leading" : "trailing"), recovery \(recovery), \(fraction), status bar hidden \(statusBarHidden): \(frame)"
                        #expect(
                            frame.size == CGSize(width: recovery ? 52 : 112, height: recovery ? 268 : 196), "\(why)")
                        #expect(read.window.contains(frame), "off the display: \(why)")
                        #expect(
                            leading ? frame.minX == read.window.minX + OpenKeysPlacement.edgeGap
                                : frame.maxX == read.window.maxX - OpenKeysPlacement.edgeGap, "not beside the edge: \(why)")
                        for occlusion in read.occlusions {
                            #expect(!frame.intersects(occlusion), "on what the system keeps at \(occlusion): \(why)")
                        }
                        for corner in [CGPoint(x: frame.minX, y: frame.minY), CGPoint(x: frame.maxX, y: frame.minY),
                            CGPoint(x: frame.minX, y: frame.maxY), CGPoint(x: frame.maxX, y: frame.maxY)] {
                            #expect(isOnTheDisplay(corner, window: read.window, radii: coverRadii), "in a rounded corner: \(why)")
                        }
                    }
                }
            }
        }
    }

    /// The turned cover has its strip on the leading side: the keys touch the display's trailing edge, as they
    /// did, and its leading edge, in the strip, below the camera's block.
    @Test func theTurnedCoversKeysAreOnTheDisplaysOwnEdgesToo() throws {
        let read = reading(.coverLeadingStrip)
        let plan = try #require(SessionPlan(read, area: .whole, housingCovered: true))
        #expect(plan.keysFrame.minX == read.window.minX && plan.keysFrame.maxX == read.window.maxX)
        for leading in [false, true] {
            for fraction in stride(from: CGFloat(0), through: 1, by: 0.05) {
                let size = plan.keysFrame.size
                let closed = ClosedKeysPlacement.frame(in: size, leading: leading, fraction: fraction, clearance: plan.keysClearance)
                    .offsetBy(dx: plan.keysFrame.minX, dy: plan.keysFrame.minY)
                let open = OpenKeysPlacement.frame(in: size, leading: leading, recovery: false, fraction: fraction, clearance: plan.keysClearance)
                    .offsetBy(dx: plan.keysFrame.minX, dy: plan.keysFrame.minY)
                #expect(leading ? closed.minX == read.window.minX : closed.maxX == read.window.maxX, "\(closed)")
                for frame in [closed, open] {
                    #expect(read.window.contains(frame))
                    for occlusion in read.occlusions { #expect(!frame.intersects(occlusion), "\(frame) is in \(occlusion)") }
                }
            }
        }
    }

    /// Nothing else moves: the frame of the keys is the controls' wherever the guest does not take the camera's
    /// column, with no clearance, on every pose, option and answer.
    @Test func theKeysFrameIsTheControlsExceptOnTheCoverOnceTheGuestTakesTheColumn() throws {
        for pose in poses {
            for statusBarHidden in [true, false] {
                let read = reading(pose, statusBarHidden: statusBarHidden)
                for area in [ScreenArea.safeArea, .bottom, .whole] {
                    for told in [false, true] {
                        let plan = try #require(SessionPlan(read, area: area, housingCovered: told))
                        let why = "\(pose), \(area), told \(told), status bar hidden \(statusBarHidden)"
                        var onTheCover = false
                        switch pose {
                        case .cover, .coverLeadingStrip: onTheCover = true
                        default: break
                        }
                        if onTheCover && area == .whole && told {
                            #expect(plan.keysFrame != plan.controls && plan.keysClearance > 0, "\(why)")
                        } else {
                            #expect(plan.keysFrame == plan.controls && plan.keysClearance == 0, "\(why)")
                        }
                    }
                }
            }
        }
    }

    /// An iPhone's, an iPad's and the inner display's keys, which keep no clearance, are placed as they always
    /// were: the closed ones on the frame's own edge, centred 18 points inside it, `fraction` of the way down,
    /// 70 points from its top and its foot at the least; the open ones 8 points from the edge, centred 118
    /// points (Android's group, 196 high) or 154 points (Recovery's column, 268 high) from the top and the
    /// foot at the least; a drag between 0.1 and 0.9 of the height.
    @Test func theKeysSitOnTheirFramesEdgeAsTheyAlwaysDid() {
        for size in [CGSize(width: 402, height: 874), CGSize(width: 834, height: 1194), CGSize(width: 951, height: 635), CGSize(width: 100, height: 120)] {
            #expect(ClosedKeysPlacement.fractions(inHeight: size.height) == 0.1...0.9)
            for fraction in [CGFloat(0), 0.1, 0.32, 0.5, 0.9, 1] {
                for leading in [false, true] {
                    let closed = ClosedKeysPlacement.frame(in: size, leading: leading, fraction: fraction)
                    #expect(closed.midX == (leading ? 18 : size.width - 18), "\(size), \(leading)")
                    #expect(closed.midY == min(max(70, size.height * fraction), size.height - 70), "\(size), \(fraction)")
                    #expect(closed.size == CGSize(width: 36, height: 124))
                    for recovery in [false, true] {
                        let open = OpenKeysPlacement.frame(in: size, leading: leading, recovery: recovery, fraction: fraction)
                        let width: CGFloat = recovery ? 52 : 112
                        let height: CGFloat = recovery ? 268 : 196
                        let keep: CGFloat = recovery ? 154 : 118
                        #expect(open.midX == (leading ? 8 + width / 2 : size.width - 8 - width / 2), "\(size), \(leading), \(recovery)")
                        #expect(
                            open.midY == min(max(keep, size.height * fraction), max(keep, size.height - keep)),
                            "\(size), \(fraction), \(recovery)")
                        #expect(open.size == CGSize(width: width, height: height))
                    }
                }
            }
        }
    }

    /// Android's answer arrives a moment after the start and a fall back follows a change of the need: the
    /// keys change form each way, the guest is resized once each way, and Safe area and Extend to bottom
    /// change nothing of the keys whatever Android is told.
    @Test func theKeysChangeFormWithTheGuestWhereAndroidsAnswerComesAndGoes() throws {
        for pose in [Pose.cover, .coverLeadingStrip] {
            let read = reading(pose)
            let waiting = try #require(SessionPlan(read, area: .whole, housingCovered: false))
            let told = try #require(SessionPlan(read, area: .whole, housingCovered: true))
            guard case .rail = waiting.keys else { Issue.record("\(pose): \(waiting.keys)"); continue }
            #expect(told.keys == .edge, "\(pose)")
            #expect(SessionPlan.resizesGuest(from: waiting, to: told), "\(pose)")
            #expect(SessionPlan.resizesGuest(from: told, to: waiting), "\(pose)")
            for area in [ScreenArea.safeArea, .bottom] {
                let kept = try #require(SessionPlan(read, area: area, housingCovered: false))
                let held = try #require(SessionPlan(read, area: area, housingCovered: true))
                #expect(kept == held, "\(pose), \(area)")
            }
        }
    }

    // MARK: The keys' form from the start of a run

    /// The plan as the application composes it (`AppModel.sessionPlan`): the area the rule gives for what the boot's
    /// exchanges have come to, the camera told when the guest takes the whole screen, and the keys on the display's
    /// edge from the start of a run under Whole screen until an exchange fails.
    private func composed(
        _ read: FoldReading, option: ScreenArea = .whole, helper: Bool = true, link: EdgesLink, need: EdgesPayload?
    ) throws -> SessionPlan {
        let kind = EdgesAreaRule.area(
            option: option, helper: helper, bottomIsSafe: false, outcome: link.outcome, covered: link.covered(need))
        let area: ScreenArea = switch kind {
        case .safe: .safeArea
        case .bottom: .bottom
        case .whole: .whole
        }
        return try #require(SessionPlan(
            read, area: area, housingCovered: kind == .whole,
            keysOnTheDisplayEdge: EdgesAreaRule.coverKeysOnTheEdge(option: option, helper: helper, outcome: link.outcome)))
    }

    /// Under Whole screen the cover's keys are the closed ones of its edge from the first frame of a run, before
    /// Android has answered: the guest is what it was (the safe area, nothing beyond it), the statistics and the
    /// controls are where they were, and the strip beside the guest holds the keys' handle alone, at the place
    /// the answer leaves it.
    @Test func theCoversKeysAreTheClosedOnesFromTheStartOfARunBeforeAndroidAnswers() throws {
        for pose in [Pose.cover, .coverLeadingStrip] {
            for statusBarHidden in [true, false] {
                let read = reading(pose, statusBarHidden: statusBarHidden)
                let why = "\(pose), status bar hidden \(statusBarHidden)"
                var link = EdgesLink()
                link.guestStarted()
                let start = try composed(read, link: link, need: LinkRig.housing)
                #expect(start.keys == .edge, "\(why): the keys at the start are \(start.keys)")
                #expect(start.guest == read.sessionSafeArea, "\(why): the guest takes nothing beyond the safe area yet")
                let column = try #require(SessionPlan(read, area: .safeArea))
                #expect(start.controls == column.controls && start.hud == column.hud, "\(why)")
                let told = try #require(SessionPlan(read, area: .whole, housingCovered: true))
                #expect(start.keysFrame == told.keysFrame && start.keysClearance == told.keysClearance, "\(why): the same place")
                #expect(start.keysFrame.minX == read.window.minX && start.keysFrame.maxX == read.window.maxX, "\(why)")
                // The same handle, the same fractions: nothing moves when the answer comes.
                #expect(
                    ClosedKeysPlacement.fractions(inHeight: start.keysFrame.height, clearance: start.keysClearance)
                        == ClosedKeysPlacement.fractions(inHeight: told.keysFrame.height, clearance: told.keysClearance), "\(why)")
            }
        }
    }

    /// An exchange that fails (a refusal, an answer that does not match, no answer within the limit) gives the
    /// keys back their column beside the guest, which is Whole screen kept to the safe area; an exchange that is
    /// answered afterwards takes it away again.
    @Test func aFailedExchangeShowsTheColumnAndALaterAnswerTheEdgeAgain() throws {
        let replies: [(String, (EdgesLink.Ticket) -> EdgesLink.Reply)] = [
            ("unreachable", { _ in .unreachable }),
            ("refused", { LinkRig.answer($0, .refused(.range)) }),
            ("no answer", { LinkRig.timeout($0, pending: false) }),
        ]
        for pose in [Pose.cover, .coverLeadingStrip] {
            let read = reading(pose)
            for (name, reply) in replies {
                let rig = LinkRig()
                rig.link.guestStarted()
                let ticket = try #require(rig.up())
                #expect(try composed(read, link: rig.link, need: LinkRig.housing).keys == .edge, "\(pose), \(name): pending")
                rig.finish(ticket, reply(ticket))
                #expect(rig.link.outcome == .failed, "\(pose), \(name)")
                let failed = try composed(read, link: rig.link, need: LinkRig.housing)
                guard case .rail = failed.keys else { Issue.record("\(pose), \(name): failed, the keys are \(failed.keys)"); continue }
                #expect(failed.guest == read.sessionSafeArea && failed.keysFrame == failed.controls, "\(pose), \(name)")
                // The next exchange, answered: the closed keys again, and the guest has the whole cover.
                let next = try #require(rig.trigger(LinkRig.housing))
                guard case .rail = try composed(read, link: rig.link, need: LinkRig.housing).keys else {
                    Issue.record("\(pose), \(name): the next exchange is pending, the column stays"); continue
                }
                rig.finish(next, LinkRig.answer(next))
                let answered = try composed(read, link: rig.link, need: LinkRig.housing)
                #expect(answered.keys == .edge && answered.guest == read.window, "\(pose), \(name): answered")
            }
        }
    }

    /// A boot, a fold and Android's answer do not change the form of the keys while the exchange is pending: from
    /// a boot told nothing, from a boot told the shape and across a fold that changes what Android is told, the
    /// keys are the closed ones at one place, until an exchange fails.
    @Test func aBootAndAFoldDoNotChangeTheFormOrThePlaceOfTheKeysWhileTheExchangeIsPending() throws {
        let read = reading(.cover)
        let told = try #require(SessionPlan(read, area: .whole, housingCovered: true))
        func steady(_ rig: LinkRig, need: EdgesPayload?, _ step: String) throws {
            let plan = try composed(read, link: rig.link, need: need)
            #expect(plan.keys == .edge, "\(step): the keys are \(plan.keys)")
            #expect(plan.keysFrame == told.keysFrame && plan.keysClearance == told.keysClearance, "\(step): the place")
        }
        for toldAtBoot in [false, true] {
            let rig = LinkRig()
            if toldAtBoot { rig.link.startTold(LinkRig.housing) } else { rig.link.guestStarted() }
            try steady(rig, need: LinkRig.housing, "boot, told at boot \(toldAtBoot)")
            let first = try #require(rig.up())
            try steady(rig, need: LinkRig.housing, "Android up, told at boot \(toldAtBoot)")
            // A fold during the exchange: a need the exchange in flight does not cover.
            _ = rig.trigger(LinkRig.wideBand)
            try steady(rig, need: LinkRig.wideBand, "fold during the first exchange, told at boot \(toldAtBoot)")
            let follow = try #require(rig.finish(first, LinkRig.answer(first), need: LinkRig.wideBand).next)
            try steady(rig, need: LinkRig.wideBand, "the follow-up is pending, told at boot \(toldAtBoot)")
            rig.finish(follow, LinkRig.answer(follow), need: LinkRig.wideBand)
            #expect(rig.link.outcome == .told)
            try steady(rig, need: LinkRig.wideBand, "answered, told at boot \(toldAtBoot)")
            // A fold that Android does not hold a shape for: the exchange for it is pending.
            let again = try #require(rig.trigger(LinkRig.housing))
            try steady(rig, need: LinkRig.housing, "fold after the answer, told at boot \(toldAtBoot)")
            rig.finish(again, .unreachable, need: LinkRig.housing)
            guard case .rail = try composed(read, link: rig.link, need: LinkRig.housing).keys else {
                Issue.record("failed after a fold, told at boot \(toldAtBoot): the keys are not the column"); continue
            }
        }
    }

    /// Nothing else changes: under Safe area, Extend to bottom and without the helper the form is the one the guest
    /// has, as before, and the inner display's is the edge's.
    @Test func theKeysFromTheStartTouchNoOtherOptionNorDisplay() throws {
        let read = reading(.cover)
        var link = EdgesLink()
        link.guestStarted()
        for (option, helper) in [(ScreenArea.safeArea, true), (.bottom, true), (.bottom, false), (.whole, false)] {
            #expect(!EdgesAreaRule.coverKeysOnTheEdge(option: option, helper: helper, outcome: .none), "\(option) \(helper)")
            let plan = try composed(read, option: option, helper: helper, link: link, need: LinkRig.housing)
            guard case .rail = plan.keys else { Issue.record("\(option), helper \(helper): the keys are \(plan.keys)"); continue }
        }
        for pose in poses.dropFirst(2) {
            let inner = reading(pose)
            #expect(
                SessionPlan(inner, area: .bottom, housingCovered: false, keysOnTheDisplayEdge: true)
                    == SessionPlan(inner, area: .bottom), "\(pose)")
        }
        for area in ScreenArea.allCases {
            #expect(SessionPlan(plainPhone, area: area, housingCovered: true, keysOnTheDisplayEdge: true) == nil)
        }
    }

    @Test func theInnerDisplayHasNoHousingAndNeverWaits() throws {
        for pose in poses.dropFirst(2) {
            let read = reading(pose)
            #expect(
                SessionPlan(read, area: .whole, housingCovered: true) == SessionPlan(read, area: .bottom), "\(pose)")
        }
    }

    /// Option 2 has no housing to wait for or to take: the cover's guest is the safe area carried down to the
    /// bottom edge, beside the camera's column, whatever Android was told.
    @Test func theCoverUnderOptionTwoNeverTakesTheCamerasColumn() throws {
        for pose in [Pose.cover, .coverLeadingStrip] {
            let read = reading(pose)
            let told = try #require(SessionPlan(read, area: .bottom, housingCovered: true))
            let waiting = try #require(SessionPlan(read, area: .bottom, housingCovered: false))
            #expect(told == waiting, "\(pose)")
            #expect(told.guest == read.sessionGuestArea, "\(pose)")
            #expect(told.guest.maxY == read.window.maxY && told.guest.width < read.window.width, "\(pose)")
        }
    }

    /// Option 3 and option 2 differ on the cover only by the camera's column, and on no other display at all.
    @Test func theTwoOptionsDifferOnlyOnTheCoverAndOnlyOnceTheCameraIsTold() throws {
        for pose in poses {
            let read = reading(pose)
            let two = try #require(SessionPlan(read, area: .bottom, housingCovered: true))
            let three = try #require(SessionPlan(read, area: .whole, housingCovered: true))
            switch pose {
            case .cover, .coverLeadingStrip: #expect(two != three, "\(pose)")
            default: #expect(two == three, "\(pose)")
            }
        }
    }

    @Test func aDisplayThatDoesNotFoldHasNoPlanWhateverIsTold() {
        for area in ScreenArea.allCases {
            #expect(SessionPlan(plainPhone, area: area, housingCovered: true) == nil)
            #expect(SessionPlan(plainPad, area: area, housingCovered: true) == nil)
        }
    }
}

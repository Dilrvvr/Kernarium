// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// What a start at launch waits for on a folding iPhone (`FoldReportWait.swift`): the hinge's first report, on the
// models that fold and nowhere else. The readings are what the iPhone Duo Simulator gives on iOS 27.2 with the inner
// display turned (the hinge across it), as the scene reads it at launch before the hinge has reported and after.

private func rect(_ x: CGFloat, _ y: CGFloat, _ w: CGFloat, _ h: CGFloat) -> CGRect {
    CGRect(x: x, y: y, width: w, height: h)
}

/// The turned inner display flat, after the hinge has reported.
private func turnedAfterTheHinge() -> ScreenReading {
    let window = rect(0, 0, 669, 951)
    let fold = FoldReading(
        window: window, safeArea: rect(0, 0, 669, 917), hinge: .fullyOpen,
        division: .init(frame: rect(0, 455.5, 669, 40), isActive: false))
    return ScreenReading(
        device: .phone, window: window, safeArea: fold.sessionSafeArea, corners: .uniform(55),
        cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3, fold: fold)
}

/// The same display at launch, before the hinge has reported: no fold, so the pose is plain, and the launch status
/// bar's inset on top of the window stays as if it were a housing.
private func turnedAtLaunch() -> ScreenReading {
    let window = rect(0, 0, 669, 951)
    return ScreenReading(
        device: .phone, window: window, safeArea: rect(0, 82, 669, 869), corners: .uniform(55),
        cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3)
}

private func coverAfterTheHinge() -> ScreenReading {
    let window = rect(0, 0, 466, 678)
    let fold = FoldReading(
        window: window, safeArea: rect(0, 0, 382, 644), hinge: .closed,
        occlusions: [rect(399.67, 29.33, 37, 37), rect(382, 0, 84, 82)])
    return ScreenReading(
        device: .phone, window: window, safeArea: fold.sessionSafeArea, occlusions: fold.occlusions,
        corners: ScreenReading.Corners(topLeft: 8, topRight: 59, bottomLeft: 8, bottomRight: 59),
        cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3, fold: fold)
}

private func phone(_ model: String, size: CGSize, top: CGFloat, radius: CGFloat) -> ScreenReading {
    ScreenReading(
        device: .phone, window: CGRect(origin: .zero, size: size),
        safeArea: rect(0, top, size.width, size.height - top - 34),
        occlusions: [rect(0, 0, size.width, 54)], corners: .uniform(radius), cornersWindow: size, model: model,
        nativeScale: 3)
}

struct FoldingModelTests {
    @Test func onlyTheDuoFolds() {
        #expect(FoldingModels.folds(model: "iPhone19,4"))
        // Every model the housing table holds is a phone that does not fold, whatever its housing.
        for model in HousingTable.notches.keys.sorted() + HousingTable.islands.keys.sorted() {
            #expect(!FoldingModels.folds(model: model), "\(model)")
        }
        for model in ["iPhone14,6", "iPhone17,3", "iPad17,2", "iPad14,3", "Mac16,1", "arm64", "RealityDevice14,1", ""] {
            #expect(!FoldingModels.folds(model: model), "\(model)")
        }
        #expect(!FoldingModels.folds(model: nil))
    }

    @Test func aFurtherFoldingModelIsOneIdentifier() {
        #expect(FoldingModels.identifiers == ["iPhone19,4"])
    }
}

struct FoldReportWaitRuleTests {
    @Test func aFoldingPhoneWhoseHingeHasNotReportedWaits() {
        #expect(FoldReportWait.awaitsHinge(turnedAtLaunch()))
        // The cover at launch is the same: a window of the cover's size, no fold yet.
        var cover = coverAfterTheHinge()
        cover.fold = nil
        #expect(FoldReportWait.awaitsHinge(cover))
    }

    @Test func aFoldingPhoneWhoseHingeHasReportedWaitsForNothing() {
        #expect(!FoldReportWait.awaitsHinge(turnedAfterTheHinge()))
        #expect(!FoldReportWait.awaitsHinge(coverAfterTheHinge()))
    }

    @Test func noOtherDeviceWaitsForAHinge() {
        let island = phone("iPhone19,2", size: CGSize(width: 402, height: 874), top: 62, radius: 62)
        let notch = phone("iPhone14,5", size: CGSize(width: 390, height: 844), top: 47, radius: 47.33)
        let homeButton = phone("iPhone14,6", size: CGSize(width: 375, height: 667), top: 0, radius: 0)
        let pad = ScreenReading(
            device: .pad, window: rect(0, 0, 834, 1210), safeArea: rect(0, 0, 834, 1190), corners: .uniform(32),
            cornersWindow: CGSize(width: 834, height: 1210), model: "iPad17,2", nativeScale: 2)
        let mac = ScreenReading(
            device: .mac, window: rect(0, 0, 1024, 768), safeArea: rect(0, 0, 1024, 768), model: "Mac16,1",
            nativeScale: 2)
        let vision = ScreenReading(
            device: .vision, window: rect(0, 0, 1280, 720), safeArea: rect(0, 0, 1280, 720), model: "RealityDevice14,1",
            nativeScale: 2)
        for (name, reading) in [
            ("an island iPhone", island), ("a notch iPhone", notch), ("an iPhone with a home button", homeButton),
            ("an iPad", pad), ("a Mac", mac), ("a Vision Pro", vision),
        ] {
            #expect(!FoldReportWait.awaitsHinge(reading), "\(name)")
        }
        // A folding model's identifier on a device that is not a phone is not a phone that folds (an iPad app on a
        // Mac reports the Mac's identifier, and never this one; the rule does not depend on it).
        var odd = pad
        odd.model = "iPhone19,4"
        #expect(!FoldReportWait.awaitsHinge(odd))
        #expect(!FoldReportWait.awaitsHinge(nil), "before the first reading nothing is known of the model")
        var unknown = turnedAtLaunch()
        unknown.model = nil
        #expect(!FoldReportWait.awaitsHinge(unknown))
    }

    @Test func theDefaultBoundIsLongerThanTheScenesWaitAndShortEnoughToNotBeFeltAsAHang() {
        #expect(FoldReportWait.bound > .milliseconds(500))
        #expect(FoldReportWait.bound <= .seconds(5))
    }
}

/// Why the start waits: the reading before the hinge has reported gives the display another shape than the one it
/// needs, and a start that holds it tells Android nothing at boot (`AppModel.edgesBootTelling` compares the shape
/// held with the need at the launch).
struct FoldReportWaitCauseTests {
    private func body(_ reading: ScreenReading) -> String? {
        GuestEdges.need(for: reading, bottomDeferred: true, area: .whole, pixelsPerPoint: 2)?.payload.body?.canonical
    }

    @Test func theTurnedInnerDisplayBeforeTheHingeNeedsAnotherShapeThanAfter() {
        #expect(body(turnedAfterTheHinge()) == "top=- bottom=- rt=110 rb=110 pad=33")
        #expect(body(turnedAtLaunch()) == "top=- bottom=- rt=0 rb=110 pad=0")
        #expect(body(turnedAtLaunch()) != body(turnedAfterTheHinge()))
    }
}

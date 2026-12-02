// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// What the system says of the scene's window on the devices the screen area is tested on, as the
/// Simulator gives it (`GuestEdgesTests` has the same numbers).
enum ScreenFixtures {
    static func island() -> ScreenReading {
        let size = CGSize(width: 402, height: 874)
        return ScreenReading(
            device: .phone, window: CGRect(origin: .zero, size: size),
            safeArea: CGRect(x: 0, y: 62, width: 402, height: 778),
            occlusions: [CGRect(x: 0, y: 0, width: 402, height: 54)], corners: .uniform(62), cornersWindow: size,
            model: "iPhone19,2", nativeScale: 3)
    }

    /// An iPhone with a home button: no housing, no strip, no corners, so it is offered no Screen area.
    static func homeButtonPhone() -> ScreenReading {
        let size = CGSize(width: 375, height: 667)
        return ScreenReading(
            device: .phone, window: CGRect(origin: .zero, size: size), safeArea: CGRect(origin: .zero, size: size),
            corners: .uniform(0), cornersWindow: size, model: "iPhone14,6", nativeScale: 2)
    }

    static func pad(size: CGSize = CGSize(width: 834, height: 1210)) -> ScreenReading {
        ScreenReading(
            device: .pad, window: CGRect(origin: .zero, size: size),
            safeArea: CGRect(x: 0, y: 0, width: size.width, height: size.height - 20),
            occlusions: [CGRect(x: 0, y: 0, width: size.width, height: 32)], corners: .uniform(32), cornersWindow: size,
            model: "iPad17,2", nativeScale: 2)
    }

    /// The cover of the folding iPhone, with its camera and the strip beside it.
    static func cover() -> ScreenReading {
        let window = CGRect(x: 0, y: 0, width: 466, height: 678)
        let fold = FoldReading(
            window: window, safeArea: CGRect(x: 0, y: 0, width: 382, height: 644), hinge: .closed,
            occlusions: [CGRect(x: 399.67, y: 29.33, width: 37, height: 37), CGRect(x: 382, y: 0, width: 84, height: 82)])
        return ScreenReading(
            device: .phone, window: window, safeArea: fold.sessionSafeArea, occlusions: fold.occlusions,
            corners: ScreenReading.Corners(topLeft: 8, topRight: 59, bottomLeft: 8, bottomRight: 59),
            cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3, fold: fold)
    }

    /// The cover with its camera over the safe area: a strip too narrow to hold it, so the safe area is the whole
    /// width and the camera, which Android is told, is over the centred capsule's place.
    static func coverUnderItsCamera() -> ScreenReading {
        let window = CGRect(x: 0, y: 0, width: 466, height: 678)
        let fold = FoldReading(
            window: window, safeArea: CGRect(x: 0, y: 0, width: 466, height: 644), hinge: .closed,
            occlusions: [CGRect(x: 399.67, y: 29.33, width: 37, height: 37)])
        return ScreenReading(
            device: .phone, window: window, safeArea: fold.sessionSafeArea, occlusions: fold.occlusions,
            corners: ScreenReading.Corners(topLeft: 8, topRight: 59, bottomLeft: 8, bottomRight: 59),
            cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3, fold: fold)
    }

    /// The inner display upright and flat.
    static func inner() -> ScreenReading {
        let window = CGRect(x: 0, y: 0, width: 951, height: 669)
        let fold = FoldReading(
            window: window, safeArea: CGRect(x: 0, y: 0, width: 951, height: 635), hinge: .fullyOpen,
            division: .init(frame: CGRect(x: 455.5, y: 0, width: 40, height: 669), isActive: false))
        return ScreenReading(
            device: .phone, window: window, safeArea: fold.sessionSafeArea, corners: .uniform(55),
            cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3, fold: fold)
    }

    /// The inner display turned, flat or standing on its lower half like a laptop (the guest then takes the
    /// upper half).
    static func turned(bent: Bool) -> ScreenReading {
        let window = CGRect(x: 0, y: 0, width: 951, height: 669)
        let fold = FoldReading(
            window: window, safeArea: CGRect(x: 0, y: 0, width: 951, height: 635), hinge: bent ? .partiallyOpen : .fullyOpen,
            division: .init(frame: CGRect(x: 0, y: 314.5, width: 951, height: 40), isActive: bent))
        return ScreenReading(
            device: .phone, window: window, safeArea: fold.sessionSafeArea, corners: .uniform(55),
            cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3, fold: fold)
    }

    /// The inner display turned and flat (the hinge across it, the window 669 by 951 points), once the hinge has
    /// reported.
    static func innerTurned() -> ScreenReading {
        let window = CGRect(x: 0, y: 0, width: 669, height: 951)
        let fold = FoldReading(
            window: window, safeArea: CGRect(x: 0, y: 0, width: 669, height: 917), hinge: .fullyOpen,
            division: .init(frame: CGRect(x: 0, y: 455.5, width: 669, height: 40), isActive: false))
        return ScreenReading(
            device: .phone, window: window, safeArea: fold.sessionSafeArea, corners: .uniform(55),
            cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3, fold: fold)
    }

    /// The same display as the scene reads it at launch, before the hinge has reported: no fold, so the pose is
    /// plain, and the launch status bar's inset on top stays as if it were a housing.
    static func innerTurnedBeforeTheHinge() -> ScreenReading {
        let window = CGRect(x: 0, y: 0, width: 669, height: 951)
        return ScreenReading(
            device: .phone, window: window, safeArea: CGRect(x: 0, y: 82, width: 669, height: 869),
            corners: .uniform(55), cornersWindow: window.size, model: "iPhone19,4", nativeScale: 3)
    }

    /// The inner display turned as a first hinge report can find it in the middle of a turn: the fold is there, and
    /// the corner probe has not yet measured the window's new size, so the reading does not agree with itself.
    static func innerTurnedUnsettled() -> ScreenReading {
        var reading = innerTurned()
        reading.cornersWindow = CGSize(width: 951, height: 669)
        return reading
    }
}

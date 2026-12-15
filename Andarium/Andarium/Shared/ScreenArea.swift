// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// What Display says of the screen area. The names are the same on every
/// display; the lines under them follow the display's housing, and say nothing
/// of a camera where there is none.
enum ScreenAreaWords {
    static let title = String(localized: "Screen area")
    static let unavailable = String(localized: "Needs a newer Android version.")

    static func name(of area: ScreenArea) -> String {
        switch area {
        case .safeArea: String(localized: "Safe area")
        case .bottom: String(localized: "Extend to bottom")
        case .whole: String(localized: "Whole screen")
        }
    }

    /// A choice's line in the sheet.
    static func line(of area: ScreenArea, on display: ScreenAreaDisplay) -> String {
        switch (display, area) {
        case (.withHousing, .safeArea): String(localized: "Android stays clear of the camera and the bar at the bottom.")
        case (.withHousing, .bottom): String(localized: "Android’s status bar stays below the camera.")
        case (.withHousing, .whole): String(localized: "Android takes every edge and is told where the camera is.")
        case (.withoutHousing, .safeArea): String(localized: "Android stays clear of the bar at the bottom.")
        case (.withoutHousing, _): String(localized: "Android reaches every edge of the screen.")
        }
    }
}

/// A drawing of where Android goes for a choice, on the kind of display the
/// person holds: a phone with its island, the folding phone's cover with the
/// camera's column, an iPad, the inner display.
struct ScreenAreaDiagram: View {
    enum Device {
        case phone, pad, cover, inner

        @MainActor
        init(model: AppModel) {
            if model.foldPose == .cover {
                self = .cover
            } else if model.foldPose.isInner {
                self = .inner
            } else {
                self = UIDevice.current.userInterfaceIdiom == .pad ? .pad : .phone
            }
        }
    }

    let device: Device
    let area: ScreenArea

    var body: some View {
        let size: CGSize = switch device {
        case .pad: CGSize(width: 44, height: 60)
        case .inner: CGSize(width: 46, height: 64)
        case .cover: CGSize(width: 36, height: 52)
        case .phone: CGSize(width: 30, height: 62)
        }
        let radius: CGFloat = device == .pad ? 5 : 8
        Canvas { context, canvas in
            let bounds = CGRect(origin: .zero, size: canvas)
            let glass = Path(roundedRect: bounds, cornerRadius: radius, style: .continuous)
            context.fill(glass, with: .color(.black))
            context.clip(to: glass)
            var covered = bounds
            let strip: CGFloat = 3
            switch (device, area) {
            case (.phone, .safeArea): covered = bounds.inset(by: UIEdgeInsets(top: 6, left: 0, bottom: strip, right: 0))
            case (.phone, .bottom): covered = bounds.inset(by: UIEdgeInsets(top: 6, left: 0, bottom: 0, right: 0))
            case (.cover, .safeArea): covered = bounds.inset(by: UIEdgeInsets(top: 0, left: 0, bottom: strip, right: 7))
            case (.cover, .bottom): covered = bounds.inset(by: UIEdgeInsets(top: 0, left: 0, bottom: 0, right: 7))
            case (.pad, .safeArea), (.inner, .safeArea):
                covered = bounds.inset(by: UIEdgeInsets(top: 0, left: 0, bottom: strip, right: 0))
            default: break
            }
            context.fill(Path(covered), with: .color(.accentColor))
            switch device {
            case .phone:
                context.fill(
                    Path(roundedRect: CGRect(x: canvas.width / 2 - 4.5, y: 2, width: 9, height: 3), cornerRadius: 1.5),
                    with: .color(.black))
            case .cover:
                context.fill(
                    Path(ellipseIn: CGRect(x: canvas.width - 5.5, y: 2.5, width: 3, height: 3)), with: .color(.black))
            case .pad, .inner:
                break
            }
            let indicator = CGRect(x: canvas.width * 0.32, y: canvas.height - 2.2, width: canvas.width * 0.36, height: 1)
            context.fill(Path(roundedRect: indicator, cornerRadius: 0.5), with: .color(.white.opacity(0.9)))
        }
        .frame(width: size.width, height: size.height)
        .overlay(
            RoundedRectangle(cornerRadius: radius, style: .continuous).stroke(Color.secondary.opacity(0.6), lineWidth: 1.5)
        )
        .accessibilityHidden(true)
    }
}

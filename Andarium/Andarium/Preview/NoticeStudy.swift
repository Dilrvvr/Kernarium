// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// The Simulator preview's stand-ins for judging the session notices
/// (`Shared/NoticeBacking.swift`): Android screens of one flat colour or a
/// busy picture to put them over, the six notices in one column, and a report
/// of the words' frames for a measuring run (`notice-report.json`, which the
/// space card's screens write too).
///
/// `-screen session-notices` draws the six notices over the screen
/// `-androidScreen white|black|photo` names (`light` and `dark` keep their
/// meaning for the side keys and the text message bar), in the column the
/// session draws them in, and `-noticeRoom <points>` gives the column that
/// height, so that it scrolls as it does in a short window.
enum NoticeStudy {
    case notices

    static var current: NoticeStudy? {
        UserDefaults.standard.string(forKey: "screen") == "session-notices" ? .notices : nil
    }
}

/// The Android screen behind the notices, from `-androidScreen`.
enum NoticeMockScreen {
    case white
    case black
    /// A busy, photo-like picture made of random shapes: bright sky, a dark
    /// skyline with lit windows across the top, bokeh and grain.
    case photo

    static var stored: NoticeMockScreen? {
        switch UserDefaults.standard.string(forKey: "androidScreen") {
        case "white": .white
        case "black": .black
        case "photo": .photo
        default: nil
        }
    }

    @ViewBuilder
    var view: some View {
        switch self {
        case .white: plain(.white, darkIcons: true)
        case .black: plain(.black, darkIcons: false)
        case .photo:
            GeometryReader { geo in
                ZStack(alignment: .top) {
                    Image("NoticePhoto")
                        .resizable()
                        .scaledToFill()
                        .frame(width: geo.size.width, height: geo.size.height)
                        .clipped()
                    AndroidStatusBar(time: "9:41")
                }
            }
        }
    }

    private func plain(_ color: Color, darkIcons: Bool) -> some View {
        ZStack(alignment: .top) {
            color
            AndroidStatusBar(time: "9:41", dark: darkIcons)
        }
    }
}

/// The six notices of the session in one column, as `SessionNoticesOverlay`
/// draws them (the same views, in its order), with the words of the Wi-Fi
/// denial, the camera that is off and an app that took too long to open.
struct NoticeStudyColumn: View {
    @Environment(AppModel.self) private var model
    /// The turn the layer draws, as the notices' column below the capsule takes it.
    @Environment(\.androidTurn) private var turn
    private static let app = AddToHomePreview.app

    /// A request to open the app, made as the model makes one, for the pill.
    private static var request: AppOpenRequest? {
        var state = AppOpenState()
        _ = state.request(
            app.component, label: app.label,
            in: AppOpenSituation(
                phase: .running(.normal), plan: .normal, verdict: .allowed(.normal),
                holdsGuestFiles: false, spacePaused: false),
            now: Date())
        return state.pending?.request
    }

    private static var room: CGFloat? {
        let points = UserDefaults.standard.double(forKey: "noticeRoom")
        return points > 0 ? points : nil
    }

    var body: some View {
        NoticeColumn {
            VStack(spacing: StatsPlacement.noticeGap) {
                if let request = Self.request { AppOpenPill(request: request) }
                AppOpenFailureBanner(
                    banner: AppOpenBanner(
                        serial: 1, failure: .tookTooLong, label: Self.app.label, app: Self.app.component,
                        component: Self.app.component, shownAt: Date()),
                    retry: {}, dismiss: {})
                NetworkNoticeBanner(denial: .wifi, openSettings: {}, dismiss: {})
                GraphicsNoticeBanner(dismiss: {})
                ThermalNoticeBanner(ask: {}, dismiss: {})
                CameraNoticeBanner(notice: .cameraOff, dismiss: {})
            }
        }
        .frame(height: Self.room)
        .padding(.top, TurnedHudPlacement.noticeTop(turn: turn, statsShowing: model.session.showStats))
        .task { await NoticeReport.write(after: .seconds(1.5)) }
    }
}

// MARK: The measuring report

/// What a measuring run needs of the screen: each accessibility element's
/// label, kind and frame in points, and the settings that decide the look,
/// written to `notice-report.json` in the caches directory. A run measures
/// the pixels of a screenshot inside those frames.
@MainActor
enum NoticeReport {
    static func write(after delay: Duration) async {
        try? await Task.sleep(for: delay)
        guard let window = UIApplication.shared.connectedScenes.compactMap({ $0 as? UIWindowScene })
            .flatMap(\.windows).first(where: \.isKeyWindow) else { return }
        var elements: [[String: Any]] = []
        func visit(_ node: NSObject, depth: Int) {
            guard depth < 64 else { return }
            if let label = node.accessibilityLabel, !label.isEmpty {
                let frame = node.accessibilityFrame
                elements.append([
                    "label": label, "id": (node as? UIAccessibilityIdentification)?.accessibilityIdentifier ?? "",
                    "button": node.accessibilityTraits.contains(.button),
                    "x": frame.minX, "y": frame.minY, "w": frame.width, "h": frame.height,
                ])
            }
            var children = (node.accessibilityElements ?? []).compactMap { $0 as? NSObject }
            if let view = node as? UIView { children += view.subviews }
            for child in children { visit(child, depth: depth + 1) }
        }
        window.layoutIfNeeded()
        visit(window, depth: 0)
        let record: [String: Any] = [
            "scale": window.traitCollection.displayScale,
            "style": window.traitCollection.userInterfaceStyle == .dark ? "dark" : "light",
            "reduceTransparency": UIAccessibility.isReduceTransparencyEnabled,
            "increaseContrast": UIAccessibility.isDarkerSystemColorsEnabled,
            "elements": elements,
        ]
        guard let caches = FileManager.default.urls(for: .cachesDirectory, in: .userDomainMask).first,
              let data = try? JSONSerialization.data(withJSONObject: record, options: [.sortedKeys]) else { return }
        try? data.write(to: caches.appendingPathComponent("notice-report.json"), options: .atomic)
    }
}

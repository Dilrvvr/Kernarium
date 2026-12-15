// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Screen edges, with UIKit's `UIRectEdge` raw values so the application
/// converts one into the other with `init(rawValue:)`.
public struct ScreenEdges: OptionSet, Hashable, Sendable {
    public let rawValue: UInt

    public init(rawValue: UInt) { self.rawValue = rawValue }

    public static let top = ScreenEdges(rawValue: 1 << 0)
    public static let left = ScreenEdges(rawValue: 1 << 1)
    public static let bottom = ScreenEdges(rawValue: 1 << 2)
    public static let right = ScreenEdges(rawValue: 1 << 3)
    public static let all: ScreenEdges = [.top, .left, .bottom, .right]
}

/// In an eligible full-screen session, the system gives the first edge swipe
/// to the application. A second swipe while the indicator is visible reaches
/// the system. The bottom edge requires a visible home indicator.
public struct SessionGestureDeferral: Equatable, Sendable {
    /// The edges to defer, or nil to leave the screen's own preference in charge.
    public let deferredEdges: ScreenEdges?

    public init(isActive: Bool, sceneSize: CGSize, screenSize: CGSize) {
        let fullScreen = abs(sceneSize.width - screenSize.width) < 0.5
            && abs(sceneSize.height - screenSize.height) < 0.5
        deferredEdges = isActive && fullScreen ? .all : nil
    }
}

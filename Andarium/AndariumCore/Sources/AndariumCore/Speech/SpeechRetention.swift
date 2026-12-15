// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public struct SpeechRetention {
    public static let idleDuration: TimeInterval = 300
    /// A voice stayed warm through a gap of 180 s and was cold after 300 s.
    public static let keepWarmInterval: TimeInterval = 120
    public var reader = false
    private var lastRender: TimeInterval?

    public init() {}

    public mutating func rendered(at time: TimeInterval) { lastRender = time }
    public mutating func released() { lastRender = nil }

    public var releaseAt: TimeInterval? {
        if reader { return nil }
        return lastRender.map { $0 + Self.idleDuration }
    }

    /// While a screen reader runs, the voices in use render again before they go cold.
    public var keepWarmAt: TimeInterval? {
        guard reader else { return nil }
        return lastRender.map { $0 + Self.keepWarmInterval }
    }
}

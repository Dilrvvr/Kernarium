// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public struct SpeechRetention {
    public static let idleDuration: TimeInterval = 300
    /// Whether a screen reader runs: the voices in use are then kept warm (`SpeechWarmth`).
    public var reader = false
    private var lastRender: TimeInterval?

    public init() {}

    public mutating func rendered(at time: TimeInterval) { lastRender = time }
    public mutating func released() { lastRender = nil }

    public var releaseAt: TimeInterval? {
        if reader { return nil }
        return lastRender.map { $0 + Self.idleDuration }
    }
}

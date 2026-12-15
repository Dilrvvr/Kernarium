// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Coalesces one kind of session announcement. The value used by admission
/// is current immediately, even when its announcement is waiting.
public struct SpeechAnnouncement<Value: Equatable> {
    public var current: Value
    private var sent: Value?
    private var sentAt: TimeInterval?

    public init(_ current: Value) { self.current = current }

    public var dueAt: TimeInterval? {
        guard sent != .some(current) else { return nil }
        return sentAt.map { $0 + 1 } ?? 0
    }

    public mutating func take(at time: TimeInterval) -> Value? {
        guard let dueAt, time >= dueAt else { return nil }
        sent = .some(current)
        sentAt = time
        return .some(current)
    }
}

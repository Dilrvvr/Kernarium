// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public struct SpeechLimits {
    private struct Bucket {
        let rate: Double
        let capacity: Double
        private var tokens: Double
        private var lastRefill: TimeInterval?

        init(rate: Double, capacity: Double) {
            self.rate = rate
            self.capacity = capacity
            tokens = capacity
        }

        /// Returns the wait for a token, or consumes one and returns zero.
        mutating func take(at now: TimeInterval) -> TimeInterval {
            if let lastRefill {
                tokens = min(capacity, tokens + max(0, now - lastRefill) * rate)
            }
            lastRefill = max(now, lastRefill ?? now)
            guard tokens >= 1 else { return (1 - tokens) / rate }
            tokens -= 1
            return 0
        }
    }

    private var speaks = Bucket(rate: 20, capacity: 50)
    private var prewarms = Bucket(rate: 1 / 5, capacity: 1)
    private var sessions = Bucket(rate: 1, capacity: 5)

    public init() {}

    public mutating func allowSpeak(at now: TimeInterval) -> Bool { speaks.take(at: now) == 0 }
    public mutating func allowPrewarm(at now: TimeInterval) -> Bool { prewarms.take(at: now) == 0 }
    public mutating func sessionWait(at now: TimeInterval) -> TimeInterval { sessions.take(at: now) }
}

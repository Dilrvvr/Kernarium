// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public struct SpeechCounters {
    public enum Event: Sendable {
        case connected, connectFailed, protocolError, accepted, noVoice, busy, limited, bounds
        case complete, stopped, truncated, renderFailed, recording, memory, version
        case replacedSynthesizer, enhancedVoiceSetAside, keptWarm
    }

    public private(set) var counts: [Event: UInt64] = [:]
    private var latencies: [TimeInterval] = []
    private var nextLatency = 0
    private static let latencyCapacity = 256

    public init() {}

    public mutating func record(_ event: Event) {
        counts[event, default: 0] &+= 1
    }

    public mutating func recordFirstOutput(_ latency: TimeInterval) {
        if latencies.count < Self.latencyCapacity {
            latencies.append(latency)
        } else {
            latencies[nextLatency] = latency
        }
        nextLatency = (nextLatency + 1) % Self.latencyCapacity
    }

    public var firstOutputPercentiles: (median: TimeInterval, p90: TimeInterval)? {
        guard !latencies.isEmpty else { return nil }
        let sorted = latencies.sorted()
        let middle = sorted.count / 2
        return ((sorted[(sorted.count - 1) / 2] + sorted[middle]) / 2,
                sorted[(sorted.count * 9 + 9) / 10 - 1])
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public enum SpeechSilentCheck {
    public static let duration: TimeInterval = 10
    public static let sampleCount = 20
    public static let maxTries = 3
    /// Limits, in seconds, for the median and the 90th percentile of the first sound
    /// of a render that starts right after another was stopped. The 90th-percentile
    /// limit stays below the guest's 303 ms wait for such a start.
    public static let medianLimit: TimeInterval = 0.130
    public static let p90Limit: TimeInterval = 0.240
    public static let key = "andarium.speechSilentCheck"

    public struct Version: Codable, Hashable, Sendable {
        public let app: String
        public let os: String

        public init(app: String, os: String) {
            self.app = app
            self.os = os
        }
    }

    public struct Result: Codable, Equatable, Sendable {
        public let passed: Bool
        public let median: TimeInterval?
        public let p90: TimeInterval?
        public let tries: Int
        public let version: Version
    }

    public static func canStart(
        home: Bool, runActive: Bool, foreground: Bool, thermal: HostThermalState,
        triedThisLaunch: Bool, previous: Result?
    ) -> Bool {
        home && !runActive && foreground && (thermal == .nominal || thermal == .fair)
            && !triedThisLaunch && previous?.passed != true && (previous?.tries ?? 0) < maxTries
    }

    public static func assess(
        version: Version, previous: Result?, latencies: [TimeInterval], elapsed: TimeInterval,
        voicesAvailable: Bool, stopsEffective: Bool, failed: Bool, interrupted: Bool
    ) -> Result? {
        guard !interrupted else { return nil }
        let sorted = latencies.sorted()
        let complete = sorted.count == sampleCount
        let median = complete ? (sorted[9] + sorted[10]) / 2 : nil
        let p90 = complete ? sorted[17] : nil
        let passed = voicesAvailable && stopsEffective && !failed && elapsed <= duration
            && median.map { $0 <= medianLimit } == true && p90.map { $0 <= p90Limit } == true
        let tries = previous?.version == version ? previous?.tries ?? 0 : 0
        return Result(passed: passed, median: median, p90: p90, tries: tries + 1, version: version)
    }

    public static func result(for version: Version, defaults: UserDefaults = .standard) -> Result? {
        results(defaults)[version]
    }

    public static func store(_ result: Result, defaults: UserDefaults = .standard) {
        var saved = results(defaults)
        saved[result.version] = result
        if let data = try? JSONEncoder().encode(saved) { defaults.set(data, forKey: key) }
    }

    private static func results(_ defaults: UserDefaults) -> [Version: Result] {
        guard let data = defaults.data(forKey: key) else { return [:] }
        return (try? JSONDecoder().decode([Version: Result].self, from: data)) ?? [:]
    }
}

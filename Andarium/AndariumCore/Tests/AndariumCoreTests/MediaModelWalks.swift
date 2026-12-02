// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// Random walks over the alphabet of `MediaModelTests`, judged by the same
// invariants and oracles.
//
// The bounded search is exhaustive and shallow; the reviews' replays were 7 to
// 12 events long. A walk is 8 to 16 events, and draws its events from a
// subset of the alphabet that it picks first, so that the lifecycle edges, the
// session and the audio events that a deep sequence needs come up together.
// The seed list is fixed: the package run takes the same walks every time.
// `MEDIA_MODEL_SOAK` runs that many walks from `MEDIA_MODEL_SOAK_SEED` instead
// (of `MEDIA_MODEL_WALK_LENGTH` events, `min,max`) and prints every distinct
// failure with its shortest sequence.

struct SplitMix64 {
    private var state: UInt64

    init(seed: UInt64) { state = seed &+ 0x9E37_79B9_7F4A_7C15 }

    mutating func next() -> UInt64 {
        state &+= 0x9E37_79B9_7F4A_7C15
        var z = state
        z = (z ^ (z >> 30)) &* 0xBF58_476D_1CE4_E5B9
        z = (z ^ (z >> 27)) &* 0x94D0_49BB_1331_11EB
        return z ^ (z >> 31)
    }

    mutating func below(_ bound: Int) -> Int { Int(next() % UInt64(bound)) }
}

enum RandomWalk {
    /// The events a walk always may use: time passes.
    private static let always: [Ev] = [.wait06, .wait4, .wait15, .wait700]

    /// The length of a walk: 8 to 16 events, or what `MEDIA_MODEL_WALK_LENGTH`
    /// (`min,max`) says of a soak.
    static let lengths: ClosedRange<Int> = {
        let text = ProcessInfo.processInfo.environment["MEDIA_MODEL_WALK_LENGTH"] ?? ""
        let parts = text.split(separator: ",").compactMap { Int($0) }
        if parts.count == 2, parts[0] >= 1, parts[0] <= parts[1] { return parts[0]...parts[1] }
        return 8...16
    }()

    /// The sequence of seed `seed`: its events, however far they ran.
    static func events(seed: UInt64) -> [Ev] {
        var rng = SplitMix64(seed: seed)
        let length = lengths.lowerBound + rng.below(lengths.count)
        var pool = Ev.allCases.filter { !always.contains($0) }
        var subset = always.filter { _ in rng.below(3) != 0 }
        if subset.isEmpty { subset = [.wait4] }
        let size = 8 + rng.below(12)
        for _ in 0..<min(size, pool.count) { subset.append(pool.remove(at: rng.below(pool.count))) }
        var events: [Ev] = []
        for _ in 0..<length { events.append(subset[rng.below(subset.count)]) }
        return events
    }

    /// Runs `events` from a started guest, skipping what does not apply, and
    /// returns the first violation with the events that were applied.
    static func run(_ events: [Ev]) -> (trace: [Ev], message: String)? {
        var sim = Sim.started()
        for event in events {
            guard sim.apply(event) else { continue }
            if let message = sim.violations.first { return (sim.trace, message) }
        }
        return nil
    }

    /// The shortest sub-sequence that still ends in the same violation.
    static func minimized(_ trace: [Ev], message: String) -> [Ev] {
        var best = trace
        var changed = true
        while changed {
            changed = false
            var index = 0
            while index < best.count {
                var candidate = best
                candidate.remove(at: index)
                if let result = run(candidate), result.message == message {
                    best = result.trace
                    changed = true
                } else {
                    index += 1
                }
            }
        }
        return best
    }

    final class Findings: @unchecked Sendable {
        private let lock = NSLock()
        private(set) var byMessage: [String: (trace: [Ev], count: Int)] = [:]

        func add(_ message: String, _ trace: [Ev]) {
            lock.lock()
            defer { lock.unlock() }
            if let known = byMessage[message] {
                byMessage[message] = (known.trace.count <= trace.count ? known.trace : trace, known.count + 1)
            } else {
                byMessage[message] = (trace, 1)
            }
        }
    }

    /// Walks seeds `base ..< base + count` on every core; each failure is
    /// minimized before it is kept.
    static func walk(count: Int, base: UInt64) -> Findings {
        let findings = Findings()
        let workers = max(min(ProcessInfo.processInfo.activeProcessorCount, 16), 1)
        DispatchQueue.concurrentPerform(iterations: workers) { worker in
            var index = worker
            while index < count {
                let seed = base + UInt64(index)
                index += workers
                if let failure = run(events(seed: seed)) {
                    findings.add(failure.message, minimized(failure.trace, message: failure.message))
                }
            }
        }
        return findings
    }
}

struct MediaRandomWalkTests {
    /// The walks of the package run: about ten seconds of the suite.
    static let packageWalks = 300_000

    @Test func theFixedSeedsOfRandomWalksHoldTheInvariantsAndTheOracles() {
        let started = Date()
        let findings = RandomWalk.walk(count: Self.packageWalks, base: 1)
        for (message, found) in findings.byMessage.sorted(by: { $0.value.trace.count < $1.value.trace.count }) {
            Issue.record("\(message) (\(found.count) walks)\n  after \(found.trace.map { "\($0)" }.joined(separator: ", "))")
        }
        print("media walks: \(Self.packageWalks) walks, \(findings.byMessage.count) distinct failures, \(String(format: "%.2f", Date().timeIntervalSince(started))) s")
    }

    /// A long run: `MEDIA_MODEL_SOAK=1000000 MEDIA_MODEL_SOAK_SEED=1000000`.
    @Test(.enabled(if: ProcessInfo.processInfo.environment["MEDIA_MODEL_SOAK"] != nil))
    func soak() {
        let env = ProcessInfo.processInfo.environment
        let count = Int(env["MEDIA_MODEL_SOAK"] ?? "") ?? 0
        let base = UInt64(env["MEDIA_MODEL_SOAK_SEED"] ?? "") ?? 1_000_000
        let started = Date()
        let findings = RandomWalk.walk(count: count, base: base)
        for (message, found) in findings.byMessage.sorted(by: { ($0.value.trace.count, $0.key) < ($1.value.trace.count, $1.key) }) {
            print("SOAK \(found.trace.count) \(message) x\(found.count) :: \(found.trace.map { "\($0)" }.joined(separator: ", "))")
        }
        print("SOAK total \(count) walks from \(base), \(findings.byMessage.count) distinct failures, \(String(format: "%.1f", Date().timeIntervalSince(started))) s")
    }
}

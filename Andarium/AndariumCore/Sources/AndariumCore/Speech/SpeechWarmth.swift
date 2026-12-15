// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// When each of a speech renderer's two synthesizers last rendered each voice to its end. A voice is warm on a
/// synthesizer only for a while after that: it went cold between a gap of 180 s and one of 300 s on a phone, so the
/// start of speech counts only warmth younger than `lifetime`, and a voice that is kept warm renders again at the
/// latest after `refresh`.
public struct SpeechWarmth: Sendable {
    public static let slots = 2
    /// How long a render keeps a voice warm on its synthesizer, for the class of a start.
    public static let lifetime: TimeInterval = 180
    /// How old warmth gets before a keep-warm render renews it.
    public static let refresh: TimeInterval = 120

    private var rendered: [String: [TimeInterval?]] = [:]

    public init() {}

    public mutating func warmed(_ voice: String, slot: Int, at time: TimeInterval) {
        guard (0..<Self.slots).contains(slot) else { return }
        var slots = rendered[voice] ?? Array(repeating: nil, count: Self.slots)
        slots[slot] = time
        rendered[voice] = slots
    }

    public func isWarm(_ voice: String, slot: Int, at time: TimeInterval) -> Bool {
        guard let at = age(voice, slot) else { return false }
        return time - at <= Self.lifetime
    }

    /// Whether a keep-warm render of the voice on this synthesizer is due, or its warmth is gone.
    public func needsRefresh(_ voice: String, slot: Int, at time: TimeInterval) -> Bool {
        guard let at = age(voice, slot) else { return true }
        return time - at >= Self.refresh
    }

    /// The time each synthesizer is due to render the voice again. Empty for a voice no synthesizer has rendered
    /// since the last release: nothing is kept for it. A synthesizer that has not rendered it, or whose warmth was
    /// lost with the synthesizer, is due when the other one is.
    public func due(_ voice: String) -> [TimeInterval] {
        guard let slots = rendered[voice], let first = slots.compactMap({ $0 }).min() else { return [] }
        return slots.map { ($0 ?? first) + Self.refresh }
    }

    /// A synthesizer was replaced: whatever it had warmed is cold.
    public mutating func retire(slot: Int) {
        for voice in rendered.keys { rendered[voice]?[slot] = nil }
    }

    /// Voices that are no longer retained, or no longer installed, keep nothing.
    public mutating func keepOnly(_ identifiers: Set<String>) {
        rendered = rendered.filter { identifiers.contains($0.key) }
    }

    public mutating func forget(_ voice: String) { rendered.removeValue(forKey: voice) }
    public mutating func removeAll() { rendered.removeAll() }

    private func age(_ voice: String, _ slot: Int) -> TimeInterval? {
        guard (0..<Self.slots).contains(slot), let slots = rendered[voice] else { return nil }
        return slots[slot]
    }
}

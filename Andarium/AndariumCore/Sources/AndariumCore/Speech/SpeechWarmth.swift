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

    /// What is known of one voice on the two synthesizers.
    private struct Entry: Sendable {
        /// When each synthesizer last rendered the voice to its end.
        var warmed: [TimeInterval?] = Array(repeating: nil, count: SpeechWarmth.slots)
        /// When a synthesizer that has no warmth is due to render the voice. It is fixed when the warmth goes
        /// missing, so that speech on the other synthesizer does not put it off.
        var repair: [TimeInterval?] = Array(repeating: nil, count: SpeechWarmth.slots)
    }

    private var rendered: [String: Entry] = [:]

    public init() {}

    public mutating func warmed(_ voice: String, slot: Int, at time: TimeInterval) {
        guard (0..<Self.slots).contains(slot) else { return }
        var entry = rendered[voice] ?? Entry()
        entry.warmed[slot] = time
        entry.repair[slot] = nil
        // The first render of a voice leaves the other synthesizer due a refresh later.
        let other = 1 - slot
        if entry.warmed[other] == nil, entry.repair[other] == nil { entry.repair[other] = time + Self.refresh }
        rendered[voice] = entry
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
    /// since the last release: nothing is kept for it. A synthesizer without warmth is due at the time that was
    /// set when its warmth went missing, which later renders of the other one do not move.
    public func due(_ voice: String) -> [TimeInterval] {
        guard let entry = rendered[voice], let first = entry.warmed.compactMap({ $0 }).min() else { return [] }
        return (0..<Self.slots).map { slot in
            entry.warmed[slot].map { $0 + Self.refresh } ?? entry.repair[slot] ?? first + Self.refresh
        }
    }

    /// A synthesizer was replaced: whatever it had warmed is cold, and the voice is due on it a refresh after the
    /// other synthesizer's last render, as it stands now. A repair time that is already set stays.
    public mutating func retire(slot: Int) {
        guard (0..<Self.slots).contains(slot) else { return }
        for (voice, var entry) in rendered {
            entry.warmed[slot] = nil
            if let other = entry.warmed[1 - slot] {
                entry.repair[slot] = entry.repair[slot] ?? other + Self.refresh
                rendered[voice] = entry
            } else {
                rendered.removeValue(forKey: voice)
            }
        }
    }

    /// Voices that are no longer retained, or no longer installed, keep nothing.
    public mutating func keepOnly(_ identifiers: Set<String>) {
        rendered = rendered.filter { identifiers.contains($0.key) }
    }

    public mutating func forget(_ voice: String) { rendered.removeValue(forKey: voice) }
    public mutating func removeAll() { rendered.removeAll() }

    private func age(_ voice: String, _ slot: Int) -> TimeInterval? {
        guard (0..<Self.slots).contains(slot), let entry = rendered[voice] else { return nil }
        return entry.warmed[slot]
    }
}

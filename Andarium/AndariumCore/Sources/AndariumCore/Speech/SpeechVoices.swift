// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

public struct SpeechVoice: Equatable, Sendable {
    public enum Quality: Int, Sendable {
        case standard, enhanced, premium
    }

    public let identifier: String
    public let tag: String
    public let quality: Quality
    public let eligible: Bool
    /// The voice the system itself picks for this voice's language tag.
    public let systemChoice: Bool

    public init(
        identifier: String, tag: String, quality: Quality, personal: Bool = false, novelty: Bool = false,
        systemChoice: Bool = false
    ) {
        self.identifier = identifier
        self.tag = tag
        self.quality = quality
        eligible = !personal && !novelty
        self.systemChoice = systemChoice
    }

    /// Eloquence voices render differently on every run, so a render cannot identify one.
    public var isEloquence: Bool { identifier.hasPrefix("com.apple.eloquence.") }

    /// The same voice, to be spoken by its identifier rather than as the system's voice for its language.
    func spokenByIdentifier() -> SpeechVoice {
        SpeechVoice(identifier: identifier, tag: tag, quality: quality)
    }
}

public struct SpeechVoices {
    private var inventory: [SpeechVoice] = []
    private var misses: [String: Int] = [:]
    /// The voice a person chose in VoiceOver, found among the installed voices. It is only ever held in memory.
    public private(set) var followed: String?

    public init() {}

    public mutating func update(_ voices: [SpeechVoice]) {
        inventory = voices.filter(\.eligible)
        let present = Set(inventory.map(\.identifier))
        misses = misses.filter { $0.value >= 3 || present.contains($0.key) }
    }

    /// Speaks the language of the followed voice with that voice, and sets no other choice aside.
    public mutating func follow(_ identifier: String?) { followed = identifier }

    public var tags: [String] {
        var seen: Set<String> = []
        let tags = eligible.compactMap { SpeechProtocol.reducedTag($0.tag) }.sorted()
        return Array(tags.filter { seen.insert($0.lowercased()).inserted }.prefix(SpeechProtocol.maximumVoiceTags))
    }

    public var eligible: [SpeechVoice] {
        inventory.filter { misses[$0.identifier, default: 0] < 3 }
    }

    public mutating func completedFirstOutput(_ voice: SpeechVoice) {
        if misses[voice.identifier, default: 0] < 3 { misses.removeValue(forKey: voice.identifier) }
    }

    /// Returns true when this miss first sets the voice aside.
    public mutating func missedFirstOutput(_ voice: SpeechVoice) -> Bool {
        guard voice.quality == .enhanced, misses[voice.identifier, default: 0] < 3 else { return false }
        misses[voice.identifier, default: 0] += 1
        return misses[voice.identifier] == 3
    }

    /// With `following`, the voice a person chose in VoiceOver outranks every other voice for text of its own
    /// language and script, and is spoken by its identifier.
    public func select(_ tag: String, silentCheck: Bool = false, following: Bool = true) -> SpeechVoice? {
        let tag = tag.lowercased()
        let language = Self.language(tag)
        let desired = Self.maximized(tag)
        return eligible.compactMap { voice -> (SpeechVoice, Int)? in
            guard let candidate = SpeechProtocol.reducedTag(voice.tag)?.lowercased() else { return nil }
            if silentCheck {
                return candidate == tag && voice.quality != .enhanced ? (voice, 0) : nil
            }
            guard Self.language(candidate) == language else { return nil }
            let spoken = Self.maximized(candidate)
            if following, voice.identifier == followed, spoken.script == desired.script {
                return (voice.spokenByIdentifier(), -1)
            }
            if candidate == tag { return (voice, 0) }
            if spoken.script == desired.script {
                return (voice, spoken.region == desired.region ? 1 : 2)
            }
            return (voice, 3)
        }.min {
            ($0.1, -$0.0.quality.rawValue, $0.0.systemChoice ? 0 : 1, $0.0.identifier)
                < ($1.1, -$1.0.quality.rawValue, $1.0.systemChoice ? 0 : 1, $1.0.identifier)
        }?.0
    }

    private static func maximized(_ tag: String) -> Locale.Language {
        Locale.Language(identifier: Locale.Language(identifier: tag).maximalIdentifier)
    }

    private static func language(_ tag: String) -> Substring {
        let subtags = tag.split(separator: "-")
        if subtags.first == "cmn" { return "zh" }
        if subtags.first == "zh", subtags.contains("hk") || subtags.contains("mo") {
            return "yue"
        }
        return subtags.first ?? ""
    }

    /// The language a tag speaks, as a lowercase word: "cmn-CN" and "zh-Hans-JP" are "zh"; Cantonese is "yue".
    public static func language(of tag: String) -> String {
        String(language(tag.lowercased().replacingOccurrences(of: "_", with: "-")))
    }
}

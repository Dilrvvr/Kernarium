// SPDX-License-Identifier: GPL-2.0-or-later
// Finding the voice a person chose in VoiceOver by rendering into buffers, never aloud.

import AndariumCore
import AndariumCoreTestSupport
import AVFoundation
import Foundation
import Testing
import UIKit
@testable import Andarium

/// A synthesizer that renders by the rules VoiceOver sets: a render with the assistive settings speaks the chosen
/// voice, at VoiceOver's level, and any other render speaks the voice it names. Utterances carry "voice|assistive".
@MainActor
final class VoiceOverSynthesizer: SpeechSynthesizing {
    var chosen: String
    var level: Float = 1
    var hold = false
    private(set) var writes: [(voice: String, assistive: Bool)] = []
    private(set) var stops = 0

    init(chosen: String) { self.chosen = chosen }

    static func utterance(_ identifier: String, _ assistive: Bool) -> AVSpeechUtterance? {
        AVSpeechUtterance(string: "\(identifier)|\(assistive)")
    }

    func write(
        _ utterance: AVSpeechUtterance, buffer: @escaping @Sendable (AVAudioBuffer) -> Void,
        markers: @escaping @Sendable ([AVSpeechSynthesisMarker]) -> Void
    ) {
        let parts = utterance.speechString.split(separator: "|").map(String.init)
        let assistive = parts[1] == "true"
        writes.append((parts[0], assistive))
        guard !hold else { return }
        let voice = assistive ? chosen : parts[0]
        let scale = assistive ? level : 1
        let seed = voice.unicodeScalars.reduce(7) { ($0 * 31 + Int($1.value)) % 9973 }
        let format = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: 22_050, channels: 1, interleaved: false)!
        let frames: AVAudioFrameCount = 2_000
        let pcm = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: frames)!
        pcm.frameLength = frames
        let samples = pcm.int16ChannelData![0]
        for index in 0..<Int(frames) {
            let phase = Double(index) * Double(100 + seed % 400) / 22_050 * 2 * .pi
            samples[index] = Int16(8_000 * Double(scale) * (sin(phase) + 0.5 * sin(phase * Double(2 + seed % 5))))
        }
        buffer(pcm)
        let end = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: 1)!
        end.frameLength = 0
        buffer(end)
    }

    func stop() { stops += 1 }
}

@MainActor
final class FollowerRig {
    let synth: VoiceOverSynthesizer
    var running = true
    var phoneLanguage = "en-US"
    private(set) var changes: [String?] = []
    private(set) var follower: SpeechVoiceFollower!

    init(chosen: String, timeout: Duration = .seconds(3)) {
        synth = VoiceOverSynthesizer(chosen: chosen)
        follower = SpeechVoiceFollower(
            environment: .init(
                makeSynthesizer: { [synth] in synth }, voiceOverRunning: { [weak self] in self?.running ?? false },
                phoneLanguage: { [weak self] in self?.phoneLanguage ?? "" }, sleep: { _ in }, renderTimeout: timeout,
                utterance: VoiceOverSynthesizer.utterance))
        follower.onChange = { [weak self] in self?.changes.append($0) }
    }
}

@MainActor
struct SpeechVoiceFollowerTests {
    private static func voice(
        _ identifier: String, _ tag: String, choice: Bool = false,
        quality: SpeechVoice.Quality = .standard
    ) -> SpeechVoice {
        SpeechVoice(identifier: identifier, tag: tag, quality: quality, systemChoice: choice)
    }

    private let samantha = voice("samantha", "en-US", choice: true)
    private let alex = voice("alex", "en-US", quality: .enhanced)
    private let zed = voice("zed", "en-US")
    private let reed = voice("com.apple.eloquence.en-US.Reed", "en-US")
    private let tingting = voice("tingting", "zh-CN", choice: true)

    private var inventory: [SpeechVoice] { [reed, zed, tingting, samantha, alex] }

    private func settled(_ rig: FollowerRig) async throws {
        let deadline = ContinuousClock.now + .seconds(5)
        while rig.follower.scanning, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        try #require(!rig.follower.scanning)
    }

    @Test func planRendersTheSystemsChoiceFirstSkipsEloquenceAndReferencesAnotherLanguage() throws {
        let plan = try #require(SpeechVoiceFollower.plan(voices: inventory, phoneLanguage: "en-US"))
        #expect(plan.candidates == ["samantha", "alex", "zed"])
        #expect(plan.reference == "tingting")
        // Nothing of the phone's language installed, or only Eloquence: nothing to find.
        #expect(SpeechVoiceFollower.plan(voices: [tingting], phoneLanguage: "en-US") == nil)
        #expect(SpeechVoiceFollower.plan(voices: [reed, tingting], phoneLanguage: "en-US") == nil)
        // With only the phone's language installed the reference is a candidate itself.
        #expect(SpeechVoiceFollower.plan(voices: [zed, samantha], phoneLanguage: "en")?.reference == "samantha")
        let many = (0..<40).map { Self.voice("v\($0)", "en-US") }
        #expect(SpeechVoiceFollower.plan(voices: many, phoneLanguage: "en-US")?.candidates.count == 16)
    }

    @Test func aChinesePhoneIsSearchedAmongItsMandarinAndCantoneseVoices() throws {
        let limu = Self.voice("limu", "zh-CN", quality: .enhanced)
        let meijia = Self.voice("meijia", "zh-TW")
        let sinji = Self.voice("sinji", "yue_HK")
        let voices = [samantha, sinji, meijia, limu, tingting]
        // The phone names its language "cmn-CN" or "zh-Hans-JP" where the voices say "zh-CN".
        for phone in ["cmn-CN", "zh-Hans-JP", "zh_CN", "zh-HK"] {
            let plan = try #require(SpeechVoiceFollower.plan(voices: voices, phoneLanguage: phone), "\(phone)")
            #expect(plan.candidates == ["tingting", "limu", "meijia", "sinji"], "\(phone)")
            #expect(plan.reference == "samantha", "\(phone)")
        }
        #expect(SpeechVoiceFollower.plan(voices: [samantha, limu], phoneLanguage: "en-US")?.reference == "limu")
    }

    private static func noise(_ seed: UInt32, count: Int = 3000) -> [Float] {
        var state = seed
        return (0..<count).map { _ in
            state = state &* 1_664_525 &+ 1_013_904_223
            return Float(state >> 8) / Float(1 << 24) - 0.5
        }
    }

    @Test func matchingIgnoresLevelAndNothingElse() {
        let wave = Self.noise(1)
        #expect(SpeechVoiceFollower.matches(wave, wave))
        #expect(SpeechVoiceFollower.matches(wave, wave.map { $0 * 0.05 }))
        #expect(!SpeechVoiceFollower.matches(wave, Self.noise(2)))
        #expect(!SpeechVoiceFollower.matches([Float](repeating: 0, count: 3000), wave))
        #expect(!SpeechVoiceFollower.matches([], []))
    }

    @Test func aRenderCutShortOrOutOfStepByTheVolumeStageStillMatches() {
        let wave = Self.noise(1)
        let quiet = wave.map { $0 * 0.07 }
        // Whole blocks of 1024 frames: the end is cut off, and the render may lead or trail by a frame or two.
        #expect(SpeechVoiceFollower.matches(quiet, Array(wave.dropLast(91))))
        #expect(SpeechVoiceFollower.matches(Array(quiet.dropLast(1000)), wave))
        #expect(SpeechVoiceFollower.matches(Array(quiet.dropFirst(1)), wave))
        #expect(SpeechVoiceFollower.matches(quiet, Array(wave.dropFirst(2).dropLast(300))))
        // A different length, or a different place in the voice, is another render.
        #expect(!SpeechVoiceFollower.matches(quiet, Array(wave.dropLast(1200))))
        #expect(!SpeechVoiceFollower.matches(Array(quiet.dropFirst(40)), wave))
    }

    @Test func theRenderThatDetectsNamesAnyVoiceWithTheAssistiveSettingsOnAndAnUnusualRate() throws {
        let identifier = try #require(AVSpeechSynthesisVoice(language: "en-US")).identifier
        let assistive = try #require(SpeechVoiceFollower.utterance(for: identifier, assistive: true))
        let plain = try #require(SpeechVoiceFollower.utterance(for: identifier, assistive: false))
        #expect(assistive.prefersAssistiveTechnologySettings && !plain.prefersAssistiveTechnologySettings)
        #expect(assistive.voice?.identifier == identifier && plain.voice?.identifier == identifier)
        // VoiceOver replaces exactly the default rate, so neither render asks for it.
        #expect(assistive.rate != AVSpeechUtteranceDefaultSpeechRate && plain.rate == assistive.rate)
        #expect(SpeechVoiceFollower.utterance(for: "not.installed", assistive: true) == nil)
    }

    @Test(arguments: [1, 0.05] as [Float])
    func findsTheVoiceVoiceOverChoseAtAnyVolume(level: Float) async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.synth.level = level
        rig.follower.refresh(voices: inventory)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
        let writes = rig.synth.writes.map { "\($0.voice):\($0.assistive)" }
        // One assistive render naming another language's voice, then plain renders in order, none of Eloquence.
        #expect(writes == ["tingting:true", "samantha:false", "alex:false", "zed:false"])
    }

    @Test func aSearchThatRanToItsEndStandsUntilItIsAskedAgain() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.follower.refresh(voices: inventory)
        try await settled(rig)
        let renders = rig.synth.writes.count
        rig.follower.refresh(voices: inventory, force: false)
        #expect(!rig.follower.scanning && rig.synth.writes.count == renders && rig.follower.found == "zed")
        rig.follower.refresh(voices: inventory)
        try await settled(rig)
        #expect(rig.synth.writes.count == 2 * renders && rig.follower.found == "zed")
    }

    @Test func aSearchThatWasInterruptedStartsAgainWithoutForce() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.follower.refresh(voices: inventory)
        try await settled(rig)
        let renders = rig.synth.writes.count
        // A search that began after the finished one and never ended leaves nothing to stand.
        rig.synth.hold = true
        rig.follower.refresh(voices: inventory)
        rig.follower.stop()
        rig.synth.hold = false
        rig.follower.refresh(voices: inventory, force: false)
        try await settled(rig)
        #expect(rig.synth.writes.count >= 2 * renders && rig.follower.found == "zed")
    }

    @Test func aChoiceNoCandidateMatchesLeavesTheSystemsVoice() async throws {
        for chosen in ["com.apple.eloquence.en-US.Reed", "elsewhere"] {
            let rig = FollowerRig(chosen: chosen)
            rig.follower.refresh(voices: inventory)
            try await settled(rig)
            #expect(rig.follower.found == nil && rig.changes.isEmpty)
            #expect(!rig.synth.writes.map(\.voice).contains("com.apple.eloquence.en-US.Reed"))
        }
    }

    @Test func voiceOverOffRendersNothingAndWithdrawsTheChoice() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.running = false
        rig.follower.refresh(voices: inventory)
        #expect(rig.synth.writes.isEmpty && rig.follower.found == nil)
        rig.running = true
        rig.follower.refresh(voices: inventory)
        try await settled(rig)
        #expect(rig.follower.found == "zed")
        let renders = rig.synth.writes.count
        rig.running = false
        rig.follower.refresh(voices: inventory)
        #expect(rig.follower.found == nil && rig.changes == ["zed", nil])
        #expect(rig.synth.writes.count == renders)
    }

    @Test func aRequestForSpeechStopsTheScanAndItStartsAgainAfterAQuietWhile() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.synth.hold = true
        rig.follower.refresh(voices: inventory)
        let deadline = ContinuousClock.now + .seconds(5)
        while rig.synth.writes.isEmpty, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        try #require(rig.synth.writes.count == 1)
        rig.synth.hold = false
        rig.follower.abandon()
        #expect(rig.synth.stops == 1 && !rig.follower.scanning && rig.follower.found == nil)
        // The interrupted render published nothing; the scan that follows the quiet does.
        while rig.follower.found == nil, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
    }

    @Test func aRenderThatNeverEndsOrFailsLeavesTheSystemsVoice() async throws {
        let rig = FollowerRig(chosen: "zed", timeout: .milliseconds(50))
        rig.synth.hold = true
        rig.follower.refresh(voices: inventory)
        try await settled(rig)
        #expect(rig.follower.found == nil && rig.synth.writes.count == 1)
        let missing = FollowerRig(chosen: "zed")
        missing.follower.refresh(voices: [])
        #expect(missing.follower.found == nil && missing.synth.writes.isEmpty && !missing.follower.scanning)
    }

    @Test func theChoiceStaysInMemory() async throws {
        let canary = "voice-\(UUID().uuidString)"
        let rig = FollowerRig(chosen: canary)
        rig.follower.refresh(voices: [Self.voice(canary, "en-US", choice: true), tingting])
        try await settled(rig)
        #expect(rig.follower.found == canary)
        #expect(!String(describing: UserDefaults.standard.dictionaryRepresentation()).contains(canary))
    }
}

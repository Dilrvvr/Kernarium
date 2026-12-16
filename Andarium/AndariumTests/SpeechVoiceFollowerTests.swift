// SPDX-License-Identifier: GPL-2.0-or-later
// Finding the voice a person chose in VoiceOver by rendering into buffers, never aloud.

import AndariumCore
import AndariumCoreTestSupport
import AVFoundation
import Foundation
import Synchronization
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
    /// Voices that render as another one, as a compact voice does where a better version of it is installed.
    var rendersAs: [String: String] = [:]
    /// How many frames the assistive render starts ahead of the plain render of the same voice.
    var assistiveLead = 0
    /// Runs as each render begins, before it produces anything.
    var onWrite: (() -> Void)?
    private(set) var writes: [(voice: String, assistive: Bool)] = []
    private(set) var stops = 0
    /// The callback of each render that was held back.
    private(set) var held: [@Sendable (AVAudioBuffer) -> Void] = []

    init(chosen: String) { self.chosen = chosen }

    static func utterance(_ identifier: String, _ assistive: Bool) -> AVSpeechUtterance? {
        AVSpeechUtterance(string: "\(identifier)|\(assistive)")
    }

    static func buffer(frames: AVAudioFrameCount, seed: Int, scale: Float = 1, offset: Int = 0) -> AVAudioPCMBuffer {
        let format = AVAudioFormat(commonFormat: .pcmFormatInt16, sampleRate: 22_050, channels: 1, interleaved: false)!
        let pcm = AVAudioPCMBuffer(pcmFormat: format, frameCapacity: max(frames, 1))!
        pcm.frameLength = frames
        let samples = pcm.int16ChannelData![0]
        for index in 0..<Int(frames) {
            let phase = Double(index + offset) * Double(100 + seed % 400) / 22_050 * 2 * .pi
            samples[index] = Int16(8_000 * Double(scale) * (sin(phase) + 0.5 * sin(phase * Double(2 + seed % 5))))
        }
        return pcm
    }

    func write(
        _ utterance: AVSpeechUtterance, buffer: @escaping @Sendable (AVAudioBuffer) -> Void,
        markers: @escaping @Sendable ([AVSpeechSynthesisMarker]) -> Void
    ) {
        let parts = utterance.speechString.split(separator: "|").map(String.init)
        let assistive = parts[1] == "true"
        writes.append((parts[0], assistive))
        onWrite?()
        guard !hold else {
            held.append(buffer)
            return
        }
        let voice = assistive ? chosen : (rendersAs[parts[0]] ?? parts[0])
        let seed = voice.unicodeScalars.reduce(7) { ($0 * 31 + Int($1.value)) % 9973 }
        // The assistive render may start ahead of the plain one by a few frames, as the volume stage's does.
        let lead = assistive ? assistiveLead : 0
        buffer(Self.buffer(frames: AVAudioFrameCount(2_000 - lead), seed: seed, scale: assistive ? level : 1, offset: lead))
        buffer(Self.buffer(frames: 0, seed: 0))
    }

    func stop() { stops += 1 }
}

/// Sleeps that last until the test opens them, and remember what they were asked to wait for.
final class FollowerSleepGate: Sendable {
    private struct State {
        var requested: [Duration] = []
        var open = false
    }

    private let state = Mutex(State())
    var requested: [Duration] { state.withLock { $0.requested } }
    func open() { state.withLock { $0.open = true } }

    func sleep(_ duration: Duration) async throws {
        state.withLock { $0.requested.append(duration) }
        while !state.withLock({ $0.open }) { try await Task.sleep(for: .milliseconds(2)) }
    }
}

/// Sleeps on a clock the test moves: a sleep ends when the clock has moved by what it asked for.
final class FollowerClock: Sendable {
    private struct State {
        var now = Duration.zero
        var requested: [Duration] = []
        var cancelled = 0
    }

    private let state = Mutex(State())
    var requested: [Duration] { state.withLock { $0.requested } }
    /// The sleeps that were cancelled before they ended.
    var cancelled: Int { state.withLock { $0.cancelled } }
    func advance(_ duration: Duration) { state.withLock { $0.now += duration } }

    func sleep(_ duration: Duration) async throws {
        let end = state.withLock { state -> Duration in
            state.requested.append(duration)
            return state.now + duration
        }
        do {
            while state.withLock({ $0.now }) < end { try await Task.sleep(for: .milliseconds(2)) }
        } catch {
            state.withLock { $0.cancelled += 1 }
            throw error
        }
    }
}

@MainActor
final class FollowerRig {
    let synth: VoiceOverSynthesizer
    var running = true
    var phoneLanguage = "en-US"
    private(set) var changes: [String?] = []
    private(set) var made = 0
    private(set) var follower: SpeechVoiceFollower!

    init(
        chosen: String, timeout: Duration = .seconds(3), gate: FollowerSleepGate? = nil,
        clock: FollowerClock? = nil, retryDelay: Duration = .seconds(60), active: Bool = true,
        matches: (@Sendable ([Float], [Float]) -> Bool)? = nil
    ) {
        synth = VoiceOverSynthesizer(chosen: chosen)
        var environment = SpeechVoiceFollower.Environment(
            makeSynthesizer: { [synth, weak self] in
                self?.made += 1
                return synth
            }, voiceOverRunning: { [weak self] in self?.running ?? false },
            phoneLanguage: { [weak self] in self?.phoneLanguage ?? "" },
            sleep: { [gate, clock] in
                if let clock { try await clock.sleep($0) } else { try await gate?.sleep($0) }
            }, renderTimeout: timeout, retryDelay: retryDelay, appActive: { active },
            utterance: VoiceOverSynthesizer.utterance)
        if let matches { environment.matches = matches }
        follower = SpeechVoiceFollower(environment: environment)
        follower.onChange = { [weak self] in self?.changes.append($0) }
    }

    /// The voices are installed and the guest's speech engine is paired and idle.
    func start(_ voices: [SpeechVoice]) {
        follower.update(voices: voices)
        follower.setIdle(true)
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
        try await until { rig.follower.settled }
        try #require(!rig.follower.scanning)
    }

    private func until(_ condition: () -> Bool) async throws {
        let deadline = ContinuousClock.now + .seconds(5)
        while !condition(), ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        try #require(condition())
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

    // What makes two renders one voice is `WaveformMatch`'s (AndariumCore's tests); the follower asks it.
    @Test func matchingIgnoresLevelAndFollowsTheShiftOfAVolumeStageRender() {
        let wave = Self.noise(1)
        #expect(SpeechVoiceFollower.matches(wave, wave))
        #expect(SpeechVoiceFollower.matches(wave, wave.map { $0 * 0.05 }))
        #expect(!SpeechVoiceFollower.matches(wave, Self.noise(2)))
        #expect(!SpeechVoiceFollower.matches([], []))
        // Whole blocks of 1024 frames at a low volume: cut short, and 91 frames ahead of the plain render.
        let quiet = wave.map { $0 * 0.07 }
        #expect(SpeechVoiceFollower.matches(Array(quiet.dropFirst(91).dropLast(700)), wave))
        #expect(SpeechVoiceFollower.matches(quiet, Array(wave.dropFirst(WaveformMatch.maxLag))))
        // A lead and a cut at the end add up within the length slack; a render longer or shorter than that is another.
        #expect(SpeechVoiceFollower.matches(quiet, Array(wave.dropLast(1200))))
        #expect(!SpeechVoiceFollower.matches(quiet, Array(wave.dropLast(WaveformMatch.lengthSlack + 100))))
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
        rig.start(inventory)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
        let writes = rig.synth.writes.map { "\($0.voice):\($0.assistive)" }
        // One assistive render naming another language's voice, then plain renders in order, none of Eloquence.
        #expect(writes == ["tingting:true", "samantha:false", "alex:false", "zed:false"])
    }

    @Test(arguments: [91, 1024])
    func findsTheVoiceWhoseAssistiveRenderStartsAheadOfItsPlainRender(lead: Int) async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.synth.level = 0.05
        rig.synth.assistiveLead = lead
        rig.start(inventory)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
    }

    @Test func aMatchThatIsNotTheLastCandidateStillRendersTheRest() async throws {
        let rig = FollowerRig(chosen: "samantha")
        rig.start(inventory)
        try await settled(rig)
        #expect(rig.follower.found == "samantha")
        #expect(rig.synth.writes.map(\.voice) == ["tingting", "samantha", "alex", "zed"])
    }

    @Test func twoMatchesAreOneVoiceAtTwoQualitiesOrNoMatch() async throws {
        let compact = Self.voice("com.apple.voice.compact.en-US.Zoe", "en-US")
        let premium = Self.voice("com.apple.voice.premium.en-US.Zoe", "en-US", quality: .premium)
        let enhanced = Self.voice("com.apple.voice.enhanced.en-US.Zoe", "en-US", quality: .enhanced)
        let other = Self.voice("com.apple.voice.compact.en-US.Evan", "en-US")
        let otherPremium = Self.voice("com.apple.voice.premium.en-US.Evan", "en-US", quality: .premium)
        func choice(_ matched: [SpeechVoice], among all: [SpeechVoice]) -> String? {
            SpeechVoiceFollower.choice(matched.map(\.identifier), among: all)
        }
        let all = [compact, enhanced, premium, other, otherPremium, tingting]
        #expect(choice([], among: all) == nil)
        #expect(choice([other], among: all) == other.identifier)
        // A compact and a premium version of one voice that both match: the better one.
        #expect(choice([compact, premium], among: all) == premium.identifier)
        #expect(choice([premium, compact, enhanced], among: all) == premium.identifier)
        // Two voices, or two versions of one at the same quality, are no match.
        #expect(choice([compact, other], among: all) == nil)
        #expect(choice([compact, premium, other], among: all) == nil)
        #expect(choice([compact, otherPremium], among: all) == nil)
        let renamed = Self.voice("com.apple.voice.default.en-US.Zoe", "en-US")
        #expect(choice([compact, renamed], among: all + [renamed]) == nil)
        let elsewhere = Self.voice("com.apple.voice.premium.en-GB.Zoe", "en-GB", quality: .premium)
        #expect(choice([compact, elsewhere], among: all + [elsewhere]) == nil)
    }

    @Test func aCompactAndAPremiumVersionOfTheChosenVoiceBothMatchAndThePremiumOneIsFollowed() async throws {
        let compact = Self.voice("com.apple.voice.compact.en-US.Zoe", "en-US")
        let premium = Self.voice("com.apple.voice.premium.en-US.Zoe", "en-US", quality: .premium)
        let rig = FollowerRig(chosen: premium.identifier)
        // The system renders the compact voice with its premium version where both are installed.
        rig.synth.rendersAs[compact.identifier] = premium.identifier
        rig.start([compact, premium, samantha, tingting])
        try await settled(rig)
        #expect(rig.follower.found == premium.identifier)
        // Two different voices that sound alike are no match.
        let same = FollowerRig(chosen: "alex")
        same.synth.rendersAs["zed"] = "alex"
        same.start(inventory)
        try await settled(same)
        #expect(same.follower.found == nil && same.changes.isEmpty)
    }

    @Test func aSearchThatRanToItsEndStandsUntilSomethingCouldHaveChangedTheChoice() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.start(inventory)
        try await settled(rig)
        let renders = rig.synth.writes.count
        // The guest speaking and going quiet again, and the same voices announced again, change nothing.
        rig.follower.setIdle(false)
        rig.follower.setIdle(true)
        rig.follower.update(voices: Array(inventory.reversed()))
        try await Task.sleep(for: .milliseconds(50))
        #expect(!rig.follower.scanning && rig.synth.writes.count == renders && rig.follower.found == "zed")
        // VoiceOver, the foreground or a closed connection may have changed it: the voice is withdrawn at once
        // and found again by the next search.
        rig.follower.invalidate()
        #expect(rig.follower.found == nil && rig.changes == ["zed", nil])
        try await settled(rig)
        #expect(rig.synth.writes.count == 2 * renders && rig.follower.found == "zed")
        #expect(rig.changes == ["zed", nil, "zed"])
        // A new set of voices is a new search too.
        rig.follower.update(voices: inventory + [Self.voice("another", "en-US")])
        #expect(rig.follower.found == nil)
        try await settled(rig)
        #expect(rig.follower.found == "zed")
    }

    @Test func aSearchThatWasInterruptedStartsAgainWhenTheGuestIsIdleAgain() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.synth.hold = true
        rig.start(inventory)
        try await until { rig.synth.writes.count == 1 }
        rig.synth.hold = false
        rig.follower.setIdle(false)
        #expect(rig.synth.stops == 1 && !rig.follower.scanning && !rig.follower.settled)
        rig.follower.setIdle(false)
        #expect(rig.synth.stops == 1)
        rig.follower.setIdle(true)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
    }

    @Test func aChoiceNoCandidateMatchesLeavesTheSystemsVoice() async throws {
        for chosen in ["com.apple.eloquence.en-US.Reed", "elsewhere"] {
            let rig = FollowerRig(chosen: chosen)
            rig.start(inventory)
            try await settled(rig)
            #expect(rig.follower.found == nil && rig.changes.isEmpty)
            #expect(!rig.synth.writes.map(\.voice).contains("com.apple.eloquence.en-US.Reed"))
        }
    }

    @Test func voiceOverOffRendersNothingAndWithdrawsTheChoiceAtOnce() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.running = false
        rig.start(inventory)
        try await settled(rig)
        #expect(rig.synth.writes.isEmpty && rig.follower.found == nil)
        rig.running = true
        rig.follower.invalidate()
        try await until { rig.follower.found == "zed" }
        let renders = rig.synth.writes.count
        rig.running = false
        rig.follower.invalidate()
        #expect(rig.follower.found == nil && rig.changes == ["zed", nil] && rig.follower.settled)
        try await Task.sleep(for: .milliseconds(50))
        #expect(rig.synth.writes.count == renders)
    }

    @Test func theSearchBeginsOnlyAfterAQuietWhileOfAnIdleGuestAndAnyRequestCancelsIt() async throws {
        let gate = FollowerSleepGate()
        let rig = FollowerRig(chosen: "zed", gate: gate)
        // Not idle: nothing waits and nothing renders, however the voices and VoiceOver change.
        rig.follower.update(voices: inventory)
        rig.follower.invalidate()
        try await Task.sleep(for: .milliseconds(30))
        #expect(gate.requested.isEmpty && rig.synth.writes.isEmpty)
        rig.follower.setIdle(true)
        try await until { gate.requested.count == 1 }
        #expect(gate.requested == [.seconds(2)] && rig.synth.writes.isEmpty)
        // A request ends the wait, and the wait starts over when the guest is idle again.
        rig.follower.setIdle(false)
        rig.follower.setIdle(true)
        try await until { gate.requested.count == 2 }
        #expect(gate.requested == [.seconds(2), .seconds(2)] && rig.synth.writes.isEmpty)
        gate.open()
        try await settled(rig)
        #expect(rig.follower.found == "zed")
    }

    @Test func theComparisonRunsOffTheMainActor() async throws {
        let onMain = Mutex<[Bool]>([])
        let rig = FollowerRig(chosen: "zed") { reference, other in
            onMain.withLock { $0.append(Thread.isMainThread) }
            return SpeechVoiceFollower.matches(reference, other)
        }
        rig.start(inventory)
        try await settled(rig)
        #expect(rig.follower.found == "zed")
        #expect(onMain.withLock { $0 } == [false, false, false])
    }

    @Test func aRenderThatNeverEndsStopsAndForgetsItsSynthesizerAndTriesAgainLaterButNotForever() async throws {
        let gate = FollowerSleepGate()
        let rig = FollowerRig(chosen: "zed", timeout: .milliseconds(30), gate: gate, retryDelay: .seconds(61))
        rig.synth.hold = true
        gate.open()
        rig.start(inventory)
        try await until { rig.follower.settled }
        // Three attempts, each on a synthesizer of its own that was stopped, and then the system's voice stands.
        #expect(rig.follower.found == nil && rig.synth.writes.count == SpeechVoiceFollower.attempts)
        #expect(rig.made == SpeechVoiceFollower.attempts && rig.synth.stops == SpeechVoiceFollower.attempts)
        #expect(gate.requested.filter { $0 == .seconds(61) }.count == SpeechVoiceFollower.attempts - 1)
        try await Task.sleep(for: .milliseconds(80))
        #expect(rig.synth.writes.count == SpeechVoiceFollower.attempts)
        // Something that could change the choice starts it again.
        rig.synth.hold = false
        rig.follower.invalidate()
        try await until { rig.follower.found == "zed" }
        #expect(rig.made == SpeechVoiceFollower.attempts + 1)
    }

    /// The guest speaks for a moment and goes quiet again, and the quiet time of the idle bridge runs out.
    private func shortSpeech(_ rig: FollowerRig, _ clock: FollowerClock) async throws {
        let before = clock.requested.count
        rig.follower.setIdle(false)
        rig.follower.setIdle(true)
        try await until { clock.requested.count == before + 1 }
        #expect(clock.requested.last == .seconds(2))
        clock.advance(.seconds(2))
        try await Task.sleep(for: .milliseconds(20))
    }

    @Test func aFailedSearchWaitsItsFullRetryDelayWhateverSpeechComesBetweenAndOnlyRealTriesCount() async throws {
        let clock = FollowerClock()
        let rig = FollowerRig(chosen: "zed", timeout: .milliseconds(200), clock: clock)
        rig.synth.hold = true
        rig.start(inventory)
        try await until { clock.requested == [.seconds(2)] }
        clock.advance(.seconds(2))
        // The first try renders nothing and fails, at 2 s on the clock: the next may begin at 62 s.
        try await until { clock.requested.contains(.seconds(60)) }
        #expect(rig.synth.writes.count == 1 && rig.synth.stops == 1)
        // Speech comes and goes every few seconds, and the quiet time runs out each time: no try begins.
        for _ in 0..<5 { try await shortSpeech(rig, clock) }
        clock.advance(.seconds(49))
        try await Task.sleep(for: .milliseconds(30))
        #expect(rig.synth.writes.count == 1 && !rig.follower.scanning)
        // At 62 s the delay is over and the bridge has been idle, so the second try begins at once.
        clock.advance(.seconds(1))
        try await until { rig.synth.writes.count == 2 }
        // Speech interrupts that try: it is not a failure. The retry delay of the first failure is over, so the
        // quiet time alone decides when the next try begins.
        rig.follower.setIdle(false)
        #expect(!rig.follower.scanning && rig.synth.stops == 2)
        rig.follower.setIdle(true)
        try await until { clock.requested.filter { $0 == .seconds(2) }.count == 8 }
        clock.advance(.seconds(2))
        // That third write fails for real (the second failure), and the delay starts over.
        try await until { rig.synth.writes.count == 3 && clock.requested.filter { $0 == .seconds(60) }.count == 2 }
        for _ in 0..<5 { try await shortSpeech(rig, clock) }
        #expect(rig.synth.writes.count == 3)
        clock.advance(.seconds(60))
        try await until { rig.follower.settled }
        // The fourth write is the third real failure, and the system's voice stands from then on.
        #expect(rig.synth.writes.count == 4 && rig.follower.found == nil && rig.changes.isEmpty)
        clock.advance(.seconds(1000))
        try await Task.sleep(for: .milliseconds(60))
        #expect(rig.synth.writes.count == 4)
    }

    @Test func aTryBeginsAtTheLaterOfTheRetryDelayAndTheQuietWhile() async throws {
        let clock = FollowerClock()
        let rig = FollowerRig(chosen: "zed", timeout: .milliseconds(200), clock: clock)
        rig.synth.hold = true
        rig.start(inventory)
        try await until { clock.requested == [.seconds(2)] }
        clock.advance(.seconds(2))
        try await until { clock.requested.contains(.seconds(60)) }
        // Speech goes on until a second before the retry delay is over, and the quiet time starts again then.
        clock.advance(.seconds(59))
        let quiet = clock.requested.filter { $0 == .seconds(2) }.count
        rig.follower.setIdle(false)
        rig.follower.setIdle(true)
        try await until { clock.requested.filter { $0 == .seconds(2) }.count == quiet + 1 }
        // At 62 s the delay is over and the quiet time is not: nothing begins until it is, at 63 s.
        clock.advance(.seconds(1))
        try await Task.sleep(for: .milliseconds(40))
        #expect(rig.synth.writes.count == 1 && !rig.follower.scanning)
        clock.advance(.seconds(1))
        try await until { rig.synth.writes.count == 2 }
    }

    @Test func somethingThatCouldChangeTheChoiceEndsTheRetryDelayAndStartsTheTriesOver() async throws {
        let clock = FollowerClock()
        let rig = FollowerRig(chosen: "zed", timeout: .milliseconds(200), clock: clock)
        rig.synth.hold = true
        rig.start(inventory)
        try await until { clock.requested == [.seconds(2)] }
        clock.advance(.seconds(2))
        try await until { clock.requested.contains(.seconds(60)) }
        try await until { clock.requested.filter { $0 == .seconds(2) }.count == 2 }
        // The person changes VoiceOver while the first failure's delay is running: a new search, not a retry.
        rig.follower.invalidate()
        try await until { clock.requested.filter { $0 == .seconds(2) }.count == 3 }
        clock.advance(.seconds(2))
        try await until { rig.synth.writes.count == 2 }
        // The two failures it takes to give up are counted from that search.
        try await until { clock.requested.filter { $0 == .seconds(60) }.count == 2 }
        clock.advance(.seconds(60))
        try await until { rig.synth.writes.count == 3 }
        try await until { clock.requested.filter { $0 == .seconds(60) }.count == 3 }
        #expect(!rig.follower.settled)
    }

    @Test func stoppingTheFollowerCancelsItsRetryDelayAndItsQuietTime() async throws {
        let clock = FollowerClock()
        let rig = FollowerRig(chosen: "zed", timeout: .milliseconds(200), clock: clock)
        rig.synth.hold = true
        rig.start(inventory)
        try await until { clock.requested == [.seconds(2)] }
        clock.advance(.seconds(2))
        try await until {
            clock.requested.filter { $0 == .seconds(2) }.count == 2 && clock.requested.contains(.seconds(60))
        }
        #expect(clock.cancelled == 0)
        rig.follower.stop()
        try await until { clock.cancelled == 2 }
    }

    @Test func nothingIsSearchedForOrPublishedWhileTheAppIsNotActiveAndTheSearchBeginsAgainWhenItIs() async throws {
        let rig = FollowerRig(chosen: "zed", active: false)
        rig.start(inventory)
        try await Task.sleep(for: .milliseconds(60))
        #expect(rig.synth.writes.isEmpty && !rig.follower.scanning && !rig.follower.settled && rig.changes.isEmpty)
        rig.follower.setActive(true)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
        // A choice that was found stays while the app is away, and a change that could affect it withdraws it
        // without a search.
        rig.follower.setActive(false)
        #expect(rig.follower.found == "zed")
        let renders = rig.synth.writes.count
        rig.follower.invalidate()
        try await Task.sleep(for: .milliseconds(60))
        #expect(rig.follower.found == nil && rig.synth.writes.count == renders && !rig.follower.scanning)
        rig.follower.setActive(true)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.synth.writes.count == 2 * renders)
    }

    @Test func aSearchThatRunsWhenTheAppResignsEndsWithoutPublishingAndBeginsAgainOnActivation() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.synth.hold = true
        rig.start(inventory)
        try await until { rig.synth.writes.count == 1 }
        let stale = rig.synth.held[0]
        rig.follower.setActive(false)
        #expect(rig.synth.stops == 1 && !rig.follower.scanning && !rig.follower.settled)
        // The render that was stopped delivers late, and the search that it belonged to is over.
        stale(VoiceOverSynthesizer.buffer(frames: 1_500, seed: 5, scale: 0.7))
        stale(VoiceOverSynthesizer.buffer(frames: 0, seed: 0))
        rig.synth.hold = false
        rig.follower.setIdle(false)
        rig.follower.setIdle(true)
        try await Task.sleep(for: .milliseconds(60))
        #expect(rig.synth.writes.count == 1 && rig.follower.found == nil && rig.changes.isEmpty)
        rig.follower.setActive(true)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
    }

    @Test func withoutInstalledVoicesThereIsNothingToSearch() async throws {
        let missing = FollowerRig(chosen: "zed")
        missing.follower.setIdle(true)
        missing.follower.update(voices: [])
        #expect(missing.follower.found == nil && missing.synth.writes.isEmpty && !missing.follower.scanning)
    }

    @Test func aMemoryWarningOrAReleaseDropsTheSynthesizerAndTheSearchStartsAgain() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.synth.hold = true
        rig.start(inventory)
        try await until { rig.synth.writes.count == 1 }
        rig.follower.drop()
        #expect(rig.synth.stops == 1 && !rig.follower.scanning && !rig.follower.settled)
        // The guest is still idle: the search begins again, on a synthesizer made for it.
        rig.synth.hold = false
        rig.follower.setIdle(true)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.made == 2)
        // A finished search keeps its result when the synthesizer goes, and asks for a new one only for a new search.
        rig.follower.drop()
        #expect(rig.follower.found == "zed" && rig.synth.stops == 1)
        rig.follower.invalidate()
        try await settled(rig)
        #expect(rig.made == 3 && rig.follower.found == "zed")
    }

    @Test func callbacksOfAStoppedRenderNeverReachTheNextOne() async throws {
        let rig = FollowerRig(chosen: "zed")
        rig.synth.hold = true
        rig.start(inventory)
        try await until { rig.synth.held.count == 1 }
        let stale = rig.synth.held[0]
        rig.follower.setIdle(false)
        rig.synth.hold = false
        // Each render of the next search is told of the stopped one's late buffers as it begins.
        rig.synth.onWrite = {
            stale(VoiceOverSynthesizer.buffer(frames: 1_500, seed: 5, scale: 0.7))
            stale(VoiceOverSynthesizer.buffer(frames: 0, seed: 0))
        }
        rig.follower.setIdle(true)
        try await settled(rig)
        #expect(rig.follower.found == "zed" && rig.changes == ["zed"])
    }

    @Test func theChoiceStaysInMemory() async throws {
        let canary = "voice-\(UUID().uuidString)"
        let rig = FollowerRig(chosen: canary)
        rig.start([Self.voice(canary, "en-US", choice: true), tingting])
        try await settled(rig)
        #expect(rig.follower.found == canary)
        #expect(!String(describing: UserDefaults.standard.dictionaryRepresentation()).contains(canary))
    }
}

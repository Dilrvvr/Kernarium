// SPDX-License-Identifier: GPL-2.0-or-later
// Speech scheduling, work limits, voice choice and rate mapping.

import Foundation
import Testing
@testable import AndariumCore

struct SpeechPolicyTests {
    @Test func connectorBuckets() {
        var limits = SpeechLimits()
        func speak(at time: Double) -> Bool { limits.allowSpeak(at: time) }
        func prewarm(at time: Double) -> Bool { limits.allowPrewarm(at: time) }
        func wait(at time: Double) -> Double { limits.sessionWait(at: time) }
        for _ in 0..<50 { #expect(speak(at: 0)) }
        #expect(!speak(at: 0))
        #expect(speak(at: 0.05))
        #expect(!speak(at: 0.05))
        #expect(prewarm(at: 0))
        #expect(!prewarm(at: 4))
        #expect(prewarm(at: 5))
        for _ in 0..<5 { #expect(wait(at: 0) == 0) }
        #expect(wait(at: 0.25) == 0.75)
        #expect(wait(at: 1) == 0)

    }

    @Test func voiceChoiceIsStableAcrossInventoryChanges() {
        let enhanced = SpeechVoice(identifier: "a", tag: "en-US", quality: .enhanced)
        let standard = SpeechVoice(identifier: "b", tag: "en-US", quality: .standard)
        let premium = SpeechVoice(identifier: "c", tag: "en-GB", quality: .premium)
        let excluded = SpeechVoice(identifier: "d", tag: "en-US", quality: .premium, personal: true)
        let novelty = SpeechVoice(identifier: "e", tag: "en-US", quality: .premium, novelty: true)
        let mandarin = SpeechVoice(identifier: "f", tag: "zh-CN", quality: .standard)
        let cantonese = SpeechVoice(identifier: "g", tag: "zh-HK", quality: .standard)
        let list = [premium, enhanced, novelty, standard, excluded, mandarin, cantonese]
        var voices = SpeechVoices()
        func miss(_ voice: SpeechVoice) -> Bool { voices.missedFirstOutput(voice) }
        voices.update(list)
        #expect(voices.select("en-AU") == premium)
        #expect(voices.select("en-US", silentCheck: true) == standard)
        #expect(voices.select("en-GB") == premium)
        #expect(voices.select("zh-TW") == mandarin)
        #expect(voices.select("yue") == cantonese)
        voices.update(list.reversed())
        #expect(voices.select("en-AU") == premium)
        for _ in 0..<2 { #expect(!miss(enhanced)) }
        voices.completedFirstOutput(enhanced)
        for _ in 0..<2 { #expect(!miss(enhanced)) }
        #expect(miss(enhanced))
        #expect(voices.select("en-US") == standard)
        for _ in 0..<4 {
            #expect(!miss(standard))
            #expect(!miss(premium))
        }
        voices.update([premium])
        #expect(voices.select("en-US", silentCheck: true) == nil)
        voices.update([mandarin])
        #expect(voices.select("zh-HK") == nil)
        voices.update([enhanced, cantonese])
        #expect(voices.select("zh-CN") == nil)
        #expect(voices.select("en-US") == nil)
    }

    @Test func matchesExactRegionAndLikelyScriptBeforeQuality() {
        let simplified = SpeechVoice(identifier: "a", tag: "zh-Hans-CN", quality: .premium)
        let traditional = SpeechVoice(identifier: "b", tag: "zh-TW", quality: .standard)
        let traditionalHK = SpeechVoice(identifier: "d", tag: "yue-Hant-HK", quality: .standard)
        let simplifiedHK = SpeechVoice(identifier: "c", tag: "yue-Hans-HK", quality: .premium)
        let australian = SpeechVoice(identifier: "au", tag: "en-AU", quality: .premium)
        let british = SpeechVoice(identifier: "gb", tag: "en-GB", quality: .standard)
        let brazilian = SpeechVoice(identifier: "br", tag: "pt-BR", quality: .premium)
        let portuguese = SpeechVoice(identifier: "pt", tag: "pt-PT", quality: .standard)
        var voices = SpeechVoices()
        voices.update([simplified, traditional, simplifiedHK, traditionalHK, australian, british, brazilian, portuguese])
        #expect(voices.select("zh-CN") == simplified)
        #expect(voices.select("zh-TW") == traditional)
        #expect(voices.select("zh-Hant-TW") == traditional)
        #expect(voices.select("zh-HK") == traditionalHK)
        #expect(voices.select("en-GB") == british)
        #expect(voices.select("pt-PT") == portuguese)

        let competingRegion = SpeechVoice(identifier: "ca", tag: "en-CA", quality: .premium)
        voices.update([competingRegion, british])
        #expect(voices.select("en-Latn-GB") == british)
        voices.update([traditional])
        #expect(voices.select("zh-HK") == nil)
    }

    @Test func theVoiceAPersonChoseInVoiceOverOutranksOthersForItsOwnLanguageAndScript() {
        let tingting = SpeechVoice(identifier: "tingting", tag: "zh-CN", quality: .standard, systemChoice: true)
        let limu = SpeechVoice(identifier: "limu", tag: "zh-CN", quality: .standard)
        let meijia = SpeechVoice(identifier: "meijia", tag: "zh-TW", quality: .standard, systemChoice: true)
        let samantha = SpeechVoice(identifier: "samantha", tag: "en-US", quality: .standard, systemChoice: true)
        let premium = SpeechVoice(identifier: "premium", tag: "zh-CN", quality: .premium)
        var voices = SpeechVoices()
        voices.update([tingting, limu, meijia, samantha, premium])
        #expect(voices.select("zh-CN") == premium)
        voices.follow("limu")
        // Quality, the system's choice and the identifier give way, and the voice speaks as itself.
        let followed = voices.select("zh-CN")
        #expect(followed?.identifier == "limu" && followed?.systemChoice == false)
        voices.follow("tingting")
        let choice = voices.select("zh-CN")
        #expect(choice?.identifier == "tingting" && choice?.systemChoice == false)
        voices.follow("limu")
        // Another script and another language keep the voices they had.
        #expect(voices.select("zh-TW") == meijia)
        #expect(voices.select("en-US") == samantha)
        #expect(voices.select("zh-CN", following: false) == premium)
        #expect(voices.select("zh-CN", silentCheck: true) == premium)
        // The choice survives an inventory change while the voice is installed, and lapses without it.
        voices.update([premium, limu, tingting])
        #expect(voices.select("zh-CN")?.identifier == "limu")
        voices.update([premium, tingting])
        #expect(voices.select("zh-CN") == premium)
        voices.update([premium, limu, tingting])
        voices.follow(nil)
        #expect(voices.select("zh-CN") == premium)
    }

    @Test func aFollowedVoiceThatFailsIsSetAsideLikeAnyOther() {
        let enhanced = SpeechVoice(identifier: "enhanced", tag: "en-US", quality: .enhanced)
        let samantha = SpeechVoice(identifier: "samantha", tag: "en-US", quality: .standard, systemChoice: true)
        var voices = SpeechVoices()
        voices.update([enhanced, samantha])
        voices.follow("enhanced")
        #expect(voices.select("en-US")?.identifier == "enhanced")
        for _ in 0..<3 { _ = voices.missedFirstOutput(enhanced) }
        #expect(voices.select("en-US") == samantha)
    }

    @Test func onlyEloquenceIdentifiersAreEloquence() {
        #expect(SpeechVoice(identifier: "com.apple.eloquence.en-US.Reed", tag: "en-US", quality: .standard).isEloquence)
        #expect(!SpeechVoice(identifier: "com.apple.voice.compact.en-US.Samantha", tag: "en-US",
                             quality: .standard).isEloquence)
    }

    @Test func systemChoiceOutranksIdentifierOrderOnlyAmongEqualVoices() {
        let eddy = SpeechVoice(identifier: "com.apple.eloquence.en-US.Eddy", tag: "en-US", quality: .standard)
        let samantha = SpeechVoice(identifier: "com.apple.voice.compact.en-US.Samantha", tag: "en-US",
                                   quality: .standard, systemChoice: true)
        let tingting = SpeechVoice(identifier: "com.apple.voice.compact.zh-CN.Tingting", tag: "zh-CN",
                                   quality: .standard, systemChoice: true)
        let binbin = SpeechVoice(identifier: "com.apple.eloquence.zh-CN.Binbin", tag: "zh-CN", quality: .standard)
        var voices = SpeechVoices()
        voices.update([eddy, binbin, samantha, tingting])
        // Identifier order alone would choose the Eloquence voices.
        #expect(voices.select("en-US") == samantha)
        #expect(voices.select("zh-CN") == tingting)
        #expect(voices.select("en-US", silentCheck: true) == samantha)
        #expect(voices.select("zh-CN", silentCheck: true) == tingting)
        voices.update([tingting, samantha, binbin, eddy])
        #expect(voices.select("en-US") == samantha)

        // Distance still decides first: another region's choice does not beat the tag asked for.
        let british = SpeechVoice(identifier: "com.apple.voice.compact.en-GB.Daniel", tag: "en-GB",
                                  quality: .standard, systemChoice: true)
        let ruralBritish = SpeechVoice(identifier: "a.en-GB.Other", tag: "en-GB", quality: .standard)
        voices.update([samantha, eddy, ruralBritish])
        #expect(voices.select("en-GB") == ruralBritish)
        voices.update([samantha, eddy, british, ruralBritish])
        #expect(voices.select("en-GB") == british)

        // Quality still decides before the system's choice, so an installed better voice is the one heard.
        let enhanced = SpeechVoice(identifier: "z.en-US.Enhanced", tag: "en-US", quality: .enhanced)
        let premium = SpeechVoice(identifier: "z.en-US.Premium", tag: "en-US", quality: .premium)
        voices.update([samantha, eddy, enhanced])
        #expect(voices.select("en-US") == enhanced)
        #expect(voices.select("en-US", silentCheck: true) == samantha)
        voices.update([samantha, eddy, enhanced, premium])
        #expect(voices.select("en-US") == premium)
        // An enhanced voice that three misses set aside leaves the system's choice.
        voices.update([samantha, eddy, enhanced])
        for _ in 0..<3 { _ = voices.missedFirstOutput(enhanced) }
        #expect(voices.select("en-US") == samantha)
    }

    @Test func aTagWithoutASystemChoiceKeepsTheOldOrderAndARenameDoesNotMoveTheChoice() {
        let a = SpeechVoice(identifier: "voice.b.fr-FR", tag: "fr-FR", quality: .standard)
        let b = SpeechVoice(identifier: "voice.a.fr-FR", tag: "fr-FR", quality: .standard)
        var voices = SpeechVoices()
        voices.update([a, b])
        #expect(voices.select("fr-FR") == b)
        // The system's choice was `voice.super-compact.es-ES.Monica` and is `voice.compact.es-ES.Monica` the next day.
        let before = SpeechVoice(identifier: "com.apple.voice.super-compact.es-ES.Monica", tag: "es-ES",
                                 quality: .standard, systemChoice: true)
        let after = SpeechVoice(identifier: "com.apple.voice.compact.es-ES.Monica", tag: "es-ES",
                                quality: .standard, systemChoice: true)
        let eloquence = SpeechVoice(identifier: "com.apple.eloquence.es-ES.Reed", tag: "es-ES", quality: .standard)
        voices.update([eloquence, before])
        #expect(voices.select("es-ES") == before)
        voices.update([eloquence, after])
        #expect(voices.select("es-ES") == after)
        // A person who changed the choice gets the new one, whatever its identifier.
        let other = SpeechVoice(identifier: "com.apple.voice.compact.es-ES.Jorge", tag: "es-ES",
                                quality: .standard, systemChoice: true)
        let monica = SpeechVoice(identifier: after.identifier, tag: "es-ES", quality: .standard)
        voices.update([eloquence, monica, other])
        #expect(voices.select("es-ES") == other)
    }

    @Test func aTagNamesItsLanguageWhateverItsSpellingOrScript() {
        #expect(SpeechVoices.language(of: "cmn-CN") == "zh")
        #expect(SpeechVoices.language(of: "zh-Hans-JP") == "zh")
        #expect(SpeechVoices.language(of: "ZH_tw") == "zh")
        #expect(SpeechVoices.language(of: "zh-HK") == "yue")
        #expect(SpeechVoices.language(of: "yue_HK") == "yue")
        #expect(SpeechVoices.language(of: "en-US") == "en")
        #expect(SpeechVoices.language(of: "").isEmpty)
    }

    @Test func advertisedTagsAreReducedAndBounded() {
        var voices = SpeechVoices()
        let inventory = (0..<300).map { index in
            SpeechVoice(identifier: "voice-\(index)", tag: "en-\(100 + index)-u-unused", quality: .standard)
        }
        let cantonese = SpeechVoice(identifier: "cantonese", tag: "yue_HK", quality: .standard)
        let mandarin = SpeechVoice(identifier: "mandarin", tag: "cmn", quality: .standard)
        voices.update([cantonese, mandarin] + inventory)
        #expect(voices.tags.count == 255)
        #expect(voices.tags.first == "cmn")
        #expect(voices.tags.last == "en-353")
        #expect(voices.select("zh-HK") == cantonese)
        #expect(voices.select("zh-TW") == mandarin)
        #expect(SpeechProtocol.reducedTag("sr_Latn_RS_variant") == "sr-Latn-RS")
        #expect(SpeechProtocol.reducedTag("123-GB") == nil)
    }

    @Test func announcementsCoalesceEachKindIndependently() {
        var available = SpeechAnnouncement<SpeechProtocol.Unavailable?>(nil)
        var voices = SpeechAnnouncement(["en-US"])
        func takeAvailability(at time: Double) -> SpeechProtocol.Unavailable?? { available.take(at: time) }
        func takeVoices(at time: Double) -> [String]? { voices.take(at: time) }
        #expect(takeAvailability(at: 0) == .some(nil))
        #expect(takeVoices(at: 0) == ["en-US"])
        available.current = .recording
        #expect(available.current == .recording)
        #expect(takeAvailability(at: 0.999) == nil)
        #expect(available.dueAt == 1)
        available.current = .memory
        #expect(takeAvailability(at: 1) == .some(.memory))
        #expect(takeAvailability(at: 2) == nil)
        #expect(available.dueAt == nil)
        voices.current = ["zh-CN"]
        #expect(takeVoices(at: 1) == ["zh-CN"])
    }

    @Test func readerRetention() {
        var retention = SpeechRetention()
        #expect(retention.releaseAt == nil)
        retention.rendered(at: 1)
        #expect(retention.releaseAt == 301)
        retention.reader = true
        #expect(retention.releaseAt == nil)
        retention.rendered(at: 500)
        retention.reader = false
        #expect(retention.releaseAt == 800)
        retention.reader = true
        retention.released()
        retention.reader = false
        #expect(retention.releaseAt == nil)
    }

    @Test func theAssistiveRateNeverRequestsTheDefaultRateExactly() {
        // VoiceOver replaces a request for exactly 0.5 with its own speaking rate. Android's normal speed is 0.5.
        let normal = SpeechRate(rate: 100, pitch: 100)
        #expect(normal.apple == 0.5)
        #expect(normal.appleKeepingRate != 0.5)
        #expect(normal.appleKeepingRate < 0.5 && 0.5 - normal.appleKeepingRate < 1e-6)
        // Every other rate, the two ends of the scale and the stretched rates stay as they are.
        for rate in [10, 50, 56, 91, 99, 101, 159, 185, 211, 282, 352, 402, 403, 600] as [UInt16] {
            let value = SpeechRate(rate: rate, pitch: 100)
            #expect(value.appleKeepingRate == value.apple, "\(rate)")
        }
    }

    @Test func invertedRateAndMarkerBases() {
        #expect(SpeechRate(rate: 100, pitch: 100).apple == 0.5)
        #expect(abs(SpeechRate(rate: 185, pitch: 400).apple - 0.65) < 0.00001)
        #expect(SpeechRate(rate: 185, pitch: 400).pitch == 2)
        #expect(SpeechRate(rate: 10, pitch: 25).timePitch == 0.1 / 0.56)
        #expect(SpeechRate(rate: 10, pitch: 25).pitch == 0.5)
        #expect(SpeechRate(rate: 600, pitch: 100).timePitch == 1)
        let fast = SpeechRate(rate: 600, pitch: 175, speedCap: 6)
        #expect(fast.apple == 1)
        #expect(fast.timePitch == 6 / 4.02)
        #expect(fast.markerSample(byteOffset: 192_000, bufferBase: 0, bytesPerFrame: 4, sampleRate: 48_000) == 14_774)
        #expect(fast.markerSample(byteOffset: 32_000, bufferBase: 40_000, bytesPerFrame: 4, sampleRate: 48_000) == 14_774)
    }

    @Test func silentCheckEdgesAndDefaultWrite() throws {
        let version = SpeechSilentCheck.Version(app: "1", os: "2")
        let latencies = Array(repeating: 0.130, count: 11) + Array(repeating: 0.240, count: 9)
        func assess(elapsed: Double = 10, voices: Bool = true, stops: Bool = true,
                    interrupted: Bool = false, previous: SpeechSilentCheck.Result? = nil) -> SpeechSilentCheck.Result? {
            SpeechSilentCheck.assess(
                version: version, previous: previous, latencies: latencies, elapsed: elapsed,
                voicesAvailable: voices, stopsEffective: stops, failed: false, interrupted: interrupted)
        }
        let pass = try #require(assess())
        #expect(pass.passed)
        #expect(pass.median == 0.130)
        #expect(pass.p90 == 0.240)
        #expect(assess(elapsed: 10.001)?.passed == false)
        #expect(assess(voices: false)?.passed == false)
        #expect(assess(stops: false)?.passed == false)
        #expect(assess(interrupted: true) == nil)
        let first = assess(stops: false)
        let second = assess(stops: false, previous: first)
        let third = assess(stops: false, previous: second)
        #expect(third?.tries == 3)
        for thermal in HostThermalState.allCases {
            #expect(SpeechSilentCheck.canStart(
                home: true, runActive: false, foreground: true, thermal: thermal,
                triedThisLaunch: false, previous: second) == (thermal <= .fair))
        }
        #expect(!SpeechSilentCheck.canStart(
            home: true, runActive: false, foreground: true, thermal: .fair,
            triedThisLaunch: false, previous: third))
        #expect(!SpeechSilentCheck.canStart(
            home: true, runActive: true, foreground: true, thermal: .nominal,
            triedThisLaunch: false, previous: nil))
        #expect(SpeechDefaultWrite.shouldSend(offered: true, passed: true, pending: true))
        #expect(!SpeechDefaultWrite.shouldSend(offered: false, passed: true, pending: true))
        #expect(!SpeechDefaultWrite.shouldSend(offered: true, passed: false, pending: true))
        #expect(!SpeechDefaultWrite.shouldSend(offered: true, passed: true, pending: false))
    }

    @Test func silentCheckLimitsAreMedian130AndNinetiethPercentile240() {
        #expect(SpeechSilentCheck.medianLimit == 0.130)
        #expect(SpeechSilentCheck.p90Limit == 0.240)
    }

    /// Twenty samples whose two middle values are `lower` and `upper` and whose 90th
    /// percentile (the 18th value, once sorted) is `p90`; the two slowest are far above it.
    private static func silentCheckSamples(lower: Double, upper: Double, p90: Double) -> [Double] {
        Array(repeating: 0.010, count: 9) + [lower, upper]
            + Array(repeating: p90, count: 6) + [p90, 1, 1]
    }

    private static func silentCheckPasses(_ samples: [Double]) -> Bool? {
        SpeechSilentCheck.assess(
            version: SpeechSilentCheck.Version(app: "1", os: "2"), previous: nil, latencies: samples,
            elapsed: 10, voicesAvailable: true, stopsEffective: true, failed: false,
            interrupted: false)?.passed
    }

    @Test func silentCheckMedianLimitIsInclusiveAtOneHundredThirtyMilliseconds() {
        func passes(_ median: Double) -> Bool? {
            Self.silentCheckPasses(Self.silentCheckSamples(lower: median, upper: median, p90: 0.200))
        }
        #expect(passes(0.1299) == true)
        #expect(passes(0.130) == true)
        #expect(passes(0.1301) == false)
        // The median is the mean of the two middle samples.
        #expect(Self.silentCheckPasses(Self.silentCheckSamples(lower: 0.100, upper: 0.150, p90: 0.200)) == true)
        #expect(Self.silentCheckPasses(Self.silentCheckSamples(lower: 0.110, upper: 0.152, p90: 0.200)) == false)
    }

    @Test func silentCheckNinetiethPercentileLimitIsInclusiveAtTwoHundredFortyMilliseconds() {
        func passes(_ p90: Double) -> Bool? {
            Self.silentCheckPasses(Self.silentCheckSamples(lower: 0.100, upper: 0.100, p90: p90))
        }
        #expect(passes(0.2399) == true)
        #expect(passes(0.240) == true)
        #expect(passes(0.2401) == false)
        // The 18th of the sorted samples decides, not the 17th or the 19th.
        var spike = Self.silentCheckSamples(lower: 0.100, upper: 0.100, p90: 0.240)
        spike[16] = 0.300
        #expect(Self.silentCheckPasses(spike) == false)
        #expect(Self.silentCheckPasses(Self.silentCheckSamples(lower: 0.100, upper: 0.100, p90: 0.240)) == true)
    }

    @Test func silentCheckNeedsTwentySamples() {
        let samples = Self.silentCheckSamples(lower: 0.100, upper: 0.100, p90: 0.200)
        #expect(Self.silentCheckPasses(samples) == true)
        #expect(Self.silentCheckPasses(Array(samples.dropLast())) == false)
        #expect(Self.silentCheckPasses(samples + [0.010]) == false)
    }
}

/// The guest's commands as a POSIX shell runs them, against a `settings` that
/// keeps each value in a file.
struct SpeechDefaultCommandTests {
    private let script = """
        #!/bin/sh
        [ "$1 $2 $4 $5" = "--user 0 secure tts_default_synth" ] || exit 9
        if [ "$3" = get ]; then
            if [ -f "$FAKE/fail-get" ]; then cat "$FAKE/fail-get"; echo failed >&2; exit 1; fi
            if [ -f "$FAKE/value" ]; then cat "$FAKE/value"; else echo null; fi
        else
            printf '%s\\n' "$6" > "$FAKE/value"
        fi

        """

    /// Runs the command with the setting at `value` (nil for unset) and returns what it then is. A read that fails
    /// prints `failingGet` first.
    private func run(value: String?, failingGet: String? = nil) throws -> String? {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent("speech-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let settings = directory.appendingPathComponent("settings")
        try Data(script.utf8).write(to: settings)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: settings.path)
        let stored = directory.appendingPathComponent("value")
        if let value { try Data("\(value)\n".utf8).write(to: stored) }
        if let failingGet { try Data(failingGet.utf8).write(to: directory.appendingPathComponent("fail-get")) }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = ["-c", SpeechDefaultWrite.command]
        process.environment = ["PATH": "\(directory.path):/usr/bin:/bin", "FAKE": directory.path]
        process.standardOutput = Pipe()
        process.standardError = Pipe()
        try process.run()
        process.waitUntilExit()
        return try? String(contentsOf: stored, encoding: .utf8).trimmingCharacters(in: .newlines)
    }

    @Test func theCommandSetsOnlyAnUnsetSetting() throws {
        #expect(try run(value: nil) == "android.kernarium.speech")
        for chosen in ["com.reecedunn.espeak", "other.engine", "android.kernarium.speech", "", "null and more"] {
            #expect(try run(value: chosen) == chosen, "\(chosen)")
        }
    }

    @Test func aReadThatFailsSetsNothingWhateverItPrints() throws {
        #expect(try run(value: nil, failingGet: "") == nil)
        #expect(try run(value: nil, failingGet: "null\n") == nil)
    }
}

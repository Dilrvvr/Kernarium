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
        let latencies = Array(repeating: 0.100, count: 11) + Array(repeating: 0.200, count: 9)
        func assess(elapsed: Double = 10, voices: Bool = true, stops: Bool = true,
                    interrupted: Bool = false, previous: SpeechSilentCheck.Result? = nil) -> SpeechSilentCheck.Result? {
            SpeechSilentCheck.assess(
                version: version, previous: previous, latencies: latencies, elapsed: elapsed,
                voicesAvailable: voices, stopsEffective: stops, failed: false, interrupted: interrupted)
        }
        let pass = try #require(assess())
        #expect(pass.passed)
        #expect(pass.median == 0.100)
        #expect(pass.p90 == 0.200)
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
        #expect(SpeechDefaultWrite.shouldRead(offered: true, passed: true, pending: true))
        #expect(!SpeechDefaultWrite.shouldRead(offered: false, passed: true, pending: true))
        #expect(!SpeechDefaultWrite.shouldRead(offered: true, passed: false, pending: true))
        #expect(!SpeechDefaultWrite.shouldRead(offered: true, passed: true, pending: false))
        #expect(SpeechDefaultWrite.settingIsUnset("null\n"))
        #expect(!SpeechDefaultWrite.settingIsUnset("android.kernarium.speech\n"))
        #expect(!SpeechDefaultWrite.settingIsUnset(""))
    }
}

/// The guest's commands as a POSIX shell runs them, against a `settings` that
/// keeps each value in a file.
struct SpeechDefaultCommandTests {
    private let script = """
        #!/bin/sh
        [ "$1 $2 $4 $5" = "--user 0 secure tts_default_synth" ] || exit 9
        if [ "$3" = get ]; then
            if [ -f "$FAKE/fail-get" ]; then echo failed >&2; exit 1; fi
            if [ -f "$FAKE/value" ]; then cat "$FAKE/value"; else echo null; fi
        else
            printf '%s\\n' "$6" > "$FAKE/value"
        fi

        """

    /// Runs `command` with the setting at `value` (nil for unset) and returns what it then is.
    private func run(
        _ command: String, value: String?, failingGet: Bool = false
    ) throws -> (status: Int32, output: String, value: String?) {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent("speech-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        let settings = directory.appendingPathComponent("settings")
        try Data(script.utf8).write(to: settings)
        try FileManager.default.setAttributes([.posixPermissions: 0o755], ofItemAtPath: settings.path)
        let stored = directory.appendingPathComponent("value")
        if let value { try Data("\(value)\n".utf8).write(to: stored) }
        if failingGet { try Data().write(to: directory.appendingPathComponent("fail-get")) }
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = ["-c", command]
        process.environment = ["PATH": "\(directory.path):/usr/bin:/bin", "FAKE": directory.path]
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = Pipe()
        try process.run()
        let output = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        let now = try? String(contentsOf: stored, encoding: .utf8).trimmingCharacters(in: .newlines)
        return (process.terminationStatus, String(decoding: output, as: UTF8.self), now)
    }

    @Test func theReadTellsAnUnsetSetting() throws {
        #expect(SpeechDefaultWrite.settingIsUnset(try run(SpeechDefaultWrite.read, value: nil).output))
        #expect(
            !SpeechDefaultWrite.settingIsUnset(try run(SpeechDefaultWrite.read, value: "com.reecedunn.espeak").output))
    }

    @Test func theWriteSetsOnlyAnUnsetSetting() throws {
        let unset = try run(SpeechDefaultWrite.write, value: nil)
        #expect(unset.status == 0 && unset.value == "android.kernarium.speech")
        // A choice made after the read, or in an earlier write, is kept.
        for chosen in ["com.reecedunn.espeak", "other.engine", "android.kernarium.speech", ""] {
            let kept = try run(SpeechDefaultWrite.write, value: chosen)
            #expect(kept.status == 0 && kept.value == chosen, "\(chosen)")
        }
    }

    @Test func theWriteDoesNothingWhenTheSettingCannotBeRead() throws {
        #expect(try run(SpeechDefaultWrite.write, value: nil, failingGet: true).value == nil)
    }
}

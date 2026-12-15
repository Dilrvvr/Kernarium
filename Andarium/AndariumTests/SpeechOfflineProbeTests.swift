// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AVFoundation
import Foundation
import Synchronization
import Testing
@testable import Andarium

// The same opt-in probe runs in Simulator and in the device measurement round.
@MainActor
@Suite(.serialized, .enabled(if: ProcessInfo.processInfo.environment["ANDARIUM_SPEECH_OFFLINE_PROBE"] == "1"))
struct SpeechOfflineProbeTests {
    @Test(.enabled(if: ProcessInfo.processInfo.environment["ANDARIUM_SPEECH_TIMINGS_ONLY"] != "1"),
          arguments: [UInt16(10), 100, 600])
    func markerOffsetsAndOfflinePCMAtEachRate(requested: UInt16) async throws {
        let voices = await Task.detached {
            SpeechRenderer.availableVoices().filter {
                $0.eligible && AVSpeechSynthesisVoice(identifier: $0.identifier) != nil
            }
        }.value
        try #require(!voices.isEmpty)
        let qualities: [SpeechVoice.Quality] = [.standard, .enhanced, .premium]
        for quality in qualities {
            let candidates = voices.filter { $0.quality == quality }
            guard let voice = candidates.first(where: { $0.tag == "en-US" }) ?? candidates.first else { continue }
            try await recordMarkerOffsets(requested: requested, voice: voice)
        }
    }

    private func recordMarkerOffsets(requested: UInt16, voice: SpeechVoice) async throws {
        let driver = RecordingSynthesizer()
        let renderer = SpeechRenderer(makeSynthesizer: { driver })
        defer { renderer.release() }
        let rate = SpeechRate(rate: requested, pitch: 100)
        var seen: [WordSample] = []
        var terminal = false
        var pcmBytes = 0
        var signal = false
        try #require(renderer.prepare(voice: voice, token: 1, prewarm: false) != nil)
        renderer.render("One two three. Four five six.", rate: rate, token: 1, room: nil, submitted: {}) { _, event in
            switch event {
            case let .word(start, _, sample): seen.append(WordSample(start: Int(start), sample: sample))
            case let .pcm(bytes, nonSilent, _):
                pcmBytes += bytes.count
                signal = signal || nonSilent
            case .finished: terminal = true
            case .failed, .truncated: Issue.record("Offline speech did not complete")
            default: break
            }
        }

        let deadline = ContinuousClock.now + .seconds(12)
        while !terminal && ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(15)) }
        let state = driver.snapshot()
        let row = "quality=\(voice.quality) rate=\(requested)"
        print("SPEECH_MARKER_EVENTS \(row) hertz=\(state.hertz) width=\(state.width) " +
              state.events.joined(separator: " | "))
        try #require(terminal)
        #expect(state.buffers > 1)
        try #require(state.width > 0 && state.hertz > 0)
        #if targetEnvironment(simulator)
        // The standard Simulator provider uses whole-utterance offsets. Before iOS 27 the Simulator gives no word
        // markers, and the renderer then reports no ranges.
        let markersOptional = !ProcessInfo.processInfo.isOperatingSystemAtLeast(
            OperatingSystemVersion(majorVersion: 27, minorVersion: 0, patchVersion: 0))
        if voice.quality == .standard, markersOptional, state.words.isEmpty {
            #expect(seen.isEmpty)
        } else if voice.quality == .standard {
            #expect(state.words.count >= 3)
            #expect(state.words.contains { $0.offset > state.largestBuffer * state.width })
            let expected = state.words.compactMap { word -> WordSample? in
                let sample = (Double(word.offset / state.width) * 22_050 / state.hertz / rate.timePitch).rounded()
                return UInt32(exactly: sample).map { WordSample(start: word.start, sample: $0) }
            }
            #expect(expected.count == state.words.count)
            #expect(seen.sorted { $0.start < $1.start } == expected.sorted { $0.start < $1.start })
        }
        #endif
        #expect(signal && pcmBytes.isMultiple(of: 2))
        let expectedFrames = Double(state.inputFrames) * 22_050 / state.hertz / rate.timePitch
        #expect(abs(Double(pcmBytes / 2) - expectedFrames) <= 2205)
        print("SPEECH_MARKER_SAMPLES \(row) pitchUnit=\(rate.timePitch) " +
              "buffers=\(state.buffers) source=\(state.inputFrames) pcm=\(pcmBytes / 2) words=\(seen.map(\.sample))")
    }

    @Test func mainActorSpeechCallTimings() async throws {
        let enumeration = Mutex<[Double]>([])
        let enumeratedOnMain = Mutex(false)
        var listed: [SpeechVoice]?
        let inventory = SpeechVoiceInventory(enumerate: {
            if Thread.isMainThread { enumeratedOnMain.withLock { $0 = true } }
            let began = ContinuousClock.now
            let voices = SpeechRenderer.availableVoices()
            let elapsed = Self.milliseconds(since: began)
            enumeration.withLock { $0.append(elapsed) }
            return voices
        })
        inventory.onChange = { listed = $0 }
        var lookup: [Double] = []
        var creation: [Double] = []
        var submission: [Double] = []
        var stop: [Double] = []
        for _ in 0..<20 {
            listed = nil
            inventory.refresh()
            let deadline = ContinuousClock.now + .seconds(2)
            while listed == nil && ContinuousClock.now < deadline {
                try await Task.sleep(for: .milliseconds(5))
            }
            let voices = try #require(listed)
            let selected = try #require(voices.first {
                $0.tag == "en-US" && $0.quality == .standard && $0.eligible
            })
            var began = ContinuousClock.now
            let resolved = AVSpeechSynthesisVoice(identifier: selected.identifier)
            lookup.append(Self.milliseconds(since: began))
            let voice = try #require(resolved)
            let utterance = SpeechRenderer.utterance("Synthetic phrase.", voice: voice,
                                                     rate: SpeechRate(rate: 100, pitch: 100))
            began = ContinuousClock.now
            let synth = AVSpeechSynthesizer()
            creation.append(Self.milliseconds(since: began))
            SpeechRenderer.configureAudioSession(onMac: ProcessInfo.processInfo.isiOSAppOnMac) {
                synth.usesApplicationAudioSession = $0
            }
            began = ContinuousClock.now
            synth.write(utterance, toBufferCallback: { _ in })
            submission.append(Self.milliseconds(since: began))
            began = ContinuousClock.now
            _ = synth.stopSpeaking(at: .immediate)
            stop.append(Self.milliseconds(since: began))
            await Task.yield()
        }
        #expect(!enumeratedOnMain.withLock { $0 })
        #if targetEnvironment(simulator)
        let destination = "Simulator"
        #else
        let destination = ProcessInfo.processInfo.isiOSAppOnMac ? "Mac" : "device"
        #endif
        for (name, samples) in [("background-enumeration", enumeration.withLock { $0 }),
                                ("main-lookup", lookup), ("main-creation", creation),
                                ("main-write", submission), ("main-stop", stop)] {
            let ordered = samples.sorted()
            let summary = String(format: "p50=%.3f ms p95=%.3f ms", ordered[9], ordered[18])
            print("SPEECH_TIMING \(destination) \(name) n=20 \(summary)")
        }
    }

    private nonisolated static func milliseconds(since start: ContinuousClock.Instant) -> Double {
        let duration = start.duration(to: ContinuousClock.now).components
        return Double(duration.seconds) * 1000 + Double(duration.attoseconds) / 1e15
    }

    private struct WordSample: Equatable {
        let start: Int
        let sample: UInt32
    }

    private final class RecordingSynthesizer: SpeechSynthesizing {
        struct State: Sendable {
            var buffers = 0
            var inputFrames = 0
            var largestBuffer = 0
            var hertz = 0.0
            var width = 0
            var words: [(start: Int, offset: Int)] = []
            var events: [String] = []
        }

        private final class Readings: Sendable {
            let state = Mutex(State())
        }

        private let readings = Readings()
        private let synth = AVSpeechSynthesizer()

        func snapshot() -> State { readings.state.withLock { $0 } }

        func write(_ utterance: AVSpeechUtterance, buffer: @escaping @Sendable (AVAudioBuffer) -> Void,
                   markers: @escaping @Sendable ([AVSpeechSynthesisMarker]) -> Void) {
            SpeechRenderer.configureAudioSession(onMac: ProcessInfo.processInfo.isiOSAppOnMac) {
                synth.usesApplicationAudioSession = $0
            }
            synth.write(utterance, toBufferCallback: { [readings] packet in
                if let pcm = packet as? AVAudioPCMBuffer {
                    readings.state.withLock { state in
                        let frames = Int(pcm.frameLength)
                        if frames > 0 {
                            state.buffers += 1
                            state.inputFrames += frames
                            state.largestBuffer = max(state.largestBuffer, frames)
                            state.hertz = pcm.format.sampleRate
                            state.width = Int(pcm.format.streamDescription.pointee.mBytesPerFrame)
                        }
                        if state.events.count < 1600 { state.events.append("B \(frames)") }
                    }
                }
                buffer(packet)
            }, toMarkerCallback: { [readings] batch in
                readings.state.withLock { state in
                    for mark in batch where mark.mark == .word && state.words.count < 100 {
                        let range = mark.textRange
                        state.words.append((range.location, mark.byteSampleOffset))
                        if state.events.count < 1600 {
                            state.events.append("M \(range.location):\(range.length):\(mark.byteSampleOffset)")
                        }
                    }
                }
                markers(batch)
            })
        }

        func stop() { _ = synth.stopSpeaking(at: .immediate) }
    }
}

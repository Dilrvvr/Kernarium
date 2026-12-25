// SPDX-License-Identifier: GPL-2.0-or-later
// Speech transport, offline qualification schedule and guarded default write.

import AndariumCore
import AndariumCoreTestSupport
import AVFoundation
import Darwin
import Foundation
import Synchronization
import Testing
@testable import Andarium

@MainActor
struct SpeechHostComponentsTests {
    @Test func connectionEpochFollowsAskabilityAndRestart() async throws {
        let guest = FakeSpeechGuest()
        var opened: [UInt64] = []
        var closed: [UInt64] = []
        var frames: [(UInt64, Data)] = []
        let connection = SpeechConnection(opener: guest) { event in
            switch event {
            case .attemptFailed: Issue.record("unexpected failed connection")
            case .opened(let epoch): opened.append(epoch)
            case .closed(let epoch): closed.append(epoch)
            case .lost: Issue.record("the app closed the connection, the guest did not")
            case .frame(let epoch, let data): frames.append((epoch, data))
            }
        }
        connection.guestWillStart()
        #expect(guest.attempts == 0)
        connection.setAskable(true)
        defer { connection.guestDidStop() }
        try await until { opened.count == 1 }
        let first = try #require(opened.first)
        let peer = try #require(guest.takePeer())
        defer { Darwin.close(peer) }
        let hello = try SpeechProtocol.Frame(
            generation: 0, body: .helloGuest(major: 1, minor: 0, window: 32768)).encoded(direction: .toHost)
        try send(hello.prefix(5), to: peer)
        try send(hello.dropFirst(5), to: peer)
        try await until { frames.count == 1 }
        #expect(frames[0].0 == first)
        #expect(frames[0].1 == hello)

        connection.setAskable(false)
        #expect(closed == [first])
        connection.setAskable(true)
        try await until { opened.count == 2 }
        let second = opened[1]
        #expect(second > first)
        let newPeer = try #require(guest.takePeer())
        defer { Darwin.close(newPeer) }
        let reply = try SpeechProtocol.Frame(
            generation: 1, body: .helloHost(major: 1, minor: 0)).encoded(direction: .toGuest)
        connection.drop(epoch: first)
        connection.send(reply, epoch: first)
        connection.send(reply, epoch: second)
        var received = Data()
        try await until {
            var bytes = [UInt8](repeating: 0, count: 128)
            let count = recv(newPeer, &bytes, bytes.count, MSG_DONTWAIT)
            if count > 0 { received.append(contentsOf: bytes.prefix(count)) }
            return received.count >= reply.count
        }
        #expect(received == reply)

        connection.guestDidStop()
        #expect(closed == [first, second])
        connection.guestWillStart()
        try await until { opened.count == 3 }
        #expect(opened[2] > second)
    }

    @Test func emptyConnectionWaitsButAPartialFrameExpires() async throws {
        let guest = FakeSpeechGuest()
        var events: [SpeechStream.Event] = []
        let stream = SpeechStream(opener: guest) { events.append($0) }
        stream.open()
        defer { stream.close() }
        try await until { events.count == 1 }
        guard case .opened = events[0] else { Issue.record("stream did not open"); return }
        let peer = try #require(guest.takePeer())
        defer { Darwin.close(peer) }
        try await Task.sleep(for: .milliseconds(2100))
        #expect(events.count == 1)
        try send(incompleteFrame(), to: peer)
        let deadline = ContinuousClock.now + .seconds(3)
        while events.count == 1, ContinuousClock.now < deadline {
            try await Task.sleep(for: .milliseconds(5))
        }
        try #require(events.count == 2)
        guard case .lost = events[1] else { Issue.record("partial frame did not expire"); return }
    }

    @Test func refusedConnectDoublesToThirtySeconds() async throws {
        let guest = FakeSpeechGuest(available: false)
        let waits = RetryDelays()
        let connection = SpeechConnection(opener: guest, sleep: { try await waits.delay($0) }) { _ in }
        connection.setAskable(true)
        connection.guestWillStart()
        defer { connection.guestDidStop() }
        for (index, delay) in [1, 2, 4, 8, 16, 30, 30].enumerated() {
            let found = try await waits.waitFor(index + 1)
            #expect(found == .seconds(delay))
            #expect(guest.attempts == index + 1)
            await waits.advance()
        }
    }

    @Test func connectorUsesTheGoldenPortAndBoundedOpen() throws {
        let requested = Mutex<(UInt32, UInt32)?>(nil)
        let connector = SpeechConnector(connect: { port, wait in
            requested.withLock { $0 = (port, wait) }
            return -ECONNREFUSED
        })
        let line = try #require(goldenFixture().split(separator: "\n").first { $0.hasPrefix("const port ") })
        let port = try #require(line.split(separator: " ").last.flatMap { UInt32($0) })
        #expect(throws: POSIXError(.ECONNREFUSED)) { try connector.openStream() }
        let actual = try #require(requested.withLock { $0 })
        #expect(actual.0 == port)
        #expect(actual.1 == 250)
    }

    @Test func blockedSocketWriterClosesAfterItsDeadline() async throws {
        let guest = FakeSpeechGuest()
        var opened = false
        var lost = false
        let stream = SpeechStream(opener: SmallSendBuffer(guest: guest)) { event in
            if case .opened = event { opened = true }
            if case .lost = event { lost = true }
        }
        stream.open()
        defer { stream.close() }
        try await until { opened }
        let peer = try #require(guest.takePeer())
        defer { Darwin.close(peer) }
        stream.send(Data(repeating: 0x3c, count: 32 * 1024))
        #expect(!lost)
        let deadline = ContinuousClock.now + .seconds(3)
        while !lost && ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        #expect(lost)
    }

    @Test func oversizedPendingWriteClosesTheSocketImmediately() async throws {
        let guest = FakeSpeechGuest()
        var opened = false
        var lost = false
        let stream = SpeechStream(opener: SmallSendBuffer(guest: guest)) { event in
            if case .opened = event { opened = true }
            if case .lost = event { lost = true }
        }
        stream.open()
        defer { stream.close() }
        try await until { opened }
        let peer = try #require(guest.takePeer())
        defer { Darwin.close(peer) }
        stream.send(Data(count: 64 * 1024 + 1))
        #expect(lost)
    }

    @Test func warmClassFollowsRendererFailureAndEviction() async throws {
        let voices = try installedVoices(count: 5)
        var made: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(makeSynthesizer: {
            let synth = ControlledSpeechSynthesizer()
            made.append(synth)
            return synth
        })
        defer { renderer.release() }
        let rate = SpeechRate(rate: 100, pitch: 100)
        var failed = false
        var finished = false
        func render(_ token: UInt64) {
            renderer.render("Test.", rate: rate, token: token, room: nil, submitted: {}) { _, event in
                if case .failed = event { failed = true }
                if case .finished = event { finished = true }
            }
        }
        #expect(renderer.prepare(voice: voices[0], token: 1, prewarm: false) == .cold)
        render(1)
        try made[0].emit(write: 0, frames: 64)
        try made[0].emit(write: 0, frames: 0)
        try await until { finished }
        #expect(renderer.prepare(voice: voices[0], token: 2, prewarm: false) == .warm)
        render(2)
        try made[0].emit(write: 1, frames: 0)
        try await until { failed }
        #expect(renderer.prepare(voice: voices[0], token: 3, prewarm: false) == .coldAfterStop)
        renderer.stop(token: 3)
        renderer.replaceAfterStopTimeout(token: 2)
        #expect(renderer.prepare(voice: voices[0], token: 4, prewarm: false) == .coldAfterStop)
        render(4)
        try #require(made.count == 2)
        finished = false
        try made[1].emit(write: 0, frames: 64)
        try made[1].emit(write: 0, frames: 0)
        try await until { finished }
        for (index, voice) in voices.dropFirst().enumerated() {
            let token = UInt64(index + 5)
            #expect(renderer.prepare(voice: voice, token: token, prewarm: false) == (index == 0 ? .cold : .coldAfterStop))
            render(token)
            renderer.stop(token: token)
        }
        #expect(renderer.prepare(voice: voices[0], token: 9, prewarm: false) == .coldAfterStop)
    }

    @Test func completedVoiceWarmthBelongsToTheSelectedSynthesizer() async throws {
        let voices = try installedVoices(count: 2)
        let a = voices[0]
        let b = voices[1]
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(makeSynthesizer: {
            let synth = ControlledSpeechSynthesizer()
            synths.append(synth)
            return synth
        })
        defer { renderer.release() }

        var finished = 0
        func render(_ token: UInt64) {
            renderer.render("Test.", rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                            submitted: {}) { _, event in
                if case .finished = event { finished += 1 }
            }
        }
        func complete(slot: Int, write: Int, count: Int) async throws {
            try #require(synths.indices.contains(slot) && synths[slot].writes.indices.contains(write))
            try synths[slot].emit(write: write, frames: 64)
            try synths[slot].emit(write: write, frames: 0)
            try await until { finished == count }
        }

        #expect(renderer.prepare(voice: a, token: 1, prewarm: false) == .cold)
        render(1)
        try await complete(slot: 0, write: 0, count: 1)
        #expect(renderer.prepare(voice: a, token: 2, prewarm: false) == .warm)
        render(2)
        renderer.stop(token: 2)

        #expect(renderer.prepare(voice: b, token: 3, prewarm: false) == .coldAfterStop)
        render(3)
        try await complete(slot: 1, write: 0, count: 2)
        // A first completed on slot 0. Slot 1 has only completed B.
        #expect(renderer.prepare(voice: a, token: 4, prewarm: false) == .cold)
        render(4)
        try await complete(slot: 1, write: 1, count: 3)
        #expect(renderer.prepare(voice: b, token: 5, prewarm: false) == .warm)
        render(5)
        renderer.stop(token: 5)

        #expect(renderer.prepare(voice: b, token: 6, prewarm: false) == .coldAfterStop)
        renderer.stop(token: 6)
        #expect(renderer.prepare(voice: a, token: 7, prewarm: false) == .afterStop)
    }

    @Test func aPrewarmWarmsTheVoiceOnBothSynthesizersSoAStopFindsTheOtherWarm() async throws {
        let voice = try installedVoices(count: 1)[0]
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(makeSynthesizer: {
            let synth = ControlledSpeechSynthesizer()
            synths.append(synth)
            return synth
        })
        defer { renderer.release() }
        var finished = 0
        func render(_ token: UInt64) {
            renderer.render(
                "1.", rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                submitted: {}
            ) { _, event in
                if case .finished = event { finished += 1 }
            }
        }
        func complete(slot: Int, write: Int, count: Int) async throws {
            try #require(synths.indices.contains(slot) && synths[slot].writes.indices.contains(write))
            try synths[slot].emit(write: write, frames: 64)
            try synths[slot].emit(write: write, frames: 0)
            try await until { finished == count }
        }

        #expect(renderer.prepare(voice: voice, token: 1, prewarm: true) == .cold)
        render(1)
        try await complete(slot: 0, write: 0, count: 1)
        // The second pre-warm goes to the synthesizer the voice is cold on.
        #expect(renderer.prepare(voice: voice, token: 2, prewarm: true) == .cold)
        render(2)
        try await complete(slot: 1, write: 0, count: 2)
        #expect(synths.count == 2)
        // Both are warm now, and repeated requests alternate.
        #expect(renderer.prepare(voice: voice, token: 3, prewarm: true) == .warm)
        render(3)
        try await complete(slot: 0, write: 1, count: 3)
        #expect(renderer.prepare(voice: voice, token: 4, prewarm: true) == .warm)
        render(4)
        try await complete(slot: 1, write: 1, count: 4)
        // A pre-warm leaves speech on its own synthesizer, and a stop finds the other one warm.
        #expect(renderer.prepare(voice: voice, token: 5, prewarm: false) == .warm)
        render(5)
        renderer.stop(token: 5)
        #expect(renderer.prepare(voice: voice, token: 6, prewarm: false) == .afterStop)
    }

    @Test func aVoiceIsWarmOnlyForAWhileAfterTheSynthesizerRenderedIt() async throws {
        let voice = try installedVoices(count: 1)[0]
        let clock = Mutex<TimeInterval>(0)
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(
            now: { clock.withLock { $0 } },
            makeSynthesizer: {
                let synth = ControlledSpeechSynthesizer()
                synths.append(synth)
                return synth
            })
        defer { renderer.release() }
        var finished = 0
        func render(_ token: UInt64, write: Int) async throws {
            renderer.render(
                "Test.", rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                submitted: {}
            ) { _, event in
                if case .finished = event { finished += 1 }
            }
            try synths[0].emit(write: write, frames: 64)
            try synths[0].emit(write: write, frames: 0)
            try await until { finished == Int(token) }
        }

        #expect(renderer.prepare(voice: voice, token: 1, prewarm: false) == .cold)
        try await render(1, write: 0)
        clock.withLock { $0 = SpeechWarmth.lifetime }
        #expect(renderer.prepare(voice: voice, token: 2, prewarm: false) == .warm)
        try await render(2, write: 1)
        // A render renews the warmth, and one more second than its lifetime after the last render it is gone.
        clock.withLock { $0 = 2 * SpeechWarmth.lifetime + 1 }
        #expect(renderer.prepare(voice: voice, token: 3, prewarm: false) == .cold)
    }

    @Test func eachSynthesizerAgesAVoiceOnItsOwnAndAPrewarmRenewsTheOneThatIsDue() async throws {
        let voices = try installedVoices(count: 2)
        let voice = voices[0]
        let clock = Mutex<TimeInterval>(0)
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(
            now: { clock.withLock { $0 } },
            makeSynthesizer: {
                let synth = ControlledSpeechSynthesizer()
                synths.append(synth)
                return synth
            })
        defer { renderer.release() }
        var finished = 0
        func render(_ token: UInt64, text: String = "1.") {
            renderer.render(
                text, rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                submitted: {}
            ) { _, event in
                if case .finished = event { finished += 1 }
            }
        }
        func complete(slot: Int, write: Int, count: Int) async throws {
            try #require(synths.indices.contains(slot) && synths[slot].writes.indices.contains(write))
            try synths[slot].emit(write: write, frames: 64)
            try synths[slot].emit(write: write, frames: 0)
            try await until { finished == count }
        }
        func at(_ time: TimeInterval) { clock.withLock { $0 = time } }

        #expect(renderer.keepWarmDue(for: voice) == [])
        #expect(renderer.prepare(voice: voice, token: 1, prewarm: true) == .cold)
        render(1)
        try await complete(slot: 0, write: 0, count: 1)
        #expect(renderer.prepare(voice: voice, token: 2, prewarm: true) == .cold)
        render(2)
        try await complete(slot: 1, write: 0, count: 2)
        #expect(renderer.keepWarmDue(for: voice) == [SpeechWarmth.refresh, SpeechWarmth.refresh])

        // Nothing is due at 100 s, so the pre-warm alternates and renews the synthesizer it did not use last.
        at(100)
        #expect(renderer.prepare(voice: voice, token: 3, prewarm: true) == .warm)
        render(3)
        try await complete(slot: 0, write: 1, count: 3)
        #expect(renderer.keepWarmDue(for: voice) == [100 + SpeechWarmth.refresh, SpeechWarmth.refresh])

        // At 125 s only the other synthesizer is due, and the pre-warm goes to it.
        at(125)
        #expect(renderer.prepare(voice: voice, token: 4, prewarm: true) == .warm)
        render(4)
        try await complete(slot: 1, write: 1, count: 4)
        #expect(renderer.keepWarmDue(for: voice) == [100 + SpeechWarmth.refresh, 125 + SpeechWarmth.refresh])

        // At 300 s the first synthesizer last rendered the voice 200 s ago, and the second 175 s ago.
        at(300)
        #expect(renderer.prepare(voice: voice, token: 5, prewarm: false) == .cold)
        render(5, text: "Test.")
        renderer.stop(token: 5)
        #expect(renderer.prepare(voice: voice, token: 6, prewarm: false) == .afterStop)
        renderer.stop(token: 6)
        at(306)
        #expect(renderer.prepare(voice: voice, token: 7, prewarm: false) == .coldAfterStop)

        // A voice the renderer no longer retains keeps no time, and a voice it never rendered has none.
        #expect(renderer.keepWarmDue(for: voices[1]) == [])
        renderer.retainVoices([])
        #expect(renderer.keepWarmDue(for: voice) == [])
    }

    @Test func aSynthesizerThatSpeechReplacedIsDueToRepairAtAFixedTimeHoweverOftenTheOtherOneSpeaks() async throws {
        let voice = try installedVoices(count: 1)[0]
        let clock = Mutex<TimeInterval>(0)
        var synths: [ControlledSpeechSynthesizer] = []
        let renderer = SpeechRenderer(
            now: { clock.withLock { $0 } },
            makeSynthesizer: {
                let synth = ControlledSpeechSynthesizer()
                synths.append(synth)
                return synth
            })
        defer { renderer.release() }
        var finished = 0
        func render(_ token: UInt64, text: String) {
            renderer.render(
                text, rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                submitted: {}
            ) { _, event in
                if case .finished = event { finished += 1 }
            }
        }
        func complete(slot: Int, write: Int, count: Int) async throws {
            try #require(synths.indices.contains(slot) && synths[slot].writes.indices.contains(write))
            try synths[slot].emit(write: write, frames: 64)
            try synths[slot].emit(write: write, frames: 0)
            try await until { finished == count }
        }

        // A pre-warm renders the voice on the first synthesizer. The next one starts on the second, and speech
        // preempts it, which replaces that synthesizer.
        #expect(renderer.prepare(voice: voice, token: 1, prewarm: true) == .cold)
        render(1, text: "1.")
        try await complete(slot: 0, write: 0, count: 1)
        #expect(renderer.prepare(voice: voice, token: 2, prewarm: true) == .cold)
        render(2, text: "1.")
        renderer.cancelPrewarm(token: 2)
        #expect(renderer.keepWarmDue(for: voice) == [SpeechWarmth.refresh, SpeechWarmth.refresh])

        // The synthesizer that is left speaks every minute, and the other one stays due where it was.
        for minute in 1...5 {
            let time = TimeInterval(60 * minute)
            clock.withLock { $0 = time }
            let token = UInt64(2 + minute)
            #expect(renderer.prepare(voice: voice, token: token, prewarm: false) == .warm)
            render(token, text: "Test.")
            try await complete(slot: 0, write: minute, count: 1 + minute)
            #expect(
                renderer.keepWarmDue(for: voice) == [time + SpeechWarmth.refresh, SpeechWarmth.refresh], "\(minute)")
        }

        // The repair is a pre-warm on the replaced synthesizer, which then ages on its own.
        clock.withLock { $0 = 305 }
        #expect(renderer.prepare(voice: voice, token: 8, prewarm: true) == .cold)
        render(8, text: "1.")
        try await complete(slot: 2, write: 0, count: 7)
        #expect(renderer.keepWarmDue(for: voice) == [300 + SpeechWarmth.refresh, 305 + SpeechWarmth.refresh])
    }

    private func installedVoices(count: Int) throws -> [SpeechVoice] {
        var seen = Set<String>()
        var voices: [SpeechVoice] = []
        for voice in SpeechRenderer.availableVoices() where voice.eligible {
            guard seen.insert(voice.identifier).inserted,
                  AVSpeechSynthesisVoice(identifier: voice.identifier) != nil else { continue }
            voices.append(voice)
            if voices.count == count { break }
        }
        try #require(voices.count == count)
        return voices
    }

    @Test func rendererInventoryIncludesSystemVoiceTagsAndTraits() {
        let system = AVSpeechSynthesisVoice.speechVoices()
        let inventory = SpeechRenderer.availableVoices()
        #expect(inventory.count == system.count)
        for voice in system {
            let traits = voice.voiceTraits
            let eligible = traits.intersection([.isPersonalVoice, .isNoveltyVoice]).isEmpty
            let listed = inventory.first { $0.identifier == voice.identifier }
            #expect(listed?.tag == voice.language)
            #expect(listed?.eligible == eligible)
            // The system's own choice for the language is the flagged voice, and only one per tag is.
            #expect(
                listed?.systemChoice
                    == (AVSpeechSynthesisVoice(language: voice.language)?.identifier == voice.identifier))
        }
        for tag in Set(inventory.map(\.tag)) {
            #expect(inventory.filter { $0.tag == tag && $0.systemChoice }.count <= 1, "\(tag)")
        }
    }

    nonisolated struct MarkerCase: CustomStringConvertible, Sendable {
        enum Step: Sendable {
            case buffer(AVAudioFrameCount)
            case word(start: Int, frameOffset: Int)
        }
        let description: String
        let steps: [Step]
        let expected: [Int: UInt32]
        var loss = false

        static let all: [Self] = [
            .init(description: "buffer-relative before its buffer",
                  steps: [.word(start: 0, frameOffset: 12), .buffer(64),
                          .word(start: 4, frameOffset: 40), .buffer(64)],
                  expected: [0: 12]),
            .init(description: "buffer-relative after its buffer",
                  steps: [.buffer(64), .word(start: 0, frameOffset: 40), .buffer(16)],
                  expected: [0: 40]),
            .init(description: "buffer-relative after last buffer",
                  steps: [.buffer(64), .word(start: 0, frameOffset: 18)],
                  expected: [0: 18]),
            .init(description: "buffer-relative short utterance, smaller first buffer",
                  steps: [.buffer(8), .word(start: 0, frameOffset: 10), .buffer(16)],
                  expected: [:]),
            .init(description: "buffer-relative with connection loss",
                  steps: [.word(start: 0, frameOffset: 0), .word(start: 4, frameOffset: 22), .buffer(64)],
                  expected: [0: 0, 4: 22], loss: true),
            .init(description: "cumulative before its buffer",
                  steps: [.word(start: 0, frameOffset: 4), .buffer(64), .buffer(64),
                          .word(start: 4, frameOffset: 144), .buffer(64)],
                  expected: [0: 4, 4: 144]),
            .init(description: "cumulative after its buffer, including a late earlier word",
                  steps: [.buffer(64), .buffer(64), .word(start: 0, frameOffset: 20),
                          .word(start: 4, frameOffset: 90), .buffer(32), .word(start: 8, frameOffset: 145)],
                  expected: [0: 20, 4: 90, 8: 145]),
            .init(description: "cumulative after last buffer",
                  steps: [.buffer(64), .buffer(64), .word(start: 0, frameOffset: 90)],
                  expected: [0: 90]),
            .init(description: "cumulative short utterance, smaller first buffer",
                  steps: [.buffer(8), .word(start: 0, frameOffset: 12), .buffer(16)],
                  expected: [:]),
            .init(description: "cumulative with connection loss",
                  steps: [.word(start: 0, frameOffset: 0), .word(start: 4, frameOffset: 22), .buffer(64),
                          .buffer(64), .word(start: 8, frameOffset: 90), .buffer(16),
                          .word(start: 12, frameOffset: 10)],
                  expected: [0: 0, 4: 22, 8: 90], loss: true),
            .init(description: "one late large offset leaves ambiguous words dropped",
                  steps: [.buffer(64), .buffer(64), .word(start: 0, frameOffset: 20),
                          .word(start: 4, frameOffset: 90)],
                  expected: [4: 90]),
            .init(description: "two words with the same late offset do not establish a convention",
                  steps: [.buffer(64), .buffer(64), .word(start: 0, frameOffset: 20),
                          .word(start: 4, frameOffset: 90), .word(start: 8, frameOffset: 90)],
                  expected: [4: 90, 8: 90]),
            .init(description: "an offset at a buffer boundary can still be relative",
                  steps: [.buffer(16), .buffer(64), .word(start: 0, frameOffset: 64), .buffer(8)],
                  expected: [:]),
        ]
    }

    @Test(arguments: MarkerCase.all)
    func markerPositionsUseOnlyKnownSamples(_ row: MarkerCase) async throws {
        let voice = try #require(SpeechRenderer.availableVoices().first { $0.eligible && $0.tag == "en-US" })
        let synth = ControlledSpeechSynthesizer()
        let renderer = SpeechRenderer(makeSynthesizer: { synth })
        var observed: [Int: UInt32] = [:]
        var finished = false
        var emittedFrames = 0
        defer { renderer.release() }
        try #require(renderer.prepare(voice: voice, token: 1, prewarm: false) == .cold)
        renderer.render("One two six end.", rate: SpeechRate(rate: 100, pitch: 100), token: 1, room: nil,
                        submitted: {}) { _, event in
            if case let .word(start, _, sample) = event { observed[Int(start)] = sample }
            if case let .pcm(bytes, _, _) = event { emittedFrames += bytes.count / 2 }
            if case .finished = event { finished = true }
        }
        var frames = 0
        for step in row.steps {
            switch step {
            case .buffer(let count):
                frames += Int(count)
                try synth.emit(write: 0, frames: count)
            case let .word(start, offset):
                synth.word(write: 0, start: start, offset: 2 * offset)
            }
        }
        if row.loss {
            try await until { emittedFrames == frames }
            #expect(observed == row.expected)
            renderer.stop(token: 1)
            #expect(!finished)
        } else {
            try synth.emit(write: 0, frames: 0)
            try await until { finished }
            #expect(observed == row.expected)
        }
    }

    @Test func replaysRecordedSimulatorMarkerCallbacks() async throws {
        let voice = try #require(SpeechRenderer.availableVoices().first { $0.eligible && $0.tag == "en-US" })
        let synth = ControlledSpeechSynthesizer()
        let renderer = SpeechRenderer(makeSynthesizer: { synth })
        defer { renderer.release() }
        var observed: [Int: UInt32] = [:]
        var finished = false
        try #require(renderer.prepare(voice: voice, token: 1, prewarm: false) == .cold)
        renderer.render("One two three. Four five six.", rate: SpeechRate(rate: 100, pitch: 100),
                        token: 1, room: nil, submitted: {}) { _, event in
            if case let .word(start, _, sample) = event { observed[Int(start)] = sample }
            if case .finished = event { finished = true }
        }

        // Trace records the source rate and width, then 0/frame-count or
        // 1/text-start/text-length/byte-offset; zero frames mark completion.
        let fixture = try fixture(named: "speech-simulator-marker-order.txt").split(separator: "\n")
        let header = try #require(fixture.first).split(separator: " ").compactMap { Int($0) }
        try #require(header == [22050, 4])
        for line in fixture.dropFirst() {
            let fields = line.split(separator: " ")
            let values = fields.compactMap { Int($0) }
            try #require(values.count == fields.count)
            switch values.first {
            case 0:
                try #require(values.count == 2)
                try synth.emit(write: 0, frames: try #require(AVAudioFrameCount(exactly: values[1])), float: true)
            case 1:
                try #require(values.count == 4)
                synth.word(write: 0, start: values[1], length: values[2], offset: values[3])
            default:
                Issue.record("Unrecognized marker trace event")
            }
        }
        try await until { finished }
        #expect(observed == [0: 0, 4: 6380, 8: 11220, 15: 25080, 20: 31460, 25: 38940])
    }

    @Test func silentCheckRunsOnlyAtIdleForegroundHome() async throws {
        let suite = "SpeechHostComponentsTests." + UUID().uuidString
        let defaults = try #require(UserDefaults(suiteName: suite))
        defer { defaults.removePersistentDomain(forName: suite) }
        let version = SpeechSilentCheck.Version(app: "test", os: "test")
        let clock = FakeSpeechClock()
        let renderer = FakeSpeechRenderer()
        let check = SpeechCheckRunner(version: version, defaults: defaults, makeRenderer: { renderer },
                                      voiceList: { FakeSpeechVoices.all }, now: { clock.now })
        check.update(home: false, runActive: false, foreground: true, thermal: .nominal)
        check.update(home: true, runActive: true, foreground: true, thermal: .nominal)
        check.update(home: true, runActive: false, foreground: false, thermal: .nominal)
        check.update(home: true, runActive: false, foreground: true, thermal: .serious)
        #expect(renderer.tokens.isEmpty)
        check.update(home: true, runActive: false, foreground: true, thermal: .fair)
        for index in 1...21 {
            try await until { renderer.tokens.count == index }
            clock.now += 0.05
            renderer.emit(.pcm(Data([0x7f, 0x7f]), nonSilent: true))
        }
        try await until { check.passed }
        #expect(renderer.releases == 1)
        #expect(renderer.selected.allSatisfy { $0.quality != .enhanced })
        #expect(renderer.tokens == renderer.stopped)
        #expect(SpeechSilentCheck.result(for: version, defaults: defaults)?.tries == 1)

        let next = SpeechSilentCheck.Version(app: "test-next", os: "test")
        let interrupted = SpeechCheckRunner(version: next, defaults: defaults, makeRenderer: { renderer },
                                            voiceList: { FakeSpeechVoices.all }, now: { clock.now })
        interrupted.update(home: true, runActive: false, foreground: true, thermal: .nominal)
        try await until { renderer.tokens.count == 22 }
        interrupted.update(home: true, runActive: true, foreground: true, thermal: .nominal)
        #expect(renderer.releases == 2)
        #expect(SpeechSilentCheck.result(for: next, defaults: defaults) == nil)
    }

    @Test func selectedVoiceIsNamedAndMacLeavesTheAudioSessionPropertyAlone() throws {
        var assigned: [Bool] = []
        SpeechRenderer.configureAudioSession(onMac: true) { assigned.append($0) }
        #expect(assigned.isEmpty)
        SpeechRenderer.configureAudioSession(onMac: false) { assigned.append($0) }
        #expect(assigned == [true])

        // Building an utterance exercises the adapter without synthesizing it.
        let voice = try #require(AVSpeechSynthesisVoice.speechVoices().first)
        let utterance = SpeechRenderer.utterance("Synthetic phrase.", voice: voice, rate: SpeechRate(rate: 100, pitch: 100))
        #expect(utterance.voice?.identifier == voice.identifier)
        #expect(!utterance.prefersAssistiveTechnologySettings)
        #expect(utterance.rate == 0.5)
    }

    @Test func theSystemsChoiceSpeaksAsTheLanguageVoiceWithAssistiveSettingsAndNeverTheDefaultRate() throws {
        let voice = try #require(AVSpeechSynthesisVoice(language: "en-US"))
        let utterance = SpeechRenderer.utterance(
            "Synthetic phrase.", voice: voice, rate: SpeechRate(rate: 100, pitch: 100),
            languageTag: "en-US")
        #expect(utterance.voice?.identifier == voice.identifier)
        #expect(utterance.prefersAssistiveTechnologySettings)
        #expect(utterance.rate != AVSpeechUtteranceDefaultSpeechRate)
        #expect(abs(utterance.rate - AVSpeechUtteranceDefaultSpeechRate) < 1e-6)
        let fast = SpeechRenderer.utterance(
            "Synthetic phrase.", voice: voice, rate: SpeechRate(rate: 185, pitch: 100),
            languageTag: "en-US")
        #expect(abs(fast.rate - 0.65) < 1e-5)
        let slow = SpeechRenderer.utterance(
            "Synthetic phrase.", voice: voice, rate: SpeechRate(rate: 10, pitch: 100),
            languageTag: "en-US")
        #expect(slow.rate == AVSpeechUtteranceMinimumSpeechRate)
    }

    @Test func onlyTheSystemsChoiceRendersWithAssistiveSettings() async throws {
        let inventory = SpeechRenderer.availableVoices().filter(\.eligible)
        let choice = try #require(inventory.first { $0.tag == "en-US" && $0.systemChoice })
        let other = try #require(inventory.first { $0.tag == "en-US" && !$0.systemChoice })
        let synth = ControlledSpeechSynthesizer()
        let renderer = SpeechRenderer(makeSynthesizer: { synth })
        defer { renderer.release() }
        let rate = SpeechRate(rate: 100, pitch: 100)
        for (token, voice) in [(UInt64(1), choice), (2, other), (3, choice)] {
            try #require(renderer.prepare(voice: voice, token: token, prewarm: token == 3) != nil)
            renderer.render("Test.", rate: rate, token: token, room: nil, submitted: {}) { _, _ in }
            renderer.stop(token: token)
        }
        try #require(synth.utterances.count == 3)
        #expect(synth.utterances.map(\.prefersAssistiveTechnologySettings) == [true, false, true])
        #expect(synth.utterances[0].voice?.identifier == choice.identifier)
        #expect(synth.utterances[1].voice?.identifier == other.identifier)
        #expect(synth.utterances[2].voice?.identifier == choice.identifier)
        // The pre-warm render, which warms the voice that speaks, builds the same utterance.
        #expect(synth.utterances.map { $0.rate == AVSpeechUtteranceDefaultSpeechRate } == [false, true, false])
    }

    private func until(_ condition: () -> Bool) async throws {
        let deadline = ContinuousClock.now + .seconds(2)
        while !condition(), ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        try #require(condition())
    }

    private func goldenFixture() throws -> String { try fixture(named: "speech-golden-frames.txt") }

    private func fixture(named name: String) throws -> String {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<3 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/\(name)")
        return try String(contentsOf: url, encoding: .utf8)
    }

    private func incompleteFrame() throws -> Data {
        let fixture = try goldenFixture()
        let line = try #require(fixture.split(separator: "\n").first {
            $0.hasPrefix("reject speak_incomplete by=host reason=deadline: ")
        })
        let hex = Array(try #require(line.split(separator: " ").last).utf8)
        try #require(hex.count.isMultiple(of: 2))
        return try Data(stride(from: 0, to: hex.count, by: 2).map { start in
            try #require(UInt8(String(decoding: hex[start..<(start + 2)], as: UTF8.self), radix: 16))
        })
    }

    private func send(_ data: Data, to peer: Int32) throws {
        let count = data.withUnsafeBytes { Darwin.send(peer, $0.baseAddress, $0.count, MSG_DONTWAIT) }
        try #require(count == data.count)
    }
}

private nonisolated struct SmallSendBuffer: GuestStreamOpener {
    let guest: FakeSpeechGuest

    func openStream() throws -> Int32 {
        let socket = try guest.openStream()
        var size: Int32 = 1024
        guard setsockopt(socket, SOL_SOCKET, SO_SNDBUF, &size, socklen_t(MemoryLayout<Int32>.size)) == 0 else {
            Darwin.close(socket)
            throw POSIXError(.EIO)
        }
        return socket
    }
}

@MainActor
final class ControlledSpeechSynthesizer: SpeechSynthesizing {
    private(set) var writes: [@Sendable (AVAudioBuffer) -> Void] = []
    private(set) var utterances: [AVSpeechUtterance] = []
    private var markerCallbacks: [@Sendable ([AVSpeechSynthesisMarker]) -> Void] = []
    private(set) var stops = 0

    func write(_ utterance: AVSpeechUtterance, buffer: @escaping @Sendable (AVAudioBuffer) -> Void,
               markers: @escaping @Sendable ([AVSpeechSynthesisMarker]) -> Void) {
        utterances.append(utterance)
        writes.append(buffer)
        markerCallbacks.append(markers)
    }

    func stop() { stops += 1 }

    func word(write: Int, start: Int, length: Int = 3, offset: Int) {
        markerCallbacks[write]([AVSpeechSynthesisMarker(wordRange: NSRange(location: start, length: length),
                                                        atByteSampleOffset: offset)])
    }

    func emit(write: Int, frames: AVAudioFrameCount, float: Bool = false) throws {
        let format = try #require(AVAudioFormat(commonFormat: float ? .pcmFormatFloat32 : .pcmFormatInt16,
                                               sampleRate: 22050, channels: 1, interleaved: false))
        let buffer = try #require(AVAudioPCMBuffer(pcmFormat: format, frameCapacity: max(frames, 1)))
        buffer.frameLength = frames
        if float {
            let samples = try #require(buffer.floatChannelData)
            samples[0].update(repeating: 0.1, count: Int(frames))
        } else {
            let samples = try #require(buffer.int16ChannelData)
            samples[0].update(repeating: 1234, count: Int(frames))
        }
        writes[write](buffer)
    }
}

/// The assertion reads each scheduled delay before letting it elapse. There
/// is no wall-clock backoff and a cancelled retry never waits past the test.
private actor RetryDelays {
    private var delays: [Duration] = []
    private var permits = 0

    func delay(_ duration: Duration) async throws {
        delays.append(duration)
        let needed = delays.count
        let deadline = ContinuousClock.now + .seconds(2)
        while permits < needed, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        guard permits >= needed else { throw CancellationError() }
    }

    func advance() { permits += 1 }

    func waitFor(_ count: Int) async throws -> Duration {
        let deadline = ContinuousClock.now + .seconds(2)
        while delays.count < count, ContinuousClock.now < deadline { try await Task.sleep(for: .milliseconds(5)) }
        try #require(delays.count >= count)
        return delays[count - 1]
    }
}

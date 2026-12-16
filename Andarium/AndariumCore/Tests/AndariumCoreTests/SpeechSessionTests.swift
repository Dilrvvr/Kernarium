// SPDX-License-Identifier: GPL-2.0-or-later
// Host speech session scenarios and bounded render/credit transitions.

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing

@MainActor
struct SpeechSessionTests {
    private typealias Wire = SpeechProtocol
    private typealias Frame = Wire.Frame

    private final class Environment: SpeechSessionEnvironment {
        var now: TimeInterval = 0
        var recording = false
        var voiceList = [FakeSpeechVoices.english]
        private(set) var voiceListReads = 0
        private weak var session: SpeechSession?
        var delayInventory = false
        private var excludedVoice: String?
        let fake = FakeSpeechRenderer()
        var renderer: any SpeechRendering { fake }
        var sent: [Frame] = []
        var closed = false
        var warmed: [String] = []
        var stallPrewarm = false

        init() {
            fake.now = { [weak self] in self?.now ?? 0 }
            fake.onRender = { [weak self] text, voice, token in
                guard text == "1.", let self, !self.stallPrewarm else { return }
                if !self.warmed.contains(voice.tag) { self.warmed.append(voice.tag) }
                self.fake.emit(.pcm(Data([1, 0]), nonSilent: true), token: token)
                self.fake.emit(.finished, token: token)
            }
        }

        func send(_ frame: Frame) { sent.append(frame) }
        func protocolError() { closed = true }
        func schedule() {}

        func makeSession(generation: UInt32, work: SpeechHostResources = SpeechHostResources()) -> SpeechSession {
            let stream = SpeechSession(generation: generation, work: work, environment: self)
            session = stream
            return stream
        }

        func requestVoiceInventory(excluding unavailableID: String?) {
            voiceListReads += 1
            excludedVoice = unavailableID
            if !delayInventory { deliverInventory() }
        }

        func deliverInventory() {
            session?.voicesChanged(voiceList.filter { $0.identifier != excludedVoice })
        }
    }

    @Test func allHostScenarios() throws {
        let fixture = SpeechProtocolTests()
        let rows = try fixture.fixture().split(separator: "\n")
        var frames: [Substring: Data] = [:]
        for row in rows where row.hasPrefix("frame ") {
            let fields = row.split(separator: " ", maxSplits: 2)
            frames[fields[1].dropLast()] = try fixture.unhex(fields[2])
        }
        let scenarios = rows.filter { $0.hasPrefix("scenario ") && $0.contains(" by=host") }
        #expect(scenarios.count == 20)
        for scenario in scenarios {
            let parts = scenario.split(separator: ":", maxSplits: 1)
            let labels = parts[0].split(separator: " ")
            let name = labels[1]
            let generation = labels.first { $0.hasPrefix("generation=") }
                .flatMap { UInt32($0.dropFirst("generation=".count)) } ?? 1
            let rig = Environment()
            let work = SpeechHostResources()
            rig.fake.warmVoiceIDs.insert(FakeSpeechVoices.english.identifier)
            let session = rig.makeSession(generation: generation, work: work)
            var expectingWarmTags = false
            for step in parts[1].split(separator: " ") {
                if expectingWarmTags {
                    #expect(rig.warmed == step.split(separator: ",").filter { $0 != "-" }.map(String.init), "\(name)")
                    expectingWarmTags = false
                    continue
                }
                switch step.first {
                case "<":
                    session.receive(try #require(frames[step.dropFirst()], "\(name): \(step)"))
                case ">":
                    let expected = try #require(frames[step.dropFirst()], "\(name): \(step)")
                    let sent = try #require(rig.sent.first, "\(name): \(step)")
                    #expect(try sent.encoded(direction: .toGuest) == expected, "\(name): \(step)")
                    rig.sent.removeFirst()
                case "~":
                    switch step {
                    case "~recording":
                        rig.recording = true
                        session.recordingChanged()
                    case "~recording-ends":
                        rig.recording = false
                        session.recordingChanged()
                    case "~memory": session.memoryWarning()
                    case "~memory-hold-ends":
                        rig.now += 10
                        session.poll()
                    case "~prewarm-bucket-empty": _ = work.limits.allowPrewarm(at: rig.now)
                    case "~render-empty": rig.fake.emit(.finished)
                    case "~voice-cold-stalls":
                        rig.fake.warmVoiceIDs.removeAll()
                        rig.stallPrewarm = true
                    default: Issue.record("unhandled fixture event \(step)")
                    }
                case "=":
                    switch step {
                    case "=close": #expect(rig.closed, "\(name)")
                    case "=stay": #expect(!rig.closed && rig.sent.isEmpty, "\(name)")
                    case "=warm": expectingWarmTags = true
                    default: Issue.record("unhandled fixture assertion \(step)")
                    }
                default: Issue.record("unhandled fixture step \(step)")
                }
            }
            #expect(!expectingWarmTags && rig.sent.isEmpty, "\(name)")
            if name == "speak_preempts_prewarm" {
                #expect(rig.fake.prewarmsCancelled == [1])
            }
        }
    }

    @Test func everyGoldenBoundsRefusalKeepsConnection() throws {
        let fixture = SpeechProtocolTests()
        let rows = try fixture.fixture().split(separator: "\n").filter { $0.hasPrefix("refuse ") }
        #expect(rows.count == 18)
        for row in rows {
            let rig = Environment()
            let session = try paired(rig)
            let words = row.split(separator: " ")
            let bytes = try fixture.unhex(try #require(words.last))
            session.receive(bytes)
            #expect(rig.sent.map(\.body) == [.refused(.bounds)], "\(words[1])")
            #expect(!rig.closed && session.isPaired, "\(words[1])")
        }
    }

    @Test func creditSlicesPendingBodyAndTruncationDrains() throws {
        let rig = Environment()
        let session = try paired(rig, window: 8192)
        try speak(1, session)
        rig.sent.removeAll()
        rig.fake.emit(.pcm(Data(repeating: 5, count: 8192), nonSilent: true))
        #expect(rig.sent.map(\.body) == [.pcm(Data(repeating: 5, count: 8192))])
        rig.sent.removeAll()
        rig.fake.emit(.pcm(Data(repeating: 6, count: SpeechSession.renderedLimit), nonSilent: true))
        #expect(session.pendingPCMBytes == SpeechSession.renderedLimit)
        #expect(rig.fake.stopped.count == 1)
        var sent = 0
        for credit in stride(from: 2, through: 8192, by: 2) {
            try giveCredit(UInt64(credit), session)
            let body = try #require(rig.sent.popLast()?.body)
            #expect(body == .pcm(Data([6, 6])))
            sent += 2
        }
        var consumed = 8192
        while session.pendingPCMBytes > 0, consumed < SpeechSession.renderedLimit + 8192 {
            consumed += 8192
            try giveCredit(UInt64(consumed), session)
            for frame in rig.sent {
                if case .pcm(let data) = frame.body { sent += data.count }
            }
            if session.pendingPCMBytes > 0 { rig.sent.removeAll() }
        }
        #expect(sent == SpeechSession.renderedLimit)
        #expect(rig.sent.last?.body == .done(.truncated, sentSamples: UInt32((sent + 8192) / 2)))
        #expect(rig.fake.stopped.count == 1)
    }

    @Test func everyEvenHeadroomSendsWithoutWaitingForAFullPCMFrame() throws {
        let bytes = Data(repeating: 1, count: 8192)
        for headroom in stride(from: 2, through: 8192, by: 2) {
            let rig = Environment()
            let session = try paired(rig, window: 8192)
            try speak(1, session)
            rig.fake.emit(.pcm(bytes, nonSilent: true))
            rig.fake.emit(.pcm(bytes, nonSilent: true))
            rig.sent.removeAll()
            try giveCredit(UInt64(headroom), session)
            #expect(rig.sent.map(\.body) == [.pcm(Data(bytes.prefix(headroom)))])
            #expect(session.pendingPCMBytes == 8192 - headroom)
        }
    }

    @Test func guardUsesSubmissionAndClassBoundary() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let voice = FakeSpeechVoices.enhanced
        rig.voiceList = [voice]
        rig.fake.warmVoiceIDs.insert(voice.identifier)
        let session = try paired(rig, work: work)
        var request: UInt32 = 0

        func begin() throws {
            request += 1
            try speak(request, session)
        }

        func output(after delta: TimeInterval) {
            rig.now += delta
            rig.fake.emit(.firstBuffer(at: rig.now))
            rig.fake.emit(.pcm(Data([1, 0]), nonSilent: true))
            rig.fake.emit(.finished)
        }

        try begin()
        output(after: 0.150)
        for _ in 0..<3 {
            try begin()
            rig.now += 0.025
            try input(.stop, session, request: request)
        }
        #expect(work.voices.select("en-US") == voice)

        try begin()
        output(after: 0.303)
        #expect(rig.fake.replacements == 0)

        rig.fake.deferSubmission = true
        try begin()
        rig.now += 0.5
        rig.fake.submit()
        output(after: 0.150)
        rig.fake.deferSubmission = false

        for _ in 0..<2 {
            try begin()
            output(after: 0.151)
        }
        #expect(work.voices.select("en-US") == voice)
        try begin()
        output(after: 0.151)
        #expect(work.voices.select("en-US") == nil)
    }

    @Test func coldMissesDoNotCountAndAfterStopReplacesSynthesizer() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let voice = FakeSpeechVoices.enhanced
        rig.voiceList = [voice]
        let session = try paired(rig, work: work)
        for request in UInt32(1)...3 {
            try speak(request, session)
            rig.now += 0.601
            try input(.stop, session, request: request)
        }
        #expect(work.voices.select("en-US") == voice)
        #expect(rig.fake.replacements == 2)
    }

    /// Cold starts of a voice take up to 600 ms to the first sound and then count as no miss. The wait for a start
    /// after a stop on a warm voice stays 303 ms, and a miss of it still replaces the synthesizer.
    @Test func coldStartsWaitSixHundredMillisecondsAndWarmOnesDoNot() throws {
        func replacements(first: TimeInterval, second: TimeInterval, warm: Bool) throws -> Int {
            let rig = Environment()
            rig.voiceList = [FakeSpeechVoices.english]
            if warm { rig.fake.warmVoiceIDs.insert(FakeSpeechVoices.english.identifier) }
            let session = try paired(rig)
            try speak(1, session)
            rig.now += first
            try input(.stop, session, request: 1)
            // The second request follows the stop: cold after a stop, or warm after a stop.
            try speak(2, session)
            rig.now += second
            try input(.stop, session, request: 2)
            return rig.fake.replacements
        }
        // Cold, then cold after a stop: both wait 600 ms.
        #expect(try replacements(first: 0.600, second: 0.600, warm: false) == 0)
        #expect(try replacements(first: 0.600, second: 0.601, warm: false) == 1)
        #expect(try replacements(first: 0.450, second: 0.450, warm: false) == 0)
        // A warm voice after a stop waits 303 ms.
        #expect(try replacements(first: 0.100, second: 0.303, warm: true) == 0)
        #expect(try replacements(first: 0.100, second: 0.304, warm: true) == 1)
    }

    /// An earlier Android release gives up after 333 ms on a start that this host still waits for, and sends STOP.
    @Test func aGuestThatGivesUpAt333MillisecondsLeavesTheHostReady() throws {
        let rig = Environment()
        let session = try paired(rig)
        try speak(1, session)
        rig.now += 0.340
        try input(.stop, session, request: 1)
        #expect(rig.sent.contains { $0.body == .done(.stopped, sentSamples: 0) })
        #expect(!rig.closed && session.isPaired)
        rig.sent.removeAll()
        try speak(2, session)
        #expect(rig.sent.map(\.body).first == .accepted(.coldAfterStop))
        #expect(!rig.closed)
    }

    /// Only a start after a stop can leave a synthesizer that has to be replaced: a cold start that takes however
    /// long is no miss and replaces nothing.
    @Test func aPlainColdStartNeverReplacesTheSynthesizerHoweverLongItTakes() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try speak(1, session)
        rig.now += 5
        try input(.stop, session, request: 1)
        #expect(rig.fake.replacements == 0 && work.counters.counts[.replacedSynthesizer, default: 0] == 0)
        try speak(2, session)
        #expect(rig.sent.map(\.body).suffix(1) == [.accepted(.coldAfterStop)] && !rig.closed)
    }

    /// Android release r39 gives up on a start after 333 ms and 10 ms more, and its STOP takes time to arrive. A cold
    /// start is allowed that long: nothing is replaced, a buffer that arrives after the STOP is dropped, and the
    /// guest's fallback to its own engine leaves the host ready for the next request.
    @Test func anEarlierGuestsExpiryOfAColdStartLeavesTheHostReadyAndItsLateSoundIsDropped() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try speak(1, session)
        let token = try #require(rig.fake.tokens.last)
        let late = try #require(rig.fake.capture(token))
        rig.now += 0.333 + 0.010 + 0.040
        try input(.stop, session, request: 1)
        #expect(rig.sent.map(\.body) == [.accepted(.cold), .done(.stopped, sentSamples: 0)])
        rig.sent.removeAll()
        late(.pcm(Data([1, 0]), nonSilent: true))
        late(.finished)
        #expect(rig.sent.isEmpty && !rig.closed && session.isPaired)
        #expect(rig.fake.replacements == 0 && work.counters.counts[.replacedSynthesizer, default: 0] == 0)
        try speak(2, session)
        #expect(rig.sent.map(\.body) == [.accepted(.coldAfterStop)])
    }

    /// The same expiry of a start after a stop on a warm voice, which this host waits 303 ms for, is a miss: the
    /// synthesizer is replaced once, and the host is as ready afterwards.
    @Test func anEarlierGuestsExpiryOfAStartAfterAStopReplacesTheSynthesizerOnce() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        rig.fake.warmVoiceIDs.insert(FakeSpeechVoices.english.identifier)
        let session = try paired(rig, work: work)
        try speak(1, session)
        rig.now += 0.100
        try input(.stop, session, request: 1)
        rig.sent.removeAll()
        try speak(2, session)
        let token = try #require(rig.fake.tokens.last)
        let late = try #require(rig.fake.capture(token))
        rig.now += 0.333 + 0.010 + 0.040
        try input(.stop, session, request: 2)
        #expect(rig.sent.map(\.body) == [.accepted(.afterStop), .done(.stopped, sentSamples: 0)])
        #expect(rig.fake.replacements == 1 && work.counters.counts[.replacedSynthesizer, default: 0] == 1)
        rig.sent.removeAll()
        late(.pcm(Data([1, 0]), nonSilent: true))
        late(.finished)
        #expect(rig.sent.isEmpty && !rig.closed && session.isPaired)
        try speak(3, session)
        #expect(rig.sent.map(\.body) == [.accepted(.coldAfterStop)])
        #expect(rig.fake.replacements == 1)
    }

    @Test func sessionLimitSurvivesRePairing() throws {
        let work = SpeechHostResources()
        for _ in 0..<5 {
            let rig = Environment()
            let session = try paired(rig, work: work)
            #expect(session.isPaired)
            session.close()
        }
        let rig = Environment()
        let session = rig.makeSession(generation: 2, work: work)
        try input(.helloGuest(major: 1, minor: 0, window: 8192), session, generation: 0)
        #expect(rig.sent.isEmpty)
        #expect(session.deadline == 1)
        rig.now = 1
        session.poll()
        #expect(rig.sent.map(\.body) == [
            .helloHost(major: 1, minor: 0), .voices(["en-US"]), .availability(nil),
        ])
    }

    @Test func scalarRangesAndStaleCallbacks() throws {
        let rig = Environment()
        let session = try paired(rig)
        try speak(1, session, text: "😀 Hi.")
        let token = try #require(rig.fake.tokens.last)
        let stale = try #require(rig.fake.capture(token))
        rig.sent.removeAll()
        rig.fake.emit(.word(start: 1, end: 2, sample: 0))
        rig.fake.emit(.word(start: 3, end: 12, sample: 0))
        for sample in 0..<4 { rig.fake.emit(.word(start: 3, end: 5, sample: UInt32(sample))) }
        #expect(rig.sent.count == 3)
        try input(.stop, session, request: 1)
        try speak(2, session)
        rig.sent.removeAll()
        stale(.pcm(Data([1, 0]), nonSilent: true))
        stale(.finished)
        #expect(rig.sent.isEmpty)
        #expect(!rig.closed)
    }

    /// A start takes three ranges. When the cap leaves out a word, the words after it
    /// at that sample stay out too, or the guest would resume past it.
    @Test func aCappedWordTakesItsSharedPositionWithIt() throws {
        let rig = Environment()
        let session = try paired(rig)
        try speak(1, session, text: "one two three four")
        rig.sent.removeAll()
        for sample: UInt32 in [10, 20, 30, 40] { rig.fake.emit(.word(start: 4, end: 7, sample: sample)) }
        rig.fake.emit(.word(start: 8, end: 13, sample: 40))
        // An earlier word at that sample and any word at a later one still go out.
        rig.fake.emit(.word(start: 0, end: 3, sample: 40))
        rig.fake.emit(.word(start: 8, end: 13, sample: 50))
        rig.fake.emit(.word(start: 14, end: 18, sample: 60))
        #expect(rig.sent.map(\.body) == [
            .range(start: 4, end: 7, sample: 10), .range(start: 4, end: 7, sample: 20),
            .range(start: 4, end: 7, sample: 30), .range(start: 0, end: 3, sample: 40),
            .range(start: 8, end: 13, sample: 50), .range(start: 14, end: 18, sample: 60),
        ])
    }

    /// A guest restart closes the session at any point of an utterance: before its
    /// first sample, inside a word, or after the last word's start.
    @Test(arguments: [0, 2, 4], [false, true])
    func closingMidUtteranceSendsNothingMore(events: Int, words: Bool) throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try speak(1, session, text: "one two")
        let token = try #require(rig.fake.tokens.last)
        let late = try #require(rig.fake.capture(token))
        let audio = SpeechRenderEvent.pcm(Data(count: 4410), nonSilent: true)
        let utterance: [SpeechRenderEvent] = words
            ? [.word(start: 0, end: 3, sample: 0), audio, .word(start: 4, end: 7, sample: 2205), audio]
            : [audio, audio, audio, audio]
        for event in utterance.prefix(events) { rig.fake.emit(event) }

        session.close()
        #expect(rig.fake.stopped.contains(token))
        rig.sent.removeAll()
        for event in utterance { late(event) }
        late(.finished)
        #expect(rig.sent.isEmpty)

        // The restarted guest gets a new session, and nothing is replayed to it.
        let next = rig.makeSession(generation: 2, work: work)
        try input(.helloGuest(major: 1, minor: 0, window: 32768), next, generation: 0)
        #expect(next.isPaired)
        #expect(rig.fake.tokens == [token])
        #expect(rig.sent.map(\.body) == [.helloHost(major: 1, minor: 0), .voices(["en-US"]), .availability(nil)])
    }

    @Test func queuedPrewarmLeavesTheAfterStopClassIntact() throws {
        let rig = Environment()
        let session = try paired(rig)
        try speak(1, session)
        try input(.prewarm(["en-US"]), session)
        #expect(rig.fake.tokens == [1])
        try input(.stop, session, request: 1, chunk: 0)
        #expect(rig.sent.last?.body == .done(.stopped, sentSamples: 0))
        #expect(rig.fake.tokens == [1, 2, 3])
        try speak(2, session)
        #expect(rig.sent.last?.body == .accepted(.afterStop))
    }

    @Test func fallingCreditClosesAnOtherwiseValidSession() throws {
        let rig = Environment()
        let session = try paired(rig)
        try speak(1, session)
        rig.fake.emit(.pcm(Data(repeating: 1, count: 8), nonSilent: true))
        try giveCredit(4, session)
        #expect(!rig.closed)
        try giveCredit(2, session)
        #expect(rig.closed)
    }

    @Test func refusalsCheckBoundsAvailabilityLimitBusyAndVoiceInOrder() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try speak(1, session)
        rig.voiceList = []
        rig.requestVoiceInventory(excluding: nil)
        for request in UInt32(2)...50 {
            try speak(request, session)
            #expect(rig.sent.last?.body == .refused(.busy))
        }
        try speak(51, session)
        #expect(rig.sent.last?.body == .refused(.limit))
        rig.recording = true
        session.recordingChanged()
        try speak(52, session)
        #expect(rig.sent.last?.body == .refused(.unavailable))
        try input(.speak(.init(rate: 9, pitch: 100, tag: "en-US", text: "Test")),
                  session, request: 53, chunk: 1)
        #expect(rig.sent.last?.body == .refused(.bounds))
        rig.recording = false
        rig.now = 1
        session.recordingChanged()
        try speak(54, session)
        #expect(rig.sent.last?.body == .refused(.noVoice))
    }

    @Test func speechReadsCachedInventoryUntilTheSystemChangesIt() throws {
        let rig = Environment()
        let session = try paired(rig)
        #expect(rig.voiceListReads == 1)
        rig.voiceList = []
        try speak(1, session)
        #expect(rig.sent.last?.body == .accepted(.cold))
        rig.fake.emit(.finished)
        #expect(rig.voiceListReads == 1)
        rig.requestVoiceInventory(excluding: nil)
        try speak(2, session)
        #expect(rig.sent.last?.body == .refused(.noVoice))
        #expect(rig.voiceListReads == 2)
    }

    @Test(arguments: [true, false])
    func firstRequestWaitsForInventoryOnlyUntilItsACKDeadline(deliveredInTime: Bool) throws {
        let rig = Environment()
        rig.delayInventory = true
        let session = rig.makeSession(generation: 1)
        try input(.helloGuest(major: 1, minor: 1, window: 32768), session, generation: 0)
        #expect(rig.sent.isEmpty)
        rig.now = 0.16
        session.poll()
        #expect(rig.sent.map(\.body) == [.helloHost(major: 1, minor: 0), .voices([]), .availability(nil)])
        rig.sent.removeAll()

        try speak(1, session)
        #expect(session.isAwaitingVoice)
        #expect(rig.sent.isEmpty && rig.fake.tokens.isEmpty)
        rig.now = deliveredInTime ? 0.25 : 0.32
        if deliveredInTime {
            rig.deliverInventory()
            #expect(rig.sent.last?.body == .accepted(.cold))
        } else {
            session.poll()
            #expect(rig.sent.last?.body == .refused(.noVoice))
            rig.deliverInventory()
            #expect(rig.sent.count == 1 && rig.fake.tokens.isEmpty)
            try speak(2, session)
            #expect(rig.sent.last?.body == .accepted(.cold))
        }
        #expect(!session.isAwaitingVoice && rig.fake.tokens.count == 1)
    }

    @Test func voiceArrivalCannotSubmitAfterAvailabilityWithdraws() throws {
        let rig = Environment()
        let session = try paired(rig)
        rig.fake.unavailableVoiceIDs = [FakeSpeechVoices.english.identifier]
        rig.delayInventory = true
        try speak(1, session)
        #expect(session.isAwaitingVoice)
        rig.recording = true
        session.recordingChanged()
        rig.deliverInventory()
        #expect(rig.sent.map(\.body) == [.availability(.recording), .refused(.unavailable)])
        #expect(!session.isAwaitingVoice && rig.fake.tokens.isEmpty)
    }

    @Test(arguments: [true, false], [true, false])
    func refreshesVanishedVoiceAndRetriesExactlyOnce(fallbackAvailable: Bool, stillListed: Bool) throws {
        let rig = Environment()
        let enhanced = FakeSpeechVoices.enhanced
        let standard = FakeSpeechVoices.english
        rig.voiceList = [enhanced, standard]
        let session = try paired(rig)
        if !stillListed { rig.voiceList = [standard] }
        rig.fake.unavailableVoiceIDs = fallbackAvailable ? [enhanced.identifier] : [enhanced.identifier, standard.identifier]

        try speak(1, session)
        #expect(rig.voiceListReads == 2)
        #expect(rig.fake.preparedVoiceIDs == [enhanced.identifier, standard.identifier])
        if fallbackAvailable {
            #expect(rig.sent.last?.body == .accepted(.cold))
            #expect(rig.fake.selected == [standard])
            rig.fake.emit(.finished)
            try speak(2, session)
            #expect(rig.voiceListReads == 2)
            #expect(rig.fake.preparedVoiceIDs == [enhanced.identifier, standard.identifier, standard.identifier])
            #expect(rig.fake.selected == [standard, standard])
        } else {
            #expect(rig.sent.last?.body == .refused(.noVoice))
            #expect(rig.fake.tokens.isEmpty)
        }
    }

    @Test func currentMajorClosesIfAFrameArrivesDuringHelloWait() throws {
        let work = SpeechHostResources()
        for _ in 0..<5 { _ = work.limits.sessionWait(at: 0) }
        let rig = Environment()
        let session = rig.makeSession(generation: 1, work: work)
        try input(.helloGuest(major: 1, minor: 0, window: 8192), session, generation: 0)
        #expect(session.deadline == 1)
        try input(.reader(false), session)
        #expect(rig.closed && rig.sent.isEmpty)
    }

    @Test func extraPrewarmsAndAvailabilityOnWaitForTheirOwnLimits() throws {
        let rig = Environment()
        let session = try paired(rig)
        for _ in 0..<3 { try input(.prewarm(["en-US"]), session) }
        #expect(rig.fake.tokens == [1, 2, 3, 4])
        rig.recording = true
        session.recordingChanged()
        #expect(rig.sent.last?.body == .availability(.recording))
        rig.recording = false
        rig.now = 0.999
        session.recordingChanged()
        #expect(rig.sent.last?.body == .availability(.recording))
        rig.now = 1
        session.poll()
        #expect(rig.sent.last?.body == .availability(nil))
        rig.now = 4.999
        try input(.prewarm(["en-US"]), session)
        #expect(rig.fake.tokens == [1, 2, 3, 4])
        rig.now = 5
        try input(.prewarm(["en-US"]), session)
        #expect(rig.fake.tokens == [1, 2, 3, 4, 5, 6])
    }

    @Test func readerResetsAtBothConnectionBoundaries() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        work.retention.reader = true
        let session = try paired(rig, work: work)
        #expect(!work.retention.reader)
        try input(.reader(true), session)
        #expect(work.retention.reader)
        session.close()
        #expect(!work.retention.reader)
    }

    @Test func failedAndEmptyRendersCountWarmAndAfterStopMisses() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let voice = FakeSpeechVoices.enhanced
        rig.voiceList = [voice]
        rig.fake.warmVoiceIDs.insert(voice.identifier)
        let session = try paired(rig, work: work)

        try speak(1, session)
        #expect(rig.sent.last?.body == .accepted(.warm))
        rig.now = 0.151
        rig.fake.emit(.finished)
        #expect(rig.sent.last?.body == .done(.failed, sentSamples: 0))

        try speak(2, session)
        rig.now += 0.151
        rig.fake.emit(.failed)
        #expect(work.voices.select("en-US") == voice)

        try speak(3, session)
        #expect(rig.sent.last?.body == .accepted(.afterStop))
        rig.now += 0.304
        rig.fake.emit(.failed)
        #expect(rig.fake.replacements == 1)
        #expect(work.voices.select("en-US") == nil)
    }

    @Test func theFollowedVoiceSpeaksWhileVoiceOverRunsAndTheSystemsVoiceSpeaksOtherwise() throws {
        let rig = Environment()
        let limu = SpeechVoice(identifier: "limu", tag: "zh-CN", quality: .standard)
        let tingting = SpeechVoice(identifier: "tingting", tag: "zh-CN", quality: .standard, systemChoice: true)
        rig.voiceList = [FakeSpeechVoices.english, tingting, limu]
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        func speakChinese(_ request: UInt32) throws {
            try input(
                .speak(.init(rate: 100, pitch: 100, tag: "zh-CN", text: "Synthetic.")), session,
                request: request, chunk: 1)
            try input(.stop, session, request: request, chunk: 0)
        }
        try speakChinese(1)
        work.voices.follow("limu")
        try speakChinese(2)
        work.followAllowed = { false }
        try speakChinese(3)
        work.followAllowed = { true }
        try speakChinese(4)
        #expect(rig.fake.selected.map(\.identifier) == ["tingting", "limu", "tingting", "limu"])
        #expect(rig.fake.selected.map(\.systemChoice) == [true, false, true, false])
    }

    @Test func aNewFollowedVoiceWarmsOnBothSynthesizersWithoutDisturbingSpeech() throws {
        let rig = Environment()
        let limu = SpeechVoice(identifier: "limu", tag: "zh-CN", quality: .standard)
        rig.voiceList = [FakeSpeechVoices.english, limu]
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        work.voices.follow("limu")
        try speak(1, session)
        session.voiceFollowChanged(tag: "zh-CN")
        // A request is being served, so nothing else renders.
        #expect(rig.fake.tokens == [1])
        try input(.stop, session, request: 1, chunk: 0)
        session.voiceFollowChanged(tag: "zh-CN")
        #expect(rig.fake.selected.map(\.identifier) == ["english", "limu", "limu"])
    }

    @Test func readerKeepsResourcesUntilItTurnsOff() throws {
        let rig = Environment()
        let session = try paired(rig)
        try input(.reader(true), session)
        try input(.prewarm(["en-US"]), session)
        rig.now = 301
        session.poll()
        #expect(rig.fake.releases == 0)
        try input(.reader(false), session)
        session.poll()
        #expect(rig.fake.releases == 0)
        rig.now += SpeechRetention.idleDuration
        session.poll()
        #expect(rig.fake.releases == 1)
    }

    @Test func aPrewarmRendersEachVoiceOnBothSynthesizers() throws {
        let rig = Environment()
        rig.voiceList = [FakeSpeechVoices.english, FakeSpeechVoices.chinese]
        let session = try paired(rig)
        try input(.prewarm(["en-US", "zh-CN"]), session)
        #expect(rig.fake.selected.map(\.identifier) == ["english", "english", "chinese", "chinese"])
    }

    @Test func aFailedPrewarmDropsTheRestOfThatVoiceOnly() throws {
        let rig = Environment()
        rig.voiceList = [FakeSpeechVoices.english, FakeSpeechVoices.chinese]
        rig.fake.onRender = { [fake = rig.fake] _, voice, token in
            fake.emit(voice.identifier == "english" ? .failed : .finished, token: token)
        }
        let session = try paired(rig)
        try input(.prewarm(["en-US", "zh-CN"]), session)
        #expect(rig.fake.selected.map(\.identifier) == ["english", "chinese", "chinese"])
    }

    @Test func theFirstPrewarmWaitsFourSecondsAndLaterOnesTwo() throws {
        let rig = Environment()
        rig.stallPrewarm = true
        let session = try paired(rig)
        try input(.prewarm(["en-US"]), session)
        rig.now = 3.999
        session.poll()
        #expect(rig.fake.prewarmsCancelled.isEmpty)
        rig.now = 4
        session.poll()
        #expect(rig.fake.prewarmsCancelled == [1])

        // A render that finishes loads the engine for the rest of the launch.
        rig.stallPrewarm = false
        rig.now = 10
        try input(.prewarm(["en-US"]), session)
        #expect(rig.fake.tokens == [1, 2, 3])
        rig.stallPrewarm = true
        rig.now = 20
        try input(.prewarm(["en-US"]), session)
        #expect(rig.fake.tokens == [1, 2, 3, 4])
        rig.now = 21.999
        session.poll()
        #expect(rig.fake.prewarmsCancelled == [1])
        rig.now = 22
        session.poll()
        #expect(rig.fake.prewarmsCancelled == [1, 4])
    }

    @Test(arguments: [true, false])
    func voicesStayWarmOnlyWhileAReaderRuns(reader: Bool) throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        if reader { try input(.reader(true), session) }
        try input(.prewarm(["en-US"]), session)
        #expect(rig.fake.tokens == [1, 2])
        rig.now = 119.999
        session.poll()
        #expect(rig.fake.tokens == [1, 2])
        rig.now = 120
        session.poll()
        #expect(rig.fake.tokens == (reader ? [1, 2, 3, 4] : [1, 2]))
        #expect(work.counters.counts[.keptWarm, default: 0] == (reader ? 1 : 0))
        rig.now = 239.999
        session.poll()
        #expect(rig.fake.tokens == (reader ? [1, 2, 3, 4] : [1, 2]))
        rig.now = 240
        session.poll()
        #expect(rig.fake.tokens == (reader ? [1, 2, 3, 4, 5, 6] : [1, 2]))
    }

    @Test func keepWarmRendersTheVoicesSpokenAndWaitsForSpeechAndAvailability() throws {
        let rig = Environment()
        rig.voiceList = [FakeSpeechVoices.english, FakeSpeechVoices.chinese]
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try input(.reader(true), session)
        try input(.speak(.init(rate: 100, pitch: 100, tag: "zh-CN", text: "Synthetic.")), session, request: 1, chunk: 1)
        // Speech holds the renderer, so nothing is due however long it takes.
        rig.now = 500
        session.poll()
        #expect(rig.fake.tokens == [1])
        rig.fake.emit(.pcm(Data([1, 0]), nonSilent: true))
        rig.fake.emit(.finished)
        #expect(rig.sent.last?.body == .done(.complete, sentSamples: 1))
        rig.now = 619.999
        session.poll()
        #expect(rig.fake.tokens == [1])
        rig.recording = true
        session.recordingChanged()
        rig.now = 620
        session.poll()
        #expect(rig.fake.tokens == [1])
        #expect(session.deadline.map { $0 > 620 } ?? true)
        rig.recording = false
        rig.now = 621
        session.recordingChanged()
        rig.now = 622
        session.poll()
        #expect(rig.fake.selected.map(\.identifier) == ["chinese", "chinese", "chinese"])
        #expect(work.counters.counts[.keptWarm, default: 0] == 1)
    }

    /// Speaking one language every minute keeps that voice warm and no other. Each voice is rendered again on each
    /// synthesizer when its own warmth reaches the refresh age, not when the last render of any voice did.
    @Test func keepWarmFollowsEachVoiceAndSynthesizerNotTheLastRenderOfAny() throws {
        let rig = Environment()
        rig.voiceList = [FakeSpeechVoices.english, FakeSpeechVoices.chinese]
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try input(.reader(true), session)
        try input(.prewarm(["zh-CN", "en-US"]), session)
        #expect(rig.fake.tokens == [1, 2, 3, 4])
        // English is spoken a minute later: that warms it on the first synthesizer only.
        rig.now = 60
        try speak(1, session)
        rig.fake.emit(.pcm(Data([1, 0]), nonSilent: true))
        rig.fake.emit(.finished)
        #expect(rig.fake.tokens == [1, 2, 3, 4, 5])
        rig.now = 119.999
        session.poll()
        #expect(rig.fake.tokens.count == 5)
        // At 120 s Chinese is due on both synthesizers and English on the one speech did not use.
        rig.now = 120
        session.poll()
        #expect(rig.fake.selected.suffix(3).map(\.tag).sorted() == ["en-US", "zh-CN", "zh-CN"])
        #expect(work.counters.counts[.keptWarm, default: 0] == 1)
        // English on the first synthesizer is due at 180 s, and the rest renewed at 120 s are not due until 240 s.
        rig.now = 179.999
        session.poll()
        #expect(rig.fake.tokens.count == 8)
        rig.now = 180
        session.poll()
        #expect(rig.fake.tokens.count == 9 && rig.fake.selected.last?.tag == "en-US")
        rig.now = 239.999
        session.poll()
        #expect(rig.fake.tokens.count == 9)
        rig.now = 240
        session.poll()
        #expect(rig.fake.tokens.count == 12)
    }

    /// The host's own searches (for the voice a person chose in VoiceOver) wait for this: Android's speech engine has
    /// paired, and nothing is rendered, awaited or queued for it.
    @Test func theSessionIsIdleOnlyOncePairedAndWithNothingToRenderOrToWaitFor() throws {
        let rig = Environment()
        rig.delayInventory = true
        let session = rig.makeSession(generation: 1, work: SpeechHostResources())
        #expect(!session.isPaired && !session.isIdle)
        try input(.helloGuest(major: 1, minor: 1, window: 32768), session, generation: 0)
        // The hello came, and the voices have not: not paired yet.
        #expect(!session.isPaired && !session.isIdle)
        rig.deliverInventory()
        session.poll()
        #expect(session.isPaired && session.isIdle)
        // A chunk being rendered, then a pre-warm in flight, each end it.
        try speak(1, session)
        #expect(!session.isIdle)
        rig.fake.emit(.pcm(Data([1, 0]), nonSilent: true))
        rig.fake.emit(.finished)
        #expect(session.isIdle)
        rig.stallPrewarm = true
        try input(.prewarm(["en-US"]), session)
        #expect(!session.isIdle)
        // The second render of the pair is the last of the queue, and it is still in flight.
        rig.fake.emit(.pcm(Data([1, 0]), nonSilent: true))
        rig.fake.emit(.finished)
        #expect(rig.fake.tokens.count == 3 && !session.isIdle)
        rig.now = 30
        session.poll()
        #expect(session.isIdle)
        // No speech while another app records.
        rig.recording = true
        session.recordingChanged()
        #expect(!session.isIdle)
        rig.recording = false
        session.recordingChanged()
        #expect(session.isIdle)
        session.close()
        #expect(!session.isIdle)
    }

    /// A batch whose renders fail is not tried again at once, and not after the usual two minutes either.
    @Test func aKeepWarmBatchThatFailsWaitsBeforeItTriesAgain() throws {
        let rig = Environment()
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try input(.reader(true), session)
        try input(.prewarm(["en-US"]), session)
        rig.stallPrewarm = true
        rig.now = 120
        session.poll()
        #expect(rig.fake.tokens == [1, 2, 3])
        rig.now = 122
        session.poll()
        #expect(rig.fake.prewarmsCancelled == [3])
        // Nothing renewed the voice, so it is still due, but not for 30 s after the batch began.
        #expect(try #require(session.deadline) == 150)
        rig.now = 149.999
        session.poll()
        #expect(rig.fake.tokens == [1, 2, 3])
        rig.stallPrewarm = false
        rig.now = 150
        session.poll()
        #expect(rig.fake.tokens.count > 3 && work.counters.counts[.keptWarm, default: 0] == 2)
    }

    /// The reader goes off while the first render of a keep-warm batch runs: that render and the rest of the batch
    /// end, and a pre-warm the guest asked for meanwhile goes on.
    @Test(arguments: [false, true])
    func theKeepWarmBatchEndsWithTheReaderAndTheGuestsOwnPrewarmDoesNot(guestAsks: Bool) throws {
        let rig = Environment()
        rig.voiceList = [FakeSpeechVoices.english, FakeSpeechVoices.chinese]
        let work = SpeechHostResources()
        let session = try paired(rig, work: work)
        try input(.reader(true), session)
        try input(.prewarm(["en-US", "zh-CN"]), session)
        #expect(rig.fake.tokens == [1, 2, 3, 4])
        // The batch of four renders starts at 120 s, and its first render has not ended.
        rig.stallPrewarm = true
        rig.now = 120
        session.poll()
        #expect(rig.fake.tokens == [1, 2, 3, 4, 5])
        #expect(work.counters.counts[.keptWarm, default: 0] == 1)
        if guestAsks { try input(.prewarm(["en-US"]), session) }
        // Touch exploration turns off.
        rig.stallPrewarm = false
        try input(.reader(false), session)
        #expect(rig.fake.prewarmsCancelled == [5])
        // A render of the cancelled batch that ends late starts nothing.
        rig.fake.emit(.finished, token: 5)
        session.poll()
        if guestAsks {
            #expect(rig.fake.tokens == [1, 2, 3, 4, 5, 6, 7] && rig.fake.selected.suffix(2).map(\.tag) == ["en-US", "en-US"])
        } else {
            #expect(rig.fake.tokens == [1, 2, 3, 4, 5])
        }
        rig.now = 500
        session.poll()
        #expect(rig.fake.tokens.count == (guestAsks ? 7 : 5) && work.counters.counts[.keptWarm, default: 0] == 1)
    }

    @Test func silentPrewarmExpiresAndLetsIdleReleaseRun() throws {
        let rig = Environment()
        rig.stallPrewarm = true
        let session = try paired(rig)
        try input(.prewarm(["en-US"]), session)
        let deadline = try #require(session.deadline)
        #expect(deadline > 0 && deadline < SpeechRetention.idleDuration)
        rig.now = deadline
        session.poll()
        #expect(rig.fake.prewarmsCancelled == [1])
        #expect(session.deadline == SpeechRetention.idleDuration)
        rig.now = SpeechRetention.idleDuration
        session.poll()
        #expect(rig.fake.releases == 1)
    }

    @Test func foreignAndCurrentHellosShareTheSessionBucket() throws {
        let work = SpeechHostResources()
        for generation in UInt32(1)...6 {
            let rig = Environment()
            let session = rig.makeSession(generation: generation, work: work)
            try input(.foreignGuest(major: 2, minor: 0, rest: Data()), session, generation: 0)
            if generation == 6 {
                #expect(rig.sent.isEmpty)
                #expect(session.deadline == 1)
                // Foreign frames after the hello drain even while the reply waits.
                try input(.reader(true), session, generation: generation - 1)
                #expect(!rig.closed)
                rig.now = 1
                session.poll()
            }
            #expect(rig.sent.map(\.body) == [.helloHost(major: 1, minor: 0), .availability(.version)])
            session.close()
        }
        let rig = Environment()
        rig.now = 1
        let compatible = rig.makeSession(generation: 7, work: work)
        try input(.helloGuest(major: 1, minor: 0, window: 8192), compatible, generation: 0)
        #expect(rig.sent.isEmpty)
        #expect(compatible.deadline == 2)
    }

    @Test func versionIdleIgnoresVersionOneChecks() throws {
        let rig = Environment()
        let session = rig.makeSession(generation: 1, work: SpeechHostResources())
        try input(.foreignGuest(major: 2, minor: 3, rest: Data([1, 2])), session, generation: 0)
        #expect(rig.sent.map(\.body) == [.helloHost(major: 1, minor: 0), .availability(.version)])
        rig.sent.removeAll()
        let unexpected = Frame(generation: 88, request: 1, body: .stop)
        session.receive(try unexpected.encoded(direction: .toHost))
        #expect(!rig.closed && rig.sent.isEmpty)
    }

    private func paired(_ rig: Environment, window: UInt32 = 32768, work: SpeechHostResources? = nil) throws -> SpeechSession {
        let session = rig.makeSession(generation: 1, work: work ?? SpeechHostResources())
        try input(.helloGuest(major: 1, minor: 1, window: window), session, generation: 0)
        rig.sent.removeAll()
        return session
    }

    private func speak(_ request: UInt32, _ session: SpeechSession, text: String = "Synthetic.") throws {
        try input(.speak(.init(rate: 100, pitch: 100, tag: "en-US", text: text)), session, request: request, chunk: 1)
    }

    private func giveCredit(_ value: UInt64, _ session: SpeechSession) throws {
        try input(.credit(value), session)
    }

    private func input(_ body: Wire.Body, _ session: SpeechSession, generation: UInt32 = 1,
                       request: UInt32 = 0, chunk: UInt32 = 0) throws {
        session.receive(try Frame(generation: generation, request: request, chunk: chunk, body: body)
            .encoded(direction: .toHost))
    }
}

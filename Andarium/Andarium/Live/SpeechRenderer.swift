// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AVFoundation
import Foundation
import Synchronization

@MainActor
protocol SpeechSynthesizing: AnyObject {
    func write(_ utterance: AVSpeechUtterance, buffer: @escaping @Sendable (AVAudioBuffer) -> Void,
               markers: @escaping @Sendable ([AVSpeechSynthesisMarker]) -> Void)
    func stop()
}

extension AVSpeechSynthesizer: SpeechSynthesizing {
    func write(_ utterance: AVSpeechUtterance, buffer: @escaping @Sendable (AVAudioBuffer) -> Void,
               markers: @escaping @Sendable ([AVSpeechSynthesisMarker]) -> Void) {
        write(utterance, toBufferCallback: buffer, toMarkerCallback: markers)
    }

    func stop() { _ = stopSpeaking(at: .immediate) }
}

@MainActor
final class SpeechRenderer: SpeechRendering {
    private nonisolated static let alternateAfterStop = true
    private let alternate: Bool
    private let makeSynthesizer: @MainActor () -> any SpeechSynthesizing
    private let now: @Sendable () -> TimeInterval
    private var synthesizers: [(any SpeechSynthesizing)?] = [nil, nil]
    private var voices: [RetainedVoice] = []
    private var slot = 0
    private var afterStop = false
    private var lastPrewarmSlot: Int?
    private var lastToken: UInt64?
    private weak var lastSynthesizer: (any SpeechSynthesizing)?

    private struct RetainedVoice {
        let voice: AVSpeechSynthesisVoice
    }

    /// When each synthesizer last rendered each voice to its end: a voice is warm on a synthesizer only for a while
    /// after that, so a start on one that has cooled counts as cold.
    private var warmth = SpeechWarmth()

    private struct PreparedRender {
        let token: UInt64
        let voice: AVSpeechSynthesisVoice
        let slot: Int
        let prewarm: Bool
        /// Set for the system's own choice of voice: it speaks as the voice for this language tag.
        let languageTag: String?
    }

    private struct ActiveRender {
        let token: UInt64
        let voice: String
        let synthesizer: any SpeechSynthesizing
        let callbacks: Callbacks
        let isPrewarm: Bool
        var produced = false
    }

    private var prepared: PreparedRender?
    private var current: ActiveRender?

    init(onMac: Bool = ProcessInfo.processInfo.isiOSAppOnMac, alternate: Bool = alternateAfterStop,
         now: @escaping @Sendable () -> TimeInterval = SpeechClock.now,
         makeSynthesizer: (@MainActor () -> any SpeechSynthesizing)? = nil) {
        self.alternate = alternate
        self.now = now
        self.makeSynthesizer = makeSynthesizer ?? { Self.makeDefaultSynthesizer(onMac: onMac) }
    }

    static func makeDefaultSynthesizer(onMac: Bool = ProcessInfo.processInfo.isiOSAppOnMac) -> any SpeechSynthesizing {
        let synth = AVSpeechSynthesizer()
        configureAudioSession(onMac: onMac) { synth.usesApplicationAudioSession = $0 }
        return synth
    }

    nonisolated static func availableVoices() -> [SpeechVoice] {
        // One system lookup per language tag; the choice is never stored, as identifiers change.
        var asked: Set<String> = []
        var choices: [String: String] = [:]
        return AVSpeechSynthesisVoice.speechVoices().map { voice in
            if asked.insert(voice.language).inserted,
                let choice = AVSpeechSynthesisVoice(language: voice.language)?.identifier
            {
                choices[voice.language] = choice
            }
            let quality: SpeechVoice.Quality
            switch voice.quality {
            case .premium: quality = .premium
            case .enhanced: quality = .enhanced
            default: quality = .standard
            }
            return SpeechVoice(identifier: voice.identifier, tag: voice.language, quality: quality,
                               personal: voice.voiceTraits.contains(.isPersonalVoice),
                novelty: voice.voiceTraits.contains(.isNoveltyVoice),
                systemChoice: choices[voice.language] == voice.identifier)
        }
    }

    /// A voice by identifier speaks as that voice. The system's own choice for a language speaks as the voice for the
    /// language with the assistive settings on: with VoiceOver on, that is the voice a person set for the language
    /// in VoiceOver's rotor, and with it off nothing changes. VoiceOver replaces exactly the default rate with its
    /// own, so the request avoids that value.
    static func utterance(
        _ text: String, voice: AVSpeechSynthesisVoice, rate: SpeechRate,
        languageTag: String? = nil
    ) -> AVSpeechUtterance {
        let utterance = AVSpeechUtterance(string: text)
        let apple: Float
        if let languageTag, let system = AVSpeechSynthesisVoice(language: languageTag) {
            utterance.voice = system
            utterance.prefersAssistiveTechnologySettings = true
            apple = rate.appleKeepingRate
        } else {
            utterance.voice = voice
            utterance.prefersAssistiveTechnologySettings = false
            apple = rate.apple
        }
        utterance.rate =
            apple == 1
            ? AVSpeechUtteranceMaximumSpeechRate
            : max(AVSpeechUtteranceMinimumSpeechRate, apple)
        utterance.pitchMultiplier = rate.pitch
        return utterance
    }

    static func configureAudioSession(onMac: Bool, set: (Bool) -> Void) {
        if !onMac { set(true) }
    }

    func prepare(voice: SpeechVoice, token: UInt64, prewarm: Bool) -> SpeechProtocol.StartClass? {
        guard current == nil, prepared == nil,
              let resolved = AVSpeechSynthesisVoice(identifier: voice.identifier),
              resolved.voiceTraits.intersection([.isPersonalVoice, .isNoveltyVoice]).isEmpty
        else { return nil }
        let retained = voices.first { $0.voice.identifier == voice.identifier }
        let time = now()
        func isWarm(_ slot: Int) -> Bool {
            synthesizers[slot] != nil && warmth.isWarm(voice.identifier, slot: slot, at: time)
        }
        // Speech alternates between the two synthesizers after a stop, so a pre-warm warms the voice on both: first
        // on the one whose warmth is gone or due for renewal, and on repeated requests on the one it did not warm
        // last.
        let renderSlot: Int
        if prewarm, alternate {
            renderSlot =
                [slot, 1 - slot].first {
                    synthesizers[$0] == nil || warmth.needsRefresh(voice.identifier, slot: $0, at: time)
                }
                ?? 1 - (lastPrewarmSlot ?? 1 - slot)
        } else {
            renderSlot = !prewarm && afterStop && alternate ? 1 - slot : slot
        }
        let warm = isWarm(renderSlot)
        prepared = PreparedRender(
            token: token, voice: retained?.voice ?? resolved, slot: renderSlot,
            prewarm: prewarm, languageTag: voice.systemChoice ? voice.tag : nil)
        if afterStop { return warm ? .afterStop : .coldAfterStop }
        return warm ? .warm : .cold
    }

    func render(_ text: String, rate: SpeechRate, token: UInt64, room: SpeechPCMRoom?,
                submitted: @escaping @MainActor () -> Void,
                receive: @escaping @MainActor (UInt64, SpeechRenderEvent) -> Void) {
        guard let prepared, prepared.token == token else { receive(token, .failed); return }
        self.prepared = nil
        retain(prepared.voice)
        let renderSlot = prepared.slot
        let synth = synthesizers[renderSlot] ?? makeSynthesizer()
        synthesizers[renderSlot] = synth
        if prepared.prewarm { lastPrewarmSlot = renderSlot }
        // Only a speech submission consumes the alternation left by a stop.
        if !prepared.prewarm {
            slot = renderSlot
            afterStop = false
            lastToken = token
            lastSynthesizer = synth
        }
        let callbacks = Callbacks(rate: rate, textUnits: text.utf16.count, room: room, now: now) { [weak self, weak synth] event in
            guard let self else { return }
            if case .lateAfterStop = event {
                // The active token retains its own synthesizer. Retiring the
                // slot only changes where the next render will run.
                if let synth, self.retire(synth) { receive(token, event) }
                return
            }
            guard let current = self.current, current.token == token else { return }
            switch event {
            case .pcm: self.current?.produced = true
            case .finished:
                self.current = nil
                if current.produced, let slot = self.synthesizers.firstIndex(where: { $0 === current.synthesizer }),
                    self.voices.contains(where: { $0.voice.identifier == current.voice })
                {
                    self.warmth.warmed(current.voice, slot: slot, at: self.now())
                }
            case .failed, .truncated:
                if current.isPrewarm { self.cancelPrewarm(token: token) }
                else { self.stop(token: token) }
            default: break
            }
            receive(token, event)
        }
        current = ActiveRender(token: token, voice: prepared.voice.identifier, synthesizer: synth,
                               callbacks: callbacks, isPrewarm: prepared.prewarm)
        let utterance = Self.utterance(text, voice: prepared.voice, rate: rate, languageTag: prepared.languageTag)
        submitted()
        synth.write(utterance, buffer: { callbacks.buffer($0) }, markers: { callbacks.markers($0) })
    }

    func firstBufferTime(token: UInt64) -> TimeInterval? {
        guard current?.token == token else { return nil }
        return current?.callbacks.firstBufferTime
    }

    func stop(token: UInt64) { stop(token: token, retiring: false) }

    func cancelPrewarm(token: UInt64) { stop(token: token, retiring: true) }

    private func stop(token: UInt64, retiring: Bool) {
        if prepared?.token == token { prepared = nil }
        guard let current, current.token == token else { return }
        current.callbacks.invalidate(stoppedAt: now())
        self.current = nil
        if retiring { _ = retire(current.synthesizer) }
        else { afterStop = true }
        current.synthesizer.stop()
    }

    func replaceAfterStopTimeout(token: UInt64) {
        guard lastToken == token, let synthesizer = lastSynthesizer else { return }
        stop(token: token)
        _ = retire(synthesizer)
    }

    func retainVoices(_ identifiers: Set<String>) {
        voices.removeAll { !identifiers.contains($0.voice.identifier) }
        warmth.keepOnly(identifiers)
    }

    func keepWarmDue(for voice: SpeechVoice) -> [TimeInterval] { warmth.due(voice.identifier) }

    func release() {
        prepared = nil
        if let current { stop(token: current.token) }
        synthesizers = [nil, nil]
        voices.removeAll()
        warmth.removeAll()
        afterStop = false
        lastPrewarmSlot = nil
        lastToken = nil
        lastSynthesizer = nil
    }

    private func retire(_ synthesizer: any SpeechSynthesizing) -> Bool {
        guard let slot = synthesizers.firstIndex(where: { $0 === synthesizer }) else { return false }
        synthesizers[slot] = nil
        warmth.retire(slot: slot)
        return true
    }

    private func retain(_ voice: AVSpeechSynthesisVoice) {
        let existing = voices.firstIndex { $0.voice.identifier == voice.identifier }
        let retained = existing.map { voices.remove(at: $0) } ?? RetainedVoice(voice: voice)
        voices.insert(retained, at: 0)
        if voices.count > 4 { warmth.forget(voices.removeLast().voice.identifier) }
    }
}

/// Keep one enumeration in flight and coalesce invalidations into one follow-up.
@MainActor
final class SpeechVoiceInventory {
    private struct Refresh {
        let excluded: String?
    }

    private let enumerate: @Sendable () -> [SpeechVoice]
    private var loading = false
    private var queued: Refresh?
    var onChange: (@MainActor ([SpeechVoice]) -> Void)?

    init(enumerate: @escaping @Sendable () -> [SpeechVoice]) {
        self.enumerate = enumerate
    }

    func loadIfIdle() {
        if !loading { start(Refresh(excluded: nil)) }
    }

    func refresh(excluding unavailableID: String? = nil) {
        let request = Refresh(excluded: unavailableID ?? queued?.excluded)
        if loading { queued = request }
        else { start(request) }
    }

    private func start(_ refresh: Refresh) {
        loading = true
        let enumerate = self.enumerate
        let excluded = refresh.excluded
        Task.detached(priority: .userInitiated) { [weak self] in
            let voices = enumerate().filter { $0.identifier != excluded }
            await self?.finished(voices)
        }
    }

    private func finished(_ voices: [SpeechVoice]) {
        if let followup = queued {
            queued = nil
            start(followup)
            // A failed lookup needs the read that follows it. An ordinary
            // notice can refresh again after this result serves the retry.
            if followup.excluded != nil { return }
        } else {
            loading = false
        }
        onChange?(voices)
    }
}

// Convert inside the buffer callback while Apple's buffer is valid. One drain
// carries the ordered results to the actor. A stopped callback can report
// one late buffer with its token, without retaining that buffer or any text.
private nonisolated final class Callbacks: Sendable {
    private struct Word {
        let start: Int
        let end: Int
        let offset: Int
    }

    private struct LocatedWord {
        let word: Word
        let frame: Int
    }

    private struct SourceFormat {
        let bytesPerFrame: Int
        let sampleRate: Double
    }

    private struct State {
        var pending: [SpeechRenderEvent] = []
        var pendingBytes = 0
        var scheduled = false
        var ended = false
        var invalidated = false
        var stoppedAt: TimeInterval?
        var lateReported = false
        var markerCount = 0
        var sourceFrames = 0
        var firstBufferTime: TimeInterval?
        var waitingMarkers: [Word] = []
        var unresolvedMarkers: [LocatedWord] = []
        var waitingForSamples: [LocatedWord] = []
        var cumulativeWitnesses: [LocatedWord] = []
        var sourceFormat: SourceFormat?
        var largestBufferFrames = 0
        var largestShiftedBufferFrames: Int?
    }

    private static let maxBytes = 2 * 1024 * 1024
    private let state = Mutex(State())
    private let processing = Mutex<SpeechPCM?>(nil)
    private let rate: SpeechRate
    private let textUnits: Int
    private let room: SpeechPCMRoom?
    private let now: @Sendable () -> TimeInterval
    private let receive: @MainActor @Sendable (SpeechRenderEvent) -> Void

    init(rate: SpeechRate, textUnits: Int, room: SpeechPCMRoom?, now: @escaping @Sendable () -> TimeInterval,
         receive: @escaping @MainActor @Sendable (SpeechRenderEvent) -> Void) {
        self.rate = rate
        self.textUnits = textUnits
        self.room = room
        self.now = now
        self.receive = receive
    }

    var firstBufferTime: TimeInterval? { state.withLock { $0.firstBufferTime } }

    func invalidate(stoppedAt: TimeInterval? = nil) {
        state.withLock {
            $0.invalidated = true
            $0.stoppedAt = stoppedAt
            room?.returnBytes($0.pendingBytes)
            $0.pending.removeAll()
            $0.waitingMarkers.removeAll()
            $0.unresolvedMarkers.removeAll()
            $0.waitingForSamples.removeAll()
            $0.cumulativeWitnesses.removeAll()
            $0.pendingBytes = 0
        }
        _ = processing.withLockIfAvailable { $0 = nil }
    }

    func buffer(_ audio: AVAudioBuffer) {
        let now = now()
        let schedule = processing.withLock { converter in
            let status = state.withLock { ($0.invalidated, $0.stoppedAt, $0.ended) }
            if status.0 {
                converter = nil
                guard let stoppedAt = status.1, now - stoppedAt > 1,
                      let pcm = audio as? AVAudioPCMBuffer, Self.nonSilent(pcm) else { return false }
                return state.withLock {
                    guard !$0.lateReported else { return false }
                    $0.lateReported = true
                    $0.pending.append(.lateAfterStop)
                    return needsDrain(&$0)
                }
            }
            guard !status.2 else { return false }
            do {
                guard let pcm = audio as? AVAudioPCMBuffer else { throw SpeechPCM.Failure.format }
                let ended = pcm.frameLength == 0
                let pending = state.withLock { state in
                    if !ended, !state.invalidated {
                        if state.firstBufferTime == nil {
                            state.firstBufferTime = now
                            state.pending.append(.firstBuffer(at: now))
                        }
                        locateMarkers(in: pcm, state: &state)
                    }
                    return state.pendingBytes
                }
                if converter == nil, !ended { converter = try SpeechPCM(source: pcm.format, rate: rate.timePitch) }
                guard let current = converter else { throw SpeechPCM.Failure.format }
                let limit = room?.reserve(upTo: Self.maxBytes) ?? Self.maxBytes - pending
                var transferred = 0
                defer { room?.returnBytes(limit - transferred) }
                let output = try current.convert(pcm, limit: limit)
                return state.withLock { state in
                    guard !state.invalidated else { converter = nil; return false }
                    if !output.bytes.isEmpty {
                        transferred = output.bytes.count
                        state.pendingBytes += transferred
                        state.pending.append(.pcm(output.bytes, nonSilent: output.nonSilent, reserved: room != nil))
                    }
                    if output.truncated || ended {
                        converter = nil
                        finish(output.truncated ? .truncated : .finished, state: &state)
                    }
                    return needsDrain(&state)
                }
            } catch {
                converter = nil
                return state.withLock {
                    guard !$0.invalidated else { return false }
                    finish(.failed, state: &$0)
                    return needsDrain(&$0)
                }
            }
        }
        if schedule { scheduleDrain() }
    }

    func markers(_ markers: [AVSpeechSynthesisMarker]) {
        state.withLock { state in
            guard !state.ended, !state.invalidated else { return }
            for marker in markers where marker.mark == .word {
                guard state.markerCount < 2 * SpeechProtocol.maximumTextUnits else { break }
                state.markerCount += 1
                let start = marker.textRange.location
                let (end, overflow) = start.addingReportingOverflow(marker.textRange.length)
                guard !overflow, start >= 0, end > start, end <= textUnits, marker.byteSampleOffset >= 0 else { continue }
                // A delayed position for this text start must not supersede a newer one.
                state.waitingMarkers.removeAll { $0.start == start }
                state.waitingForSamples.removeAll { $0.word.start == start }
                state.unresolvedMarkers.removeAll { $0.word.start == start }
                state.cumulativeWitnesses.removeAll { $0.word.start == start }
                state.waitingMarkers.append(Word(start: start, end: end, offset: marker.byteSampleOffset))
            }
        }
    }

    private func locateMarkers(in pcm: AVAudioPCMBuffer, state: inout State) {
        let base = state.sourceFrames
        let frames = Int(pcm.frameLength)
        let width = Int(pcm.format.streamDescription.pointee.mBytesPerFrame)
        let rate = pcm.format.sampleRate
        guard width > 0, rate > 0 else { return }
        if let format = state.sourceFormat {
            guard format.bytesPerFrame == width, format.sampleRate == rate else { return }
        } else {
            state.sourceFormat = SourceFormat(bytesPerFrame: width, sampleRate: rate)
        }
        state.largestBufferFrames = max(state.largestBufferFrames, frames)
        if base > 0 { state.largestShiftedBufferFrames = max(state.largestShiftedBufferFrames ?? 0, frames) }
        state.sourceFrames = base + frames
        resolveWaitingMarkers(state: &state)
        emitReadyMarkers(state: &state)
    }

    private func resolveWaitingMarkers(state: inout State) {
        guard let format = state.sourceFormat else { return }
        for word in state.waitingMarkers {
            let marker = LocatedWord(word: word, frame: word.offset / format.bytesPerFrame)
            // Without a buffer ID a word can refer to any earlier buffer, or to
            // the next delivery. Any fitting buffer above frame zero can shift it.
            if let largest = state.largestShiftedBufferFrames, marker.frame <= largest {
                state.unresolvedMarkers.append(marker)
            } else {
                state.waitingForSamples.append(marker)
            }
            if !state.cumulativeWitnesses.contains(where: { $0.frame == marker.frame }) {
                state.cumulativeWitnesses.append(marker)
                state.cumulativeWitnesses.sort { $0.frame > $1.frame }
                if state.cumulativeWitnesses.count > 2 { state.cumulativeWitnesses.removeLast() }
            }
        }
        state.waitingMarkers.removeAll(keepingCapacity: true)
    }

    private func emitReadyMarkers(state: inout State) {
        let ready = state.waitingForSamples.filter { $0.frame < state.sourceFrames }
        state.waitingForSamples.removeAll { $0.frame < state.sourceFrames }
        for marker in ready {
            if let largest = state.largestShiftedBufferFrames, marker.frame <= largest {
                state.unresolvedMarkers.append(marker)
            } else {
                addMarker(marker, to: &state)
            }
        }
    }

    private func addMarker(_ marker: LocatedWord, to state: inout State) {
        guard let format = state.sourceFormat, let sample = rate.markerSample(
            byteOffset: marker.word.offset, bufferBase: 0,
            bytesPerFrame: format.bytesPerFrame, sampleRate: format.sampleRate)
        else { return }
        state.pending.append(.word(start: UInt32(marker.word.start), end: UInt32(marker.word.end), sample: sample))
    }

    private func finish(_ event: SpeechRenderEvent, state: inout State) {
        if case .finished = event {
            resolveWaitingMarkers(state: &state)
            emitReadyMarkers(state: &state)
        }
        // The Simulator probe measured whole-utterance offsets. Two distinct
        // in-utterance offsets that fit no completed buffer establish that convention.
        if case .finished = event, state.cumulativeWitnesses.count == 2,
           state.cumulativeWitnesses.allSatisfy({ $0.frame > state.largestBufferFrames && $0.frame < state.sourceFrames }) {
            for marker in state.unresolvedMarkers where marker.frame < state.sourceFrames {
                addMarker(marker, to: &state)
            }
        }
        state.pending.append(event)
        state.ended = true
        state.waitingMarkers.removeAll()
        state.waitingForSamples.removeAll()
        state.unresolvedMarkers.removeAll()
        state.cumulativeWitnesses.removeAll()
    }

    private func needsDrain(_ state: inout State) -> Bool {
        guard !state.scheduled, !state.pending.isEmpty else { return false }
        state.scheduled = true
        return true
    }

    private func scheduleDrain() {
        Task { @MainActor in
            let events = state.withLock {
                let events = $0.pending
                $0.pending.removeAll()
                $0.pendingBytes = 0
                $0.scheduled = false
                return events
            }
            for event in events { receive(event) }
        }
    }

    private static func nonSilent(_ pcm: AVAudioPCMBuffer) -> Bool {
        let frames = Int(pcm.frameLength)
        guard frames > 0 else { return false }
        let channels = Int(pcm.format.channelCount)
        let stride = pcm.stride
        func contains<T>(_ data: UnsafePointer<UnsafeMutablePointer<T>>, audible: (T) -> Bool) -> Bool {
            for channel in 0..<channels {
                let samples = pcm.format.isInterleaved ? data[0].advanced(by: channel) : data[channel]
                for frame in 0..<frames where audible(samples[frame * stride]) { return true }
            }
            return false
        }
        if let samples = pcm.floatChannelData { return contains(samples) { abs($0) > 0.001 } }
        if let samples = pcm.int16ChannelData { return contains(samples) { $0.magnitude > 32 } }
        if let samples = pcm.int32ChannelData { return contains(samples) { $0.magnitude > 2_147_483 } }
        return false
    }
}

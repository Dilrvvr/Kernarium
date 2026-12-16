// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AVFoundation
import Foundation
import Synchronization
import UIKit

/// Finds the voice a person chose in VoiceOver, so Android speaks text in that voice's language with it.
///
/// A render with the assistive settings on speaks with that voice whatever voice it names, and a render without
/// them speaks with the voice it names. One hidden phrase rendered both ways identifies the voice: the installed
/// voice of the phone's language whose plain render has the same waveform up to the level VoiceOver's volume sets.
/// Detection renders into buffers on a synthesizer of its own and never plays.
///
/// It runs only while the app is active and the bridge is idle: Android's speech engine has paired and nothing is
/// being rendered for it. Whatever starts speech, or takes the app out of the foreground, stops it, and it starts
/// again after a quiet while. The waveforms are compared off the main actor. A search that fails stops and forgets
/// its synthesizer and may try again no sooner than a minute after the failure, whatever speech comes between, and
/// it gives up after three failures; a memory warning and a release of the renderer stop and forget a search that is
/// running.
///
/// The result lives in memory only, and it stands only as long as nothing could have changed it: a change of
/// VoiceOver, the app returning to the foreground, new voices or a closed connection withdraw it at once, and
/// the next search finds it again. A choice already found stays while the app is away. With VoiceOver off, no
/// match, an ambiguous match or an error, nothing is followed.
@MainActor
final class SpeechVoiceFollower {
    struct Environment {
        var makeSynthesizer: @MainActor () -> any SpeechSynthesizing
        var voiceOverRunning: @MainActor () -> Bool
        var phoneLanguage: @MainActor () -> String
        var sleep: @Sendable (Duration) async throws -> Void
        var renderTimeout: Duration = .seconds(3)
        /// How long the bridge stays idle before a search begins.
        var quiet: Duration = .seconds(2)
        /// How long after a failed search the next try may begin. It runs beside the quiet time, and a try begins
        /// when both have run out.
        var retryDelay: Duration = .seconds(60)
        /// Whether the app is in front, as it is when the follower is made.
        var appActive: @MainActor () -> Bool = { true }
        var utterance: @MainActor (_ identifier: String, _ assistive: Bool) -> AVSpeechUtterance? = {
            SpeechVoiceFollower.utterance(for: $0, assistive: $1)
        }
        /// Whether two renders are one voice. It runs off the main actor.
        var matches: @Sendable ([Float], [Float]) -> Bool = { SpeechVoiceFollower.matches($0, $1) }

        static let live = Environment(
            makeSynthesizer: { SpeechRenderer.makeDefaultSynthesizer() },
            voiceOverRunning: { UIAccessibility.isVoiceOverRunning },
            phoneLanguage: { AVSpeechSynthesisVoice.currentLanguageCode() },
            sleep: { try await Task.sleep(for: $0) },
            appActive: { UIApplication.shared.applicationState == .active })
    }

    struct Plan: Equatable {
        /// The voice the assistive render names. Another language than the candidates', so that a candidate can
        /// only match by being the voice VoiceOver chose.
        let reference: String
        let candidates: [String]
    }

    static let phrase = "1."
    /// Not the default rate, which VoiceOver replaces with its own, so both renders run at the same speed.
    static let rate = AVSpeechUtteranceDefaultSpeechRate.nextDown
    static let candidateLimit = 16
    /// How far two renders of one voice may differ in length and in step, in frames.
    nonisolated static let lengthSlack = 1100
    nonisolated static let maxLag = 8
    /// Failed searches in a row after which the follower waits for something to change.
    static let attempts = 3
    private static let pause = Duration.milliseconds(50)

    private let environment: Environment
    private var synthesizer: (any SpeechSynthesizing)?
    private var voices: [SpeechVoice] = []
    private var knownVoices: Set<String>?
    private var generation = 0
    private var capture: Capture?
    /// The quiet time of an idle bridge, which a request for speech or the end of activity cancels.
    private var waiting: Task<Void, Never>?
    private var quietPassed = false
    /// The time after a failed search before the next try, which only a change of the choice's inputs or the end of
    /// the follower cancels: speech between two tries does not.
    private var holding: Task<Void, Never>?
    private var holdingEpoch = 0
    private var failures = 0
    private var idle = false
    private var active: Bool
    private(set) var found: String?
    private(set) var scanning = false
    /// The search for the current voices and VoiceOver state ran to its end, or gave up.
    private(set) var settled = false
    var onChange: (@MainActor (String?) -> Void)?

    init(environment: Environment) {
        self.environment = environment
        active = environment.appActive()
    }

    /// The installed voices, which the search is over. A different set of them is a new search.
    func update(voices: [SpeechVoice]) {
        self.voices = voices
        let identifiers = Set(voices.map(\.identifier))
        guard identifiers != knownVoices else { return }
        knownVoices = identifiers
        invalidate()
    }

    /// Something that could change the person's choice happened: the voice found is withdrawn at once, and the
    /// search runs again as soon as the bridge is idle.
    func invalidate() {
        interrupt()
        endHold()
        failures = 0
        settled = false
        publish(nil)
        if currentPlan() == nil { settled = true }
        evaluate()
    }

    /// Whether a guest that can ask for speech has nothing to render or wait for. Detection runs only then, after
    /// a quiet while, and the first thing to stop being idle ends it.
    func setIdle(_ idle: Bool) {
        self.idle = idle
        evaluate()
    }

    /// Whether the app is in front. Nothing is searched for while it is not: a search that runs ends, and none
    /// begins until the app is active again.
    func setActive(_ active: Bool) {
        self.active = active
        evaluate()
    }

    /// Stops a search and forgets its synthesizer, as a memory warning and the release of the renderer do. A
    /// search that was running starts again when the bridge has been idle for a while.
    func drop() {
        interrupt()
        synthesizer = nil
    }

    func stop() {
        idle = false
        endHold()
        drop()
    }

    static func utterance(for identifier: String, assistive: Bool) -> AVSpeechUtterance? {
        guard let voice = AVSpeechSynthesisVoice(identifier: identifier) else { return nil }
        let utterance = AVSpeechUtterance(string: phrase)
        utterance.voice = voice
        utterance.prefersAssistiveTechnologySettings = assistive
        utterance.rate = rate
        return utterance
    }

    static func plan(voices: [SpeechVoice], phoneLanguage: String) -> Plan? {
        // A Chinese phone calls its language "cmn-CN" while its voices say "zh-CN"; Cantonese voices belong to it.
        func language(_ tag: String) -> String {
            let word = SpeechVoices.language(of: tag)
            return word == "yue" ? "zh" : word
        }
        let home = language(phoneLanguage)
        let usable = voices.filter { !$0.isEloquence }
        let candidates = usable.filter { language($0.tag) == home }.sorted {
            ($0.systemChoice ? 0 : 1, -$0.quality.rawValue, $0.identifier)
                < ($1.systemChoice ? 0 : 1, -$1.quality.rawValue, $1.identifier)
        }.prefix(candidateLimit)
        guard let first = candidates.first else { return nil }
        let abroad = usable.filter { language($0.tag) != home }
        let reference = abroad.first { $0.systemChoice } ?? abroad.first ?? first
        return Plan(reference: reference.identifier, candidates: candidates.map(\.identifier))
    }

    /// Both are the same render, one at a level the volume setting may have scaled. With the volume below its
    /// full setting the render also arrives as whole blocks of 1024 frames, cut short and a frame or two out of
    /// step, so the comparison runs over the frames the two share.
    nonisolated static func matches(_ reference: [Float], _ other: [Float]) -> Bool {
        guard !reference.isEmpty, !other.isEmpty, abs(reference.count - other.count) <= lengthSlack else {
            return false
        }
        return (-maxLag...maxLag).contains { correlation(reference, other, lag: $0) >= 0.999 }
    }

    /// The normalized correlation of `reference[i]` with `other[i + lag]` over the frames both have.
    private nonisolated static func correlation(_ reference: [Float], _ other: [Float], lag: Int) -> Double {
        let first = max(0, -lag)
        let end = min(reference.count, other.count - lag)
        guard end - first >= min(reference.count, other.count) / 2 else { return 0 }
        var cross: Double = 0, left: Double = 0, right: Double = 0
        for index in first..<end {
            let a = Double(reference[index]), b = Double(other[index + lag])
            cross += a * b
            left += a * a
            right += b * b
        }
        guard left > 0, right > 0 else { return 0 }
        return cross / (left * right).squareRoot()
    }

    /// A voice for each of the choices a search can end in: none, one, or several that are one voice at different
    /// qualities, of which the best is the one a person has installed. Two voices that both match and are not one
    /// voice leave the system's choice.
    nonisolated static func choice(_ matched: [String], among voices: [SpeechVoice]) -> String? {
        let found = matched.compactMap { identifier in voices.first { $0.identifier == identifier } }
        guard found.count == matched.count, let first = found.first else { return nil }
        guard found.count > 1 else { return first.identifier }
        guard found.allSatisfy({ family(of: $0) == family(of: first) }) else { return nil }
        let best = found.map(\.quality.rawValue).max()
        let top = found.filter { $0.quality.rawValue == best }
        return top.count == 1 ? top[0].identifier : nil
    }

    /// The voice without its quality: two identifiers that differ only by a word such as "compact" or "premium"
    /// name one voice.
    nonisolated static func family(of voice: SpeechVoice) -> String {
        let qualities: Set<String> = ["compact", "enhanced", "premium", "standard", "default"]
        let words = voice.identifier.lowercased().split { ".-_".contains($0) }.map(String.init)
        return voice.tag.lowercased() + "|" + words.filter { !qualities.contains($0) }.joined(separator: ".")
    }

    private func currentPlan() -> Plan? {
        guard environment.voiceOverRunning() else { return nil }
        return Self.plan(voices: voices, phoneLanguage: environment.phoneLanguage())
    }

    private func evaluate() {
        guard idle, active else {
            interrupt()
            return
        }
        guard !settled, !scanning, waiting == nil, !quietPassed else { return }
        wait()
    }

    private func wait() {
        let mine = generation
        waiting = Task { [weak self, sleep = environment.sleep, delay = environment.quiet] in
            do { try await sleep(delay) } catch { return }
            guard let self, !Task.isCancelled, mine == self.generation else { return }
            waiting = nil
            quietPassed = true
            begin()
        }
    }

    /// A failed search holds the next try back for `retryDelay`, on a timer of its own.
    private func hold() {
        endHold()
        let mine = holdingEpoch
        holding = Task { [weak self, sleep = environment.sleep, delay = environment.retryDelay] in
            do { try await sleep(delay) } catch { return }
            guard let self, !Task.isCancelled, mine == self.holdingEpoch else { return }
            holding = nil
            begin()
            evaluate()
        }
    }

    private func endHold() {
        holdingEpoch += 1
        holding?.cancel()
        holding = nil
    }

    private func begin() {
        guard idle, active, quietPassed, holding == nil, !settled, !scanning else { return }
        guard let plan = currentPlan() else {
            settled = true
            publish(nil)
            return
        }
        scanning = true
        let mine = generation
        Task(priority: .utility) { [weak self] in await self?.scan(plan, generation: mine) }
    }

    /// Ends whatever the search is doing: a render in flight, a wait to begin, and a comparison.
    private func interrupt() {
        generation += 1
        scanning = false
        quietPassed = false
        waiting?.cancel()
        waiting = nil
        if let capture {
            capture.finish(nil)
            self.capture = nil
            synthesizer?.stop()
        }
    }

    private func scan(_ plan: Plan, generation mine: Int) async {
        guard let reference = await render(plan.reference, assistive: true, generation: mine) else {
            return failed(generation: mine)
        }
        // Every candidate is rendered: two that match are told apart afterwards.
        var matched: [String] = []
        for candidate in plan.candidates {
            do { try await environment.sleep(Self.pause) } catch { return }
            guard mine == generation else { return }
            guard let sample = await render(candidate, assistive: false, generation: mine) else {
                return failed(generation: mine)
            }
            let compare = environment.matches
            let same = await Task.detached(priority: .utility) { compare(reference, sample) }.value
            guard mine == generation else { return }
            if same { matched.append(candidate) }
        }
        finish(Self.choice(matched, among: voices))
    }

    /// A render that never ends, fails or names a voice that is gone leaves the system's choice, stops the
    /// synthesizer and forgets it, and tries again later, up to `attempts` times. Only a render that was not
    /// interrupted counts as a try.
    private func failed(generation mine: Int) {
        guard mine == generation else { return }
        interrupt()
        synthesizer?.stop()
        synthesizer = nil
        failures += 1
        if failures >= Self.attempts {
            settled = true
            publish(nil)
        } else {
            hold()
            evaluate()
        }
    }

    private func finish(_ identifier: String?) {
        scanning = false
        settled = true
        failures = 0
        capture = nil
        publish(identifier)
    }

    private func publish(_ identifier: String?) {
        guard identifier != found else { return }
        found = identifier
        onChange?(identifier)
    }

    private func render(_ identifier: String, assistive: Bool, generation mine: Int) async -> [Float]? {
        guard mine == generation, let utterance = environment.utterance(identifier, assistive) else { return nil }
        let synth = synthesizer ?? environment.makeSynthesizer()
        synthesizer = synth
        let capture = Capture()
        self.capture = capture
        let timeout = Task { [limit = environment.renderTimeout] in
            do { try await Task.sleep(for: limit) } catch { return }
            capture.finish(nil)
        }
        // `write` renders into the callback and never plays.
        synth.write(utterance, buffer: { capture.append($0) }, markers: { _ in })
        let samples = await capture.wait()
        timeout.cancel()
        if self.capture === capture { self.capture = nil }
        return mine == generation ? samples : nil
    }

    private final class Capture: Sendable {
        private enum Outcome { case pending, finished([Float]?) }
        private struct State {
            var samples: [Float] = []
            var outcome = Outcome.pending
            var waiter: CheckedContinuation<[Float]?, Never>?
        }

        private static let capacity = 48_000 * 6
        private let state = Mutex(State())

        func append(_ buffer: AVAudioBuffer) {
            guard let pcm = buffer as? AVAudioPCMBuffer else { return finish(nil) }
            let count = Int(pcm.frameLength)
            if count == 0 { return finish(state.withLock { $0.samples }) }
            let converted: [Float]
            if let samples = pcm.floatChannelData?[0] {
                converted = Array(UnsafeBufferPointer(start: samples, count: count))
            } else if let samples = pcm.int16ChannelData?[0] {
                converted = UnsafeBufferPointer(start: samples, count: count).map { Float($0) / 32_768 }
            } else {
                return finish(nil)
            }
            let overflow = state.withLock { state -> Bool in
                guard case .pending = state.outcome else { return false }
                state.samples.append(contentsOf: converted)
                return state.samples.count > Self.capacity
            }
            if overflow { finish(nil) }
        }

        func finish(_ samples: [Float]?) {
            let waiter = state.withLock { state -> CheckedContinuation<[Float]?, Never>? in
                guard case .pending = state.outcome else { return nil }
                state.outcome = .finished(samples)
                state.samples = []
                defer { state.waiter = nil }
                return state.waiter
            }
            waiter?.resume(returning: samples)
        }

        func wait() async -> [Float]? {
            await withCheckedContinuation { continuation in
                let ready = state.withLock { state -> [Float]?? in
                    if case .finished(let samples) = state.outcome { return .some(samples) }
                    state.waiter = continuation
                    return nil
                }
                if let ready { continuation.resume(returning: ready) }
            }
        }
    }
}

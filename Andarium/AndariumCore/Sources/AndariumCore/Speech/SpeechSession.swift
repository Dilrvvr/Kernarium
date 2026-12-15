// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Work limits, voice state and availability survive a new socket.
@MainActor
public final class SpeechHostResources {
    public var limits = SpeechLimits()
    public var voices = SpeechVoices()
    public var counters = SpeechCounters()
    public var retention = SpeechRetention()
    fileprivate var hasVoiceInventory = false
    /// The first render of a launch loads the speech engine, which takes longer than the ones after it.
    public internal(set) var engineLoaded = false
    /// Whether the voice a person chose in VoiceOver still applies: it does only while VoiceOver runs.
    public var followAllowed: @MainActor () -> Bool = { true }
    private var holds: [SpeechProtocol.Unavailable] = []
    public private(set) var memoryUntil: TimeInterval?
    private var lastToken: UInt64 = 0

    public init() {}

    public func updateVoices(_ list: [SpeechVoice], renderer: any SpeechRendering) {
        hasVoiceInventory = true
        voices.update(list)
        renderer.retainVoices(Set(voices.eligible.map(\.identifier)))
    }

    func select(_ tag: String) -> SpeechVoice? { voices.select(tag, following: followAllowed()) }

    func nextToken() -> UInt64 {
        lastToken += 1
        return lastToken
    }

    public func setRecording(_ recording: Bool) {
        if recording {
            if !holds.contains(.recording) { holds.append(.recording) }
        } else {
            holds.removeAll { $0 == .recording }
        }
    }

    public func holdMemory(at time: TimeInterval) {
        expireMemory(at: time)
        if !holds.contains(.memory) { holds.append(.memory) }
        memoryUntil = time + 10
    }

    public func expireMemory(at time: TimeInterval) {
        if let memoryUntil, time >= memoryUntil {
            self.memoryUntil = nil
            holds.removeAll { $0 == .memory }
        }
    }

    var unavailable: SpeechProtocol.Unavailable? { holds.first }
}

@MainActor
public protocol SpeechSessionEnvironment: AnyObject {
    var now: TimeInterval { get }
    var recording: Bool { get }
    var renderer: any SpeechRendering { get }
    func requestVoiceInventory(excluding unavailableID: String?)
    func send(_ frame: SpeechProtocol.Frame)
    func protocolError()
    func schedule()
}

@MainActor
public final class SpeechSession {
    private typealias Wire = SpeechProtocol
    public nonisolated static let renderedLimit = 2 * 1024 * 1024

    private enum Phase { case hello, waiting, waitingForVersion, waitingForVoices, paired, version, closed }

    private struct ID: Comparable {
        let request: UInt32
        let chunk: UInt32

        static func < (lhs: ID, rhs: ID) -> Bool {
            (lhs.request, lhs.chunk) < (rhs.request, rhs.chunk)
        }
    }

    private struct Admission {
        let id: ID
        let tag: String
        let text: String
        let rate: SpeechRate
        let deadline: TimeInterval
    }

    private final class Chunk {
        let id: ID
        let token: UInt64
        let voice: SpeechVoice
        let startClass: Wire.StartClass
        let boundaries: Set<UInt32>
        var ranges: [UInt32: Int] = [:]
        /// The first start in the text that the cap left out at each sample.
        var capped: [UInt32: UInt32] = [:]
        var submittedAt: TimeInterval?
        var firstBuffer = false
        var rendering = true
        var replaceSynthesizer = false
        let room = SpeechPCMRoom(capacity: SpeechSession.renderedLimit)
        var pending = Data()
        var sentSamples: UInt32 = 0
        var outcome: Wire.Outcome?

        init(id: ID, token: UInt64, voice: SpeechVoice, startClass: Wire.StartClass, text: String) {
            self.id = id
            self.token = token
            self.voice = voice
            self.startClass = startClass
            var offset: UInt32 = 0
            var boundaries: Set<UInt32> = [offset]
            for scalar in text.unicodeScalars {
                offset += scalar.value > 0xffff ? 2 : 1
                boundaries.insert(offset)
            }
            self.boundaries = boundaries
        }
    }

    public let generation: UInt32
    private let env: any SpeechSessionEnvironment
    private let work: SpeechHostResources
    private var phase = Phase.hello
    private var pairingAt: TimeInterval?
    private var window: UInt64 = 0
    private var sent: UInt64 = 0
    private var consumed: UInt64 = 0
    private var mark = ID(request: 0, chunk: 0)
    private var active: Chunk?
    private var awaitingVoice: (admission: Admission, retrying: Bool)?
    // Leave time for transport within the wire's 200 ms minimum ACK budget.
    private static let inventoryWait: TimeInterval = 0.150
    /// A hidden render of a voice, asked for by the guest or the host's follow of a voice, or started only because
    /// a reader runs: it ends with the reader.
    private struct Prewarm {
        let tag: String
        let readerOnly: Bool
    }

    private var prewarm: (token: UInt64, deadline: TimeInterval, tag: String, readerOnly: Bool)?
    private static let prewarmTimeout: TimeInterval = 2
    private static let firstPrewarmTimeout: TimeInterval = 4
    private static let usedTagLimit = 4
    private var queuedPrewarm: [Prewarm] = []
    /// The tags spoken or warmed in this session, the latest first, for the renders that keep their voices warm.
    private var usedTags: [String] = []
    private var firstPrewarm = true
    private var voices = SpeechAnnouncement<[String]>([])
    private var lastAvailability: Wire.Unavailable??
    private var lastOn: TimeInterval?

    public init(generation: UInt32, work: SpeechHostResources, environment: any SpeechSessionEnvironment) {
        self.generation = generation
        self.work = work
        env = environment
        work.retention.reader = false
    }

    public var isPaired: Bool { phase == .paired }
    public var isAwaitingVoice: Bool { awaitingVoice != nil }
    /// Android's speech engine has paired and nothing is rendered, awaited or queued for it.
    public var isIdle: Bool {
        isAvailable && active == nil && prewarm == nil && awaitingVoice == nil && queuedPrewarm.isEmpty
    }
    public var pendingPCMBytes: Int { active?.pending.count ?? 0 }

    public var deadline: TimeInterval? {
        let onDue = lastAvailability != .some(nil) && work.unavailable == nil ? lastOn.map { $0 + 1 } : nil
        let idle = active == nil && prewarm == nil && awaitingVoice == nil ? work.retention.releaseAt : nil
        let keepWarm = keepWarmIsDue ? keepWarmAt : nil
        return [pairingAt, phase == .paired ? voices.dueAt : nil, phase == .paired ? onDue : nil,
            work.memoryUntil, prewarm?.deadline, awaitingVoice?.admission.deadline, idle, keepWarm,
        ]
        .compactMap { $0 }.min()
    }

    private var keepWarmIsDue: Bool {
        isAvailable && active == nil && prewarm == nil && awaitingVoice == nil && !usedTags.isEmpty
    }

    /// A batch that renders nothing, or whose renders fail, is tried again no sooner than this.
    private static let keepWarmRetry: TimeInterval = 30
    private var keepWarmNotBefore: TimeInterval = 0

    /// While a screen reader runs, each voice in use renders again on each synthesizer before it goes cold: the
    /// renderer says when each one is due, so a voice that speech keeps warm on one does not put off the other.
    private var keepWarmAt: TimeInterval? {
        guard work.retention.reader else { return nil }
        let due = usedTags.compactMap { work.select($0) }.flatMap { env.renderer.keepWarmDue(for: $0) }.min()
        return due.map { max($0, keepWarmNotBefore) }
    }

    private func keepWarmBatch(at now: TimeInterval) -> [Prewarm] {
        usedTags.flatMap { tag -> [Prewarm] in
            guard let voice = work.select(tag) else { return [] }
            let due = env.renderer.keepWarmDue(for: voice).filter { $0 <= now }.count
            return Array(repeating: Prewarm(tag: tag, readerOnly: true), count: due)
        }
    }

    public func receive(_ bytes: Data) {
        do {
            switch phase {
            case .closed, .version, .waitingForVersion: return
            case .waiting, .waitingForVoices: throw Wire.Failure.phase
            case .hello:
                let frame = try Wire.decode(bytes, direction: .toHost, expectHello: true)
                switch frame.body {
                case .helloGuest(_, _, let window):
                    self.window = UInt64(window)
                    phase = .waiting
                    tryPair()
                case .foreignGuest:
                    phase = .waitingForVersion
                    tryPair()
                default: throw Wire.Failure.phase
                }
            case .paired:
                try receivedPaired(Wire.decode(bytes, direction: .toHost, generation: generation))
            }
        } catch {
            work.counters.record(.protocolError)
            close()
            env.protocolError()
        }
    }

    public func poll() {
        guard phase != .closed else { return }
        let now = env.now
        work.expireMemory(at: now)
        if let pairingAt, now >= pairingAt {
            if phase == .waitingForVoices { completePair() }
            else { tryPair() }
        }
        publishAvailability()
        publishVoices()
        if let waiting = awaitingVoice, now >= waiting.admission.deadline {
            awaitingVoice = nil
            refuse(isAvailable ? .noVoice : .unavailable, id: waiting.admission.id)
        }
        if let prewarm, now >= prewarm.deadline {
            self.prewarm = nil
            queuedPrewarm.removeAll { $0.tag == prewarm.tag }
            env.renderer.cancelPrewarm(token: prewarm.token)
            startPrewarm()
        }
        if keepWarmIsDue, let at = keepWarmAt, now >= at {
            work.counters.record(.keptWarm)
            keepWarmNotBefore = now + Self.keepWarmRetry
            queuedPrewarm = keepWarmBatch(at: now)
            startPrewarm()
        }
        if active == nil, prewarm == nil, awaitingVoice == nil,
           let releaseAt = work.retention.releaseAt, now >= releaseAt {
            release()
        }
    }

    public func recordingChanged() {
        work.setRecording(env.recording)
        work.expireMemory(at: env.now)
        publishAvailability()
    }

    public func memoryWarning() {
        work.holdMemory(at: env.now)
        work.counters.record(.memory)
        publishAvailability()
        release()
    }

    public func voicesChanged(_ list: [SpeechVoice]) {
        work.updateVoices(list, renderer: env.renderer)
        voices.current = work.voices.tags
        if phase == .waitingForVoices { completePair() }
        publishVoices()
        guard let waiting = awaitingVoice else { return }
        awaitingVoice = nil
        recordingChanged()
        guard isAvailable else { refuse(.unavailable, id: waiting.admission.id); return }
        guard env.now < waiting.admission.deadline else { refuse(.noVoice, id: waiting.admission.id); return }
        submit(waiting.admission, canRetry: !waiting.retrying)
    }

    public func close() {
        guard phase != .closed else { return }
        phase = .closed
        pairingAt = nil
        awaitingVoice = nil
        work.retention.reader = false
        cancelPrewarm()
        if let chunk = active {
            active = nil
            stop(chunk)
        }
    }

    private func tryPair() {
        let now = env.now
        let wait = work.limits.sessionWait(at: now)
        if wait > 0 {
            pairingAt = now + wait
            return
        }
        pairingAt = nil
        if phase == .waitingForVersion {
            phase = .version
            send(.helloHost(major: 1, minor: 0))
            send(.availability(.version))
            work.counters.record(.version)
            return
        }
        if work.hasVoiceInventory {
            completePair()
        } else {
            phase = .waitingForVoices
            pairingAt = now + Self.inventoryWait
            env.requestVoiceInventory(excluding: nil)
        }
    }

    private func completePair() {
        pairingAt = nil
        voices.current = work.voices.tags
        let now = env.now
        work.setRecording(env.recording)
        work.expireMemory(at: now)
        phase = .paired
        send(.helloHost(major: 1, minor: 0))
        publishVoices()
        publishAvailability()
    }

    private func receivedPaired(_ frame: Wire.Frame) throws {
        let id = ID(request: frame.request, chunk: frame.chunk)
        switch frame.body {
        case .speak(let speak):
            guard id > mark else { throw Wire.Failure.id }
            mark = id
            cancelPrewarm()
            admit(speak, id: id)
        case .stop:
            guard id <= mark else { throw Wire.Failure.id }
            if let chunk = active, chunk.id.request == id.request,
               id.chunk == 0 || id.chunk == chunk.id.chunk {
                end(chunk, outcome: .stopped, stopRender: true)
            }
        case .credit(let total):
            guard total >= consumed, total <= sent else { throw Wire.Failure.value }
            consumed = total
            flush()
        case .prewarm(let tags):
            let permitted = firstPrewarm || work.limits.allowPrewarm(at: env.now)
            firstPrewarm = false
            if permitted, isAvailable {
                queuedPrewarm = Self.bothSlots(tags).map { Prewarm(tag: $0, readerOnly: false) }
                startPrewarm()
            }
        case .reader(let on):
            work.retention.reader = on
            if !on { endReaderWork() }
        case .unknown: break
        default: throw Wire.Failure.phase
        }
    }

    private var isAvailable: Bool { phase == .paired && lastAvailability == .some(nil) && work.unavailable == nil }

    private func admit(_ speak: Wire.Speak, id: ID) {
        recordingChanged()
        guard let fields = speak.fields else { refuse(.bounds, id: id); return }
        guard isAvailable else { refuse(.unavailable, id: id); return }
        guard work.limits.allowSpeak(at: env.now) else { refuse(.limit, id: id); return }
        guard active == nil, awaitingVoice == nil else { refuse(.busy, id: id); return }
        let admission = Admission(id: id, tag: fields.tag, text: fields.text,
                                  rate: SpeechRate(rate: speak.rate, pitch: speak.pitch),
                                  deadline: env.now + Self.inventoryWait)
        if work.hasVoiceInventory {
            submit(admission, canRetry: true)
        } else {
            awaitVoiceInventory(admission, excluding: nil)
        }
    }

    private func awaitVoiceInventory(_ admission: Admission, excluding unavailableID: String?) {
        awaitingVoice = (admission, unavailableID != nil)
        env.requestVoiceInventory(excluding: unavailableID)
    }

    private func submit(_ admission: Admission, canRetry: Bool) {
        let id = admission.id
        guard let voice = work.select(admission.tag) else { refuse(.noVoice, id: id); return }
        let token = work.nextToken()
        guard let start = env.renderer.prepare(voice: voice, token: token, prewarm: false) else {
            if canRetry {
                awaitVoiceInventory(admission, excluding: voice.identifier)
            } else {
                refuse(.noVoice, id: id)
            }
            return
        }
        let chunk = Chunk(id: id, token: token, voice: voice, startClass: start, text: admission.text)
        noteUsed(admission.tag)
        active = chunk
        work.counters.record(.accepted)
        send(.accepted(start), id: id)
        guard active === chunk else { return }
        env.renderer.render(admission.text, rate: admission.rate,
                            token: chunk.token, room: chunk.room, submitted: { [weak self, weak chunk] in
            guard let self, let chunk, self.active === chunk else { return }
            chunk.submittedAt = self.env.now
            self.work.retention.rendered(at: self.env.now)
        }, receive: { [weak self] token, event in
            self?.rendered(token, event)
        })
    }

    private func refuse(_ reason: Wire.Refusal, id: ID) {
        switch reason {
        case .bounds: work.counters.record(.bounds)
        case .limit: work.counters.record(.limited)
        case .busy: work.counters.record(.busy)
        case .noVoice: work.counters.record(.noVoice)
        case .unavailable: break
        }
        send(.refused(reason), id: id)
    }

    private func startPrewarm() {
        guard prewarm == nil, active == nil, awaitingVoice == nil, isAvailable else { return }
        while !queuedPrewarm.isEmpty {
            let next = queuedPrewarm.removeFirst()
            guard let voice = work.select(next.tag) else { continue }
            let token = work.nextToken()
            guard env.renderer.prepare(voice: voice, token: token, prewarm: true) != nil else { continue }
            prewarm = (
                token, env.now + (work.engineLoaded ? Self.prewarmTimeout : Self.firstPrewarmTimeout), next.tag,
                next.readerOnly
            )
            env.renderer.render("1.", rate: SpeechRate(rate: 100, pitch: 100), token: token, room: nil,
                                submitted: { [weak self] in
                guard let self else { return }
                self.work.retention.rendered(at: self.env.now)
            }, receive: { [weak self] token, event in self?.rendered(token, event) })
            return
        }
    }

    /// A voice is warm per synthesizer, and speech alternates between two of them after a stop.
    private static func bothSlots(_ tags: [String]) -> [String] { tags.flatMap { [$0, $0] } }

    private func noteUsed(_ tag: String) {
        usedTags.removeAll { $0 == tag }
        usedTags.insert(tag, at: 0)
        if usedTags.count > Self.usedTagLimit { usedTags.removeLast() }
    }

    /// The voice for a language changed under the guest, so the new voice warms before a request needs it.
    public func voiceFollowChanged(tag: String) {
        guard prewarm == nil, active == nil, awaitingVoice == nil, isAvailable else { return }
        queuedPrewarm = Self.bothSlots([tag]).map { Prewarm(tag: $0, readerOnly: false) }
        startPrewarm()
    }

    /// The reader went off: the renders kept for it end, and the guest's own pre-warms go on.
    private func endReaderWork() {
        queuedPrewarm.removeAll { $0.readerOnly }
        if let warming = prewarm, warming.readerOnly {
            prewarm = nil
            env.renderer.cancelPrewarm(token: warming.token)
            startPrewarm()
        }
    }

    private func cancelPrewarm() {
        queuedPrewarm.removeAll()
        let token = prewarm?.token
        prewarm = nil
        if let token { env.renderer.cancelPrewarm(token: token) }
    }

    private func rendered(_ token: UInt64, _ event: SpeechRenderEvent) {
        defer { env.schedule() }
        if case .lateAfterStop = event {
            work.counters.record(.replacedSynthesizer)
            return
        }
        if let warming = prewarm, warming.token == token {
            switch event {
            case .finished:
                work.engineLoaded = true
                noteUsed(warming.tag)
                prewarm = nil
                startPrewarm()
            case .failed, .truncated:
                queuedPrewarm.removeAll { $0.tag == warming.tag }
                prewarm = nil
                startPrewarm()
            default: break
            }
            return
        }
        guard let chunk = active, chunk.token == token, chunk.outcome == nil else { return }
        switch event {
        case .firstBuffer(let at): firstBuffer(chunk, at: at)
        case .pcm(let bytes, _, let reserved):
            guard !bytes.isEmpty, bytes.count.isMultiple(of: 2) else { return }
            firstBuffer(chunk, at: env.now)
            let accepted = reserved ? bytes.count : chunk.room.reserve(upTo: bytes.count)
            chunk.pending.append(contentsOf: bytes.prefix(accepted))
            if !reserved, chunk.pending.count == Self.renderedLimit {
                chunk.outcome = .truncated
                stop(chunk)
            }
            flush()
        case let .word(start, end, sample):
            guard start < end, chunk.boundaries.contains(start), chunk.boundaries.contains(end) else { return }
            // A start takes three ranges. A word the cap leaves out hides the later
            // words at its sample, or the guest would resume past it.
            guard chunk.ranges[start, default: 0] < 3 else {
                chunk.capped[sample] = min(start, chunk.capped[sample] ?? start)
                return
            }
            if let first = chunk.capped[sample], first < start { return }
            chunk.ranges[start, default: 0] += 1
            send(.range(start: start, end: end, sample: sample), id: chunk.id)
        case .finished:
            if !chunk.firstBuffer { judge(chunk, time: env.now, received: false) }
            chunk.rendering = false
            work.engineLoaded = true
            let produced = chunk.sentSamples > 0 || !chunk.pending.isEmpty
            chunk.outcome = produced ? .complete : .failed
            flush()
        case .failed:
            if !chunk.firstBuffer { judge(chunk, time: env.now, received: false) }
            chunk.rendering = false
            chunk.outcome = .failed
            flush()
        case .truncated:
            chunk.outcome = .truncated
            stop(chunk)
            flush()
        case .lateAfterStop: break
        }
    }

    private func firstBuffer(_ chunk: Chunk, at time: TimeInterval) {
        guard !chunk.firstBuffer, let submitted = chunk.submittedAt else { return }
        chunk.firstBuffer = true
        let elapsed = max(0, time - submitted)
        work.counters.recordFirstOutput(elapsed)
        judge(chunk, time: time, received: true)
    }

    private func judge(_ chunk: Chunk, time: TimeInterval, received: Bool) {
        guard let submitted = chunk.submittedAt else { return }
        let limit: TimeInterval
        switch chunk.startClass {
        case .warm: limit = 0.150
        case .afterStop: limit = 0.303
        case .cold, .coldAfterStop: limit = 0.600
        }
        let counts = chunk.startClass == .warm || chunk.startClass == .afterStop
        if time > submitted + limit {
            if counts, work.voices.missedFirstOutput(chunk.voice) {
                work.counters.record(.enhancedVoiceSetAside)
                voices.current = work.voices.tags
            }
            chunk.replaceSynthesizer = chunk.startClass == .afterStop || chunk.startClass == .coldAfterStop
        } else if counts, received {
            work.voices.completedFirstOutput(chunk.voice)
        }
    }

    private func stop(_ chunk: Chunk) {
        if chunk.rendering {
            chunk.rendering = false
            if let at = env.renderer.firstBufferTime(token: chunk.token) {
                firstBuffer(chunk, at: at)
            } else if !chunk.firstBuffer {
                judge(chunk, time: env.now, received: false)
            }
            env.renderer.stop(token: chunk.token)
            if chunk.submittedAt != nil {
                work.retention.rendered(at: env.now)
            }
        }
        replaceIfNeeded(chunk)
    }

    private func replaceIfNeeded(_ chunk: Chunk) {
        guard chunk.replaceSynthesizer else { return }
        chunk.replaceSynthesizer = false
        env.renderer.replaceAfterStopTimeout(token: chunk.token)
        work.counters.record(.replacedSynthesizer)
    }

    private func flush() {
        guard let chunk = active else { return }
        while active === chunk, !chunk.pending.isEmpty {
            let headroom = Int(window - (sent - consumed))
            let count = min(Wire.maximumPCM, headroom, chunk.pending.count)
            guard count >= 2 else { return }
            let bytes = Data(chunk.pending.prefix(count))
            chunk.pending.removeFirst(count)
            chunk.room.returnBytes(count)
            sent += UInt64(count)
            chunk.sentSamples += UInt32(count / 2)
            send(.pcm(bytes), id: chunk.id)
        }
        if active === chunk, let result = chunk.outcome {
            end(chunk, outcome: result, stopRender: false)
        }
    }

    private func end(_ chunk: Chunk, outcome: Wire.Outcome, stopRender: Bool) {
        active = nil
        let done = Wire.Body.done(outcome, sentSamples: chunk.sentSamples)
        if outcome == .stopped { send(done, id: chunk.id) }
        if stopRender { stop(chunk) }
        else { replaceIfNeeded(chunk) }
        work.retention.rendered(at: env.now)
        switch outcome {
        case .complete: work.counters.record(.complete)
        case .stopped: work.counters.record(.stopped)
        case .truncated: work.counters.record(.truncated)
        case .failed: work.counters.record(.renderFailed)
        }
        if outcome != .stopped { send(done, id: chunk.id) }
        startPrewarm()
    }

    private func publishVoices() {
        guard phase == .paired, let tags = voices.take(at: env.now) else { return }
        send(.voices(tags))
    }

    private func publishAvailability() {
        guard phase == .paired else { return }
        let reason = work.unavailable
        guard lastAvailability != .some(reason) else { return }
        if reason == nil {
            if let lastOn, env.now < lastOn + 1 { return }
            lastOn = env.now
        }
        lastAvailability = .some(reason)
        send(.availability(reason))
        if let reason {
            if reason == .recording { work.counters.record(.recording) }
            cancelPrewarm()
            if let chunk = active { end(chunk, outcome: .failed, stopRender: true) }
        }
    }

    private func release() {
        env.renderer.release()
        work.retention.released()
    }

    private func send(_ body: Wire.Body, id: ID = ID(request: 0, chunk: 0)) {
        guard phase != .closed else { return }
        env.send(Wire.Frame(generation: generation, request: id.request, chunk: id.chunk, body: body))
    }
}

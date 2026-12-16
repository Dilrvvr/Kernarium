// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Darwin
import Foundation
import Synchronization

@MainActor
public final class FakeSpeechRenderer: SpeechRendering {
    public private(set) var tokens: [UInt64] = []
    public private(set) var selected: [SpeechVoice] = []
    public private(set) var stopped: [UInt64] = []
    public private(set) var releases = 0
    public private(set) var prewarmsCancelled: [UInt64] = []
    public private(set) var replacements = 0
    public var deferSubmission = false
    public var onRender: (@MainActor (String, SpeechVoice, UInt64) -> Void)?
    public var warmVoiceIDs: Set<String> = []
    public var unavailableVoiceIDs: Set<String> = []
    public private(set) var preparedVoiceIDs: [String] = []
    /// The time the renders end at, which stamps the warmth a keep-warm render renews.
    public var now: @MainActor () -> TimeInterval = { 0 }
    private var warmth = SpeechWarmth()
    private var prepared: (voice: SpeechVoice, token: UInt64, prewarm: Bool, slot: Int)?
    private var active: (voice: SpeechVoice, token: UInt64, prewarm: Bool, produced: Bool, slot: Int)?
    private var afterStop = false
    private var submission: (@MainActor () -> Void)?
    private var callback: (@MainActor (UInt64, SpeechRenderEvent) -> Void)?

    public init() {}

    public func prepare(voice: SpeechVoice, token: UInt64, prewarm: Bool) -> SpeechProtocol.StartClass? {
        preparedVoiceIDs.append(voice.identifier)
        guard prepared == nil, active == nil, !unavailableVoiceIDs.contains(voice.identifier) else { return nil }
        // Speech runs on the first synthesizer, and a pre-warm on the first one that needs its voice rendered.
        let slot =
            prewarm
            ? (0..<SpeechWarmth.slots).first { warmth.needsRefresh(voice.identifier, slot: $0, at: now()) } ?? 0 : 0
        prepared = (voice, token, prewarm, slot)
        let warm = warmVoiceIDs.contains(voice.identifier)
        return afterStop ? (warm ? .afterStop : .coldAfterStop) : (warm ? .warm : .cold)
    }

    public func render(
        _ text: String, rate: SpeechRate, token: UInt64, room: SpeechPCMRoom?,
        submitted: @escaping @MainActor () -> Void,
        receive: @escaping @MainActor (UInt64, SpeechRenderEvent) -> Void
    ) {
        guard let prepared, prepared.token == token else { receive(token, .failed); return }
        self.prepared = nil
        let voice = prepared.voice
        active = (voice, token, prepared.prewarm, false, prepared.slot)
        if !prepared.prewarm { afterStop = false }
        tokens.append(token)
        selected.append(voice)
        callback = receive
        if deferSubmission { submission = submitted } else { submitted() }
        onRender?(text, voice, token)
    }

    public func submit() {
        let next = submission
        submission = nil
        next?()
    }

    public func firstBufferTime(token: UInt64) -> TimeInterval? { nil }

    public func stop(token: UInt64) {
        stopped.append(token)
        if prepared?.token == token { prepared = nil }
        if active?.token == token {
            active = nil
            afterStop = submission == nil
            submission = nil
        }
    }

    public func cancelPrewarm(token: UInt64) {
        prewarmsCancelled.append(token)
        if prepared?.token == token { prepared = nil }
        if active?.token == token {
            active = nil
            submission = nil
        }
    }

    public func replaceAfterStopTimeout(token: UInt64) {
        replacements += 1
        // The fake maintains a single warm cache. A replacement drops it.
        warmVoiceIDs.removeAll()
        warmth.removeAll()
    }

    public func retainVoices(_ identifiers: Set<String>) {
        warmVoiceIDs.formIntersection(identifiers)
        warmth.keepOnly(identifiers)
    }

    public func keepWarmDue(for voice: SpeechVoice) -> [TimeInterval] { warmth.due(voice.identifier) }

    public func release() {
        releases += 1
        prepared = nil
        active = nil
        callback = nil
        submission = nil
        warmVoiceIDs.removeAll()
        warmth.removeAll()
        afterStop = false
    }

    public func capture(_ token: UInt64) -> (@MainActor (SpeechRenderEvent) -> Void)? {
        guard let callback else { return nil }
        return { @MainActor event in callback(token, event) }
    }

    public func emit(_ event: SpeechRenderEvent, token: UInt64? = nil) {
        guard let token = token ?? tokens.last else { return }
        if let active, active.token == token {
            switch event {
            case .pcm(let bytes, _, _): if !bytes.isEmpty { self.active?.produced = true }
            case .finished:
                if active.produced {
                    warmVoiceIDs.insert(active.voice.identifier)
                    warmth.warmed(active.voice.identifier, slot: active.slot, at: now())
                }
                self.active = nil
            case .failed:
                self.active = nil
                if !active.prewarm { afterStop = true }
            default: break
            }
        }
        callback?(token, event)
    }
}

@MainActor
public final class FakeSpeechClock {
    public var now: TimeInterval

    public init(now: TimeInterval = 0) { self.now = now }
}

public enum FakeSpeechVoices {
    public static let english = SpeechVoice(identifier: "english", tag: "en-US", quality: .standard)
    public static let chinese = SpeechVoice(identifier: "chinese", tag: "zh-CN", quality: .premium)
    public static let enhanced = SpeechVoice(identifier: "enhanced", tag: "en-US", quality: .enhanced)
    public static let all = [english, chinese, enhanced]
}

/// The fake guest end of a pair. Each open transfers a new connected fd to
/// the app. Tests get the peers in the same order the opener created them.
public final class FakeSpeechGuest: GuestStreamOpener {
    private struct State {
        var available: Bool
        var attempts = 0
        var peers: [Int32] = []
    }

    private let state: Mutex<State>

    public init(available: Bool = true) { state = Mutex(State(available: available)) }

    deinit {
        for peer in state.withLock({ $0.peers }) { Darwin.close(peer) }
    }

    public var attempts: Int { state.withLock { $0.attempts } }

    public var available: Bool {
        get { state.withLock { $0.available } }
        set { state.withLock { $0.available = newValue } }
    }

    public func takePeer() -> Int32? {
        state.withLock { $0.peers.isEmpty ? nil : $0.peers.removeFirst() }
    }

    public func openStream() throws -> Int32 {
        try state.withLock {
            $0.attempts += 1
            guard $0.available else { throw POSIXError(.ECONNREFUSED) }
            var pair: [Int32] = [-1, -1]
            guard socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { throw POSIXError(.EIO) }
            var one: Int32 = 1
            guard setsockopt(pair[1], SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size)) == 0
            else {
                Darwin.close(pair[0])
                Darwin.close(pair[1])
                throw POSIXError(.EIO)
            }
            $0.peers.append(pair[1])
            return pair[0]
        }
    }
}

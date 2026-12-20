// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Synchronization

@MainActor
public protocol SpeechRendering: AnyObject {
    func prepare(voice: SpeechVoice, token: UInt64, prewarm: Bool) -> SpeechProtocol.StartClass?
    func render(_ text: String, rate: SpeechRate, token: UInt64, room: SpeechPCMRoom?,
                submitted: @escaping @MainActor () -> Void,
                receive: @escaping @MainActor (UInt64, SpeechRenderEvent) -> Void)
    func firstBufferTime(token: UInt64) -> TimeInterval?
    func stop(token: UInt64)
    func cancelPrewarm(token: UInt64)
    func replaceAfterStopTimeout(token: UInt64)
    func retainVoices(_ identifiers: Set<String>)
    /// When each of the two synthesizers is next due to render the voice again to stay warm (`SpeechWarmth.due`).
    func keepWarmDue(for voice: SpeechVoice) -> [TimeInterval]
    func release()
}

extension SpeechRendering {
    /// A renderer that keeps no record of warmth has nothing to keep warm.
    public func keepWarmDue(for voice: SpeechVoice) -> [TimeInterval] { [] }
}

public enum SpeechRenderEvent: Sendable {
    case firstBuffer(at: TimeInterval)
    case pcm(Data, nonSilent: Bool, reserved: Bool = false)
    case word(start: UInt32, end: UInt32, sample: UInt32)
    case finished
    case failed
    case truncated
    case lateAfterStop
}

/// Credits the callback mailbox and the session's output queue against the
/// same space. A render owns its reservation even when the socket is replaced.
public final class SpeechPCMRoom: Sendable {
    private let available: Mutex<Int>

    public init(capacity: Int) { available = Mutex(capacity) }

    public func reserve(upTo limit: Int) -> Int {
        available.withLock {
            let count = min(limit, $0)
            $0 -= count
            return count
        }
    }

    public func returnBytes(_ count: Int) { available.withLock { $0 += count } }
}

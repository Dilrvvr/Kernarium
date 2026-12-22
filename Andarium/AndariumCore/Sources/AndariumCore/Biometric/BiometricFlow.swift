// SPDX-License-Identifier: GPL-2.0-or-later

import Dispatch
import Foundation

/// The events of the sensor's connection on their way from the connection's queue to the main thread, where
/// the machine runs: in the order they came, in batches, and bounded.
///
/// One hop to the main thread carries everything that came while it was waiting, so a sensor that talks
/// faster than the application listens costs one block of the main queue and not one for each frame. The
/// inbox holds at most `capacity` events; an event past it is a sensor that does not keep to the wire, and
/// what the inbox holds then is one `malformed` event, which ends the link as any broken frame does. A CANCEL
/// that repeats the one before it carries nothing the machine has not been told, and is not kept.
final class BiometricEventInbox: @unchecked Sendable {
    /// More events than the wire's rules let a sensor have in flight at once: a request, its cancel and a
    /// boot's worth of the rest, many times over.
    static let capacity = 256

    private let capacity: Int
    private let schedule: @Sendable (@escaping @Sendable () -> Void) -> Void
    private let deliver: @Sendable ([BiometricStream.Event]) -> Void
    private let lock = NSLock()
    private var pending: [BiometricStream.Event] = []
    private var scheduled = false
    private var overflowed = false

    /// `schedule` runs a block later, on the thread `deliver` is to run on (the main queue by default).
    init(
        capacity: Int = BiometricEventInbox.capacity,
        schedule: @escaping @Sendable (@escaping @Sendable () -> Void) -> Void = {
            DispatchQueue.main.async(execute: $0)
        },
        deliver: @escaping @Sendable ([BiometricStream.Event]) -> Void
    ) {
        self.capacity = capacity
        self.schedule = schedule
        self.deliver = deliver
    }

    /// May be called from any thread.
    func post(_ event: BiometricStream.Event) {
        let hop = lock.withLock { () -> Bool in
            guard !overflowed else { return false }
            if case .frame(let frame) = event, frame.kind == .cancel, case .frame(let last)? = pending.last,
                last == frame
            {
                return false
            }
            if pending.count >= capacity {
                pending = [.malformed(.shape)]
                overflowed = true
            } else {
                pending.append(event)
            }
            guard !scheduled else { return false }
            scheduled = true
            return true
        }
        if hop { schedule { [self] in drain() } }
    }

    private func drain() {
        let batch = lock.withLock { () -> [BiometricStream.Event] in
            defer {
                pending = []
                scheduled = false
                overflowed = false
            }
            return pending
        }
        if !batch.isEmpty { deliver(batch) }
    }
}

/// How many lines of trace a window of time admits, so that a sensor which makes the machine write a line
/// for each of its frames cannot make the log what it fills.
struct BiometricTraceLimit {
    enum Verdict: Equatable {
        /// The line is written.
        case line
        /// The first line over the limit in this window: it is left out, and a line says so.
        case limited
        /// Over the limit, and already said.
        case left
    }

    private let lines: Int
    private let window: Int64
    private var start: Int64?
    private var count = 0

    init(lines: Int, windowMilliseconds: Int64) {
        self.lines = lines
        window = windowMilliseconds
    }

    /// The verdict for a line at `now` milliseconds on the run's clock. A window begins at its first line; a
    /// clock that went back begins one too.
    mutating func admit(at now: Int64) -> Verdict {
        if let begun = start, now >= begun, now - begun < window {
            count += 1
        } else {
            start = now
            count = 1
        }
        if count <= lines { return .line }
        return count == lines + 1 ? .limited : .left
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation

/// Opens the stream to the guest one open at a time, however often the session asks. An open takes up to a second and
/// cannot be called off; an attempt that a later one superseded (the boot restarted while it ran) must not leave its
/// successor queued behind it, and one that restarted again must not queue a third: at most one open runs and one
/// request waits for it, the newest, and what the open that ran returns when a newer request waited is closed (it was
/// made before that request, and may be the former boot's) and made again for the newest.
public final class SingleFlightOpener: @unchecked Sendable {
    public typealias Completion = @Sendable (Int32?) -> Void

    private let post: @Sendable (@escaping @Sendable () -> Void) -> Void
    private let open: @Sendable () -> Int32?
    private let discard: @Sendable (Int32) -> Void
    private let lock = NSLock()
    private var running: Completion?
    private var waiting: Completion?
    /// How many opens were made, and how many were closed unused (for the tests).
    public private(set) var opens = 0
    public private(set) var discarded = 0

    /// `post` runs a block on the opener's own queue (the session's utility queue).
    public init(
        post: @escaping @Sendable (@escaping @Sendable () -> Void) -> Void, open: @escaping @Sendable () -> Int32?,
        discard: @escaping @Sendable (Int32) -> Void = { _ = Darwin.close($0) }
    ) {
        self.post = post
        self.open = open
        self.discard = discard
    }

    /// Asks for an open; `completion` is called once, with the descriptor or nil, or with nil when a newer request
    /// superseded it.
    public func request(_ completion: @escaping Completion) {
        enum Decision {
            case start
            case queued(superseded: Completion?)
        }
        let decision: Decision = lock.withLock {
            guard running != nil else {
                running = completion
                return .start
            }
            defer { waiting = completion }
            return .queued(superseded: waiting)
        }
        switch decision {
        case .start: post { [self] in work() }
        case .queued(let superseded): superseded?(nil)
        }
    }

    /// Drops the request that waits, which is answered nil: the boot it was for has ended. An open that runs is not
    /// called off, and its descriptor goes to the request it ran for (which finds its boot gone and closes it); no
    /// further open is made for a boot that is over.
    public func withdrawWaiting() {
        let dropped = lock.withLock {
            defer { waiting = nil }
            return waiting
        }
        dropped?(nil)
    }

    private func work() {
        while true {
            let descriptor = open()
            let step: (finished: Completion, again: Bool) = lock.withLock {
                opens += 1
                let finished = running!
                if let next = waiting {
                    running = next
                    waiting = nil
                    return (finished, true)
                }
                running = nil
                return (finished, false)
            }
            guard step.again else {
                step.finished(descriptor)
                return
            }
            if let descriptor {
                discard(descriptor)
                lock.withLock { discarded += 1 }
            }
            step.finished(nil)
        }
    }
}

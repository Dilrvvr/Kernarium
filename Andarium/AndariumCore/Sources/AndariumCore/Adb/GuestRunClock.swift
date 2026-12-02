// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// A clock that counts only the time the guest runs. The application pauses it
/// while `PauseController` holds the guest paused, so a timeout on an adb
/// operation never fires because Andarium spent minutes in the background: the
/// guest could not have answered meanwhile.
public final class GuestRunClock: @unchecked Sendable {
    private let lock = NSLock()
    private let source: @Sendable () -> Duration
    private var accumulated = Duration.zero
    /// The source's reading when the clock last resumed; nil while paused.
    private var resumedAt: Duration?
    private var resumeObservers: [Int: @Sendable () -> Void] = [:]
    private var pauseObservers: [Int: @Sendable () -> Void] = [:]
    private var nextObserver = 0

    /// `source` is a monotonic reading; the default is the system's continuous
    /// clock, which also counts the time the device sleeps.
    public init(source: @escaping @Sendable () -> Duration = GuestRunClock.continuousNow) {
        self.source = source
        resumedAt = source()
    }

    public static let continuousNow: @Sendable () -> Duration = {
        ContinuousClock.now - GuestRunClock.origin
    }

    private static let origin = ContinuousClock.now

    /// Running time since the clock was made, without the paused spans.
    public var now: Duration {
        lock.withLock {
            guard let resumedAt else { return accumulated }
            return accumulated + (source() - resumedAt)
        }
    }

    /// `now` in seconds.
    public var seconds: TimeInterval {
        let elapsed = now.components
        return TimeInterval(elapsed.seconds) + TimeInterval(elapsed.attoseconds) / 1e18
    }

    public var isPaused: Bool {
        lock.withLock { resumedAt == nil }
    }

    /// Stops counting. Pausing a paused clock changes nothing.
    public func pause() {
        let observers = lock.withLock { () -> [@Sendable () -> Void] in
            guard let resumedAt else { return [] }
            accumulated += source() - resumedAt
            self.resumedAt = nil
            return Array(pauseObservers.values)
        }
        for observer in observers { observer() }
    }

    /// Counts again from now. Resuming a running clock changes nothing.
    public func resume() {
        let observers = lock.withLock { () -> [@Sendable () -> Void] in
            guard resumedAt == nil else { return [] }
            resumedAt = source()
            return Array(resumeObservers.values)
        }
        for observer in observers { observer() }
    }

    /// Calls `handler` each time the clock stops counting, once it has stopped, on the thread that paused it (so
    /// it must be quick). The result removes it. Work that goes through the guest ends here: a guest held still
    /// answers nothing, and what waits on its running time waits for the resume (`observeResume`).
    public func observePause(_ handler: @escaping @Sendable () -> Void) -> @Sendable () -> Void {
        let id = lock.withLock { () -> Int in
            nextObserver += 1
            pauseObservers[nextObserver] = handler
            return nextObserver
        }
        return { [weak self] in
            _ = self?.lock.withLock { self?.pauseObservers.removeValue(forKey: id) }
        }
    }

    /// Calls `handler` each time the clock counts again after a pause, on the
    /// thread that resumed it (so it must be quick). The result removes it. A
    /// timer on this clock needs no wake-ups while the clock is paused: it
    /// waits for this.
    public func observeResume(_ handler: @escaping @Sendable () -> Void) -> @Sendable () -> Void {
        let id = lock.withLock { () -> Int in
            nextObserver += 1
            resumeObservers[nextObserver] = handler
            return nextObserver
        }
        return { [weak self] in
            _ = self?.lock.withLock { self?.resumeObservers.removeValue(forKey: id) }
        }
    }
}

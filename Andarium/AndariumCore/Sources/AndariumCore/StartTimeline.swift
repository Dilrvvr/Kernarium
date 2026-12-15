// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// First observations on the slow-start clock. The runtime thread marks its
/// call and return directly, so a busy main queue cannot move those times.
public final class StartTimeline: @unchecked Sendable {
    public enum Stage: String, CaseIterable, Sendable {
        case tap, layout, jit
        case files, adb
        case debuggerSettled = "debugger_settled"
        case runtimeLoaded = "runtime_loaded"
        case runEntered = "run_entered"
        case restart
        case firstByte = "first_byte"
        case linux, initStarted = "init", zygote, screen, recovery, ready
        case rootApp = "root_app"
        case runReturned = "run_returned"

        public init?(_ milestone: BootMilestone) {
            switch milestone {
            case .starting: return nil
            case .kernelRunning: self = .linux
            case .androidStarting: self = .initStarted
            case .screenStarting: self = .screen
            case .ready: self = .ready
            }
        }
    }

    private let lock = NSLock()
    private var began: TimeInterval
    private var readings: [Stage: TimeInterval]

    public init(at reading: TimeInterval) {
        began = reading
        readings = [.tap: reading]
    }

    public func reach(_ stage: Stage, at reading: TimeInterval) {
        lock.withLock {
            if readings[stage] == nil { readings[stage] = reading }
        }
    }

    /// An in-place restart during startup keeps the original clock and host
    /// stages. A restart from a running session starts its own clock.
    public func restart(at reading: TimeInterval, startUnfinished: Bool) {
        lock.withLock {
            if !startUnfinished {
                began = reading
                readings = readings.filter { $0.key == .runReturned }
            }
            for stage in [Stage.firstByte, .linux, .initStarted, .zygote, .screen, .recovery, .ready, .rootApp] {
                readings.removeValue(forKey: stage)
            }
            readings[.restart] = reading
        }
    }

    public var seconds: [Stage: Int] {
        lock.withLock { readings.mapValues { Int(max($0 - began, 0)) } }
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import CoreHaptics
import Foundation
import GuestHostCore

nonisolated extension HapticShape {
    /// The Core Haptics pattern that plays the shape. It needs no engine to
    /// build; it throws what Core Haptics throws for a value it refuses.
    func makePattern() throws -> CHHapticPattern {
        var events: [CHHapticEvent] = []
        var curves: [CHHapticParameterCurve] = []
        for piece in pieces {
            var parameters = [
                CHHapticEventParameter(parameterID: .hapticIntensity, value: piece.intensity),
                CHHapticEventParameter(parameterID: .hapticSharpness, value: piece.sharpness),
            ]
            switch piece.kind {
            case .transient:
                events.append(
                    CHHapticEvent(eventType: .hapticTransient, parameters: parameters, relativeTime: piece.start))
            case .continuous:
                if !piece.sustained {
                    parameters.append(CHHapticEventParameter(parameterID: .sustained, value: 0))
                    parameters.append(CHHapticEventParameter(parameterID: .decayTime, value: piece.decay))
                }
                events.append(
                    CHHapticEvent(
                        eventType: .hapticContinuous, parameters: parameters, relativeTime: piece.start,
                        duration: piece.duration))
            }
            if !piece.intensityRamp.isEmpty {
                curves.append(Self.curve(.hapticIntensityControl, piece.intensityRamp, start: piece.start))
            }
            if !piece.sharpnessRamp.isEmpty {
                curves.append(Self.curve(.hapticSharpnessControl, piece.sharpnessRamp, start: piece.start))
            }
        }
        return try CHHapticPattern(events: events, parameterCurves: curves)
    }

    private static func curve(
        _ parameter: CHHapticDynamicParameter.ID, _ points: [Point], start: Double
    ) -> CHHapticParameterCurve {
        CHHapticParameterCurve(
            parameterID: parameter,
            controlPoints: points.map { .init(relativeTime: $0.time, value: $0.value) },
            relativeTime: start)
    }
}

/// Supplies the Core Haptics engine for an actuator.
nonisolated protocol HapticEngineSource: Sendable {
    func engine(for target: HapticTarget) throws -> CHHapticEngine
}

/// Plays the guest's scores on Core Haptics engines. One engine serves a
/// target, made when it first plays and kept until it is forgotten (`forget`:
/// a game controller that disconnected, or a rumble let go of); the engine is
/// started for a score and stopped when the application leaves the front, and
/// starts again by itself when the system stopped it, a second after a failure
/// at the soonest. A score makes a player for each element that has a shape: a
/// ramp belongs to its own pattern, and an element that starts later is
/// scheduled on the engine's clock. A score replaces what the target played,
/// and every element ends by itself within the duration the guest reported,
/// a tone with an explicit stop besides, so nothing plays on after a missed
/// stop.
nonisolated final class CoreHapticsPlayer: HapticPlayer, @unchecked Sendable {
    /// What the engine of one target holds. The engine's handlers run on its
    /// own queue.
    private nonisolated final class Channel: @unchecked Sendable {
        let engine: CHHapticEngine
        private let log: @Sendable (String) -> Void
        private let lock = NSLock()
        private var running = false
        private var failedAt: ContinuousClock.Instant?
        private var players: [any CHHapticPatternPlayer] = []
        private var tone: (any CHHapticPatternPlayer)?
        /// When the tone ends by itself, on the engine's clock.
        private var toneEnd: TimeInterval = 0

        init(engine: CHHapticEngine, log: @escaping @Sendable (String) -> Void) {
            self.engine = engine
            self.log = log
            // Whatever the reason, the engine is not running: the next score
            // starts it, and what played has ended, so a tone is not there to
            // change. A reset also drops the players, which the engine says
            // must be made again.
            engine.stoppedHandler = { [weak self] _ in
                self?.lock.withLock {
                    self?.running = false
                    self?.players.removeAll()
                    self?.tone = nil
                }
            }
            engine.resetHandler = { [weak self] in
                self?.lock.withLock {
                    self?.running = false
                    self?.players.removeAll()
                    self?.tone = nil
                }
            }
        }

        /// Starts the engine unless it runs. A failure is not tried again for a second.
        func ensureRunning() -> Bool {
            if lock.withLock({ running }) { return true }
            let now = ContinuousClock.now
            if let failed = lock.withLock({ failedAt }), now - failed < .seconds(1) { return false }
            do {
                try engine.start()
                lock.withLock {
                    running = true
                    failedAt = nil
                }
                return true
            } catch {
                lock.withLock { failedAt = now }
                log("the haptic engine would not start: \(error)")
                return false
            }
        }

        func stopEngine() {
            markStopped()
            engine.stop { _ in }
        }

        /// The engine is taken as stopped until it is started again, which
        /// costs nothing if it runs: the system says so only for the stops it
        /// causes itself.
        func markStopped() {
            lock.withLock { running = false }
        }

        func hold(_ player: any CHHapticPatternPlayer, isTone: Bool, endingAt end: TimeInterval) {
            lock.withLock {
                players.append(player)
                if isTone {
                    tone = player
                    toneEnd = end
                }
            }
        }

        /// The tone that plays now: none once it was cancelled, the engine
        /// stopped, or its own end has passed.
        var playingTone: (any CHHapticPatternPlayer)? {
            let held = lock.withLock { (tone, toneEnd) }
            guard let player = held.0, engine.currentTime < held.1 else { return nil }
            return player
        }

        /// Cancels what the target plays.
        func cancelPlayers() {
            let held = lock.withLock { () -> [any CHHapticPatternPlayer] in
                defer {
                    players.removeAll()
                    tone = nil
                }
                return players
            }
            for player in held { try? player.cancel() }
        }
    }

    private let source: any HapticEngineSource
    private let log: @Sendable (String) -> Void
    private let lock = NSLock()
    private var channels: [HapticTarget: Channel] = [:]

    init(source: any HapticEngineSource, log: @escaping @Sendable (String) -> Void) {
        self.source = source
        self.log = log
    }

    private func channel(for target: HapticTarget) -> Channel? {
        lock.withLock {
            if let existing = channels[target] { return existing }
            let engine: CHHapticEngine
            do {
                engine = try source.engine(for: target)
            } catch {
                log("no haptic engine for target \(target.rawValue): \(error)")
                return nil
            }
            let channel = Channel(engine: engine, log: log)
            channels[target] = channel
            return channel
        }
    }

    func play(_ score: HapticScore) -> HapticPlayResult {
        guard let channel = channel(for: score.target) else { return .failed }
        channel.cancelPlayers()
        let shaped = score.events.compactMap { event in HapticShapes.shape(for: event).map { (event, $0) } }
        // A score of delays and effects with no haptic has nothing to feel and
        // nothing wrong.
        guard !shaped.isEmpty else { return .played }
        guard channel.ensureRunning() else { return .failed }
        do {
            for (event, shape) in shaped {
                let player = try channel.engine.makePlayer(with: shape.makePattern())
                let start =
                    event.startMilliseconds == 0
                    ? CHHapticTimeImmediate : channel.engine.currentTime + Double(event.startMilliseconds) / 1000
                try player.start(atTime: start)
                let end = (start == CHHapticTimeImmediate ? channel.engine.currentTime : start) + shape.end
                channel.hold(player, isTone: shape.toneIntensity != nil, endingAt: end)
                if let level = shape.toneIntensity {
                    if level < 1 { try player.sendParameters([Self.intensity(level)], atTime: start) }
                    // The event ends by itself; this ends it again, as the
                    // guest's duration says, if anything held it.
                    try? player.stop(atTime: end)
                }
            }
            return .played
        } catch {
            log("a haptic score could not be played: \(error)")
            channel.cancelPlayers()
            channel.markStopped()
            return .failed
        }
    }

    func setToneIntensity(_ intensity: Float, on target: HapticTarget) -> Bool {
        guard let channel = lock.withLock({ channels[target] }), let tone = channel.playingTone else { return false }
        do {
            try tone.sendParameters([Self.intensity(intensity)], atTime: CHHapticTimeImmediate)
            return true
        } catch {
            return false
        }
    }

    func stop(_ target: HapticTarget) {
        lock.withLock { channels[target] }?.cancelPlayers()
    }

    func forget(_ target: HapticTarget) {
        guard let channel = lock.withLock({ channels.removeValue(forKey: target) }) else { return }
        channel.cancelPlayers()
        channel.stopEngine()
    }

    func stopAll() {
        let all = lock.withLock { Array(channels.values) }
        for channel in all {
            channel.cancelPlayers()
            channel.stopEngine()
        }
    }

    func prepare() {
        guard let channel = channel(for: .device) else { return }
        _ = channel.ensureRunning()
    }

    private static func intensity(_ level: Float) -> CHHapticDynamicParameter {
        CHHapticDynamicParameter(parameterID: .hapticIntensityControl, value: level, relativeTime: 0)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// Does what `AndroidTurnWatch` asks, for one run: one events stream over the run's adb link, one read of the
/// display's rotation when it asks, and the waits between tries. The runner holds no rule of its own; every
/// decision is the watch's, and what the surroundings do is injected, so that a test drives it without a guest.
@MainActor
final class AndroidTurnRunner {
    /// What the runner uses of the world.
    struct Surroundings {
        /// Opens the events stream and holds it until it ends (a throw is an end too). `opened` says adbd took the
        /// command and `line` that a line asked for a read; both may be called from any thread. Cancelling the task
        /// ends the stream.
        var stream:
            @Sendable (_ opened: @escaping @Sendable () -> Void, _ line: @escaping @Sendable () -> Void) async throws ->
                Void
        /// The display's rotation as the guest says it, nil where it says nothing usable.
        var read: @Sendable () async -> Int?
        var sleep: @Sendable (Duration) async throws -> Void = { try await Task.sleep(for: $0) }
    }

    private let surroundings: Surroundings
    private let report: @MainActor (AndroidTurn) -> Void
    private let clock = ContinuousClock()

    private var watch = AndroidTurnWatch()
    private var reported = AndroidTurn.upright
    private var streamTask: Task<Void, Never>?
    private var streamNumber = 0
    private var openedAt: ContinuousClock.Instant?
    private var readTask: Task<Void, Never>?
    private var readNumber = 0
    private var timerTask: Task<Void, Never>?

    /// How many streams the run has opened, and how many reads it has made: what a test counts.
    private(set) var streamsOpened = 0
    private(set) var readsMade = 0
    /// Whether a stream is open or being opened now.
    var streamIsUp: Bool { streamTask != nil }

    init(surroundings: Surroundings, report: @escaping @MainActor (AndroidTurn) -> Void) {
        self.surroundings = surroundings
        self.report = report
    }

    /// What the run wants of the watch now (`AndroidTurnWatch.Wish`).
    func wish(_ wish: AndroidTurnWatch.Wish) {
        apply(.wish(wish))
    }

    /// The run is over: everything stops, and the views are upright.
    func end() {
        apply(.wish(.off))
    }

    private func apply(_ input: AndroidTurnWatch.Input) {
        let effects = watch.handle(input)
        for effect in effects { perform(effect) }
        if watch.turn != reported {
            reported = watch.turn
            report(reported)
        }
    }

    private func perform(_ effect: AndroidTurnWatch.Effect) {
        switch effect {
        case .openStream: openStream()
        case .closeStream: closeStream()
        case .read: read()
        case .startTimer(let delay): startTimer(delay)
        case .cancelTimer:
            timerTask?.cancel()
            timerTask = nil
        }
    }

    private func openStream() {
        streamNumber += 1
        streamsOpened += 1
        let number = streamNumber
        openedAt = nil
        let stream = surroundings.stream
        streamTask = Task { [weak self] in
            do {
                try await stream(
                    { Task { @MainActor in self?.streamOpened(number) } },
                    { Task { @MainActor in self?.lineArrived(number) } })
            } catch {}
            self?.streamEnded(number)
        }
    }

    private func closeStream() {
        // The number moves on, so that what the old stream still says is not heard.
        streamNumber += 1
        streamTask?.cancel()
        streamTask = nil
        readTask?.cancel()
        readTask = nil
        readNumber += 1
        openedAt = nil
    }

    private func streamOpened(_ number: Int) {
        guard number == streamNumber else { return }
        openedAt = clock.now
        apply(.streamOpened)
    }

    private func lineArrived(_ number: Int) {
        guard number == streamNumber else { return }
        apply(.line)
    }

    private func streamEnded(_ number: Int) {
        guard number == streamNumber else { return }
        let lived = openedAt.map { clock.now - $0 } ?? .zero
        streamTask = nil
        openedAt = nil
        apply(.streamEnded(lived: lived))
    }

    private func read() {
        readNumber += 1
        readsMade += 1
        let number = readNumber
        let read = surroundings.read
        readTask = Task { [weak self] in
            let turns = await read()
            guard !Task.isCancelled, let self, number == self.readNumber else { return }
            self.readTask = nil
            self.apply(.readFinished(quarterTurns: turns))
        }
    }

    private func startTimer(_ delay: Duration) {
        timerTask?.cancel()
        let sleep = surroundings.sleep
        timerTask = Task { [weak self] in
            do { try await sleep(delay) } catch { return }
            guard !Task.isCancelled else { return }
            self?.timerTask = nil
            self?.apply(.timerFired)
        }
    }
}

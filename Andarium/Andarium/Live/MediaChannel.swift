// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_BACKGROUND_MODES

import AndariumCore
import Foundation

/// Reads Android's media for the policy and sends the commands iOS gave it,
/// through a `MediaSource`. It reads while Android's sound plays and not
/// otherwise (`MediaReadScheduler`), so a silent guest is never woken for it,
/// and it asks no guest that cannot be asked (`PauseController.guestCanBeAsked`).
///
/// What a source returns reaches the policy as `mediaSessionDidChange`, with
/// the guest run the read began in: a frame of an earlier run is dropped there.
/// A read has `readTimeout`: one that does not answer in time is given up on,
/// its late answer says nothing of the present and is dropped, whether or not
/// the timeout's callback has run when it arrives, and nothing more is asked of
/// a source that has not returned it. Work queued for a run that ended finds
/// the run changed before it reaches the source, and a call that waits for the
/// source's own queue is cancelled with the run (`MediaSource`).
@MainActor
final class MediaChannel {
    /// How long a read may take before the channel stops waiting for it.
    static let readTimeout = 15.0

    private let source: any MediaSource
    private let pause: PauseController
    private let timers: any PauseTimers
    private let now: @MainActor () -> Double
    private var scheduler = MediaReadScheduler()
    private var timer: (any PauseTimerHandle)?
    private var reads: Task<Void, Never>?
    private var readTimer: (any PauseTimerHandle)?
    /// Tells a read that ended from the one that replaced it.
    private var generation = 0
    /// The source's changes on their way to the actor.
    private let notices = MediaChangeNotices()
    private var readID = 0
    /// The reads given up on whose source has not returned yet.
    private var abandoned: Set<Int> = []
    /// The commands whose source has not returned yet, cancelled with their run.
    private var sends: [Int: Task<Void, Never>] = [:]
    private var sendID = 0

    init(
        source: any MediaSource, pause: PauseController, timers: any PauseTimers,
        now: @escaping @MainActor () -> Double = { MonotonicClock.continuousSeconds() }
    ) {
        self.source = source
        self.pause = pause
        self.timers = timers
        self.now = now
        // A source that is told of a change by the guest (the bridge's stream)
        // says so, from any thread, and the channel reads it again at once.
        // One notice waits for the actor at a time, however many changes come
        // meanwhile, and a notice of a run that ended meanwhile is void.
        let notices = notices
        source.observe { [weak self] in
            guard let run = notices.admit() else { return }
            Task { @MainActor [weak self] in
                guard notices.deliver(run) else { return }
                self?.sourceChanged()
            }
        }
    }

    isolated deinit {
        timer?.cancel()
        readTimer?.cancel()
        reads?.cancel()
        for task in sends.values { task.cancel() }
        source.observe {}
        source.reset()
    }

    /// The source has something new to read.
    private func sourceChanged() {
        perform(scheduler.sourceChanged(now: now()))
    }

    /// The output reported something (the policy was told too).
    func audio(_ event: AudioEvent) {
        perform(scheduler.audio(event, now: now()))
    }

    /// Sends `op` to the session of `package`, which the host shows, and reads
    /// the session again once Android has settled.
    func send(_ op: AndroidMediaOp, to package: String) {
        let run = generation
        sendID += 1
        let id = sendID
        sends[id] = Task { [weak self, source] in
            // The run may have ended while this waited its turn: the source
            // is asked only for the run that asked, and a run that ends while
            // the call waits for the source cancels it.
            guard let self, run == generation else { return }
            let result = try? await source.send(op, to: package)
            sends.removeValue(forKey: id)
            guard run == generation else { return }
            if result != nil { perform(scheduler.commandSent()) }
        }
    }

    /// A guest run began or ended: nothing of the last one carries over, and a
    /// stream the source holds ends.
    func reset() {
        generation += 1
        // The calls of the run that ended are cancelled before the source is
        // reset (`MediaSource`): a read that has not yet taken the source's lock
        // sees it, and starts nothing.
        for task in sends.values { task.cancel() }
        sends = [:]
        reads?.cancel()
        reads = nil
        readTimer?.cancel()
        readTimer = nil
        abandoned = []
        perform(scheduler.reset())
        // The source ends its stream, and with it every notice of the run that
        // ended, even one that is raised in the middle of the reset; the
        // notices that are on their way are void only then. The other way
        // round, a notice of the old stream would be counted in the new run.
        source.reset()
        notices.invalidate()
    }

    private func perform(_ action: MediaReadScheduler.Action) {
        switch action {
        case .none:
            break
        case .cancelTimer:
            timer?.cancel()
            timer = nil
        case .arm(let seconds):
            timer?.cancel()
            timer = timers.schedule(after: seconds) { [weak self] in
                guard let self else { return }
                timer = nil
                perform(scheduler.timerFired(now: now()))
            }
        case .read:
            timer?.cancel()
            timer = nil
            read()
        }
    }

    private func read() {
        let run = generation
        readID += 1
        let id = readID
        let started = now()
        // A source that has not returned a read the channel gave up on is not
        // asked again: the read ends at once, and the next comes later.
        guard abandoned.isEmpty else {
            reads = nil
            perform(scheduler.readFinished(now: now()))
            return
        }
        readTimer?.cancel()
        readTimer = timers.schedule(after: Self.readTimeout) { [weak self] in
            guard let self, readID == id, generation == run else { return }
            readTimer = nil
            abandoned.insert(id)
            reads?.cancel()
            reads = nil
            perform(scheduler.readFinished(now: now()))
        }
        reads = Task { [weak self, source] in
            // Whether the run that asked still stands is looked at before the
            // source is, not after it.
            guard let self, run == generation, readID == id, !Task.isCancelled else { return }
            var reading: MediaReading?
            let guestRun = pause.guestRun
            if pause.guestCanBeAsked {
                reading = try? await source.read()
            }
            guard run == generation else { return }
            // A read the channel gave up on: its answer is of a time long past
            // and renews nothing; the source is free again.
            if abandoned.remove(id) != nil { return }
            guard readID == id, !Task.isCancelled else { return }
            readTimer?.cancel()
            readTimer = nil
            // The time the read took is the clock's at receipt: an answer that
            // came after the timeout is of a time past, even when the main
            // actor was busy and the timeout's callback has not run.
            if now() - started > Self.readTimeout { reading = nil }
            if let reading, guestRun == pause.guestRun, case .session(let session) = reading.outcome {
                pause.mediaSessionDidChange(session, uptimeMs: reading.uptimeMs, guestRun: guestRun)
            }
            reads = nil
            perform(scheduler.readFinished(now: now()))
        }
    }
}

#endif

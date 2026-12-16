// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation

/// The host's connection to the fingerprint sensor in the guest, vsock 706:
/// it opens on request, reads the sensor's frames, writes the host's, and says
/// what happened. It decides nothing about when to connect again: the host
/// machine (`BiometricHost`) owns that, and asks with `open()`.
///
/// Nothing blocks: the descriptor is non-blocking, a write the connection
/// cannot take whole is kept (at most two frames' worth) and retried every
/// 20 ms, and no timer runs while the connection is idle. A frame that has
/// started and is not whole after `frameDeadline`, or bytes that cannot be
/// written within `writeDeadline`, end the connection; so
/// does an end of stream, an error or a frame that breaks the format. An end
/// is reported once, and the stream is then closed. `close()` is immediate: no
/// event of the connection it closed is delivered afterwards, and a connection
/// that completes after it is closed on arrival. The opener must bound its
/// wait (the app uses 250 ms). While the guest is paused (`setPaused`) neither
/// deadline runs, and each starts again with its whole time when the guest does.
public final class BiometricStream: @unchecked Sendable {
    public enum Event: Equatable, Sendable {
        /// The connection was made.
        case opened
        /// The attempt failed: the sensor is not there (yet).
        case attemptFailed
        /// An end of stream, an I/O error, a frame or a write that was not whole in time.
        case lost
        /// The sensor sent bytes that break the format.
        case malformed(BiometricProtocol.Failure)
        case frame(BiometricFrame)
    }

    public static let defaultDeadline: DispatchTimeInterval = .seconds(2)
    private static let writeRetry: DispatchTimeInterval = .milliseconds(20)

    private let opener: any GuestStreamOpener
    private let frameDeadline: DispatchTimeInterval
    private let writeDeadline: DispatchTimeInterval
    private let events: @Sendable (Event) -> Void
    private let lock = NSLock()
    private let queue = DispatchQueue(label: "andarium-biometric-stream")
    private var generation: UInt64 = 0
    private var connecting = false
    private var connection: Connection?
    private var paused = false

    /// `events` is called on the stream's own queue, in order.
    public init(
        opener: any GuestStreamOpener, frameDeadline: DispatchTimeInterval = BiometricStream.defaultDeadline,
        writeDeadline: DispatchTimeInterval = BiometricStream.defaultDeadline,
        events: @escaping @Sendable (Event) -> Void
    ) {
        self.opener = opener
        self.frameDeadline = frameDeadline
        self.writeDeadline = writeDeadline
        self.events = events
    }

    deinit { close() }

    /// One attempt to connect. Ignored while connecting or connected.
    public func open() {
        let epoch: UInt64? = lock.withLock {
            guard !connecting, connection == nil else { return nil }
            connecting = true
            generation &+= 1
            return generation
        }
        guard let epoch else { return }
        queue.async { [self] in attempt(epoch: epoch) }
    }

    /// The guest is paused or running again: it cannot send or read while it is paused, so no deadline
    /// counts that time.
    public func setPaused(_ paused: Bool) {
        let current = lock.withLock { () -> Connection? in
            guard self.paused != paused else { return nil }
            self.paused = paused
            return connection
        }
        current?.setPaused(paused)
    }

    /// Ends the connection or the attempt, silently.
    public func close() {
        let ended = lock.withLock { () -> Connection? in
            generation &+= 1
            connecting = false
            defer { connection = nil }
            return connection
        }
        ended?.cancel()
    }

    /// Queues the frame; a frame that cannot be encoded is dropped.
    public func send(_ frame: BiometricFrame) {
        guard let bytes = frame.encoded() else { return }
        let target = lock.withLock { connection }
        guard let target else { return }
        queue.async { target.write(bytes) }
    }

    private func attempt(epoch: UInt64) {
        let current = lock.withLock { connecting && generation == epoch }
        guard current else { return }
        let opened = try? opener.openStream()
        let made = lock.withLock { () -> Connection?? in
            guard connecting, generation == epoch else {
                if let opened { Darwin.close(opened) }
                return nil
            }
            connecting = false
            guard let opened else { return .some(nil) }
            var one: Int32 = 1
            guard setsockopt(opened, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout.size(ofValue: one))) == 0,
                fcntl(opened, F_SETFL, fcntl(opened, F_GETFL) | O_NONBLOCK) == 0
            else {
                Darwin.close(opened)
                return .some(nil)
            }
            let made = Connection(
                descriptor: opened, epoch: epoch, queue: queue, frameDeadline: frameDeadline,
                writeDeadline: writeDeadline, paused: paused, owner: self)
            connection = made
            return .some(made)
        }
        guard let outcome = made else { return }
        guard let connected = outcome else {
            events(.attemptFailed)
            return
        }
        connected.start()
        events(.opened)
    }

    /// Delivers `event` if the connection is still the current one.
    fileprivate func emit(_ event: Event, from epoch: UInt64) {
        let current = lock.withLock { generation == epoch && connection != nil }
        if current { events(event) }
    }

    /// Ends the connection that reported a loss, and reports it once.
    fileprivate func end(_ event: Event, epoch: UInt64) {
        let ended = lock.withLock { () -> Connection? in
            guard generation == epoch, let ended = connection else { return nil }
            generation &+= 1
            connection = nil
            return ended
        }
        guard let ended else { return }
        ended.cancel()
        events(event)
    }

    /// One connection: its descriptor, its readers and its timers, all used on the stream's queue.
    fileprivate final class Connection: @unchecked Sendable {
        private let descriptor: Int32
        private let epoch: UInt64
        private let queue: DispatchQueue
        private let frameDeadline: DispatchTimeInterval
        private let writeDeadline: DispatchTimeInterval
        private weak var owner: BiometricStream?
        private var reader: DispatchSourceRead?
        private var frames = BiometricFrameReader()
        private var frameTimer: DispatchSourceTimer?
        private var writeTimer: DispatchSourceTimer?
        private var retryTimer: DispatchSourceTimer?
        private var outbound: [UInt8] = []
        private var cancelled = false
        private var paused: Bool

        init(
            descriptor: Int32, epoch: UInt64, queue: DispatchQueue, frameDeadline: DispatchTimeInterval,
            writeDeadline: DispatchTimeInterval, paused: Bool, owner: BiometricStream
        ) {
            self.descriptor = descriptor
            self.epoch = epoch
            self.queue = queue
            self.frameDeadline = frameDeadline
            self.writeDeadline = writeDeadline
            self.paused = paused
            self.owner = owner
        }

        func start() {
            let source = DispatchSource.makeReadSource(fileDescriptor: descriptor, queue: queue)
            let descriptor = descriptor
            source.setEventHandler { [self] in read() }
            source.setCancelHandler { Darwin.close(descriptor) }
            reader = source
            source.resume()
        }

        /// May be called from any thread; the timers and the source are cancelled on the queue.
        func cancel() {
            queue.async { [self] in
                guard !cancelled else { return }
                cancelled = true
                for timer in [frameTimer, writeTimer, retryTimer] { timer?.cancel() }
                frameTimer = nil
                writeTimer = nil
                retryTimer = nil
                reader?.cancel()
                reader = nil
            }
        }

        /// The deadlines stop with the guest and start again, whole, when it runs.
        func setPaused(_ paused: Bool) {
            queue.async { [self] in
                guard !cancelled, self.paused != paused else { return }
                self.paused = paused
                if paused {
                    for timer in [frameTimer, writeTimer, retryTimer] { timer?.cancel() }
                    frameTimer = nil
                    writeTimer = nil
                    retryTimer = nil
                } else {
                    if frames.pendingByteCount > 0 {
                        frameTimer = makeTimer(after: frameDeadline) { [self] in lost(.lost) }
                    }
                    flush()
                }
            }
        }

        private func lost(_ event: Event) { owner?.end(event, epoch: epoch) }

        private func read() {
            guard !cancelled else { return }
            var buffer = [UInt8](repeating: 0, count: 64 * 1024)
            let count = recv(descriptor, &buffer, buffer.count, MSG_DONTWAIT)
            if count < 0, errno == EAGAIN || errno == EINTR { return }
            guard count > 0 else {
                lost(.lost)
                return
            }
            let output = frames.feed(buffer.prefix(count))
            for frame in output.frames { owner?.emit(.frame(frame), from: epoch) }
            if let failure = output.failure {
                lost(.malformed(failure))
                return
            }
            // A frame that has begun must finish, and each frame has its own time: a read that
            // finishes frames and starts another gives the new one a fresh deadline.
            if !output.frames.isEmpty {
                frameTimer?.cancel()
                frameTimer = nil
            }
            if frames.pendingByteCount == 0 {
                frameTimer?.cancel()
                frameTimer = nil
            } else if frameTimer == nil, !paused {
                frameTimer = makeTimer(after: frameDeadline) { [self] in lost(.lost) }
            }
        }

        func write(_ bytes: [UInt8]) {
            guard !cancelled else { return }
            if outbound.count + bytes.count > 2 * (BiometricProtocol.headerSize + BiometricProtocol.maximumPayload) {
                lost(.lost)
                return
            }
            outbound.append(contentsOf: bytes)
            flush()
        }

        private func flush() {
            while !outbound.isEmpty {
                let sent = outbound.withUnsafeBytes { Darwin.send(descriptor, $0.baseAddress, $0.count, MSG_DONTWAIT) }
                if sent > 0 {
                    outbound.removeFirst(sent)
                } else if sent < 0, errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR {
                    break
                } else {
                    lost(.lost)
                    return
                }
            }
            if outbound.isEmpty {
                writeTimer?.cancel()
                writeTimer = nil
                retryTimer?.cancel()
                retryTimer = nil
                return
            }
            // Bytes that stay unwritten end the connection. The retry runs only while some are.
            guard !paused else { return }
            if writeTimer == nil { writeTimer = makeTimer(after: writeDeadline) { [self] in lost(.lost) } }
            if retryTimer == nil {
                retryTimer = makeTimer(after: BiometricStream.writeRetry, repeating: BiometricStream.writeRetry) {
                    [self] in
                    guard !cancelled else { return }
                    flush()
                }
            }
        }

        private func makeTimer(
            after delay: DispatchTimeInterval, repeating interval: DispatchTimeInterval = .never,
            _ handler: @escaping () -> Void
        ) -> DispatchSourceTimer {
            let timer = DispatchSource.makeTimerSource(queue: queue)
            timer.schedule(deadline: .now() + delay, repeating: interval)
            timer.setEventHandler(handler: handler)
            timer.resume()
            return timer
        }
    }
}

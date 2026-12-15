// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Darwin
import Foundation

nonisolated struct SpeechConnector: GuestStreamOpener {
    private let connect: @Sendable (UInt32, UInt32) -> Int32

    init(connect: @escaping @Sendable (UInt32, UInt32) -> Int32 = { port, timeout in
        kernarium_runtime_loader_connect_vsock(port, timeout)
    }) {
        self.connect = connect
    }

    func openStream() throws -> Int32 {
        let descriptor = connect(SpeechProtocol.port, 250)
        guard descriptor >= 0 else { throw POSIXError(POSIXErrorCode(rawValue: -descriptor) ?? .EIO) }
        return descriptor
    }
}

/// One socket, with all I/O and its owner on the main actor. The opener's
/// bounded wait runs off the actor. Closing invalidates even an in-flight open.
@MainActor
final class SpeechStream {
    enum Event {
        case opened, attemptFailed, lost
        case frame(Data)
    }

    private static let maximumPendingWrite = 64 * 1024
    private let opener: any GuestStreamOpener
    private let event: (Event) -> Void
    private var reader: DispatchSourceRead?
    private var descriptor: Int32 = -1
    private var generation = 0
    private var opening = false
    private var paused = false
    private var readingPaused = false
    private var readerIsSuspended: Bool { paused || readingPaused }
    private var incoming = Data()
    private var expected: Int?
    private var outgoing = Data()
    private var writeOffset = 0
    private var frameDue: TimeInterval?
    private var writeDue: TimeInterval?
    private var frameTimer: DispatchSourceTimer?
    private var writeTimer: DispatchSourceTimer?

    init(opener: any GuestStreamOpener, event: @escaping (Event) -> Void) {
        self.opener = opener
        self.event = event
    }

    isolated deinit { close() }

    func open() {
        guard !opening, descriptor == -1 else { return }
        opening = true
        let attempt = generation
        let opener = opener
        Task.detached { [weak self] in
            let opened = try? opener.openStream()
            await MainActor.run { [weak self] in
                guard let self else {
                    if let opened { Darwin.close(opened) }
                    return
                }
                self.didOpen(opened, attempt: attempt)
            }
        }
    }

    func close() {
        generation += 1
        opening = false
        if let reader {
            Darwin.shutdown(descriptor, SHUT_RDWR)
            if readerIsSuspended { reader.resume() }
            reader.cancel()
        }
        reader = nil
        descriptor = -1
        incoming.removeAll()
        expected = nil
        outgoing.removeAll()
        writeOffset = 0
        clearFrameDeadline()
        clearWriteDeadline()
    }

    func setPaused(_ paused: Bool) {
        guard paused != self.paused else { return }
        let wasSuspended = readerIsSuspended
        self.paused = paused
        updateReader(wasSuspended: wasSuspended)
        if paused {
            clearWriteDeadline()
        } else {
            flush()
        }
    }

    func setReadingPaused(_ paused: Bool) {
        let wasSuspended = readerIsSuspended
        readingPaused = paused
        updateReader(wasSuspended: wasSuspended)
    }

    private func updateReader(wasSuspended: Bool) {
        guard wasSuspended != readerIsSuspended else { return }
        if readerIsSuspended {
            reader?.suspend()
            clearFrameDeadline()
        } else {
            reader?.resume()
            if !incoming.isEmpty { startFrameDeadline() }
        }
    }

    func send(_ data: Data) {
        guard descriptor >= 0 else { return }
        guard outgoing.count - writeOffset + data.count <= Self.maximumPendingWrite else { lost(); return }
        if writeOffset > 0 {
            outgoing.removeFirst(writeOffset)
            writeOffset = 0
        }
        outgoing.append(data)
        flush()
    }

    private func didOpen(_ opened: Int32?, attempt: Int) {
        guard opening, generation == attempt else {
            if let opened { Darwin.close(opened) }
            return
        }
        opening = false
        guard let opened else { event(.attemptFailed); return }
        var one: Int32 = 1
        let flags = fcntl(opened, F_GETFL)
        guard flags >= 0, fcntl(opened, F_SETFL, flags | O_NONBLOCK) == 0,
              setsockopt(opened, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size)) == 0
        else {
            Darwin.close(opened)
            event(.attemptFailed)
            return
        }
        descriptor = opened
        let source = DispatchSource.makeReadSource(fileDescriptor: opened, queue: .main)
        source.setEventHandler { [weak self] in
            MainActor.assumeIsolated {
                guard let self, self.generation == attempt else { return }
                self.read()
            }
        }
        source.setCancelHandler { Darwin.close(opened) }
        reader = source
        source.activate()
        if readerIsSuspended { source.suspend() }
        event(.opened)
    }

    private func read() {
        guard descriptor >= 0, !readerIsSuspended else { return }
        if let frameDue, now >= frameDue { lost(); return }
        let remaining = (expected ?? SpeechProtocol.headerSize) - incoming.count
        var bytes = [UInt8](repeating: 0, count: min(remaining, 4096))
        let count = bytes.withUnsafeMutableBytes {
            Darwin.recv(descriptor, $0.baseAddress, $0.count, MSG_DONTWAIT)
        }
        if count < 0, errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR { return }
        guard count > 0 else { lost(); return }
        if incoming.isEmpty { startFrameDeadline() }
        incoming.append(contentsOf: bytes.prefix(count))
        if expected == nil, incoming.count == SpeechProtocol.headerSize {
            guard let size = try? SpeechProtocol.frameSize(incoming) else { lost(); return }
            expected = size
        }
        if incoming.count == expected {
            let data = incoming
            incoming = Data()
            expected = nil
            clearFrameDeadline()
            event(.frame(data))
        }
    }

    private func flush() {
        guard descriptor >= 0, !paused else { return }
        if let writeDue, now >= writeDue { lost(); return }
        while writeOffset < outgoing.count {
            let count = outgoing.withUnsafeBytes {
                Darwin.send(descriptor, $0.baseAddress?.advanced(by: writeOffset),
                            $0.count - writeOffset, MSG_DONTWAIT)
            }
            if count > 0 {
                writeOffset += count
            } else if count < 0, errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR {
                startWriteDeadline()
                return
            } else {
                lost()
                return
            }
        }
        outgoing.removeAll(keepingCapacity: true)
        writeOffset = 0
        clearWriteDeadline()
    }

    private var now: TimeInterval { SpeechClock.now() }

    private func startFrameDeadline() {
        frameDue = now + SpeechProtocol.frameDeadline
        frameTimer = timer(delay: .seconds(2)) { [weak self] in self?.lost() }
    }

    private func startWriteDeadline() {
        guard writeTimer == nil else { return }
        writeDue = now + SpeechProtocol.frameDeadline
        writeTimer = timer(delay: .milliseconds(20), repeating: .milliseconds(20)) { [weak self] in
            self?.flush()
        }
    }

    private func clearFrameDeadline() {
        frameTimer?.cancel()
        frameTimer = nil
        frameDue = nil
    }

    private func clearWriteDeadline() {
        writeTimer?.cancel()
        writeTimer = nil
        writeDue = nil
    }

    private func timer(delay: DispatchTimeInterval, repeating: DispatchTimeInterval = .never,
                       action: @escaping @MainActor () -> Void) -> DispatchSourceTimer {
        let source = DispatchSource.makeTimerSource(queue: .main)
        source.schedule(deadline: .now() + delay, repeating: repeating)
        source.setEventHandler { MainActor.assumeIsolated { action() } }
        source.activate()
        return source
    }

    private func lost() {
        close()
        event(.lost)
    }
}

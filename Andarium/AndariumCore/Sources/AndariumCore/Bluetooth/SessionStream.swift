// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Dispatch
import Foundation

/// The connected socket the session holds to the guest's HAL: a read source, a write source made when a write would
/// block, and the descriptor, which is closed only after both sources are cancelled (a source still registered for a
/// closed descriptor could remove the registration of the next descriptor of that number). Everything runs on the
/// session's queue.
final class BluetoothSessionStream {
    enum ReadResult {
        case bytes([UInt8])
        case wouldBlock
        case endOfStream
        case failed(Int32)
    }

    enum SendResult {
        case sent(Int)
        case wouldBlock
        case failed(Int32)
    }

    private enum WriteState {
        case none, waiting, suspended
    }

    let descriptor: Int32
    private let queue: DispatchQueue
    private let readSource: DispatchSourceRead
    private var writeSource: DispatchSourceWrite?
    private var writeState = WriteState.none
    private var onWritable: (() -> Void)?
    private var buffer = [UInt8](repeating: 0, count: BluetoothLimits.streamReadBuffer)
    private var closed = false
    private var sourcesToCancel = 1

    /// Makes the descriptor non-blocking and not raising SIGPIPE. Nil if it cannot be (the descriptor is not closed).
    init?(descriptor: Int32, queue: DispatchQueue, onReadable: @escaping () -> Void, onWritable: @escaping () -> Void) {
        var one: Int32 = 1
        guard setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout.size(ofValue: one))) == 0,
            fcntl(descriptor, F_SETFL, fcntl(descriptor, F_GETFL) | O_NONBLOCK) == 0
        else { return nil }
        self.descriptor = descriptor
        self.queue = queue
        self.onWritable = onWritable
        readSource = DispatchSource.makeReadSource(fileDescriptor: descriptor, queue: queue)
        readSource.setEventHandler(handler: onReadable)
        readSource.setCancelHandler { [self] in sourceCancelled() }
        readSource.resume()
    }

    /// At most `BluetoothLimits.streamReadBuffer` bytes.
    func read() -> ReadResult {
        guard !closed else { return .endOfStream }
        while true {
            let count = buffer.withUnsafeMutableBytes { Darwin.read(descriptor, $0.baseAddress, $0.count) }
            if count > 0 { return .bytes(Array(buffer[0..<count])) }
            if count == 0 { return .endOfStream }
            switch errno {
            case EINTR: continue
            case EAGAIN: return .wouldBlock
            default: return .failed(errno)
            }
        }
    }

    func send(_ bytes: [UInt8]) -> SendResult {
        guard !closed else { return .failed(EBADF) }
        while true {
            let count = bytes.withUnsafeBytes { Darwin.write(descriptor, $0.baseAddress, $0.count) }
            if count > 0 { return .sent(count) }
            if count == 0 { return .wouldBlock }
            switch errno {
            case EINTR: continue
            case EAGAIN: return .wouldBlock
            default: return .failed(errno)
            }
        }
    }

    /// Whether a write that would block is waiting for the socket to take bytes.
    var waitingToWrite: Bool { writeState == .waiting }

    /// The write source calls back once, when the socket takes bytes.
    func waitToWrite() {
        guard !closed, writeState != .waiting else { return }
        if let writeSource {
            writeState = .waiting
            writeSource.resume()
            return
        }
        let source = DispatchSource.makeWriteSource(fileDescriptor: descriptor, queue: queue)
        source.setEventHandler { [self] in
            guard writeState == .waiting else { return }
            writeState = .suspended
            source.suspend()
            onWritable?()
        }
        source.setCancelHandler { [self] in sourceCancelled() }
        sourcesToCancel += 1
        writeSource = source
        writeState = .waiting
        source.resume()
    }

    /// Cancels the sources; the descriptor closes when both have stopped.
    func close() {
        guard !closed else { return }
        closed = true
        onWritable = nil
        readSource.cancel()
        if let writeSource {
            // A suspended source is resumed before it is cancelled, or its cancellation never completes.
            if writeState == .suspended { writeSource.resume() }
            writeState = .none
            writeSource.cancel()
        }
    }

    private func sourceCancelled() {
        sourcesToCancel -= 1
        if sourcesToCancel == 0 { Darwin.close(descriptor) }
    }
}

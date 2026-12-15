// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation

/// Which local interfaces the ADB listener binds to.
public enum AdbBindScope: Equatable, Hashable, Sendable, CaseIterable {
    /// Bind to `127.0.0.1` only (USB tunnels such as `iproxy` and on-device apps).
    case loopbackOnly
    /// Bind to `0.0.0.0` (every IPv4 interface on the local network).
    case allInterfaces
}

/// ADB over the network: a listener on the device's network addresses, or on
/// the loopback address alone (`setBindScope`), whose every accepted
/// connection is joined to a fresh stream to the guest's adbd.
///
/// Without a signer, as in a normal session, the bridge copies bytes both ways
/// and understands none of them, so the guest's adbd does the authentication,
/// and a client whose key the guest does not know gets the guest's own prompt.
/// With one (`setGuestSigner`), as in Recovery, which shows no prompt, it
/// completes the handshake with the guest first, reading whole ADB messages of
/// at most `AdbWire.maxData` bytes of payload and answering the guest's
/// challenge with that key, and copies bytes from then on. It asks no client
/// who it is, so whatever reaches the listener is served; the scope chooses
/// what can reach it.
///
/// Every connection has two threads, one for each direction. A thread waits
/// until its source can be read, reads one block, and writes it, waiting
/// until the sink can take the rest. A slow side therefore holds back its
/// sender through the socket buffers (TCP's window; the vsock device's
/// credit), and, while copying, nothing is buffered beyond one 64 KiB block
/// per direction.
/// Every wait also watches a pipe of the connection's own, which is how a
/// stop or a failure ends both threads at once: on Darwin, `shutdown` does
/// nothing to a TCP socket whose peer has already closed its end, so it
/// cannot be what wakes a thread blocked in a write. When one side ends, the
/// end passes on as a half close, and the connection goes when both
/// directions are done. A client that vanishes is found by TCP keepalive.
///
/// Every peer is served alike, wherever it connects from: a computer on the
/// network, and a process of the device itself, another application or, for
/// the iPad build on a Mac, the Mac's own adb, reaching the listener through
/// 127.0.0.1 or the device's own address. The listener is IPv4 only, so `::1`
/// is not served.
public final class AdbNetworkBridge: @unchecked Sendable {
    public static let defaultPort: UInt16 = 5555
    /// The most clients connected at once. The runtime allows 32 open
    /// streams to the guest in all; the rest are for the app's own use.
    public static let defaultMaxPeers = 8

    private let port: UInt16
    private let maxPeers: Int
    private let opener: any GuestStreamOpener
    private let listenerEnded: (@Sendable () -> Void)?
    private let acceptConnection: @Sendable (Int32) -> Int32
    private let reopenDelay: TimeInterval
    /// Runs on the loop's thread once its listener is closed and before the
    /// wake pipe is retired, which is where a stop can still write to it; a
    /// test holds the thread there.
    private let beforeRetiring: (@Sendable (_ wakeReader: Int32) -> Void)?

    /// After a listener that never accepted anyone ended, the next ones are
    /// opened at most this many times, `reopenDelay` apart. Then the bridge
    /// says why it cannot listen, instead of opening listeners for ever.
    static let pacedReopens = 3
    static let defaultReopenDelay: TimeInterval = 1

    /// Time limit for one host-key handshake step when Recovery authenticates
    /// incoming adb peers with Andarium's key.
    private static let handshakeTimeoutMilliseconds: Int32 = 15_000

    /// Guards the state below. A report that waits its turn waits on it, and
    /// every change of the listener or a stop wakes that wait.
    private let lock = NSCondition()
    private var running = false
    /// When set (in Recovery), the bridge performs the initial CNXN/AUTH
    /// exchange with the guest using Andarium's key before forwarding bytes
    /// between the peer and the guest.
    private var guestSigner: (any AdbSigner)?
    /// Which interfaces new listeners bind to (`127.0.0.1` vs `0.0.0.0`).
    private var bindScope: AdbBindScope = .allInterfaces
    /// The accept loop of the current listener is alive. It ends on its own
    /// when the listener fails (iOS can end a listening socket while the
    /// application is suspended), and `start()` then opens it again.
    private var listening = false
    /// Names the current accept loop, so that a loop that ended long ago
    /// cannot mark a newer one as ended.
    private var generation = 0
    private var boundAddressValue: UInt32 = INADDR_ANY
    private var boundPort: UInt16 = 0
    /// The write end of the current loop's wake pipe. While it is open the
    /// loop's read end is too: both are closed in one locked section.
    private var wakeWriter: Int32 = -1
    /// Listeners in a row that ended on their own without accepting anyone,
    /// and why the last one ended.
    private var futileListeners = 0
    private var lastFailure: Int32 = EIO
    /// The loss of the current listener is waiting out its pause before it
    /// is reported; the bridge still counts as listening meanwhile.
    private var reportPending = false
    private var links: [ObjectIdentifier: Link] = [:]
    private var acceptFinished: DispatchSemaphore?
    /// Threads alive, for `waitUntilIdle`.
    private let threadsIdle = NSCondition()
    private var threads = 0

    /// `port` 0 asks for any free port, which tests use. `onListenerEnded`
    /// runs, on a thread of the bridge, when the listener fails on its own;
    /// the connections already made go on, and `start()` opens a new listener
    /// on the same port. It does not run for `stop()`.
    public convenience init(
        port: UInt16 = AdbNetworkBridge.defaultPort, maxPeers: Int = AdbNetworkBridge.defaultMaxPeers,
        opener: any GuestStreamOpener, onListenerEnded: (@Sendable () -> Void)? = nil
    ) {
        self.init(
            port: port, maxPeers: maxPeers, opener: opener, onListenerEnded: onListenerEnded,
            acceptConnection: { Darwin.accept($0, nil, nil) })
    }

    /// `acceptConnection` takes the next connection off the listener, as
    /// `accept(2)` does; a test makes it fail the way a listener does when the
    /// system has ended it, which no call from outside can do on Darwin.
    /// `reopenDelay` and `beforeRetiring` are for tests as well.
    init(
        port: UInt16, maxPeers: Int, opener: any GuestStreamOpener, onListenerEnded: (@Sendable () -> Void)?,
        acceptConnection: @escaping @Sendable (Int32) -> Int32,
        reopenDelay: TimeInterval = AdbNetworkBridge.defaultReopenDelay,
        beforeRetiring: (@Sendable (_ wakeReader: Int32) -> Void)? = nil
    ) {
        self.port = port
        self.maxPeers = maxPeers
        self.opener = opener
        self.listenerEnded = onListenerEnded
        self.acceptConnection = acceptConnection
        self.reopenDelay = reopenDelay
        self.beforeRetiring = beforeRetiring
    }

    /// The number of clients connected now.
    public var peerCount: Int { lock.withLock { links.count } }

    public var isRunning: Bool { lock.withLock { running } }

    /// Configures whether accepted connections authenticate to the guest with
    /// `signer` during the initial ADB handshake (used in Recovery, where
    /// there is no on-screen prompt and `/data` is unmounted), or nil for raw
    /// byte pass-through.
    public func setGuestSigner(_ signer: (any AdbSigner)?) {
        lock.withLock { guestSigner = signer }
    }

    /// Configures whether future listeners bind only to `127.0.0.1` or to every
    /// IPv4 interface (`0.0.0.0`).
    public func setBindScope(_ scope: AdbBindScope) {
        lock.withLock { bindScope = scope }
    }

    /// The IPv4 address (in host byte order) that the current listener bound to.
    var boundAddress: UInt32 { lock.withLock { boundAddressValue } }

    /// The listener is open: started, not stopped, and not ended by a
    /// failure of its own. A listener that failed before accepting anyone
    /// still counts while its loss waits out the pause (`reopenDelay`) before
    /// it is reported: what reopens a lost listener (the application becoming
    /// active) must not do it before the report, which paces the reopens.
    public var isListening: Bool { lock.withLock { running && (listening || reportPending) } }

    /// Binds the listener as `setBindScope` chose (every IPv4 address unless it
    /// chose the loopback one) and starts accepting. Returns
    /// the port bound. Throws `AdbError.io(EADDRINUSE)` when another
    /// listener holds the port. Starting a listening bridge changes nothing;
    /// starting one whose listener ended on its own opens a new listener on
    /// the port it had and keeps the connections already made, unless
    /// listeners have ended that many times in a row without accepting
    /// anyone: then it throws the error the last one ended with.
    @discardableResult
    public func start() throws -> UInt16 {
        try lock.withLock { () throws -> UInt16 in
            if running && listening { return boundPort }
            if !running {
                futileListeners = 0
                lastFailure = EIO
            } else if futileListeners > Self.pacedReopens {
                throw AdbError.io(lastFailure)
            }
            let listener = try Self.makeListener(port: running ? boundPort : port, scope: bindScope)
            var pipeEnds: [Int32] = [-1, -1]
            guard pipe(&pipeEnds) == 0 else {
                let code = errno
                Darwin.close(listener)
                throw AdbError.io(code)
            }
            let wakeReader = pipeEnds[0]
            // A stop writes under the lock, and must neither wait nor raise
            // SIGPIPE, whatever the process does with that signal.
            _ = fcntl(pipeEnds[1], F_SETFL, fcntl(pipeEnds[1], F_GETFL) | O_NONBLOCK)
            _ = fcntl(pipeEnds[1], F_SETNOSIGPIPE, 1)
            let endpoint: (address: UInt32, port: UInt16)
            do {
                endpoint = try Self.localEndpoint(of: listener)
            } catch {
                Darwin.close(listener)
                Darwin.close(wakeReader)
                Darwin.close(pipeEnds[1])
                throw error
            }
            running = true
            listening = true
            // A report still waiting for the listener this one replaces is
            // not wanted any more.
            reportPending = false
            lock.broadcast()
            boundAddressValue = endpoint.address
            boundPort = endpoint.port
            wakeWriter = pipeEnds[1]
            generation += 1
            let mine = generation
            let finished = DispatchSemaphore(value: 0)
            acceptFinished = finished
            spawn(name: "andarium-adb-listener") { [self] in
                let outcome = acceptLoop(listener: listener, wake: wakeReader)
                Darwin.close(listener)
                beforeRetiring?(wakeReader)
                listenerReturned(generation: mine, wakeReader: wakeReader, outcome: outcome)
                finished.signal()
            }
            return endpoint.port
        }
    }

    /// Stops accepting, ends every connection, and returns once the port is
    /// free again. Stopping a stopped bridge changes nothing.
    public func stop() {
        let taken: (links: [Link], finished: DispatchSemaphore?)? = lock.withLock {
            guard running else { return nil }
            running = false
            listening = false
            // A loop that ended by itself has retired the pipe already. One
            // that has not still holds the read end, which it closes only
            // under this lock after the write end is gone, so this write
            // always has a reader.
            if wakeWriter >= 0 {
                var byte: UInt8 = 1
                _ = Darwin.write(wakeWriter, &byte, 1)
                Darwin.close(wakeWriter)
                wakeWriter = -1
            }
            // A report that is waiting its turn is not wanted any more.
            reportPending = false
            lock.broadcast()
            let finished = acceptFinished
            acceptFinished = nil
            return (Array(links.values), finished)
        }
        guard let taken else { return }
        for link in taken.links { link.abort() }
        _ = taken.finished?.wait(timeout: .now() + 2)
    }

    /// Waits until every thread of the bridge has ended; false when `timeout`
    /// passed first. For tests, and for a caller that must be sure nothing
    /// still touches a descriptor.
    public func waitUntilIdle(timeout: Duration) -> Bool {
        let deadline = Date().addingTimeInterval(
            Double(timeout.components.seconds) + Double(timeout.components.attoseconds) / 1e18)
        threadsIdle.lock()
        defer { threadsIdle.unlock() }
        while threads > 0 {
            if !threadsIdle.wait(until: deadline) { return threads == 0 }
        }
        return true
    }

    // MARK: Listener

    private static func makeListener(port: UInt16, scope: AdbBindScope) throws -> Int32 {
        let fd = socket(AF_INET, SOCK_STREAM, 0)
        guard fd >= 0 else { throw AdbError.io(errno) }
        var on: Int32 = 1
        _ = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, socklen_t(MemoryLayout<Int32>.size))
        _ = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
        var address = sockaddr_in()
        address.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        address.sin_family = sa_family_t(AF_INET)
        address.sin_port = port.bigEndian
        let hostAddress = scope == .loopbackOnly ? INADDR_LOOPBACK : INADDR_ANY
        address.sin_addr = in_addr(s_addr: hostAddress.bigEndian)
        let bound = withUnsafePointer(to: &address) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) {
                Darwin.bind(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bound == 0, listen(fd, 8) == 0 else {
            let code = errno
            Darwin.close(fd)
            throw AdbError.io(code)
        }
        // Polled before every accept; a connection reset in between must not
        // block the loop.
        _ = fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK)
        return fd
    }

    private static func localEndpoint(of fd: Int32) throws -> (address: UInt32, port: UInt16) {
        var address = sockaddr_in()
        var length = socklen_t(MemoryLayout<sockaddr_in>.size)
        let result = withUnsafeMutablePointer(to: &address) { pointer in
            pointer.withMemoryRebound(to: sockaddr.self, capacity: 1) { getsockname(fd, $0, &length) }
        }
        guard result == 0 else { throw AdbError.io(errno) }
        return (UInt32(bigEndian: address.sin_addr.s_addr), UInt16(bigEndian: address.sin_port))
    }

    /// How an accept loop ended: whether it took any connection, and the
    /// error that ended it (0 for the wake pipe's byte, which is a stop).
    private struct LoopOutcome {
        var accepted = false
        var failure: Int32 = 0
    }

    /// The accept loop of `generation` has returned and closed the listener.
    /// The loop's end of the wake pipe goes in the same locked section that
    /// retires the stop's end of it, so a stop never writes to a pipe nobody
    /// reads. For a stop, or a loop that a restart replaced, nothing is left
    /// to say; otherwise the listener failed on its own: the bridge is not
    /// listening any more, and whoever asked for a listener is told. A
    /// listener that never accepted anyone is told after `reopenDelay`, so a
    /// listener that fails at once is not opened again at once, over and over.
    private func listenerReturned(generation ended: Int, wakeReader: Int32, outcome: LoopOutcome) {
        let wanted: Bool = lock.withLock {
            Darwin.close(wakeReader)
            guard running, ended == generation else { return false }
            listening = false
            if wakeWriter >= 0 {
                Darwin.close(wakeWriter)
                wakeWriter = -1
            }
            futileListeners = outcome.accepted ? 0 : futileListeners + 1
            lastFailure = outcome.failure
            guard futileListeners > 0, futileListeners <= Self.pacedReopens else { return true }
            // The wait ends at its time, or when the state it waits on is no
            // longer this listener's: a stop, or a listener that replaced it.
            reportPending = true
            let deadline = Date(timeIntervalSinceNow: reopenDelay)
            while running, ended == generation, !listening {
                if !lock.wait(until: deadline) { break }
            }
            guard running, ended == generation, !listening else { return false }
            reportPending = false
            return true
        }
        if wanted { listenerEnded?() }
    }

    private func acceptLoop(listener: Int32, wake: Int32) -> LoopOutcome {
        var outcome = LoopOutcome()
        var fds = [
            pollfd(fd: listener, events: Int16(POLLIN), revents: 0),
            pollfd(fd: wake, events: Int16(POLLIN), revents: 0),
        ]
        while true {
            let ready = poll(&fds, 2, -1)
            if ready < 0 {
                if errno == EINTR { continue }
                outcome.failure = errno
                return outcome
            }
            if fds[1].revents != 0 { return outcome }
            guard fds[0].revents & Int16(POLLIN) != 0 else {
                // An error on the listener itself ends the loop; nothing else
                // would clear it.
                if fds[0].revents != 0 {
                    outcome.failure = EIO
                    return outcome
                }
                continue
            }
            let peer = acceptConnection(listener)
            if peer < 0 {
                let code = errno
                switch code {
                case EINTR, EAGAIN, ECONNABORTED, EPROTO:
                    continue
                case EMFILE, ENFILE, ENOBUFS, ENOMEM:
                    // Out of descriptors: wait for some to be freed.
                    usleep(50_000)
                    continue
                default:
                    outcome.failure = code
                    return outcome
                }
            }
            outcome.accepted = true
            admit(peer)
        }
    }

    // MARK: Connections

    private func admit(_ peer: Int32) {
        Self.configure(peer: peer)
        guard let link = Link(peer: peer) else {
            Darwin.close(peer)
            return
        }
        let admitted = lock.withLock { () -> Bool in
            guard running, links.count < maxPeers else { return false }
            links[ObjectIdentifier(link)] = link
            return true
        }
        guard admitted else {
            link.closeDescriptors()
            return
        }
        spawn(name: "andarium-adb-peer") { [self] in serve(link) }
    }

    private static func configure(peer: Int32) {
        Link.makeNonBlocking(peer)
        var on: Int32 = 1
        let size = socklen_t(MemoryLayout<Int32>.size)
        _ = setsockopt(peer, SOL_SOCKET, SO_NOSIGPIPE, &on, size)
        _ = setsockopt(peer, IPPROTO_TCP, TCP_NODELAY, &on, size)
        // A client that went away without a word is found in about a minute.
        _ = setsockopt(peer, SOL_SOCKET, SO_KEEPALIVE, &on, size)
        var idle: Int32 = 30
        var interval: Int32 = 10
        var count: Int32 = 3
        _ = setsockopt(peer, IPPROTO_TCP, TCP_KEEPALIVE, &idle, size)
        _ = setsockopt(peer, IPPROTO_TCP, TCP_KEEPINTVL, &interval, size)
        _ = setsockopt(peer, IPPROTO_TCP, TCP_KEEPCNT, &count, size)
    }

    /// One client's connection, on its own thread: open the guest's stream,
    /// then carry bytes from the client to the guest here and from the guest
    /// to the client on another.
    private func serve(_ link: Link) {
        let guest: Int32
        do {
            guest = try opener.openStream()
        } catch {
            finish(link, closing: nil)
            return
        }
        var on: Int32 = 1
        _ = setsockopt(guest, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
        Link.makeNonBlocking(guest)
        guard link.attach(guest: guest) else {
            // Stopped while the stream was opening.
            finish(link, closing: guest)
            return
        }
        if let signer = lock.withLock({ guestSigner }) {
            guard Self.authenticateGuest(peer: link.peer, guest: guest, signer: signer, link: link) else {
                link.abort()
                finish(link, closing: nil)
                return
            }
        }
        guard link.beginPumping() else {
            finish(link, closing: nil)
            return
        }
        spawn(name: "andarium-adb-guest") { [self] in
            pump(from: guest, to: link.peer, link: link)
            if link.pumpEnded() { finish(link, closing: nil) }
        }
        pump(from: link.peer, to: guest, link: link)
        if link.pumpEnded() { finish(link, closing: nil) }
    }

    private static func authenticateGuest(
        peer: Int32, guest: Int32, signer: any AdbSigner, link: Link
    ) -> Bool {
        guard let peerConnect = readMessage(from: peer, link: link),
              peerConnect.command == AdbWire.cnxn,
              writeAll(peerConnect.encoded(includingChecksum: true), to: guest, link: link)
        else { return false }

        guard let reply = readMessage(from: guest, link: link) else { return false }
        switch reply.command {
        case AdbWire.cnxn:
            // minadbd in sideload mode answers CNXN directly without AUTH.
            return writeAll(reply.encoded(includingChecksum: true), to: peer, link: link)
        case AdbWire.auth where reply.arg0 == AdbWire.authToken:
            guard let signature = try? signer.sign(token: reply.payload) else { return false }
            let authReply = AdbMessage(command: AdbWire.auth, arg0: AdbWire.authSignature, payload: signature)
            guard writeAll(authReply.encoded(includingChecksum: true), to: guest, link: link),
                  let connected = readMessage(from: guest, link: link),
                  connected.command == AdbWire.cnxn
            else { return false }
            return writeAll(connected.encoded(includingChecksum: true), to: peer, link: link)
        default:
            return false
        }
    }

    private static func readMessage(from fd: Int32, link: Link) -> AdbMessage? {
        guard let headerBytes = readExactly(AdbWire.headerSize, from: fd, link: link),
              let header = try? AdbMessage.Header(headerBytes)
        else { return nil }
        let payload: Data
        if header.length > 0 {
            guard let body = readExactly(header.length, from: fd, link: link) else { return nil }
            payload = body
        } else {
            payload = Data()
        }
        return AdbMessage(command: header.command, arg0: header.arg0, arg1: header.arg1, payload: payload)
    }

    private static func readExactly(_ count: Int, from fd: Int32, link: Link) -> Data? {
        var buffer = [UInt8](repeating: 0, count: count)
        var offset = 0
        while offset < count {
            guard link.wait(for: fd, events: Int16(POLLIN), timeoutMilliseconds: handshakeTimeoutMilliseconds) else {
                return nil
            }
            let got = buffer.withUnsafeMutableBytes { Darwin.read(fd, $0.baseAddress! + offset, count - offset) }
            if got > 0 {
                offset += got
            } else if got == 0 {
                return nil
            } else if errno == EINTR || errno == EAGAIN {
                continue
            } else {
                return nil
            }
        }
        return Data(buffer)
    }

    private static func writeAll(_ data: Data, to fd: Int32, link: Link) -> Bool {
        var done = 0
        while done < data.count {
            let wrote = data.withUnsafeBytes { Darwin.write(fd, $0.baseAddress! + done, data.count - done) }
            if wrote > 0 {
                done += wrote
            } else if wrote < 0 && errno == EINTR {
                continue
            } else if wrote < 0 && errno == EAGAIN {
                guard link.wait(for: fd, events: Int16(POLLOUT), timeoutMilliseconds: handshakeTimeoutMilliseconds)
                else { return false }
            } else {
                return false
            }
        }
        return true
    }

    private func pump(from source: Int32, to sink: Int32, link: Link) {
        var buffer = [UInt8](repeating: 0, count: 64 * 1024)
        while true {
            guard link.wait(for: source, events: Int16(POLLIN)) else { return }
            let got = buffer.withUnsafeMutableBytes { Darwin.read(source, $0.baseAddress, $0.count) }
            if got == 0 {
                // The sender is done; the receiver hears it as the end of
                // the stream, and its own reply still flows the other way.
                _ = Darwin.shutdown(sink, SHUT_WR)
                return
            }
            if got < 0 {
                if errno == EINTR || errno == EAGAIN { continue }
                link.abort()
                return
            }
            var done = 0
            while done < got {
                let wrote = buffer.withUnsafeBytes { Darwin.write(sink, $0.baseAddress! + done, got - done) }
                if wrote > 0 {
                    done += wrote
                } else if wrote < 0 && errno == EINTR {
                    continue
                } else if wrote < 0 && errno == EAGAIN {
                    // The sink is full: the source is not read again until it
                    // takes the rest, which is the backpressure.
                    guard link.wait(for: sink, events: Int16(POLLOUT)) else { return }
                } else {
                    link.abort()
                    return
                }
            }
        }
    }

    /// Closes the connection's descriptors, once nothing reads or writes
    /// them, and forgets it.
    private func finish(_ link: Link, closing extra: Int32?) {
        if let extra { Darwin.close(extra) }
        link.closeDescriptors()
        lock.withLock { _ = links.removeValue(forKey: ObjectIdentifier(link)) }
    }

    private func spawn(name: String, _ body: @escaping @Sendable () -> Void) {
        threadsIdle.lock()
        threads += 1
        threadsIdle.unlock()
        let thread = Thread { [self] in
            body()
            threadsIdle.lock()
            threads -= 1
            threadsIdle.broadcast()
            threadsIdle.unlock()
        }
        thread.name = name
        thread.qualityOfService = .userInitiated
        thread.start()
    }

    /// The two descriptors of one connection, the pipe that wakes its threads,
    /// and who may still use them.
    private final class Link: @unchecked Sendable {
        let peer: Int32
        private let wakeReader: Int32
        private let wakeWriter: Int32
        private let lock = NSLock()
        private var guest: Int32 = -1
        private var aborted = false
        private var closed = false
        private var pumpsRunning = 0

        init?(peer: Int32) {
            var ends: [Int32] = [-1, -1]
            guard pipe(&ends) == 0 else { return nil }
            self.peer = peer
            wakeReader = ends[0]
            wakeWriter = ends[1]
            Self.makeNonBlocking(ends[0])
            Self.makeNonBlocking(ends[1])
        }

        static func makeNonBlocking(_ descriptor: Int32) {
            _ = fcntl(descriptor, F_SETFL, fcntl(descriptor, F_GETFL) | O_NONBLOCK)
        }

        /// Gives the connection its guest stream; false when it was aborted
        /// first, in which case the caller closes the stream.
        func attach(guest: Int32) -> Bool {
            lock.withLock {
                guard !aborted else { return false }
                self.guest = guest
                return true
            }
        }

        /// Starts the two directional pumps once any initial handshake has
        /// finished; false when the connection was aborted meanwhile.
        func beginPumping() -> Bool {
            lock.withLock {
                guard !aborted else { return false }
                pumpsRunning = 2
                return true
            }
        }

        /// Waits until `descriptor` has one of `events` (or has ended, which
        /// the next read or write reports); false when the connection was
        /// aborted meanwhile or `timeoutMilliseconds` elapsed.
        func wait(for descriptor: Int32, events: Int16, timeoutMilliseconds: Int32 = -1) -> Bool {
            var fds = [
                pollfd(fd: wakeReader, events: Int16(POLLIN), revents: 0),
                pollfd(fd: descriptor, events: events, revents: 0),
            ]
            while true {
                let ready = poll(&fds, 2, timeoutMilliseconds)
                if ready < 0 {
                    if errno == EINTR { continue }
                    return false
                }
                if ready == 0 { return false }
                if fds[0].revents != 0 { return false }
                if fds[1].revents & Int16(POLLNVAL) != 0 { return false }
                if fds[1].revents != 0 { return true }
            }
        }

        /// Ends both directions at once: a thread waiting for either
        /// descriptor wakes and leaves.
        func abort() {
            lock.withLock {
                aborted = true
                guard !closed else { return }
                var byte: UInt8 = 1
                _ = Darwin.write(wakeWriter, &byte, 1)
                // Tells the far ends sooner, where the system allows it.
                _ = Darwin.shutdown(peer, SHUT_RDWR)
                if guest >= 0 { _ = Darwin.shutdown(guest, SHUT_RDWR) }
            }
        }

        /// A direction is done; true for the last one.
        func pumpEnded() -> Bool {
            lock.withLock {
                pumpsRunning -= 1
                return pumpsRunning == 0
            }
        }

        func closeDescriptors() {
            lock.withLock {
                guard !closed else { return }
                closed = true
                Darwin.close(peer)
                if guest >= 0 { Darwin.close(guest) }
                Darwin.close(wakeReader)
                Darwin.close(wakeWriter)
            }
        }
    }
}

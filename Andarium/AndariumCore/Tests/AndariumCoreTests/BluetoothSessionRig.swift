// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// State both the session's queue and the test's thread touch.
final class SessionLocked<Value>: @unchecked Sendable {
    private let lock = NSLock()
    private var stored: Value

    init(_ value: Value) { stored = value }

    var value: Value {
        get { lock.withLock { stored } }
        set { lock.withLock { stored = newValue } }
    }

    func modify<Result>(_ body: (inout Value) -> Result) -> Result { lock.withLock { body(&stored) } }
}

/// A timer the test fires: it keeps the time it was armed for.
final class ManualSessionTimer: BluetoothSessionTimer, @unchecked Sendable {
    private let state = SessionLocked<(deadline: UInt64?, cancelled: Bool)>((nil, false))
    var fired: (() -> Void)?

    var deadline: UInt64? { state.value.deadline }
    var cancelled: Bool { state.value.cancelled }

    func arm(at deadline: UInt64?) { state.modify { $0.deadline = deadline } }

    func cancel() {
        state.modify {
            $0.deadline = nil
            $0.cancelled = true
        }
        fired = nil
    }
}

/// `ScriptedRadio` as the session's radio, and what a real one does at its end: it is released once.
final class SessionTestRadio: BluetoothSessionRadio {
    let inner: ScriptedRadio
    private(set) var releases = 0
    var activity: (() -> Void)?
    var statistics = RadioStatistics()
    /// Runs once, inside the next call that starts radio work (a scan start or the need for the radio), before the
    /// call reaches the scripted radio.
    let insideStart: SessionLocked<(@Sendable () -> Void)?>

    init(clock: @escaping () -> UInt64, insideStart: SessionLocked<(@Sendable () -> Void)?> = SessionLocked(nil)) {
        inner = ScriptedRadio(clock: clock)
        self.insideStart = insideStart
    }

    private func runInsideStart() {
        if let hook = insideStart.modify({ hook -> (@Sendable () -> Void)? in
            defer { hook = nil }
            return hook
        }) { hook() }
    }

    var events: (any BluetoothRadioEvents)? {
        get { inner.events }
        set { inner.events = newValue }
    }

    var nextDeadline: UInt64? { inner.nextDeadline }
    func tick() { inner.run() }

    func releaseRadio() {
        releases += 1
        // What a real radio does: nothing it said before reaches the bridge now.
        inner.events = nil
    }

    func radioNeeded() {
        runInsideStart()
        inner.radioNeeded()
    }

    func setScanning(_ on: Bool, allowDuplicates: Bool) {
        if on { runInsideStart() }
        inner.setScanning(on, allowDuplicates: allowDuplicates)
    }
    func connect(_ peer: PeerKey, _ operation: RadioOperation) { inner.connect(peer, operation) }
    func cancelConnect(_ peer: PeerKey, _ operation: RadioOperation) { inner.cancelConnect(peer, operation) }
    func disconnect(_ peer: PeerKey, _ operation: RadioOperation) { inner.disconnect(peer, operation) }
    func discover(_ peer: PeerKey, _ operation: RadioOperation) { inner.discover(peer, operation) }
    func read(_ peer: PeerKey, _ attribute: AttributeID) { inner.read(peer, attribute) }
    func write(_ peer: PeerKey, _ attribute: AttributeID, _ value: [UInt8], withResponse: Bool) {
        inner.write(peer, attribute, value, withResponse: withResponse)
    }
    func setNotify(_ peer: PeerKey, _ characteristic: AttributeID, _ on: Bool) { inner.setNotify(peer, characteristic, on) }
    func readRSSI(_ peer: PeerKey) { inner.readRSSI(peer) }
    func canSendWriteWithoutResponse(_ peer: PeerKey) -> Bool { inner.canSendWriteWithoutResponse(peer) }
    func maximumWriteLength(_ peer: PeerKey, withResponse: Bool) -> Int { inner.maximumWriteLength(peer, withResponse: withResponse) }
}

/// The guest HAL's end of a stream: what its stack would send, and what it receives.
final class SessionGuest {
    let descriptor: Int32
    private var reader = BluetoothHostFrameReader()
    private(set) var events: [BluetoothEvent] = []
    private(set) var controls: [BluetoothWire.ControlKind] = []
    /// The ATT PDUs received, by handle.
    private(set) var att: [UInt16: [[UInt8]]] = [:]
    private(set) var aclFrames = 0
    private(set) var endOfStream = false
    private(set) var failure: String?
    /// Whether the guest reads what the session sends (a HAL that stopped reading).
    var reading = true

    var helloReceived: Bool { reader.helloReceived }

    init(descriptor: Int32) {
        self.descriptor = descriptor
        _ = fcntl(descriptor, F_SETFL, fcntl(descriptor, F_GETFL) | O_NONBLOCK)
        var one: Int32 = 1
        _ = setsockopt(descriptor, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout.size(ofValue: one)))
    }

    deinit { Darwin.close(descriptor) }

    /// Reads what is there.
    func drain() {
        guard reading, !endOfStream else { return }
        var buffer = [UInt8](repeating: 0, count: 16384)
        while true {
            let count = buffer.withUnsafeMutableBytes { Darwin.read(descriptor, $0.baseAddress, $0.count) }
            if count > 0 {
                let output = reader.feed(buffer[0..<count])
                if let failure = output.failure { self.failure = failure }
                for frame in output.frames { take(frame) }
                continue
            }
            if count == 0 { endOfStream = true }
            return
        }
    }

    private func take(_ frame: BluetoothHostFrame) {
        switch frame {
        case .event(let code, let parameters): events.append(BluetoothEvent(code: code, parameters: parameters))
        case .control(let kind, _): controls.append(kind)
        case .acl(let handleAndFlags, let data):
            aclFrames += 1
            // One fragment holds a whole ATT PDU at the default MTU.
            guard data.count >= 4, UInt16(data[2]) | UInt16(data[3]) << 8 == L2capChannel.att else { return }
            att[handleAndFlags & 0x0fff, default: []].append(Array(data[4...]))
        }
    }

    func takeEvents() -> [BluetoothEvent] {
        defer { events.removeAll() }
        return events
    }

    func takeATT(_ handle: UInt16) -> [[UInt8]] {
        defer { att[handle] = nil }
        return att[handle] ?? []
    }

    @discardableResult
    func write(_ bytes: [UInt8]) -> Bool {
        var offset = 0
        var waits = 0
        while offset < bytes.count {
            let count = bytes[offset...].withUnsafeBytes { Darwin.write(descriptor, $0.baseAddress, $0.count) }
            if count > 0 {
                offset += count
                continue
            }
            if count < 0, errno == EAGAIN, waits < 2000 {
                waits += 1
                usleep(500)
                continue
            }
            return false
        }
        return true
    }

    @discardableResult
    func send(_ frame: BluetoothGuestFrame) -> Bool { write(BluetoothWire.encode(guest: frame)) }

    /// An ATT PDU on a handle, in one fragment.
    @discardableResult
    func sendATT(_ handle: UInt16, _ pdu: [UInt8]) -> Bool {
        send(.acl(handleAndFlags: handle | 0x2000, data: L2capChannel.frame(channel: L2capChannel.att, payload: pdu)))
    }

    func closeFromTheGuest() {
        Darwin.shutdown(descriptor, SHUT_RDWR)
    }
}

/// A session over a socketpair, with a clock and a timer the test moves, and a radio for each boot.
final class SessionRig: @unchecked Sendable {
    static let identity = ControllerIdentity(
        address: HciAddress(type: 0, bytes: [0x11, 0x22, 0x33, 0x44, 0x55, 0x6a]),
        salt: (0..<32).map { UInt8(0xa0 + $0 % 16) }, fromFile: false)

    let clockValue = SessionLocked<UInt64>(10 * BluetoothLimits.nanosecondsPerSecond)
    let queue = DispatchQueue(label: "andarium-test-bluetooth-session")
    let timer = ManualSessionTimer()
    private(set) var session: BluetoothSession!
    let radios = SessionLocked<[SessionTestRadio]>([])
    let logs = SessionLocked<[String]>([])
    let snapshots = SessionLocked<[BluetoothSessionSnapshot]>([])
    /// When the attempts ran, and whether a listener answers them: a connected socket each time, or none.
    let attemptTimes = SessionLocked<[UInt64]>([])
    let listening = SessionLocked<Bool>(false)
    /// Whether the attempts wait for the test to answer them, and the answers they wait for.
    let holding = SessionLocked<Bool>(false)
    private let held = SessionLocked<[@Sendable (Int32?) -> Void]>([])
    private let pending = SessionLocked<[SessionGuest]>([])
    private(set) var guest: SessionGuest?
    /// What each new radio is given before the controller uses it.
    var configure: (ScriptedRadio) -> Void = { _ in }
    /// How many times the session withdrew the attempt that waits behind an open.
    let attemptsWithdrawn = SessionLocked<Int>(0)
    /// Runs once, the next time the session's queue reads the clock (the owner's call lands while the gate decides).
    let atNextQueueClockRead = SessionLocked<(@Sendable () -> Void)?>(nil)
    /// Runs once, inside the next call that starts radio work (the owner's call lands while the gate's call is made).
    let insideNextStart = SessionLocked<(@Sendable () -> Void)?>(nil)
    private static let onQueue = DispatchSpecificKey<Bool>()

    init(listening: Bool = false, flushRounds: Int = 256, flushChunk: Int = 16 * 1024) {
        self.listening.value = listening
        let clockValue = self.clockValue
        let atRead = atNextQueueClockRead
        let insideStart = insideNextStart
        queue.setSpecific(key: SessionRig.onQueue, value: true)
        let clock: @Sendable () -> UInt64 = {
            if DispatchQueue.getSpecific(key: SessionRig.onQueue) == true,
                let hook = atRead.modify({ hook -> (@Sendable () -> Void)? in
                    defer { hook = nil }
                    return hook
                })
            { hook() }
            return clockValue.value
        }
        session = BluetoothSession(
            identity: SessionRig.identity, queue: queue, clock: clock,
            log: { [logs] line in logs.modify { $0.append(line) } },
            makeRadio: { [unowned self] in
                let radio = SessionTestRadio(clock: clock, insideStart: insideStart)
                configure(radio.inner)
                radios.modify { $0.append(radio) }
                return radio
            },
            timer: timer,
            attempt: { [unowned self] completion in
                if holding.value {
                    attemptTimes.modify { $0.append(now) }
                    held.modify { $0.append(completion) }
                } else {
                    completion(openAttempt())
                }
            },
            snapshots: { [snapshots] snapshot in snapshots.modify { $0.append(snapshot) } },
            flushRounds: flushRounds, flushChunk: flushChunk,
            cancelAttempts: { [attemptsWithdrawn] in attemptsWithdrawn.modify { $0 += 1 } })
    }

    var now: UInt64 {
        get { clockValue.value }
        set { clockValue.value = newValue }
    }

    /// Answers the attempts that waited, each with a descriptor if a listener answers.
    func completeHeldAttempts() {
        let list = held.modify { list -> [@Sendable (Int32?) -> Void] in
            defer { list.removeAll() }
            return list
        }
        for completion in list { completion(openAttempt(record: false)) }
        settle()
    }

    private func openAttempt(record: Bool = true) -> Int32? {
        if record { attemptTimes.modify { $0.append(now) } }
        guard listening.value else { return nil }
        var pair: [Int32] = [0, 0]
        guard socketpair(AF_UNIX, SOCK_STREAM, 0, &pair) == 0 else { return nil }
        pending.modify { $0.append(SessionGuest(descriptor: pair[1])) }
        return pair[0]
    }

    // MARK: Driving

    func update(enabled: Bool = true, running: Bool = true, booted: Bool = false, foreground: Bool = true) {
        session.update(enabled: enabled, running: running, booted: booted, foreground: foreground)
        settle()
    }

    func settle() {
        session.settle()
        adoptGuest()
    }

    /// The guest end of the newest stream the session opened.
    private func adoptGuest() {
        let opened = pending.modify { list -> SessionGuest? in
            defer { list.removeAll() }
            return list.last
        }
        if let opened { guest = opened }
    }

    /// Fires the timer for every deadline that is due, then lets posted work run.
    func wake() {
        queue.sync {
            for _ in 0..<2000 {
                guard let deadline = timer.deadline, deadline <= now else { break }
                timer.arm(at: nil)
                timer.fired?()
            }
        }
        queue.sync {}
        adoptGuest()
    }

    /// Moves the clock by `milliseconds` and fires what is due.
    func advance(milliseconds: UInt64) {
        now += milliseconds * BluetoothLimits.nanosecondsPerMillisecond
        wake()
    }

    /// Moves the clock `seconds` in steps, waking at each.
    func run(seconds: Double, step milliseconds: UInt64 = 10) {
        let steps = Int((seconds * 1000).rounded()) / Int(milliseconds)
        for _ in 0..<steps { advance(milliseconds: milliseconds) }
    }

    /// Wakes the session and reads for the guest until `condition` holds, at most `seconds` of real time.
    @discardableResult
    func pump(seconds: Double = 5, until condition: () -> Bool) -> Bool {
        let limit = Date().addingTimeInterval(seconds)
        while Date() < limit {
            wake()
            guest?.drain()
            if condition() { return true }
            usleep(300)
        }
        wake()
        guest?.drain()
        return condition()
    }

    // MARK: What the session holds

    var lines: [String] { logs.value }
    var attempts: [UInt64] { attemptTimes.value }
    var allRadios: [SessionTestRadio] { radios.value }
    var latest: BluetoothSessionSnapshot? { snapshots.value.last }

    /// A snapshot as the session would publish it now.
    func snapshot() -> BluetoothSessionSnapshot {
        queue.sync { session.currentSnapshot() }
    }

    // MARK: The guest's HAL

    /// Hello both ways, OPEN, READY and the event masks.
    func startGuest() {
        pump { guest?.helloReceived == true }
        guard let guest else {
            Issue.record("no stream")
            return
        }
        guest.write(BluetoothWire.hello)
        guest.send(.control(.open, body: []))
        #expect(pump { guest.controls.contains(.ready) })
        command(0x0c01, HciEvents.le64(.max))
        command(0x2001, HciEvents.le64(.max))
        _ = guest.takeEvents()
    }

    @discardableResult
    func command(_ opcode: UInt16, _ parameters: [UInt8] = []) -> [BluetoothEvent] {
        guard let guest else { return [] }
        guest.send(.command(opcode: opcode, parameters: parameters))
        var seen: [BluetoothEvent] = []
        pump {
            guest.drain()
            seen += guest.takeEvents()
            return seen.contains { $0.opcode == opcode }
        }
        return seen
    }

    func scan(_ on: Bool) {
        if on { command(0x200b, [0] + HciEvents.le16(0x10) + HciEvents.le16(0x10) + [0, 0]) }
        command(0x200c, [on ? 1 : 0, 0])
    }

    static func address(of key: PeerKey) -> HciAddress { PeerAddress.derive(salt: identity.salt, key: key) }

    /// LE Create Connection to a peer, and the handle from LE Connection Complete.
    func connect(_ key: PeerKey, seconds: Double = 5) -> UInt16? {
        guard let guest else { return nil }
        var seen = command(0x200d, BluetoothRig.createConnection(peer: SessionRig.address(of: key)))
        var handle: UInt16?
        pump(seconds: seconds) {
            guest.drain()
            seen += guest.takeEvents()
            handle = seen.compactMap(BridgeRig.connectionHandle).first
            return handle != nil
        }
        return handle
    }

    /// An ATT request, and the first answer, with the clock moved enough for credits to return.
    func request(_ handle: UInt16, _ pdu: [UInt8], seconds: Double = 5) -> [UInt8]? {
        guard let guest else { return nil }
        guest.sendATT(handle, pdu)
        var answer: [UInt8]?
        pump(seconds: seconds) {
            advance(milliseconds: 11)
            guest.drain()
            answer = guest.takeATT(handle).first
            return answer != nil
        }
        return answer
    }

    // MARK: The lock of the submitted front

    /// Calls `noticed` once, from the first thread that finds the lock of the session's submitted front held by
    /// another thread: that thread waits for the lock, and it says so before it does. The session keeps the lock in
    /// a private property; it is found by reflection and takes `WaitNoticingLock` as its class, so that nothing in
    /// the session is a hook for it. False when the lock cannot be found or taken over.
    func noticeWaitForSubmittedFront(_ noticed: @escaping @Sendable () -> Void) -> Bool {
        guard let front = Mirror(reflecting: session!).children.first(where: { $0.label == "submittedFront" })?.value,
            let lock = Mirror(reflecting: front).children.first(where: { $0.label == "lock" })?.value as? NSRecursiveLock
        else { return false }
        return WaitNoticingLock.notice(lock, noticed)
    }

    /// The lock of the submitted front is the session's own again, with nothing to tell.
    func forgetWaitForSubmittedFront() {
        guard let front = Mirror(reflecting: session!).children.first(where: { $0.label == "submittedFront" })?.value,
            let lock = Mirror(reflecting: front).children.first(where: { $0.label == "lock" })?.value as? NSRecursiveLock
        else { return }
        WaitNoticingLock.forget(lock)
    }

    // MARK: Closing

    func end() {
        update(enabled: true, running: false)
        pump { true }
    }
}

/// A recursive lock that says when a thread finds it held by another thread, and so waits for it. It has no state of
/// its own (the instance keeps the size of the class it takes over from); what it tells is kept beside the instance.
final class WaitNoticingLock: NSRecursiveLock, @unchecked Sendable {
    private final class Notice: @unchecked Sendable {
        private let hook: SessionLocked<(@Sendable () -> Void)?>
        init(_ hook: @escaping @Sendable () -> Void) { self.hook = SessionLocked(hook) }
        func take() -> (@Sendable () -> Void)? {
            hook.modify { hook -> (@Sendable () -> Void)? in
                defer { hook = nil }
                return hook
            }
        }
    }

    nonisolated(unsafe) private static var noticeKey: UInt8 = 0

    override func lock() {
        guard !self.try() else { return }
        let notice = objc_getAssociatedObject(self, &Self.noticeKey) as? Notice
        notice?.take()?()
        super.lock()
    }

    /// Makes `lock` one that tells `noticed` once. False when the lock is not a plain `NSRecursiveLock` of the
    /// size this class has.
    static func notice(_ lock: NSRecursiveLock, _ noticed: @escaping @Sendable () -> Void) -> Bool {
        let own = object_getClass(lock)
        guard own === NSRecursiveLock.self || own === WaitNoticingLock.self,
            class_getInstanceSize(WaitNoticingLock.self) == class_getInstanceSize(NSRecursiveLock.self)
        else { return false }
        objc_setAssociatedObject(lock, &noticeKey, Notice(noticed), .OBJC_ASSOCIATION_RETAIN_NONATOMIC)
        object_setClass(lock, WaitNoticingLock.self)
        return true
    }

    /// Makes `lock` a plain `NSRecursiveLock` again, with nothing to tell.
    static func forget(_ lock: NSRecursiveLock) {
        guard object_getClass(lock) === WaitNoticingLock.self else { return }
        objc_setAssociatedObject(lock, &noticeKey, nil, .OBJC_ASSOCIATION_RETAIN_NONATOMIC)
        object_setClass(lock, NSRecursiveLock.self)
    }
}

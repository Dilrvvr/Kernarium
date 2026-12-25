// SPDX-License-Identifier: GPL-2.0-or-later

import CryptoKit
import Foundation

@testable import AndariumCore

/// The values every golden frame of the fixture is made of.
enum BiometricFixture {
    static let nonce: [UInt8] = (0..<16).map { UInt8($0) }
    static let enrolmentNonce: [UInt8] = (0..<32).map { UInt8(0x20 + $0) }
    static let tag: [UInt8] = (0..<32).map { UInt8(0x40 + $0) }

    /// `name: bytes` lines of `tests/unit/andarium/fixtures/biometric-golden-frames.txt`, which the sensor's
    /// codec reads too.
    static func read() throws -> [(name: String, bytes: [UInt8])] {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<5 { url.deleteLastPathComponent() }
        url.append(path: "tests/unit/andarium/fixtures/biometric-golden-frames.txt")
        let text = try String(contentsOf: url, encoding: .utf8)
        var lines: [(String, [UInt8])] = []
        for line in text.split(separator: "\n") where !line.hasPrefix("#") && !line.isEmpty {
            let parts = line.split(separator: ":", maxSplits: 1)
            guard parts.count == 2 else { continue }
            let bytes = parts[1].split(separator: " ").map { UInt8($0, radix: 16)! }
            lines.append((String(parts[0]), bytes))
        }
        return lines
    }

    struct Missing: Error { var name: String }

    static func bytes(_ name: String) throws -> [UInt8] {
        guard let line = try read().first(where: { $0.name == name }) else { throw Missing(name: name) }
        return line.bytes
    }
}

/// The sensor's rules for what a host may send, as `host_protocol.hpp` states them: the host's frames are READY
/// once and RESULT, and a RESULT is judged against the request the sensor has outstanding. A frame the sensor
/// would end the link for is a violation here.
@MainActor
final class ScriptedSensor {
    private(set) var violations: [String] = []
    let nonce: [UInt8]
    private var ready = false
    private var nextNumber: UInt64 = 1
    private(set) var outstanding: UInt64 = 0
    private var outstandingKind = BiometricFrame.Kind.enrol
    private var withdrawn: [(number: UInt64, kind: BiometricFrame.Kind)] = []
    /// What the sensor got as answers, in order.
    private(set) var answers: [(number: UInt64, outcome: BiometricFrame.Outcome, tag: [UInt8]?)] = []

    init(nonce: [UInt8] = BiometricFixture.nonce) { self.nonce = nonce }

    var hello: BiometricFrame { BiometricFrame(kind: .hello, nonce: nonce, number: 0) }

    /// A new request; its number.
    @discardableResult
    func enrol(
        user: UInt32 = 10, template: UInt32 = 0x0102_0304, enrolmentNonce: [UInt8] = BiometricFixture.enrolmentNonce
    ) -> BiometricFrame {
        begin(.enrol, BiometricFrame.Subject(user: user, template: template, enrolmentNonce: enrolmentNonce, tag: nil))
    }

    @discardableResult
    func auth(
        user: UInt32 = 10, template: UInt32 = 0x0102_0304, enrolmentNonce: [UInt8] = BiometricFixture.enrolmentNonce,
        tag: [UInt8]
    ) -> BiometricFrame {
        begin(.auth, BiometricFrame.Subject(user: user, template: template, enrolmentNonce: enrolmentNonce, tag: tag))
    }

    private func begin(_ kind: BiometricFrame.Kind, _ subject: BiometricFrame.Subject) -> BiometricFrame {
        let number = nextNumber
        nextNumber += 1
        outstanding = number
        outstandingKind = kind
        return BiometricFrame(
            kind: kind, nonce: nonce, number: number, payload: BiometricFrame.subjectPayload(subject))
    }

    /// The sensor withdraws the request it has outstanding.
    func cancel() -> BiometricFrame {
        let number = outstanding
        withdrawn.append((number, outstandingKind))
        outstanding = 0
        return BiometricFrame(kind: .cancel, nonce: nonce, number: number)
    }

    /// One frame the host sent.
    func take(_ frame: BiometricFrame) {
        guard frame.nonce == nonce else { return violation("a frame with another nonce") }
        if frame.kind == .ready {
            if ready { violation("a second READY") }
            if frame.number != 0 || !frame.payload.isEmpty { violation("a READY that is not empty and number 0") }
            ready = true
            return
        }
        guard frame.kind == .result, ready, frame.number != 0, let first = frame.payload.first,
            let outcome = BiometricFrame.Outcome(rawValue: first)
        else { return violation("a frame the host may not send: kind \(frame.kind)") }
        let withTag = frame.payload.count == 1 + BiometricProtocol.secretSize
        guard frame.payload.count == 1 || withTag else { return violation("a RESULT of a wrong size") }
        let tag = withTag ? Array(frame.payload.dropFirst()) : nil
        if frame.number == outstanding, outstanding != 0 {
            guard withTag == (outstandingKind == .enrol && outcome == .match) else {
                return violation("a RESULT whose tag does not fit its request")
            }
            answers.append((frame.number, outcome, tag))
            outstanding = 0
            return
        }
        if let late = withdrawn.firstIndex(where: { $0.number == frame.number }) {
            // A late answer to a withdrawn request is ignored once, if it is shaped for what the request was.
            if withTag != (withdrawn[late].kind == .enrol && outcome == .match) {
                violation("a late RESULT whose tag does not fit")
            }
            withdrawn.remove(at: late)
            return
        }
        violation("a RESULT for request \(frame.number), which is not outstanding")
    }

    private func violation(_ text: String) { violations.append(text) }
}

/// The environment of a scripted run, with a clock that only the test moves.
@MainActor
final class FakeBiometricEnvironment: BiometricHostEnvironment {
    var now: Int64 = 1_000
    var presentationHolds = true
    /// Something the person opened is over Android's picture; the presentation does not hold then either.
    var presentationCovered = false { didSet { if presentationCovered { presentationHolds = false } } }
    var placeInWords: String { presentationHolds ? "in front" : presentationCovered ? "covered" : "not in front" }
    /// Where a person sees Android's screen; another value is another window, scene or view.
    var presentation: BiometricPresentation? = BiometricPresentation()
    /// What `readDomain` answers, one reading each; the last one repeats.
    var domains: [BiometricDomain] = [.hash([9, 9, 9, 9])]
    private(set) var domainReads = 0
    private(set) var sent: [BiometricFrame] = []
    private(set) var opens = 0
    private(set) var closes = 0
    private(set) var shown: [(kind: BiometricFrame.Kind, continuing: Bool, serial: Int)] = []
    /// Runs inside every read of the device's faces: a slow read, or whatever else happens meanwhile.
    var onReadDomain: (() -> Void)?
    private(set) var ended = 0
    private(set) var resolved: [(serial: Int, end: BiometricCheckEnd)] = []
    private(set) var abandoned = 0
    private(set) var lost = 0
    private(set) var traces: [String] = []
    var onSend: ((BiometricFrame) -> Void)?

    func openLink() { opens += 1 }
    func closeLink() { closes += 1 }
    func send(_ frame: BiometricFrame) {
        sent.append(frame)
        onSend?(frame)
    }
    func readDomain() -> BiometricDomain {
        domainReads += 1
        onReadDomain?()
        return domains.count > 1 ? domains.removeFirst() : domains[0]
    }
    func requestShown(kind: BiometricFrame.Kind, continuing: Bool, shown serial: Int) {
        shown.append((kind, continuing, serial))
    }
    func requestEnded() { ended += 1 }
    func checkResolved(serial: Int, _ end: BiometricCheckEnd) { resolved.append((serial, end)) }
    func abandonCheck() { abandoned += 1 }
    func linkLost() { lost += 1 }
    func trace(_ line: String) { traces.append(line) }

    func advance(_ milliseconds: Int64) { now += milliseconds }
}

/// The Keychain's secret, in memory.
final class FakeSecrets: PairingSecretStore, @unchecked Sendable {
    private let lock = NSLock()
    private var value: PairingSecretRead = .absent
    private var readFailure: PairingSecretRead?
    private(set) var creations = 0
    func set(_ value: PairingSecretRead) { lock.withLock { self.value = value } }
    /// What `read` says while the stored secret is as it is: a read that fails now and then, where making still finds
    /// the secret there.
    func failReads(with failure: PairingSecretRead?) { lock.withLock { readFailure = failure } }
    func read() -> PairingSecretRead { lock.withLock { readFailure ?? value } }
    func createIfAbsent() -> PairingSecretRead {
        lock.withLock {
            if case .absent = value {
                creations += 1
                value = .present((0..<32).map { UInt8(0xa0 + $0) })
            }
            return value
        }
    }
}

/// A host machine on a fake environment, a real folder for the generations and a scripted sensor.
@MainActor
final class BiometricHarness {
    let environment = FakeBiometricEnvironment()
    let secrets: FakeSecrets
    let folder: URL
    private let ownsFolder: Bool
    let generations: PairingGenerations
    let machine: String
    private(set) var sensor: ScriptedSensor
    let host: BiometricHost

    /// `sharing` is another run of the same device: the same Keychain secret and generation files.
    init(machine: String = "ordinary", sharing other: BiometricHarness? = nil) {
        self.machine = machine
        secrets = other?.secrets ?? FakeSecrets()
        ownsFolder = other == nil
        folder =
            other?.folder
            ?? FileManager.default.temporaryDirectory.appendingPathComponent("faceid-\(UUID().uuidString)")
        generations = PairingGenerations(root: folder)
        sensor = ScriptedSensor()
        host = BiometricHost(machine: machine, secrets: secrets, generations: generations, environment: environment)
        environment.onSend = { [weak self] in self?.sensor.take($0) }
    }

    deinit { if ownsFolder { try? FileManager.default.removeItem(at: folder) } }

    /// Android boots again: another sensor, another boot nonce.
    func reboot(nonce: [UInt8] = (0..<16).map { UInt8(0xf0 - $0) }) {
        sensor = ScriptedSensor(nonce: nonce)
    }

    /// The person's act on the control that is shown now: the first step of asking iOS.
    func begin() -> BiometricCheckStart { host.beginCheck(shown: environment.shown.last?.serial ?? -1) }

    /// The run's boot up to a ready link.
    func bringUp() {
        host.guestWillStart()
        host.guestDidBoot()
        host.linkOpened()
        host.received(sensor.hello)
    }

    /// The tag a setup returns for the given subject under the harness's secret and generation, made without
    /// the machine's code.
    func expectedTag(
        user: UInt32 = 10, template: UInt32 = 0x0102_0304, nonce: [UInt8] = BiometricFixture.enrolmentNonce,
        domain: [UInt8] = [9, 9, 9, 9], machine: String? = nil
    ) -> [UInt8]? {
        guard case .present(let generation) = generations.read(machine ?? self.machine),
            case .present(let secret) = secrets.read()
        else { return nil }
        func word(_ value: UInt32) -> [UInt8] { [24, 16, 8, 0].map { UInt8(truncatingIfNeeded: value >> UInt32($0)) } }
        var message: [UInt8] = []
        func field(_ bytes: [UInt8]) { message += word(UInt32(bytes.count)) + bytes }
        field(Array("andarium.faceid.tag".utf8) + [1])
        field(Array((machine ?? self.machine).utf8))
        field(generation)
        field(word(user))
        field(word(template))
        field(nonce)
        field(domain)
        return Array(HMAC<SHA256>.authenticationCode(for: message, using: SymmetricKey(data: secret)))
    }

    /// A setup the person completes, so that the guest holds a tag: returns it.
    func pairedTag() throws -> [UInt8] {
        bringUp()
        environment.domains = [.hash([9, 9, 9, 9])]
        host.received(sensor.enrol())
        guard case .proceed(let serial) = begin() else { throw Unpaired() }
        host.finishCheck(serial: serial, result: .matched)
        guard let tag = sensor.answers.last?.tag else { throw Unpaired() }
        return tag
    }

    struct Unpaired: Error {}
}

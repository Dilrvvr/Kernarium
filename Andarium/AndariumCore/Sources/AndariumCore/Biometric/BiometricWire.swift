// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// One frame of the fingerprint stream on vsock port 706, between the sensor in
/// the Android image, which listens, and this application, which connects. Every
/// number is big endian. A frame is a 28-byte header (version 1, kind, payload
/// length, the sensor's 16-byte boot nonce, the request number) and at most 128
/// bytes of payload. The frames the guest's encoder and reader and this one agree
/// on are `tests/unit/andarium/fixtures/biometric-golden-frames.txt`.
public struct BiometricFrame: Equatable, Sendable {
    public enum Kind: UInt8, CaseIterable, Sendable {
        /// Sensor to host, once, when the host has connected: empty, number 0.
        case hello = 1
        /// Host to sensor: empty, number 0, the HELLO's nonce.
        case ready = 2
        /// Sensor to host: a fingerprint is to be added.
        case enrol = 3
        /// Sensor to host: the person is to be recognised.
        case auth = 4
        /// Sensor to host: the request with this number is withdrawn.
        case cancel = 5
        /// Host to sensor: the answer to the request with this number.
        case result = 6
    }

    /// The answer's first byte.
    public enum Outcome: UInt8, CaseIterable, Sendable {
        case match = 1, miss = 2, cancel = 3, unavailable = 4, timeout = 5
    }

    public var kind: Kind
    public var nonce: [UInt8]
    public var number: UInt64
    public var payload: [UInt8]

    public init(kind: Kind, nonce: [UInt8], number: UInt64, payload: [UInt8] = []) {
        self.kind = kind
        self.nonce = nonce
        self.number = number
        self.payload = payload
    }

    /// READY for the HELLO that carried `nonce`.
    public static func ready(nonce: [UInt8]) -> BiometricFrame {
        BiometricFrame(kind: .ready, nonce: nonce, number: 0)
    }

    /// The answer to request `number`. Only a matching setup carries the tag.
    public static func result(
        nonce: [UInt8], number: UInt64, outcome: Outcome, tag: [UInt8]? = nil
    ) -> BiometricFrame {
        BiometricFrame(kind: .result, nonce: nonce, number: number, payload: [outcome.rawValue] + (tag ?? []))
    }

    /// What a setup or a scan asks about.
    public struct Subject: Equatable, Sendable {
        public var user: UInt32
        public var template: UInt32
        /// The sensor's 32 random bytes of this setup.
        public var enrolmentNonce: [UInt8]
        /// The tag the host returned at setup; only a scan carries it.
        public var tag: [UInt8]?

        public init(user: UInt32, template: UInt32, enrolmentNonce: [UInt8], tag: [UInt8]?) {
            self.user = user
            self.template = template
            self.enrolmentNonce = enrolmentNonce
            self.tag = tag
        }
    }

    /// The user, template, nonce and (for a scan) tag of an ENROL or AUTH; nil for another kind.
    public var subject: Subject? {
        guard kind == .enrol || kind == .auth else { return nil }
        let size = BiometricProtocol.secretSize
        guard payload.count == (kind == .enrol ? 8 + size : 8 + 2 * size) else { return nil }
        func word(_ at: Int) -> UInt32 { payload[at..<at + 4].reduce(0) { $0 << 8 | UInt32($1) } }
        return Subject(
            user: word(0), template: word(4), enrolmentNonce: Array(payload[8..<8 + size]),
            tag: kind == .auth ? Array(payload[8 + size..<8 + 2 * size]) : nil)
    }

    /// The bytes of the frame; nil where the payload is longer than the wire allows.
    public func encoded() -> [UInt8]? {
        guard payload.count <= BiometricProtocol.maximumPayload, nonce.count == BiometricProtocol.nonceSize else {
            return nil
        }
        var bytes: [UInt8] = [
            BiometricProtocol.version, kind.rawValue, UInt8(payload.count >> 8), UInt8(payload.count & 0xff),
        ]
        bytes += nonce
        for shift in stride(from: 56, through: 0, by: -8) {
            bytes.append(UInt8(truncatingIfNeeded: number >> UInt64(shift)))
        }
        return bytes + payload
    }

    /// The payload of an ENROL or AUTH, as the sensor writes it.
    public static func subjectPayload(_ subject: Subject) -> [UInt8] {
        func word(_ value: UInt32) -> [UInt8] { [24, 16, 8, 0].map { UInt8(truncatingIfNeeded: value >> UInt32($0)) } }
        return word(subject.user) + word(subject.template) + subject.enrolmentNonce + (subject.tag ?? [])
    }
}

/// The fixed numbers of the wire.
public enum BiometricProtocol {
    public static let port: UInt32 = 706
    public static let version: UInt8 = 1
    public static let headerSize = 28
    public static let maximumPayload = 128
    public static let nonceSize = 16
    /// The size of an enrolment nonce and of a tag.
    public static let secretSize = 32

    /// Why a byte stream is no stream of this wire; the stream is then closed.
    public enum Failure: Equatable, Sendable {
        case version, length, kind, shape
    }
}

/// Turns the bytes of the sensor's stream into frames, one frame at a time. A
/// header that cannot start a frame the sensor may send (version, kind, length)
/// ends the stream as soon as it is whole, and so does a whole frame the wire does
/// not allow (a number of zero on a request, a payload of the wrong size).
public struct BiometricFrameReader: Sendable {
    public struct Output: Sendable {
        public var frames: [BiometricFrame] = []
        public var failure: BiometricProtocol.Failure?
    }

    private var buffer: [UInt8] = []
    private var failed = false

    public init() {}

    /// The bytes of a frame that is not whole yet.
    public var pendingByteCount: Int { buffer.count }

    /// Whole frames from `bytes`, and the reason the stream must end where it must. Nothing
    /// is read after a failure.
    public mutating func feed<Bytes: Sequence>(_ bytes: Bytes) -> Output where Bytes.Element == UInt8 {
        var output = Output()
        guard !failed else {
            output.failure = .shape
            return output
        }
        buffer.append(contentsOf: bytes)
        while buffer.count >= BiometricProtocol.headerSize {
            let length = Int(buffer[2]) << 8 | Int(buffer[3])
            guard buffer[0] == BiometricProtocol.version else { return fail(&output, .version) }
            guard length <= BiometricProtocol.maximumPayload else { return fail(&output, .length) }
            guard let kind = BiometricFrame.Kind(rawValue: buffer[1]), Self.fromSensor(kind) else {
                return fail(&output, .kind)
            }
            guard buffer.count >= BiometricProtocol.headerSize + length else { break }
            let number = buffer[20..<28].reduce(0) { $0 << 8 | UInt64($1) }
            let frame = BiometricFrame(
                kind: kind, nonce: Array(buffer[4..<20]), number: number,
                payload: Array(buffer[BiometricProtocol.headerSize..<BiometricProtocol.headerSize + length]))
            buffer.removeFirst(BiometricProtocol.headerSize + length)
            guard Self.shapeValid(frame) else { return fail(&output, .shape) }
            output.frames.append(frame)
        }
        return output
    }

    private mutating func fail(_ output: inout Output, _ failure: BiometricProtocol.Failure) -> Output {
        failed = true
        buffer = []
        output.failure = failure
        return output
    }

    private static func fromSensor(_ kind: BiometricFrame.Kind) -> Bool {
        kind == .hello || kind == .enrol || kind == .auth || kind == .cancel
    }

    private static func shapeValid(_ frame: BiometricFrame) -> Bool {
        let size = BiometricProtocol.secretSize
        switch frame.kind {
        case .hello: return frame.number == 0 && frame.payload.isEmpty
        case .enrol: return frame.number != 0 && frame.payload.count == 8 + size
        case .auth: return frame.number != 0 && frame.payload.count == 8 + 2 * size
        case .cancel: return frame.number != 0 && frame.payload.isEmpty
        case .ready, .result: return false
        }
    }
}

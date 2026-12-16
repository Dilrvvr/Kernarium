// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The wire of the fingerprint stream against the golden frames the sensor's own codec is held to.
struct BiometricProtocolTests {
    private let nonce = BiometricFixture.nonce

    @Test func everyFrameTheSensorSendsIsReadAsTheFixtureSays() throws {
        var reader = BiometricFrameReader()
        let hello = reader.feed(try BiometricFixture.bytes("guest-hello"))
        #expect(hello.failure == nil)
        #expect(hello.frames == [BiometricFrame(kind: .hello, nonce: nonce, number: 0)])

        let enrol = BiometricFrameReader.read(try BiometricFixture.bytes("guest-enrol"))
        let subject = try #require(enrol.frames.first?.subject)
        #expect(enrol.frames.first?.kind == .enrol)
        #expect(enrol.frames.first?.number == 1)
        #expect(subject.user == 10)
        #expect(subject.template == 0x0102_0304)
        #expect(subject.enrolmentNonce == BiometricFixture.enrolmentNonce)
        #expect(subject.tag == nil)

        let auth = BiometricFrameReader.read(try BiometricFixture.bytes("guest-auth"))
        let scan = try #require(auth.frames.first?.subject)
        #expect(auth.frames.first?.kind == .auth)
        #expect(auth.frames.first?.number == 2)
        #expect(scan.tag == BiometricFixture.tag)
        #expect(scan.enrolmentNonce == BiometricFixture.enrolmentNonce)

        let cancel = BiometricFrameReader.read(try BiometricFixture.bytes("guest-cancel"))
        #expect(cancel.frames == [BiometricFrame(kind: .cancel, nonce: nonce, number: 2)])
    }

    @Test func everyFrameTheHostSendsIsTheFixturesBytes() throws {
        #expect(BiometricFrame.ready(nonce: nonce).encoded() == (try BiometricFixture.bytes("host-ready")))
        let results: [(String, UInt64, BiometricFrame.Outcome)] = [
            ("host-result-match", 2, .match), ("host-result-miss", 2, .miss), ("host-result-cancel", 3, .cancel),
            ("host-result-unavailable", 3, .unavailable), ("host-result-timeout", 3, .timeout),
        ]
        for (name, number, outcome) in results {
            let frame = BiometricFrame.result(nonce: nonce, number: number, outcome: outcome)
            #expect(frame.encoded() == (try BiometricFixture.bytes(name)), "\(name)")
        }
        let tagged = BiometricFrame.result(nonce: nonce, number: 1, outcome: .match, tag: BiometricFixture.tag)
        #expect(tagged.encoded() == (try BiometricFixture.bytes("host-result-enrol-match-with-tag")))
    }

    @Test func theEncodersOfTheSensorsFramesAgreeWithTheFixture() throws {
        // The test double of the sensor must be the sensor: its frames are the fixture's.
        let enrol = BiometricFrame(
            kind: .enrol, nonce: nonce, number: 1,
            payload: BiometricFrame.subjectPayload(
                .init(user: 10, template: 0x0102_0304, enrolmentNonce: BiometricFixture.enrolmentNonce, tag: nil)))
        #expect(enrol.encoded() == (try BiometricFixture.bytes("guest-enrol")))
        let auth = BiometricFrame(
            kind: .auth, nonce: nonce, number: 2,
            payload: BiometricFrame.subjectPayload(
                .init(
                    user: 10, template: 0x0102_0304, enrolmentNonce: BiometricFixture.enrolmentNonce,
                    tag: BiometricFixture.tag)))
        #expect(auth.encoded() == (try BiometricFixture.bytes("guest-auth")))
    }

    @Test func everyFrameTheHostMustRefuseIsRefused() throws {
        // The fixture's `reject-guest-*` lines are what the sensor must never send; each ends the stream.
        let lines = try BiometricFixture.read().filter { $0.name.hasPrefix("reject-guest-") }
        #expect(lines.count >= 12)
        for line in lines {
            let output = BiometricFrameReader.read(line.bytes)
            #expect(output.failure != nil, "\(line.name)")
            #expect(output.frames.isEmpty, "\(line.name)")
        }
    }

    @Test func theHostsOwnKindsAreNotAcceptedFromTheSensor() throws {
        for name in ["host-ready", "host-result-match", "host-result-enrol-match-with-tag"] {
            #expect(BiometricFrameReader.read(try BiometricFixture.bytes(name)).failure == .kind, "\(name)")
        }
    }

    @Test func aStreamIsReadWhateverWayItIsCut() throws {
        let stream = try ["guest-hello", "guest-enrol", "guest-cancel", "guest-auth"].flatMap {
            try BiometricFixture.bytes($0)
        }
        let whole = BiometricFrameReader.read(stream)
        #expect(whole.frames.map(\.kind) == [.hello, .enrol, .cancel, .auth])
        for size in [1, 2, 3, 7, 27, 28, 29, 55, 56, 100] {
            var reader = BiometricFrameReader()
            var frames: [BiometricFrame] = []
            var start = 0
            while start < stream.count {
                let end = min(start + size, stream.count)
                let output = reader.feed(stream[start..<end])
                #expect(output.failure == nil, "cut every \(size)")
                frames += output.frames
                start = end
            }
            #expect(frames == whole.frames, "cut every \(size)")
            #expect(reader.pendingByteCount == 0)
        }
    }

    @Test func aFrameThatIsNotWholeIsPendingNotAFrame() throws {
        let bytes = try BiometricFixture.bytes("guest-auth")
        var reader = BiometricFrameReader()
        let output = reader.feed(bytes.dropLast())
        #expect(output.frames.isEmpty)
        #expect(output.failure == nil)
        #expect(reader.pendingByteCount == bytes.count - 1)
        #expect(reader.feed(bytes.suffix(1)).frames.count == 1)
    }

    @Test func aFailureIsFinal() throws {
        var reader = BiometricFrameReader()
        #expect(reader.feed(try BiometricFixture.bytes("reject-guest-version-0")).failure == .version)
        // Whole frames after it are not read.
        let after = reader.feed(try BiometricFixture.bytes("guest-hello"))
        #expect(after.frames.isEmpty)
        #expect(after.failure != nil)
    }

    @Test func aHeaderIsJudgedAsSoonAsItIsWhole() throws {
        // A length the wire does not allow ends the stream before the payload that would follow.
        let bytes = try BiometricFixture.bytes("reject-host-length-129")
        var reader = BiometricFrameReader()
        #expect(reader.feed(bytes.prefix(BiometricProtocol.headerSize)).failure == .length)
        var other = BiometricFrameReader()
        #expect(other.feed(try BiometricFixture.bytes("reject-host-version-2")).failure == .version)
    }

    @Test func aFrameThatCannotBeEncodedIsNone() {
        let frame = BiometricFrame(kind: .result, nonce: nonce, number: 1, payload: [UInt8](repeating: 1, count: 129))
        #expect(frame.encoded() == nil)
        #expect(BiometricFrame(kind: .ready, nonce: [1, 2, 3], number: 0).encoded() == nil)
    }

    @Test func subjectIsOnlyOfASetupOrAScan() throws {
        #expect(BiometricFrame(kind: .cancel, nonce: nonce, number: 1).subject == nil)
        // A payload of the wrong size for its kind has no subject.
        #expect(BiometricFrame(kind: .enrol, nonce: nonce, number: 1, payload: [1, 2, 3]).subject == nil)
        let scanBytes = try BiometricFixture.bytes("guest-auth")
        var frame = try #require(BiometricFrameReader.read(scanBytes).frames.first)
        frame.kind = .enrol
        #expect(frame.subject == nil)
    }
}

extension BiometricFrameReader {
    /// One whole stream at once.
    static func read(_ bytes: [UInt8]) -> Output {
        var reader = BiometricFrameReader()
        return reader.feed(bytes)
    }
}

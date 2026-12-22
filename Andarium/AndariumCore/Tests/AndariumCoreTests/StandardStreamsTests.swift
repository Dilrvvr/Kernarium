// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// What a launch does with a piped standard output and error, on private
/// descriptors: no test here touches the process's own.
struct StandardStreamsTests {
    /// A pipe whose own write end never blocks, so a redirect that failed
    /// fails the test instead of hanging it.
    private func privatePipe() throws -> (read: Int32, write: Int32) {
        var ends: [Int32] = [0, 0]
        try #require(pipe(&ends) == 0)
        try #require(fcntl(ends[1], F_SETFL, O_NONBLOCK) == 0)
        return (ends[0], ends[1])
    }

    /// Standard output and error are two pipes: redirecting one leaves the
    /// other, and each takes far more than a pipe holds once it is redirected.
    @Test func eachPipeIsDiscardedOnItsOwn() throws {
        let (output, error) = (try privatePipe(), try privatePipe())
        defer { for end in [output.read, output.write, error.read, error.write] { close(end) } }
        try #require(StandardStreams.discardIfPipe(output.write))
        #expect(Foundation.write(error.write, "kept", 4) == 4)
        var kept = [UInt8](repeating: 0, count: 4)
        #expect(Foundation.read(error.read, &kept, 4) == 4 && kept == Array("kept".utf8))
        try #require(StandardStreams.discardIfPipe(error.write))
        for (read, write) in [output, error] { expectDiscarded(read: read, write: write) }
    }

    private func expectDiscarded(read: Int32, write: Int32) {
        let chunk = [UInt8](repeating: 0x78, count: 4096)
        var written = 0
        for _ in 0..<1024 { written += Foundation.write(write, chunk, chunk.count) }
        #expect(written == 1024 * chunk.count)
        // The pipe's own write end is gone: its reader sees the end of the data.
        var byte: UInt8 = 0
        #expect(Foundation.read(read, &byte, 1) == 0)
    }

    @Test func aDescriptorThatIsNotAPipeIsLeftAlone() throws {
        let path = NSTemporaryDirectory() + "standard-streams-\(UUID().uuidString)"
        let file = open(path, O_WRONLY | O_CREAT, 0o600)
        try #require(file >= 0)
        defer { close(file); unlink(path) }
        #expect(!StandardStreams.discardIfPipe(file))
        #expect(Foundation.write(file, "kept", 4) == 4)
        #expect(try String(contentsOfFile: path, encoding: .utf8) == "kept")
        #expect(!StandardStreams.discardIfPipe(-1))
    }

    @Test func aHarnessTestHostedOrMacLaunchKeepsItsOutput() {
        func discards(_ environment: [String: String] = [:], hosted: Bool = false, onMac: Bool = false) -> Bool {
            StandardStreams.discardsPipedOutput(environment: environment, isHosted: hosted, isiOSAppOnMac: onMac)
        }
        #expect(discards())
        #expect(discards(["HOME": "/var/mobile"]))
        #expect(!discards(["XCTestConfigurationFilePath": "/tmp/x"]))
        #expect(!discards(["DEVICECTL_CHILD_FOO": "1"]))
        #expect(!discards(["ANDARIUM_STATS": "1"]))
        #expect(!discards(["KERNARIUM_VCPU_COUNT": "2"]))
        #expect(!discards(hosted: true))
        #expect(!discards(onMac: true))
    }
}

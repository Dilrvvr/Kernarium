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

    /// What the launch hook does with two private pipes: whether each still
    /// reaches its reader afterwards.
    private func launch(
        _ environment: [String: String] = [:], hosted: Bool = false, onMac: Bool = false, developer: Bool = false
    ) throws -> [Bool] {
        let pipes = [try privatePipe(), try privatePipe()]
        defer { for pipe in pipes { close(pipe.read); close(pipe.write) } }
        StandardStreams.discardPipedOutput(
            environment: environment, isHosted: hosted, isiOSAppOnMac: onMac, isDeveloperBuild: developer,
            descriptors: pipes.map(\.write))
        return pipes.map { reaches($0) }
    }

    private func reaches(_ pipe: (read: Int32, write: Int32)) -> Bool {
        #expect(Foundation.write(pipe.write, "kept", 4) == 4)
        #expect(fcntl(pipe.read, F_SETFL, O_NONBLOCK) == 0)
        var bytes = [UInt8](repeating: 0, count: 4)
        return Foundation.read(pipe.read, &bytes, 4) == 4 && bytes == Array("kept".utf8)
    }

    @Test(arguments: [[:], ["HOME": "/var/mobile"], ["DEVICECTL_CHILD_FOO": "1"], ["MESA_GLSL": "1"]])
    func aLaunchOfItsOwnDiscardsBothPipes(environment: [String: String]) throws {
        #expect(try launch(environment) == [false, false])
    }

    @Test(arguments: [
        "XCTestConfigurationFilePath", "ANDARIUM_STATS", "KERNARIUM_VCPU_COUNT", "UML_GPU_FRAME_STATS",
        "DARWIN_UML_LOG",
    ])
    func aHarnessOrDiagnosticLaunchKeepsBothPipes(variable: String) throws {
        #expect(try launch([variable: "1"]) == [true, true])
    }

    @Test func aHostedOrMacLaunchKeepsBothPipes() throws {
        #expect(try launch(hosted: true) == [true, true])
        #expect(try launch(onMac: true) == [true, true])
    }

    @Test func aDevelopersBuildKeepsBothPipes() throws {
        #expect(try launch(developer: true) == [true, true])
    }

    /// The descriptor of `/dev/null` is not for a child process to inherit.
    @Test func devNullIsOpenedForWritingAndClosedOnExec() throws {
        let pipe = try privatePipe()
        defer { close(pipe.read); close(pipe.write) }
        var flags: [Int32] = []
        let redirected = StandardStreams.discardIfPipe(
            pipe.write,
            openNull: {
                flags.append($0)
                return open("/dev/null", $0)
            })
        #expect(redirected)
        #expect(flags == [O_WRONLY | O_CLOEXEC])
        // The stream itself is inherited as it was.
        #expect(fcntl(pipe.write, F_GETFD) & FD_CLOEXEC == 0)
    }

    @Test func anInterruptedCallIsMadeAgain() throws {
        let pipe = try privatePipe()
        defer { close(pipe.read); close(pipe.write) }
        var opens = 0
        var duplicates = 0
        let redirected = StandardStreams.discardIfPipe(
            pipe.write,
            openNull: {
                opens += 1
                guard opens > 1 else {
                    errno = EINTR
                    return -1
                }
                return open("/dev/null", $0)
            },
            duplicate: {
                duplicates += 1
                guard duplicates > 1 else {
                    errno = EINTR
                    return -1
                }
                return dup2($0, $1)
            })
        #expect(redirected && opens == 2 && duplicates == 2)
        expectDiscarded(read: pipe.read, write: pipe.write)
    }

    @Test func anotherFailureEndsItAndLeavesThePipe() throws {
        let pipe = try privatePipe()
        defer { close(pipe.read); close(pipe.write) }
        var opens = 0
        let redirected = StandardStreams.discardIfPipe(
            pipe.write,
            openNull: { _ in
                opens += 1
                errno = EMFILE
                return -1
            })
        #expect(!redirected && opens == 1)
        #expect(reaches(pipe))
    }

    /// `/dev/null` can open on the very descriptor, when another thread closed
    /// it: it is left open, and inherited like a stream.
    @Test func devNullOpenedOnTheDescriptorItselfStaysOpen() throws {
        let pipe = try privatePipe()
        defer { close(pipe.read); close(pipe.write) }
        let redirected = StandardStreams.discardIfPipe(
            pipe.write,
            openNull: { flags in
                let null = open("/dev/null", flags)
                #expect(dup2(null, pipe.write) == pipe.write)
                #expect(close(null) == 0)
                #expect(fcntl(pipe.write, F_SETFD, FD_CLOEXEC) == 0)
                return pipe.write
            })
        #expect(redirected)
        #expect(fcntl(pipe.write, F_GETFD) & FD_CLOEXEC == 0)
        expectDiscarded(read: pipe.read, write: pipe.write)
    }
}

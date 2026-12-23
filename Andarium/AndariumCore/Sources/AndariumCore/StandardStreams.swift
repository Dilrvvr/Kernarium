// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Standard output and error of a process a debugger launched. StikDebug
/// gives the app pipes to the debugger connection; once nothing reads them (the
/// device locks, iPhone Mirroring ends), a `print` blocks in `write` and the
/// watchdog ends the process.
public enum StandardStreams {
    /// The variables of a harness or a diagnostic launch, which reads the output.
    private static let harnessPrefixes = ["ANDARIUM_", "KERNARIUM_", "UML_", "DARWIN_UML_"]

    /// Whether a launch discards what it writes to a piped standard output and
    /// error. A launch that states a variable of a harness or a diagnostic run,
    /// a test host, a hosted run, an iPad app on a Mac and a developer's build
    /// (Debug, or the Simulator's) read their output, so they keep it.
    public static func discardsPipedOutput(
        environment: [String: String], isHosted: Bool, isiOSAppOnMac: Bool, isDeveloperBuild: Bool
    ) -> Bool {
        if isHosted || isiOSAppOnMac || isDeveloperBuild { return false }
        return !environment.keys.contains { name in
            name == "XCTestConfigurationFilePath" || harnessPrefixes.contains { name.hasPrefix($0) }
        }
    }

    /// The launch's redirect: each of `descriptors` that is a pipe is discarded,
    /// unless the launch keeps its output. Call it before anything else writes:
    /// a write that runs while its pipe is replaced fails and can raise
    /// `SIGPIPE`.
    public static func discardPipedOutput(
        environment: [String: String], isHosted: Bool, isiOSAppOnMac: Bool, isDeveloperBuild: Bool,
        descriptors: [Int32] = [STDOUT_FILENO, STDERR_FILENO]
    ) {
        guard
            discardsPipedOutput(
                environment: environment, isHosted: isHosted, isiOSAppOnMac: isiOSAppOnMac,
                isDeveloperBuild: isDeveloperBuild)
        else { return }
        for descriptor in descriptors { discardIfPipe(descriptor) }
    }

    /// Points `descriptor` at `/dev/null` when it is a pipe, so all later output
    /// to it is discarded and never blocks; any other kind of descriptor is
    /// left as it is. `dup2` changes only this process's descriptor, not the
    /// open file description it shared with other descriptors and processes.
    /// Returns whether it redirected. `openNull` and `duplicate` are `open` and
    /// `dup2`.
    @discardableResult
    static func discardIfPipe(
        _ descriptor: Int32,
        openNull: (Int32) -> Int32 = { open("/dev/null", $0) },
        duplicate: (Int32, Int32) -> Int32 = { dup2($0, $1) }
    ) -> Bool {
        var status = stat()
        guard fstat(descriptor, &status) == 0, (status.st_mode & S_IFMT) == S_IFIFO else { return false }
        let null = uninterrupted { openNull(O_WRONLY | O_CLOEXEC) }
        guard null >= 0 else { return false }
        // `descriptor` was closed meanwhile and `/dev/null` opened on it: it is
        // where it belongs, and stays open across an exec as a stream does.
        guard null != descriptor else { return fcntl(descriptor, F_SETFD, 0) == 0 }
        defer { close(null) }
        return uninterrupted { duplicate(null, descriptor) } >= 0
    }

    /// `call`'s result, asked again while a signal interrupted it.
    private static func uninterrupted(_ call: () -> Int32) -> Int32 {
        while true {
            let result = call()
            if result >= 0 || errno != EINTR { return result }
        }
    }
}

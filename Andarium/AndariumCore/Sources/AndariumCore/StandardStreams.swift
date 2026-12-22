// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Standard output and error of a process a debugger launched. StikDebug
/// gives the app pipes to the debugger connection; once nothing reads them (the
/// device locks, iPhone Mirroring ends), a `print` blocks in `write` and the
/// watchdog ends the process.
public enum StandardStreams {
    /// Whether a launch discards what it writes to a piped standard output and
    /// error. A harness launch (`devicectl`, the `ANDARIUM_` and `KERNARIUM_`
    /// variables), a test host, a hosted run and an iPad app on a Mac read
    /// their output, so they keep it.
    public static func discardsPipedOutput(
        environment: [String: String], isHosted: Bool, isiOSAppOnMac: Bool
    ) -> Bool {
        if isHosted || isiOSAppOnMac { return false }
        return !environment.keys.contains {
            $0 == "XCTestConfigurationFilePath" || $0.hasPrefix("DEVICECTL_CHILD_")
                || $0.hasPrefix("ANDARIUM_") || $0.hasPrefix("KERNARIUM_")
        }
    }

    /// Points `descriptor` at `/dev/null` when it is a pipe, so all later output
    /// to it is discarded and never blocks; any other kind of descriptor is
    /// left as it is. `dup2` changes only this process's descriptor, not the
    /// open file description it shared with other descriptors and processes.
    /// Returns whether it redirected.
    @discardableResult
    public static func discardIfPipe(_ descriptor: Int32) -> Bool {
        var status = stat()
        guard fstat(descriptor, &status) == 0, (status.st_mode & S_IFMT) == S_IFIFO else { return false }
        let null = open("/dev/null", O_WRONLY)
        guard null >= 0 else { return false }
        defer { close(null) }
        return dup2(null, descriptor) >= 0
    }
}

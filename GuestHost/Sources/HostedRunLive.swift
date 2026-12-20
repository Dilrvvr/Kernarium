// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore
import MachO

extension HostedRun {
    /// Whether this process runs inside another application.
    nonisolated static let current = isHosted(
        executablePath: ProcessExecutable.path(), mainBundlePath: Bundle.main.bundlePath)

    /// The name the application that hosts this process shows for itself
    /// (`hostDisplayName`): nil where the process is no hosted run, and where
    /// the host gives none.
    nonisolated static let currentHostName: String? = {
        guard current, let executable = ProcessExecutable.path() else { return nil }
        return hostDisplayName(executablePath: executable)
    }()
}

/// Where the system says this process's executable is.
nonisolated enum ProcessExecutable {
    /// The path the kernel recorded when it started the process, which no
    /// library of the process can change, and failing that the one dyld
    /// reports; nil when neither is read.
    static func path() -> String? {
        kernelPath() ?? dyldPath()
    }

    private static func kernelPath() -> String? {
        var request: [Int32] = [CTL_KERN, KERN_PROCARGS2, getpid()]
        var size = 0
        guard sysctl(&request, UInt32(request.count), nil, &size, nil, 0) == 0, size > 0, size <= 4 << 20 else {
            return nil
        }
        var bytes = [UInt8](repeating: 0, count: size)
        guard sysctl(&request, UInt32(request.count), &bytes, &size, nil, 0) == 0 else { return nil }
        return HostedRun.executablePath(fromProcessArguments: Array(bytes.prefix(size)))
    }

    private static func dyldPath() -> String? {
        var size: UInt32 = 0
        _ = _NSGetExecutablePath(nil, &size)
        guard size > 0 else { return nil }
        var buffer = [CChar](repeating: 0, count: Int(size))
        guard _NSGetExecutablePath(&buffer, &size) == 0 else { return nil }
        return String(validatingCString: buffer)
    }
}

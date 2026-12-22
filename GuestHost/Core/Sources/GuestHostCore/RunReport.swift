// SPDX-License-Identifier: GPL-2.0-or-later

/// The copyable end-of-run report. The caller supplies its localized last
/// line, whose elapsed time is absent when a run never started for lack of memory.
public enum RunReport {
    public static func text(
        appName: String, appVersion: String, release: String, kernel: String,
        vCPUs: Int, memoryMiB: Int, uptimeSeconds: Int?, memoryRefused: Bool,
        ending: (String?) -> String
    ) -> String {
        let elapsed = memoryRefused ? nil : uptimeSeconds.map(Formats.elapsed)
        return [
            "\(appName) \(appVersion) · \(release)",
            "\(kernel) · \(Formats.vcpus(vCPUs)) · \(Formats.size(mib: memoryMiB, in: nil))",
            ending(elapsed),
        ].joined(separator: "\n")
    }
}

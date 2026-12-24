// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Testing

struct RunReportTests {
    @Test(arguments: [false, true])
    func theHeaderNamesTheApplicationAndElapsedTimeRequiresARun(memoryRefused: Bool) {
        let report = RunReport.text(
            appName: "Example", appVersion: "1.0 (1)", release: "release", kernel: "Linux",
            vCPUs: 1, memoryMiB: 1536, uptimeSeconds: 197, memoryRefused: memoryRefused
        ) { elapsed in
            elapsed ?? "no elapsed time"
        }
        #expect(
            report == "Example 1.0 (1) · release\nLinux · 1 vCPU · 1.5 GiB\n"
                + (memoryRefused ? "no elapsed time" : "3:17"))
    }

    /// Where no size of memory fits, the guest has none, and the line says the processors alone.
    @Test func theHeaderLeavesOutAMemorySizeNoGuestHas() {
        let report = RunReport.text(
            appName: "Example", appVersion: "1.0 (1)", release: "release", kernel: "Linux",
            vCPUs: 2, memoryMiB: 0, uptimeSeconds: nil, memoryRefused: true
        ) { _ in "ended" }
        #expect(report == "Example 1.0 (1) · release\nLinux · 2 vCPUs\nended")
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation
import Testing
@testable import Andarium

/// The launch hook in the test host, which reads its output and so keeps it.
struct LaunchStandardStreamsTests {
    private func identity(_ descriptor: Int32) -> [Int64] {
        var status = stat()
        fstat(descriptor, &status)
        return [Int64(status.st_dev), Int64(bitPattern: status.st_ino), Int64(status.st_mode)]
    }

    @Test func theLaunchHookLeavesStandardOutputAndErrorAlone() {
        let before = [identity(STDOUT_FILENO), identity(STDERR_FILENO)]
        AndariumApp.discardPipedOutputAtLaunch()
        #expect([identity(STDOUT_FILENO), identity(STDERR_FILENO)] == before)
    }
}

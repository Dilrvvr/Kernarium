// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

/// Runs each test of a suite at a task priority above the package's other
/// tests, for a suite whose checks are counted in real time.
///
/// Swift Testing starts every test of the package at once, at the default
/// priority. For the first seconds of a whole run the tests that block a
/// thread (a file call, a child process, a lock) or compute fill that
/// priority's pool, which is as wide as the host has cores, and the first
/// `Task.sleep`, continuation or `Task` of any other test at that priority
/// waits behind them, ten seconds on a busy host where the suite alone takes
/// one. A test that this trait starts, and every task it creates, run at
/// `priority`, whose pool the burst does not touch.
struct AheadOfTheBurstTrait: SuiteTrait, TestTrait, TestScoping {
    let priority: TaskPriority

    var isRecursive: Bool { true }

    func provideScope(
        for test: Test, testCase: Test.Case?, performing function: @Sendable () async throws -> Void
    ) async throws {
        // A suite's own scope has no test to run: only a test case is moved.
        guard testCase != nil else { return try await function() }
        try await withoutActuallyEscaping(function) { function in
            let work = Task(priority: priority) { try await function() }
            try await withTaskCancellationHandler { try await work.value } onCancel: { work.cancel() }
        }
    }
}

extension Trait where Self == AheadOfTheBurstTrait {
    /// The suite's tests run above the default priority (see `AheadOfTheBurstTrait`).
    static var aheadOfTheBurst: Self { Self(priority: .userInitiated) }
}

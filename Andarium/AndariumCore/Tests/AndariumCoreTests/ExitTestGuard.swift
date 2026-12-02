// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

/// What a suite with exit tests does in the process it runs in.
enum ExitTestEnvironmentVerdict: Equatable, Sendable {
    /// No variable of the environment can answer a control lookup of an exit test.
    case run
    /// `SWT_EXIT_TEST_ID` itself is set. A test only sees it in an exit-test child that could not find its test and
    /// fell through to a normal run of the whole plan.
    case endProcess
    /// These variables are proper prefixes of a control variable's name (sorted), so a lookup of that name finds them.
    case refuse(prefixes: [String])
}

enum ExitTestEnvironment {
    /// The variable the parent sets so that its child runs one exit test and nothing else.
    static let childID = "SWT_EXIT_TEST_ID"
    /// The variables Swift Testing reads to start an exit test and to run it in the child.
    static let controlNames = [childID, "SWT_BACKCHANNEL", "SWT_CAPTURED_VALUES"]
    /// The status of a process the guard ended, `EX_CONFIG` of `sysexits.h`: not a status an exit test asks for.
    static let endStatus: Int32 = 78

    /// The decision as a function of the environment alone. The names are compared byte for byte, as the lookup does
    /// (it compares as many bytes as the variable's name has).
    static func verdict(for environment: [String: String]) -> ExitTestEnvironmentVerdict {
        if environment[childID] != nil { return .endProcess }
        let shadowing = environment.keys.filter { key in
            controlNames.contains { $0.utf8.count > key.utf8.count && $0.utf8.starts(with: key.utf8) }
        }
        return shadowing.isEmpty ? .run : .refuse(prefixes: shadowing.sorted())
    }
}

/// An exit-test suite that cannot run because of the environment.
struct ExitTestGuardRefusal: Error, Equatable, CustomStringConvertible {
    let prefixes: [String]

    var description: String {
        let names = prefixes.map { "'\($0)'" }.joined(separator: ", ")
        return "exit tests not run: the environment variable \(names) would answer a lookup of Swift Testing's own "
            + "variables, which this toolchain matches by prefix, and every exit-test child would rerun the whole plan"
    }
}

/// Keeps the exit tests of the suites that carry it from multiplying processes. This toolchain's Swift Testing looks
/// its control variables up by prefix, so a variable named `SW` answers the lookup of `SWT_EXIT_TEST_ID`, and a child
/// that cannot find its exit test then runs the whole plan, which starts the exit tests again.
///
/// - A process that has the exact `SWT_EXIT_TEST_ID` is such a child: it ends at once, as soon as the plan is built
///   (`prepare`, before any test of the plan has started) and again before each test of the suite, and the parent
///   records an exit test that failed.
/// - A process with a variable that is a proper prefix of a control variable's name does not run the suite's tests;
///   each records an issue instead.
///
/// Remove it, with the `exitTestsGuarded` traits, when the platform's Testing binary matches the variables by exact
/// name and an exit-test child that cannot find its test stops (swift-testing pull requests 2040 and 2055).
struct ExitTestGuardTrait: SuiteTrait, TestTrait, TestScoping {
    var environment: @Sendable () -> [String: String] = { ProcessInfo.processInfo.environment }
    /// Ends the process. Only a double returns, and nothing runs after it.
    var terminate: @Sendable (_ status: Int32, _ message: String) -> Void = ExitTestGuardTrait.terminateThisProcess

    var isRecursive: Bool { true }

    func prepare(for test: Test) async throws {
        _ = try admitsTests()
    }

    func provideScope(
        for test: Test, testCase: Test.Case?, performing function: @Sendable () async throws -> Void
    ) async throws {
        guard try admitsTests() else { return }
        try await function()
    }

    /// Whether the tests may run; a refusal throws, which Swift Testing records as the issue of each test.
    private func admitsTests() throws -> Bool {
        switch ExitTestEnvironment.verdict(for: environment()) {
        case .run:
            return true
        case .endProcess:
            terminate(
                ExitTestEnvironment.endStatus,
                "\(ExitTestEnvironment.childID) is set in a process that reached a test: an exit-test child that "
                    + "could not find its test fell through to a normal run. Ending it.\n")
            return false
        case .refuse(let prefixes):
            throw ExitTestGuardRefusal(prefixes: prefixes)
        }
    }

    private static func terminateThisProcess(status: Int32, message: String) {
        FileHandle.standardError.write(Data(message.utf8))
        _exit(status)
    }
}

extension Trait where Self == ExitTestGuardTrait {
    /// A suite with exit tests carries this (see `ExitTestGuardTrait`); `ExitTestSourceRuleTests` requires it.
    static var exitTestsGuarded: Self { Self() }
}

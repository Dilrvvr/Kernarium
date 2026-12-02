// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Synchronization
import Testing

/// The decision of `ExitTestGuardTrait` as a function of the environment. No test of this file sets a variable or
/// starts an exit test: the dangerous environments are only dictionaries.
struct ExitTestEnvironmentTests {
    private static let childID = "SWT_EXIT_TEST_ID"

    @Test(arguments: [
        ("an empty environment", [String: String]()),
        ("an ordinary environment", ["PATH": "/usr/bin", "HOME": "/home", "TMPDIR": "/tmp/"]),
        ("a name that starts alike, without being a prefix", ["SWIFT_X": "1"]),
        ("a longer name with the prefix SWT_", ["SWT_OTHER": "1"]),
        ("a short name that is not a prefix", ["SX": "1"]),
        ("a name of another case", ["swt": "1", "Sw": "1", "swt_exit_test_id": "1"]),
        ("the other Swift Testing variables", ["SWT_SF_SYMBOLS_ENABLED": "1", "SWT_USE_LEGACY_TEST_DISCOVERY": "1"]),
        ("a name that extends a control variable's name", ["SWT_EXIT_TEST_ID_X": "1", "SWT_BACKCHANNELS": "1"]),
        ("BACKCHANNEL set on purpose, under its full name", ["SWT_BACKCHANNEL": "3"]),
        ("CAPTURED_VALUES set on purpose, under its full name", ["SWT_CAPTURED_VALUES": "4"]),
        ("both of them set on purpose", ["SWT_BACKCHANNEL": "3", "SWT_CAPTURED_VALUES": "4"]),
    ])
    func anEnvironmentWithoutAShadowingNameRuns(_ label: String, _ environment: [String: String]) {
        #expect(ExitTestEnvironment.verdict(for: environment) == .run, "\(label)")
    }

    @Test(arguments: [
        ("the exact name alone", ["SWT_EXIT_TEST_ID": "{}"]),
        ("the exact name among others", ["SWT_EXIT_TEST_ID": "{}", "PATH": "/usr/bin", "SWT_BACKCHANNEL": "3"]),
        ("all three names set on purpose", ["SWT_EXIT_TEST_ID": "{}", "SWT_BACKCHANNEL": "3", "SWT_CAPTURED_VALUES": "4"]),
        ("the exact name with a prefix beside it", ["SWT_EXIT_TEST_ID": "{}", "SW": "/scratch"]),
        ("the exact name with an empty value", ["SWT_EXIT_TEST_ID": ""]),
    ])
    func theExactChildNameEndsTheProcess(_ label: String, _ environment: [String: String]) {
        #expect(ExitTestEnvironment.verdict(for: environment) == .endProcess, "\(label)")
    }

    @Test(arguments: [
        "S", "SW", "SWT", "SWT_",
        // A prefix of the exit-test ID.
        "SWT_E", "SWT_EXIT", "SWT_EXIT_TEST_I",
        // A prefix of the back channel's name, and one of the captured values'.
        "SWT_B", "SWT_BACKCHANNE", "SWT_C", "SWT_CAPTURED_VALUE",
    ])
    func aProperPrefixOfAControlNameRefuses(_ name: String) {
        #expect(ExitTestEnvironment.verdict(for: [name: "/scratch"]) == .refuse(prefixes: [name]))
        #expect(ExitTestEnvironment.verdict(for: [name: "", "PATH": "/usr/bin"]) == .refuse(prefixes: [name]))
    }

    @Test func everyPrefixIsNamedInOrder() {
        let environment = ["SWT_": "1", "S": "1", "SWT_B": "1", "SW": "1", "SWIFT_X": "1", "SWT_OTHER": "1"]
        #expect(ExitTestEnvironment.verdict(for: environment) == .refuse(prefixes: ["S", "SW", "SWT_", "SWT_B"]))
    }

    @Test func aNameWithNoBytesIsAPrefixOfEverything() {
        // The lookup compares as many bytes as a variable's name has, so an empty name matches any request.
        #expect(ExitTestEnvironment.verdict(for: ["": "1"]) == .refuse(prefixes: [""]))
    }

    @Test func theChildNameWinsOverEveryPrefix() {
        // A process that fell through is ended whatever else its environment holds.
        let environment = [Self.childID: "{}", "S": "1", "SWT_": "1"]
        #expect(ExitTestEnvironment.verdict(for: environment) == .endProcess)
    }

    @Test func theControlNamesAreTheOnesSwiftTestingStartsExitTestsWith() {
        #expect(ExitTestEnvironment.controlNames == [Self.childID, "SWT_BACKCHANNEL", "SWT_CAPTURED_VALUES"])
        #expect(ExitTestEnvironment.endStatus != 0)
    }
}

/// The trait on a fake environment, with a double in place of the end of the process.
struct ExitTestGuardTraitTests {
    private final class Calls: Sendable {
        private let entries = Mutex<[String]>([])
        func add(_ entry: String) { entries.withLock { $0.append(entry) } }
        var all: [String] { entries.withLock { $0 } }
    }

    private static func trait(_ environment: [String: String], _ calls: Calls) -> ExitTestGuardTrait {
        ExitTestGuardTrait(
            environment: { environment },
            terminate: { status, message in calls.add("terminate \(status) \(message.contains("SWT_EXIT_TEST_ID"))") })
    }

    private static func scope(_ trait: ExitTestGuardTrait, _ calls: Calls) async throws {
        try await trait.provideScope(for: try #require(Test.current), testCase: nil) { calls.add("body") }
    }

    @Test func aCleanEnvironmentRunsTheTests() async throws {
        let calls = Calls()
        let trait = Self.trait(["PATH": "/usr/bin", "SWT_BACKCHANNEL": "3"], calls)
        try await trait.prepare(for: try #require(Test.current))
        try await Self.scope(trait, calls)
        #expect(calls.all == ["body"])
    }

    @Test func aProcessWithTheChildNameIsEndedBeforeAnyBodyAndAtPlanTime() async throws {
        let calls = Calls()
        let trait = Self.trait(["SWT_EXIT_TEST_ID": "{}", "SW": "/scratch"], calls)
        let expected = "terminate \(ExitTestEnvironment.endStatus) true"
        try await trait.prepare(for: try #require(Test.current))
        #expect(calls.all == [expected], "the plan is the first place it is caught")
        try await Self.scope(trait, calls)
        #expect(calls.all == [expected, expected], "and again before a test, which then does not run")
    }

    @Test func aPrefixRefusesEveryTestAndEndsNothing() async throws {
        let calls = Calls()
        let trait = Self.trait(["SW": "/scratch", "SWT_B": "1", "PATH": "/usr/bin"], calls)
        let refusal = ExitTestGuardRefusal(prefixes: ["SW", "SWT_B"])
        // Swift Testing records an error thrown by `prepare` as an issue of the test and does not run it, and one thrown
        // by a scope as the issue of its test case.
        await #expect(throws: refusal) { try await trait.prepare(for: try #require(Test.current)) }
        await #expect(throws: refusal) { try await Self.scope(trait, calls) }
        #expect(calls.all.isEmpty, "no body ran and no process was ended")
        #expect(refusal.description.contains("'SW', 'SWT_B'"))
    }

    @Test func theTraitScopesEveryTestOfASuite() {
        #expect(ExitTestGuardTrait().isRecursive)
    }
}

/// Every test file that holds an exit test belongs to a suite that carries `ExitTestGuardTrait`.
struct ExitTestSourceRuleTests {
    /// The call that makes a test an exit test. It is split so that no line of this file holds it whole, and the
    /// scan of this file finds none.
    static let call = "processExits" + "With"
    static let guardName = "exitTestsGuarded"

    /// The top-level declarations of one source file that hold an exit test: each one's own lines (its attributes
    /// and its first line) and whether they carry the guard. A declaration starts at a line with no indentation. An
    /// exit test in an extension, a helper or a test outside a suite is found like one in a suite, and is guarded only
    /// by the guard on that declaration's own attributes: a suite's trait covers the tests nested in it.
    static func declarationsWithExitTests(in source: String) -> [(header: String, guarded: Bool)] {
        var found: [(header: String, guarded: Bool)] = []
        var attributes: [String] = []
        var header: String?
        var holdsExitTest = false

        func close() {
            if let header, holdsExitTest { found.append((header, header.contains(guardName))) }
            header = nil
            holdsExitTest = false
        }

        for line in source.split(separator: "\n", omittingEmptySubsequences: false) {
            let text = String(line)
            let trimmed = text.trimmingCharacters(in: .whitespaces)
            if trimmed.isEmpty || trimmed.hasPrefix("//") { continue }
            let indented = text.first == " " || text.first == "\t"
            // The lines of an attribute that is not complete yet belong to the declaration it precedes.
            if !attributes.isEmpty && (indented || trimmed.hasPrefix(")") || trimmed.hasPrefix("]")) {
                attributes.append(text)
                continue
            }
            if indented {
                if text.contains(call) { holdsExitTest = true }
                continue
            }
            if text.hasPrefix("}") || text.hasPrefix(")") || text.hasPrefix("]") || text.hasPrefix("import ") {
                continue
            }
            if text.hasPrefix("@") && !text.contains("{") && !text.contains(" struct ") && !text.contains(" func ") {
                if attributes.isEmpty { close() }
                attributes.append(text)
                continue
            }
            if attributes.isEmpty { close() }
            header = (attributes + [text]).joined(separator: "\n")
            attributes = []
            if text.contains(call) { holdsExitTest = true }
        }
        close()
        return found
    }

    @Test func aSuiteThatCarriesTheGuardPasses() {
        let source = """
            import Testing

            /// A doc comment that names \(Self.call) is not an exit test.
            @Suite(.\(Self.guardName))
            struct Guarded {
                @Test func a() async { await #expect(\(Self.call): .success) { } }
                @Test func b() async { await #expect(\(Self.call): .failure) { } }
            }
            """
        let found = Self.declarationsWithExitTests(in: source)
        #expect(found.count == 1 && found.allSatisfy(\.guarded))
    }

    @Test func theGuardOnItsOwnLinesOrAmongOtherTraitsPasses() {
        let source = """
            @Suite(
                .serialized,
                .\(Self.guardName)
            )
            struct Wrapped {
                @Test func a() async { await #expect(\(Self.call): .success) { } }
            }

            @Suite(.timeLimit(.minutes(1)), .\(Self.guardName)) struct OneLine {
                @Test func a() async { await #expect(\(Self.call): .success) { } }
            }

            @Test(.\(Self.guardName)) func free() async {
                await #expect(\(Self.call): .success) { }
            }
            """
        let found = Self.declarationsWithExitTests(in: source)
        #expect(found.count == 3 && found.allSatisfy(\.guarded))
    }

    @Test func anExitTestWithoutTheGuardIsFound() {
        let source = """
            struct Bare {
                @Test func a() async { await #expect(\(Self.call): .success) { } }
            }

            @Suite(.serialized)
            struct OtherTraits {
                @Test func a() async { await #expect(\(Self.call): .success) { } }
            }

            @Suite(.\(Self.guardName)) struct Guarded {
                @Test func a() async { await #expect(\(Self.call): .success) { } }
            }

            @Test func free() async {
                await #expect(\(Self.call): .success) { }
            }

            extension Guarded {
                @Test func more() async { await #expect(\(Self.call): .success) { } }
            }

            private func helper() async {
                await #expect(\(Self.call): .success) { }
            }
            """
        let found = Self.declarationsWithExitTests(in: source)
        #expect(found.map(\.guarded) == [false, false, true, false, false, false])
        #expect(found[1].header.hasPrefix("@Suite(.serialized)\nstruct OtherTraits"))
    }

    @Test func aSuiteWithoutAnExitTestIsNotInvolved() {
        let source = """
            @Suite(.\(Self.guardName))
            struct NoExitTests {
                @Test func a() { }
            }

            struct Plain {
                @Test func a() { #expect(true) }
                // await #expect(\(Self.call): .success) { }
            }
            """
        #expect(Self.declarationsWithExitTests(in: source).isEmpty)
    }

    @Test func everyTestFileWithAnExitTestCarriesTheGuard() throws {
        var directory = URL(fileURLWithPath: #filePath)
        directory.deleteLastPathComponent()
        let manager = FileManager.default
        let names = try #require(manager.enumerator(atPath: directory.path)).compactMap { $0 as? String }
            .filter { $0.hasSuffix(".swift") }.sorted()
        // The scan has found this package's sources, this file among them.
        #expect(names.contains(URL(fileURLWithPath: #filePath).lastPathComponent))

        var unguarded: [String] = []
        var exitTests = 0
        for name in names {
            let source = try String(contentsOf: directory.appending(path: name), encoding: .utf8)
            for declaration in Self.declarationsWithExitTests(in: source) {
                exitTests += 1
                if !declaration.guarded {
                    unguarded.append("\(name): \(declaration.header.split(separator: "\n").last ?? "")")
                }
            }
        }
        #expect(unguarded.isEmpty, "put the suite under `.\(Self.guardName)` (see ExitTestGuardTrait): \(unguarded)")
        // Without any exit test left, delete the guard and this rule together.
        #expect(exitTests > 0)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

// The request to Android and its answer (`EdgesProtocol.swift`), against the
// golden vectors the helper's own test reads too.

private func payload(_ text: String) -> EdgesPayload? {
    if text == "off" { return .off }
    return EdgesBody(parsing: text).map { .shape($0) }
}

struct EdgesBodyTests {
    @Test func everyBodyOfTheFixtureCanonicalizesToItsGoldenBytesAndDigest() {
        #expect(!EdgesFixture.canons.isEmpty)
        for row in EdgesFixture.canons {
            guard let parsed = payload(row.body) else {
                Issue.record("\(row.name): \(row.body) does not parse")
                continue
            }
            #expect(parsed.canonical == row.canonical, "\(row.name)")
            #expect(parsed.digest == row.digest, "\(row.name)")
        }
    }

    @Test func everyShapeAndRangeRowOfTheFixtureHasItsCanonicalBodyAndDigest() {
        #expect(EdgesFixture.shapes.count > 80)
        for row in EdgesFixture.shapes + EdgesFixture.ranges {
            guard let parsed = payload(row.body) else {
                Issue.record("\(row.name): \(row.body) does not parse")
                continue
            }
            #expect(parsed.canonical == row.canonical, "\(row.name)")
            #expect(parsed.digest == row.digest, "\(row.name)")
            // The canonical text parses to the same value, and says itself.
            #expect(payload(row.canonical) == parsed, "\(row.name)")
        }
    }

    @Test func theHelperRulesOfTheTestsAgreeWithTheFixtureOnEveryDisplay() throws {
        for row in EdgesFixture.shapes + EdgesFixture.ranges {
            let display = try #require(EdgesFixture.displays[row.display], "\(row.name)")
            let helper = EdgesHelperRules.Display(width: display.width, height: display.height, dpi: display.dpi)
            // `off` has no body to refuse.
            guard let body = payload(row.body)?.body else { continue }
            let refusal = EdgesHelperRules.refusal(of: body, on: helper)
            if row.refusal != nil {
                #expect(refusal != nil, "\(row.name) is refused by the helper")
            } else {
                #expect(refusal == nil, "\(row.name) is accepted by the helper (\(refusal ?? ""))")
            }
        }
    }

    @Test func aBodyWithADeviationFromTheGrammarDoesNotParse() {
        for text in [
            "", "top=- bottom=- rt=1 rb=1", "top=- bottom=- rt=1 rb=1 pad=1 ", " top=- bottom=- rt=1 rb=1 pad=1",
            "top=-  bottom=- rt=1 rb=1 pad=1", "top=- bottom=- rt=1 rb=1 pad=-1", "top=- bottom=- rt=1 rb=1 pad=100000",
            "top=0,1,2 bottom=- rt=1 rb=1 pad=1", "top=0,1,2,3 bottom=1 rt=1 rb=1 pad=1",
            "top=l:0,1,2,3 bottom=1,2,3 rt=1 rb=1 pad=1", "top=0,1,2,3\tbottom=- rt=1 rb=1 pad=1", "off ",
        ] where text != "off " {
            #expect(EdgesBody(parsing: text) == nil, "\(text)")
        }
        #expect(payload("off ") == nil)
    }

    @Test func thePaddingIsWhereTheCornerCrossesTheDiagonal() {
        // ceil(radius * (1 - sqrt(1/2))).
        #expect(EdgesBody.padding(forTopRadius: 0) == 0)
        #expect(EdgesBody.padding(forTopRadius: 124) == 37)
        #expect(EdgesBody.padding(forTopRadius: 95) == 28)
        #expect(EdgesBody.padding(forTopRadius: 118) == 35)
        #expect(EdgesBody.padding(forTopRadius: 110) == 33)
        #expect(EdgesBody.padding(forTopRadius: 64) == 19)
        #expect(EdgesBody.padding(forTopRadius: 62) == 19)
    }
}

struct EdgesRequestTests {
    @Test func everyRequestOfTheFixtureParsesToItsFieldsAndEncodesToTheSameLine() throws {
        #expect(!EdgesFixture.requests.isEmpty)
        for row in EdgesFixture.requests {
            guard case .request(let request) = EdgesRequest.parse(row.line) else {
                Issue.record("\(row.name): \(row.line) does not parse")
                continue
            }
            #expect(request.id == row.id, "\(row.name)")
            #expect(request.generation == row.generation, "\(row.name)")
            #expect(request.mode.rawValue == row.mode, "\(row.name)")
            #expect(request.payload.canonical == row.canonical, "\(row.name)")
            #expect(request.payload.digest == row.digest, "\(row.name)")
            #expect(request.line == row.line, "\(row.name)")
            #expect(row.line.utf8.count <= EdgesProtocol.maximumRequestBytes, "\(row.name)")
            // The host builds exactly that line from the fields.
            let built = try #require(EdgesRequest(
                id: row.id, generation: row.generation, mode: request.mode, payload: request.payload), "\(row.name)")
            #expect(built.line == row.line, "\(row.name)")
        }
    }

    @Test func everyLineTheGrammarRefusesIsAnsweredAsTheFixtureSays() {
        #expect(EdgesFixture.syntaxes.count > 50)
        for row in EdgesFixture.syntaxes {
            switch EdgesRequest.parse(row.line) {
            case .request:
                Issue.record("\(row.name): \(row.line) parses")
            case .refused(let answer):
                #expect(answer.line == row.answer, "\(row.name)")
                #expect(EdgesAnswer(parsing: row.answer) == answer, "\(row.name)")
            }
        }
    }

    @Test func theModeSaysWhetherTheHelperMayCommit() throws {
        let body = EdgesPayload.shape(EdgesBody(top: nil, band: nil, topRadius: 64, bottomRadius: 64, padding: 19))
        let apply = try #require(EdgesRequest(id: "0000000a", generation: 3, mode: .apply, payload: body))
        let check = try #require(EdgesRequest(id: "0000000b", generation: 3, mode: .check, payload: body))
        #expect(apply.line == "v=1 n=0000000a g=3 m=a top=- bottom=- rt=64 rb=64 pad=19")
        #expect(check.line == "v=1 n=0000000b g=3 m=c top=- bottom=- rt=64 rb=64 pad=19")
        let off = try #require(EdgesRequest(id: "0000000c", generation: 99999, mode: .apply, payload: .off))
        #expect(off.line == "v=1 n=0000000c g=99999 m=a off")
    }

    @Test func aRequestOutsideTheProtocolIsNotBuilt() {
        let body = EdgesPayload.shape(EdgesBody(top: nil, band: nil, topRadius: 1, bottomRadius: 1, padding: 1))
        #expect(EdgesRequest(id: "3F9A01C2", generation: 1, mode: .apply, payload: body) == nil)
        #expect(EdgesRequest(id: "3f9a01c", generation: 1, mode: .apply, payload: body) == nil)
        #expect(EdgesRequest(id: "3f9a01cg", generation: 1, mode: .apply, payload: body) == nil)
        #expect(EdgesRequest(id: "3f9a01c2", generation: 0, mode: .apply, payload: body) == nil)
        #expect(EdgesRequest(id: "3f9a01c2", generation: 100000, mode: .apply, payload: body) == nil)
        // The longest line the grammar writes is 104 bytes, inside the 116
        // the helper reads.
        let long = EdgesPayload.shape(EdgesBody(
            top: .init(anchor: .right, x: -99999, y: 99999, width: 99999, height: 99999),
            band: .init(width: 99999, height: 99999), topRadius: 99999, bottomRadius: 99999, padding: 99999))
        #expect(EdgesRequest(id: "ffffffff", generation: 99999, mode: .apply, payload: long)?.line.utf8.count == 104)
        // A line over the cap is refused as syntax, before anything else is read.
        let over = "v=1 n=3f9a01c2 g=1 m=a top=- bottom=- rt=1 rb=1 pad=1" + String(repeating: " ", count: 70)
        #expect(over.utf8.count > EdgesProtocol.maximumRequestBytes)
        #expect(EdgesRequest.parse(over) == .refused(EdgesAnswer(
            subject: .none, generation: nil, digest: .none, state: .refused(.syntax))))
    }

    @Test func aFreshIdIsEightLowerCaseHexDigits() {
        var generator = SystemRandomNumberGenerator()
        for _ in 0..<50 {
            let id = EdgesRequest.freshID(using: &generator)
            #expect(id.count == 8 && id.allSatisfy { $0.isHexDigit && !$0.isUppercase }, "\(id)")
        }
        #expect(Set((0..<50).map { _ in EdgesRequest.randomID() }).count > 40)
    }
}

struct EdgesAnswerTests {
    @Test func everyAnswerOfTheFixtureParsesToItsFieldsAndWritesTheSameBytes() {
        #expect(!EdgesFixture.answers.isEmpty)
        for row in EdgesFixture.answers {
            guard let answer = EdgesAnswer(parsing: row.line) else {
                Issue.record("\(row.name): \(row.line) does not parse")
                continue
            }
            switch answer.subject {
            case .request(let id): #expect(id == row.id, "\(row.name)")
            case .boot: #expect(row.id == "boot", "\(row.name)")
            case .none: #expect(row.id == "-", "\(row.name)")
            }
            #expect(answer.generation.map(String.init) ?? "-" == row.generation, "\(row.name)")
            switch answer.digest {
            case .value(let digest): #expect(digest == row.digest, "\(row.name)")
            case .off: #expect(row.digest == "off", "\(row.name)")
            case .none: #expect(row.digest == "-", "\(row.name)")
            }
            #expect(answer.state.text == row.state, "\(row.name)")
            #expect(answer.line == row.line, "\(row.name)")
            #expect(row.line.utf8.count <= EdgesProtocol.maximumAnswerBytes, "\(row.name)")
        }
    }

    @Test func everyStateIsInTheFixtureAndRoundTrips() {
        let states = ["pending", "applied", "lost", "off", "refused:syntax", "refused:version", "refused:range",
                      "refused:busy", "refused:quarantined", "error:commit", "error:verify"]
        for state in states {
            #expect(EdgesFixture.answers.contains { $0.state == state }, "\(state) has a vector")
            #expect(EdgesAnswer.State(text: state)?.text == state, "\(state)")
        }
        #expect(!EdgesAnswer.State.pending.isFinal)
        #expect(EdgesAnswer.State.applied.isFinal)
    }

    @Test func aLineBreakAfterTheAnswerIsAllowedAndNothingElseIs() {
        let line = "v=1 n=3f9a01c2 g=1 d=0a829a34 s=applied"
        #expect(EdgesAnswer(parsing: line + "\n") == EdgesAnswer(parsing: line))
        #expect(EdgesAnswer(parsing: line + "\r\n") == EdgesAnswer(parsing: line))
        #expect(EdgesAnswer(parsing: line)?.state == .applied)
    }

    @Test func theBytesAreBoundedAndCheckedBeforeTheyAreText() {
        let line = "v=1 n=3f9a01c2 g=1 d=0a829a34 s=applied"
        let wanted = EdgesAnswer(parsing: line)
        // One ASCII line ending, of either kind, and no other.
        #expect(EdgesAnswer(parsingOutput: Data((line + "\n").utf8)) == wanted)
        #expect(EdgesAnswer(parsingOutput: Data((line + "\r\n").utf8)) == wanted)
        #expect(EdgesAnswer(parsingOutput: Data(line.utf8)) == wanted)
        #expect(EdgesAnswer(parsingOutput: Data((line + "\n\n").utf8)) == nil)
        #expect(EdgesAnswer(parsingOutput: Data((line + String(repeating: "\n", count: 32)).utf8)) == nil, "a flood of line endings")
        #expect(EdgesAnswer(parsingOutput: Data((line + "\r").utf8)) == nil)
        #expect(EdgesAnswer(parsingOutput: Data((line + "\u{2028}").utf8)) == nil)
        #expect(EdgesAnswer(parsingOutput: Data((line + "\u{85}").utf8)) == nil)
        #expect(EdgesAnswer(parsingOutput: Data((line + "\n\u{2029}").utf8)) == nil)
        #expect(EdgesAnswer(parsingOutput: Data((line + "\0").utf8)) == nil)
        #expect(EdgesAnswer(parsingOutput: Data(("é" + line).utf8)) == nil)
        #expect(EdgesAnswer(parsingOutput: Data([0xFF, 0xFE] + Array(line.utf8))) == nil, "bytes that are not text at all")
        #expect(EdgesAnswer(parsingOutput: Data(repeating: 0x41, count: 5 * 1024 * 1024)) == nil)
        // The answer is 64 bytes at most, besides its line ending.
        let longest = "v=1 n=3f9a01c2 g=99999 d=0a829a34 s=refused:quarantined"
        #expect(longest.utf8.count <= 64 && EdgesAnswer(parsing: longest) != nil)
        #expect(EdgesAnswer(parsing: longest + "      ") == nil)
    }

    @Test func aResultThatIsNotOneShortLineIsUnexpectedWhateverItsStatus() {
        let line = "v=1 n=3f9a01c2 g=1 d=0a829a34 s=applied"
        let answer = EdgesAnswer(parsing: line)
        #expect(EdgesShell.outcome(status: 0, stdout: Data((line + "\n").utf8)) == .answer(answer!))
        for status in [0, 4, 5, 6] as [Int] {
            for tail in [String(repeating: "\n", count: 32), "\u{2028}", "\n\n"] {
                let output = (status == 0 ? line : "timeout 1 idle") + tail
                if case .unexpected = EdgesShell.outcome(status: status, stdout: Data(output.utf8)) {} else {
                    Issue.record("status \(status) with a tail of \(tail.unicodeScalars.map(\.value)) was accepted")
                }
            }
        }
        if case .unexpected = EdgesShell.outcome(status: 0, stdout: Data(repeating: 0x20, count: 10_000)) {} else {
            Issue.record("a long output was accepted")
        }
        #expect(EdgesShell.outcome(status: 4, stdout: Data("timeout 1 idle\n".utf8)) == .timedOut(pendingSeen: true, state: "idle"))
    }

    @Test func anAnswerTheHelperDoesNotWriteIsMalformed() {
        for text in [
            "", "applied", "v=2 n=3f9a01c2 g=1 d=0a829a34 s=applied", "v=1 g=1 n=3f9a01c2 d=0a829a34 s=applied",
            "v=1 n=3F9A01C2 g=1 d=0a829a34 s=applied", "v=1 n=3f9a01c g=1 d=0a829a34 s=applied",
            "v=1 n=3f9a01c2 g=100000 d=0a829a34 s=applied", "v=1 n=3f9a01c2 g=x d=0a829a34 s=applied",
            "v=1 n=3f9a01c2 g=1 d=0A829A34 s=applied", "v=1 n=3f9a01c2 g=1 d=0a829a3 s=applied",
            "v=1 n=3f9a01c2 g=1 d=0a829a34 s=done", "v=1 n=3f9a01c2 g=1 d=0a829a34 s=refused:other",
            "v=1 n=3f9a01c2 g=1 d=0a829a34 s=error:other", "v=1 n=3f9a01c2 g=1 d=0a829a34 s=applied extra",
            "v=1  n=3f9a01c2 g=1 d=0a829a34 s=applied", "v=1 n=3f9a01c2 g=1 d=0a829a34",
            "v=1 n=3f9a01c2 g=1 d=0a829a34 s=refused:quarantined " + String(repeating: "x", count: 20),
            "pending v=1 n=3f9a01c2 g=1 d=0a829a34 s=applied",
        ] {
            #expect(EdgesAnswer(parsing: text) == nil, "\(text)")
        }
    }

    @Test func theBootAnswerIsOnlyAHintWithNoGeneration() {
        let boot = EdgesAnswer(parsing: "v=1 n=boot g=- d=0a829a34 s=applied")
        #expect(boot?.subject == .boot)
        #expect(boot?.generation == nil)
        #expect(boot?.digest == .value("0a829a34"))
    }
}

struct EdgesShellTests {
    private func request(
        _ mode: EdgesRequest.Mode = .apply, id: String = "3f9a01c2", generation: Int = 7
    ) throws -> EdgesRequest {
        let body = EdgesBody(
            top: .init(x: 0, y: 28, width: 189, height: 73), band: .init(width: 322, height: 68), topRadius: 124,
            bottomRadius: 124, padding: 37)
        return try #require(EdgesRequest(id: id, generation: generation, mode: mode, payload: .shape(body)))
    }

    @Test func theCommandChecksTheUserWritesTheKeyAndWaitsForTheIdAndGeneration() throws {
        let command = EdgesShell.command(for: try request())
        let line = "v=1 n=3f9a01c2 g=7 m=a top=0,28,189,73 bottom=322,68 rt=124 rb=124 pad=37"
        let expected = "u=$(am get-current-user); r=$(pm list users | grep -c running); "
            + "if [ \"$u\" != 0 ] || [ \"$r\" != 1 ]; then echo \"ineligible $u $r\"; exit 5; fi; "
            + "settings put global kernarium_display_edges '\(line)' || { echo noput; exit 6; }; "
            + "i=0; p=0; while [ $i -lt 300 ]; do s=$(getprop sys.kernarium.edges.state); "
            + "case \"$s\" in \"v=1 n=3f9a01c2 g=7 \"*\" s=pending\") p=1;; \"v=1 n=3f9a01c2 g=7 \"*) echo \"$s\"; exit 0;; esac; "
            + "i=$((i+1)); sleep 0.1; done; echo \"timeout $p $s\"; exit 4"
        #expect(command == expected)
        // The user check comes before the write.
        let check = try #require(command.range(of: "exit 5"))
        let write = try #require(command.range(of: "settings put"))
        #expect(check.lowerBound < write.lowerBound)
    }

    @Test func thereIsOneBoundOfThirtySecondsToAnswerAndThirtyFiveForTheShell() throws {
        // 300 reads of 0.1 s, and nothing else that ends the wait: no separate bound for the job's start.
        let command = EdgesShell.command(for: try request())
        #expect(command.contains("[ $i -lt 300 ]") && command.contains("sleep 0.1"))
        #expect(!command.contains("nostart") && !command.contains("-ge 30"))
        #expect(EdgesShell.answerLimit == .seconds(30))
        #expect(EdgesShell.shellLimit == .seconds(35))
        #expect(EdgesShell.shellLimit > EdgesShell.answerLimit)
        #expect(EdgesShell.readCount == 300)
    }

    @Test func aCheckWritesTheSameKeyAsAnApplyWithItsOwnMode() throws {
        #expect(EdgesShell.command(for: try request(.check)).contains("m=c top=0,28,189,73"))
    }

    @Test func theResultsMapAsTheDesignSays() throws {
        let line = "v=1 n=3f9a01c2 g=7 d=0a829a34 s=applied"
        let answer = EdgesAnswer(parsing: line)!
        #expect(EdgesShell.outcome(status: 0, output: line + "\n") == .answer(answer))
        #expect(EdgesShell.outcome(status: 4, output: "timeout 0 \n") == .timedOut(pendingSeen: false, state: ""))
        #expect(EdgesShell.outcome(status: 4, output: "timeout 1 v=1 n=3f9a01c2 g=7 d=- s=pending\n")
            == .timedOut(pendingSeen: true, state: "v=1 n=3f9a01c2 g=7 d=- s=pending"))
        #expect(EdgesShell.outcome(status: 4, output: "timeout 0 v=1 n=boot g=- d=- s=off\n")
            == .timedOut(pendingSeen: false, state: "v=1 n=boot g=- d=- s=off"))
        #expect(EdgesShell.outcome(status: 5, output: "ineligible 0 2\n") == .ineligible(user: "0", running: "2"))
        #expect(EdgesShell.outcome(status: 5, output: "ineligible 10 1\n") == .ineligible(user: "10", running: "1"))
        #expect(EdgesShell.outcome(status: 6, output: "noput\n") == .notWritten)
    }

    @Test func anyOtherOutputOrStatusIsAFailure() {
        let line = "v=1 n=3f9a01c2 g=7 d=0a829a34 s=applied"
        let cases: [(Int?, String)] = [
            (nil, line), (1, line), (2, line), (127, ""), (0, ""), (0, "hello"), (0, line + "\n" + line),
            (0, "v=1 n=3f9a01c2 g=7 d=0a829a34 s=pending"), (0, "timeout 1 "), (3, "nostart idle"), (3, line),
            (4, "timeout "), (4, "timeout 2 idle"), (4, "timeout idle"), (4, "timeout1 idle"), (4, "nostart idle"), (4, line),
            (5, "ineligible"), (5, "ineligible 0"), (5, "ineligible 0 1 2"), (5, "noput"), (6, "ineligible 0 2"),
            (6, "noput extra"), (7, "noput"), (-1, line),
        ]
        for (status, output) in cases {
            if case .unexpected = EdgesShell.outcome(status: status, output: output) { continue }
            Issue.record("\(String(describing: status)) \(output) is not a failure")
        }
    }

    #if os(macOS)
    /// The shell runs `command` with the guest's tools replaced by `stubs` (functions: `am`, `pm`, `settings`,
    /// `getprop` and a `sleep` that does not wait), and says what the command's exit status and output came to.
    private func run(_ command: String, stubs: String) throws -> (status: Int32, output: String) {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/bin/sh")
        process.arguments = ["-c", "\(stubs); \(command)"]
        let pipe = Pipe()
        process.standardOutput = pipe
        process.standardError = FileHandle.nullDevice
        process.standardInput = FileHandle.nullDevice
        try process.run()
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(decoding: data, as: UTF8.self))
    }

    private func stubs(
        user: String = "0", running: Int = 1, put: Bool = true, properties: [String], counter: URL
    ) -> String {
        // The property reads give `properties` in order, and then the last one again.
        let reads = properties.enumerated().map { "[ $n -eq \($0.offset + 1) ] && echo '\($0.element)' && return" }
            .joined(separator: "; ")
        let users = String(repeating: "running\\n", count: running)
        return "am() { echo \(user); }; pm() { printf '\(users)'; }; settings() { \(put ? "return 0" : "return 1"); }; "
            + "sleep() { :; }; getprop() { n=$(cat '\(counter.path)' 2>/dev/null || echo 0); n=$((n+1)); echo $n > '\(counter.path)'; "
            + "\(reads); echo '\(properties.last ?? "")'; }"
    }

    private func counterFile() -> URL {
        FileManager.default.temporaryDirectory.appendingPathComponent("edges-shell-\(UUID().uuidString)")
    }

    /// The loop's meaning, run against stubs of the guest's tools: the answer for this id and generation ends it,
    /// an answer for another request does not, `pending` does not, and with no final answer in 300 reads the end
    /// is `timeout`, which says whether `pending` was seen.
    @Test func theLoopEndsOnTheFinalAnswerOfThisRequestAndOnNothingElse() throws {
        let command = EdgesShell.command(for: try request())
        let counter = counterFile()
        defer { try? FileManager.default.removeItem(at: counter) }
        let pending = "v=1 n=3f9a01c2 g=7 d=- s=pending"
        let final = "v=1 n=3f9a01c2 g=7 d=0a829a34 s=applied"
        let other = "v=1 n=ffffffff g=7 d=0a829a34 s=applied"
        let otherGeneration = "v=1 n=3f9a01c2 g=8 d=0a829a34 s=applied"
        let answered = try run(command, stubs: stubs(properties: [other, otherGeneration, pending, pending, final], counter: counter))
        #expect(answered.status == 0 && answered.output == final + "\n")
        #expect(try String(contentsOf: counter, encoding: .utf8).trimmingCharacters(in: .newlines) == "5")
        try? FileManager.default.removeItem(at: counter)
        let neverStarted = try run(command, stubs: stubs(properties: [other], counter: counter))
        #expect(neverStarted.status == 4 && neverStarted.output == "timeout 0 \(other)\n")
        // 300 reads and no more.
        #expect(try String(contentsOf: counter, encoding: .utf8).trimmingCharacters(in: .newlines) == "300")
        try? FileManager.default.removeItem(at: counter)
        let neverFinished = try run(command, stubs: stubs(properties: [pending], counter: counter))
        #expect(neverFinished.status == 4 && neverFinished.output == "timeout 1 \(pending)\n")
    }

    @Test func theUserCheckAndTheWriteEndTheCommandBeforeAnyRead() throws {
        let command = EdgesShell.command(for: try request())
        let counter = counterFile()
        defer { try? FileManager.default.removeItem(at: counter) }
        let property = "v=1 n=3f9a01c2 g=7 d=0a829a34 s=applied"
        let anotherUser = try run(command, stubs: stubs(user: "10", properties: [property], counter: counter))
        #expect(anotherUser.status == 5 && anotherUser.output == "ineligible 10 1\n")
        let twoUsers = try run(command, stubs: stubs(running: 2, properties: [property], counter: counter))
        #expect(twoUsers.status == 5 && twoUsers.output == "ineligible 0 2\n")
        let notWritten = try run(command, stubs: stubs(put: false, properties: [property], counter: counter))
        #expect(notWritten.status == 6 && notWritten.output == "noput\n")
        #expect(!FileManager.default.fileExists(atPath: counter.path), "the property is not read")
        // What the shell prints maps to the outcomes the host acts on.
        #expect(EdgesShell.outcome(status: Int(anotherUser.status), output: anotherUser.output) == .ineligible(user: "10", running: "1"))
        #expect(EdgesShell.outcome(status: Int(notWritten.status), output: notWritten.output) == .notWritten)
    }
    #endif
}

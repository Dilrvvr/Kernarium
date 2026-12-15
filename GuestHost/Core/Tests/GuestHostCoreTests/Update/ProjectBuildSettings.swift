// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What a build setting is for one configuration of Andarium's Xcode project, read from the project file and
/// the configuration files it names, the way the build resolves it. It follows only what a test needs of a
/// setting such as the bundle identifier, which names another setting (`$(BUNDLE_IDENTIFIER_SUFFIX)`) that a
/// configuration file sets: a setting that is defined nowhere, a condition other than `config=`, and a
/// reference with a modifier or a nested reference are errors, never a guess, so that a change in how the
/// project spells a value fails the test that reads it.
struct ProjectBuildSettings {
    enum Failure: Error, Equatable, CustomStringConvertible {
        case undefined(String)
        case unsupported(String)
        case missingFile(String)
        case loop(String)
        case project(String)

        var description: String {
            switch self {
            case .undefined(let name): "the build setting \(name) is defined nowhere the project reads"
            case .unsupported(let what): "\(what) is not something the test's reading of build settings follows"
            case .missingFile(let path): "the configuration file \(path) does not exist"
            case .loop(let what): "\(what) refers to itself"
            case .project(let what): "the project file \(what)"
            }
        }
    }

    struct Assignment: Equatable {
        struct Condition: Equatable {
            let key: String
            let value: String
        }

        let name: String
        let conditions: [Condition]
        let value: String
    }

    let configuration: String
    /// The assignments of each level the build reads, the highest first: the target's settings, the
    /// project's, and the configuration file of the project's configuration.
    private let levels: [[Assignment]]

    /// The settings of `configuration` for the target and the project given as the project file holds them,
    /// and for the configuration file `file`, whose own `#include` files `read` returns (nil for a file that
    /// does not exist).
    init(
        configuration: String, target: [String: String], project: [String: String], file: URL, read: (URL) -> String?
    ) throws {
        guard let text = read(file) else { throw Failure.missingFile(file.path) }
        self.configuration = configuration
        levels = [
            Self.assignments(of: target), Self.assignments(of: project),
            try Self.assignments(in: text, at: file, read: read, depth: 0),
        ]
    }

    /// The settings of `configuration` of the application target in the repository's `Andarium.xcodeproj`, a
    /// JSON file with trailing commas (the format Xcode 27 reads), and the configuration file it lists.
    ///
    /// `appending` adds lines to the end of the configuration file named by its last path component, for a test
    /// that asks what a changed file would make of a setting; the repository's files are never written.
    static func read(configuration: String, appending: (file: String, lines: String)? = nil) throws
        -> ProjectBuildSettings
    {
        let projectFile = repositoryFile("Andarium/Andarium.xcodeproj/project.xcproj")
        let data = try Data(contentsOf: projectFile)
        guard let root = try JSONSerialization.jsonObject(with: data, options: [.json5Allowed]) as? [String: Any],
            let targets = root["targets"] as? [[String: Any]],
            let app = targets.first(where: { $0["name"] as? String == "Andarium" }),
            let configurations = root["configurations"] as? [[String: Any]],
            let listed = configurations.first(where: { $0["name"] as? String == configuration }),
            let path = listed["file"] as? String
        else { throw Failure.project("has no target Andarium or no configuration \(configuration) with a file") }
        // The paths of the configuration files are relative to the folder that holds the project.
        let folder = projectFile.deletingLastPathComponent().deletingLastPathComponent()
        return try ProjectBuildSettings(
            configuration: configuration,
            target: strings(of: app["build-settings"]), project: strings(of: root["build-settings"]),
            file: URL(fileURLWithPath: path, relativeTo: folder).standardizedFileURL,
            read: { url in
                guard let text = try? String(contentsOf: url, encoding: .utf8) else { return nil }
                return url.lastPathComponent == appending?.file ? text + "\n" + (appending?.lines ?? "") + "\n" : text
            })
    }

    /// Where the repository's files are, from this file's own place in it.
    static func repositoryFile(_ path: String) -> URL {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<6 { url.deleteLastPathComponent() }
        return url.appending(path: path)
    }

    /// The value of the build setting `name` for the configuration, with every reference in it resolved.
    func value(of name: String) throws -> String {
        try value(of: name, from: 0, depth: 0)
    }

    // MARK: Resolving

    private func value(of name: String, from level: Int, depth: Int) throws -> String {
        guard depth < 32 else { throw Failure.loop(name) }
        for index in level..<levels.count {
            if let assignment = try chosen(name, in: levels[index]) {
                return try expand(assignment.value, of: name, at: index, depth: depth + 1)
            }
        }
        throw Failure.undefined(name)
    }

    /// The assignment of `name` in one level that applies to the configuration: one with a condition is the
    /// more specific, and of equals the last is the one the build takes.
    private func chosen(_ name: String, in level: [Assignment]) throws -> Assignment? {
        var plain: Assignment?
        var conditional: Assignment?
        for assignment in level where assignment.name == name {
            var applies = true
            var unsupported: Assignment.Condition?
            for condition in assignment.conditions {
                if condition.key == "config", !condition.value.contains("*") {
                    if condition.value != configuration { applies = false }
                } else {
                    unsupported = unsupported ?? condition
                }
            }
            guard applies else { continue }
            if let unsupported { throw Failure.unsupported("\(name)[\(unsupported.key)=\(unsupported.value)]") }
            if assignment.conditions.isEmpty { plain = assignment } else { conditional = assignment }
        }
        return conditional ?? plain
    }

    /// `text`, the value of `name` at `level`, with each `$(NAME)` or `${NAME}` replaced by that setting's
    /// value, and `$(inherited)` by the value of `name` at the levels below.
    private func expand(_ text: String, of name: String, at level: Int, depth: Int) throws -> String {
        var result = ""
        var index = text.startIndex
        while index < text.endIndex {
            let next = text.index(after: index)
            guard text[index] == "$", next < text.endIndex, text[next] == "(" || text[next] == "{" else {
                result.append(text[index])
                index = next
                continue
            }
            let open = text[next]
            let close: Character = open == "(" ? ")" : "}"
            var nesting = 1
            var cursor = text.index(after: next)
            let start = cursor
            while cursor < text.endIndex {
                if text[cursor] == open {
                    nesting += 1
                } else if text[cursor] == close {
                    nesting -= 1
                    if nesting == 0 { break }
                }
                cursor = text.index(after: cursor)
            }
            guard cursor < text.endIndex else { throw Failure.unsupported("an unclosed reference in \(text)") }
            let inner = String(text[start..<cursor])
            if inner == "inherited" {
                result += try value(of: name, from: level + 1, depth: depth)
            } else if !inner.isEmpty, inner.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "_" }) {
                result += try value(of: inner, from: 0, depth: depth)
            } else {
                throw Failure.unsupported("$\(open)\(inner)\(close)")
            }
            index = text.index(after: cursor)
        }
        return result
    }

    // MARK: Reading

    /// The settings of a project file's `build-settings` as text: a list is its words.
    private static func strings(of settings: Any?) -> [String: String] {
        var result: [String: String] = [:]
        for (key, value) in settings as? [String: Any] ?? [:] {
            if let text = value as? String {
                result[key] = text
            } else if let words = value as? [String] {
                result[key] = words.joined(separator: " ")
            }
        }
        return result
    }

    /// The assignments of a project file's settings, whose keys are a name with its conditions in brackets.
    private static func assignments(of settings: [String: String]) -> [Assignment] {
        settings.compactMap { assignment(left: $0.key, value: $0.value) }
    }

    /// The assignments of a configuration file in the order the build reads them, those of the files it
    /// includes (`#include`; `#include?` when the file may be missing) at the place of the line.
    static func assignments(in text: String, at file: URL, read: (URL) -> String?, depth: Int) throws -> [Assignment] {
        guard depth < 16 else { throw Failure.loop(file.path) }
        var found: [Assignment] = []
        for raw in text.split(omittingEmptySubsequences: false, whereSeparator: \.isNewline) {
            // `//` starts a comment anywhere in a line of a configuration file.
            let line = (String(raw).components(separatedBy: "//").first ?? "").trimmingCharacters(in: .whitespaces)
            if line.hasPrefix("#include") {
                guard let open = line.firstIndex(of: "\""), let close = line.lastIndex(of: "\""), open < close else {
                    continue
                }
                let path = String(line[line.index(after: open)..<close])
                let target = URL(fileURLWithPath: path, relativeTo: file.deletingLastPathComponent())
                    .standardizedFileURL
                guard let included = read(target) else {
                    if line.hasPrefix("#include?") { continue }
                    throw Failure.missingFile(target.path)
                }
                found += try assignments(in: included, at: target, read: read, depth: depth + 1)
                continue
            }
            // The first `=` outside the brackets of the conditions separates the name from the value.
            var bracket = 0
            var equals: String.Index?
            for index in line.indices {
                switch line[index] {
                case "[": bracket += 1
                case "]": bracket -= 1
                case "=" where bracket == 0 && equals == nil: equals = index
                default: break
                }
            }
            guard let equals else { continue }
            let left = String(line[..<equals]).trimmingCharacters(in: .whitespaces)
            let value = String(line[line.index(after: equals)...]).trimmingCharacters(in: .whitespaces)
            if let assignment = assignment(left: left, value: value) { found.append(assignment) }
        }
        return found
    }

    /// `NAME` or `NAME[key=value,key=value][key=value]` with `value`; nil for a left side that is no name.
    private static func assignment(left: String, value: String) -> Assignment? {
        let nameEnd = left.firstIndex(of: "[") ?? left.endIndex
        let name = String(left[..<nameEnd]).trimmingCharacters(in: .whitespaces)
        guard !name.isEmpty, name.allSatisfy({ $0.isLetter || $0.isNumber || $0 == "_" }) else { return nil }
        var conditions: [Assignment.Condition] = []
        var rest = left[nameEnd...]
        while let open = rest.firstIndex(of: "["), let close = rest[open...].firstIndex(of: "]") {
            for pair in rest[rest.index(after: open)..<close].split(separator: ",") {
                let parts = pair.split(separator: "=", maxSplits: 1).map { $0.trimmingCharacters(in: .whitespaces) }
                guard let key = parts.first else { continue }
                conditions.append(Assignment.Condition(key: key, value: parts.count > 1 ? parts[1] : ""))
            }
            rest = rest[rest.index(after: close)...]
        }
        return Assignment(name: name, conditions: conditions, value: value)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import GuestHostCore

/// The version file the maker publishes (`sideload/source.json`), read the way
/// Andarium reads it: through `UpdateFile`, on the address and the link host a
/// release build is given, for the version and the build the project builds.
/// The file is updated after a release is published, so it may trail the
/// project: its newest entry is the build the project builds, or an older one.
/// It is never newer, and the entry for the built build, when there is one,
/// agrees with the project. The size and the day are the release's own, so
/// they are checked for their shape and never pinned. A release is listed only
/// once it is published: every release the committed file lists has its tag in
/// the repository.
struct SideloadSourceTests {
    /// Where the repository's files are, from this file's own place in it.
    private static func repositoryFile(_ path: String) -> URL {
        var url = URL(fileURLWithPath: #filePath)
        for _ in 0..<6 { url.deleteLastPathComponent() }
        return url.appending(path: path)
    }

    private struct Project {
        let identifier: String
        let version: String
        let build: String
        let deploymentTarget: String

        /// The application target's settings for the Release configuration, which is the build the file
        /// describes: the identifier is the one Release resolves to, read from the project and the
        /// configuration files it names as the build resolves it, so that the suffix of a distribution
        /// (AltStore's) is not part of it. A setting the reading cannot resolve fails the test.
        /// `releaseAppending` adds lines to `Release.xcconfig` for a test that asks what a changed file would be.
        static func read(releaseAppending lines: String? = nil) throws -> Project {
            let settings = try ProjectBuildSettings.read(
                configuration: "Release", appending: lines.map { ("Release.xcconfig", $0) })
            return Project(
                identifier: try settings.value(of: "PRODUCT_BUNDLE_IDENTIFIER"),
                version: try settings.value(of: "MARKETING_VERSION"),
                build: try settings.value(of: "CURRENT_PROJECT_VERSION"),
                deploymentTarget: try settings.value(of: "IPHONEOS_DEPLOYMENT_TARGET"))
        }
    }

    private static func fileData() throws -> Data {
        try Data(contentsOf: repositoryFile("sideload/source.json"))
    }

    private static func fileObject() throws -> [String: Any] {
        try #require(try JSONSerialization.jsonObject(with: fileData()) as? [String: Any])
    }

    /// The reading a build with the file's own address, and the host of the
    /// repository the file names for its download links, would make of `data`
    /// (the tracked file by default). The host is the repository's, not the one
    /// `data` names, so a file that names another host is not given its own.
    private static func read(installedBuild: Int, project: Project, data given: Data? = nil) throws -> UpdateFile.Reading {
        let data = try given ?? fileData()
        let address = try #require(try fileObject()["sourceURL"] as? String)
        let source = try #require(URL(string: address))
        let host = try #require(source.host)
        let appHost = try #require(URL(string: Self.releases)?.host)
        let rule = try #require(UpdateHostRule(appHost))
        let links = UpdateLinkPolicy(sourceHost: host, hosts: [rule])
        return UpdateFile.read(
            data, appIdentifier: project.identifier, installedBuild: installedBuild, os: UpdateOSVersion(major: 26), links: links)
    }

    // MARK: The contract of a file that trails the build

    /// The address every release's page and app file lie under: the repository the tracked file names by its own
    /// address (the one the README gives, `theFileNamesTheAddressTheReadmeTellsPeopleToAdd`), so that no test names
    /// the account. Empty when the address is not a raw file of a repository, which fails every test that uses it.
    private static let releases: String = {
        // https://raw.githubusercontent.com/<account>/<repository>/<branch>/<path in the repository>
        guard let root = try? fileObject(), let text = root["sourceURL"] as? String, let url = URL(string: text),
            url.host == "raw.githubusercontent.com", url.pathComponents.count > 4
        else { return "" }
        return "https://github.com/\(url.pathComponents[1])/\(url.pathComponents[2])"
    }()

    /// A version label as numbers: "1.2" is [1, 2]. Nil for a label that is not.
    private static func numbers(_ label: String) -> [Int]? {
        let parts = label.split(separator: ".", omittingEmptySubsequences: false).map { Int($0) }
        return parts.isEmpty || parts.contains { $0 == nil } ? nil : parts.compactMap { $0 }
    }

    /// Whether the label `first` is newer than `second`.
    private static func isNewer(_ first: [Int], than second: [Int]) -> Bool {
        let count = max(first.count, second.count)
        let pad = { (numbers: [Int]) in numbers + Array(repeating: 0, count: count - numbers.count) }
        return pad(second).lexicographicallyPrecedes(pad(first))
    }

    /// What Git said in `repository`: its status and its output, or nil when it cannot be run.
    private static func git(_ arguments: [String], in repository: URL) -> (status: Int32, output: String)? {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: "/usr/bin/git")
        process.arguments = ["-C", repository.path] + arguments
        var environment = ProcessInfo.processInfo.environment
        for name in ["GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE"] { environment.removeValue(forKey: name) }
        process.environment = environment
        let output = Pipe()
        process.standardInput = FileHandle.nullDevice
        process.standardOutput = output
        process.standardError = FileHandle.nullDevice
        do { try process.run() } catch { return nil }
        let data = output.fileHandleForReading.readDataToEndOfFile()
        process.waitUntilExit()
        return (process.terminationStatus, String(decoding: data, as: UTF8.self))
    }

    /// Whether Git runs, and whether the repository's files are a Git checkout, whose tags a release names.
    private static let gitRuns = git(["--version"], in: URL(fileURLWithPath: "/"))?.status == 0
    private static let inCheckout = git(["rev-parse", "--is-inside-work-tree"], in: repositoryFile(""))?.status == 0

    /// The versions a version file lists.
    private static func versions(in data: Data) -> [String] {
        guard let root = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any],
            let apps = root["apps"] as? [[String: Any]]
        else { return [] }
        return apps.flatMap { ($0["versions"] as? [[String: Any]] ?? []).compactMap { $0["version"] as? String } }
    }

    /// The releases `file` lists that the committed file in `repository` lists too and whose tag
    /// `andarium-<version>` the repository does not have. A release is listed once it is published, so none
    /// may be left. The release cut tests the entry it is about to add with the file swapped in, before
    /// anything is committed, and no tag exists for it yet: a release the committed file does not list is
    /// not asked for its tag.
    private static func listedWithoutTag(_ file: URL, in repository: URL, path: String = "sideload/source.json") throws -> [String] {
        let committed = git(["show", "HEAD:\(path)"], in: repository)
        let held = Set(committed.flatMap { $0.status == 0 ? versions(in: Data($0.output.utf8)) : nil } ?? [])
        return try versions(in: Data(contentsOf: file)).filter { version in
            guard held.contains(version), numbers(version) != nil else { return false }
            let found = git(["rev-parse", "--verify", "--quiet", "refs/tags/andarium-\(version)"], in: repository)
            return found?.status != 0
        }
    }

    /// What is wrong with a version file for the application `project` builds, none when it is as it must be:
    /// every entry is well formed and names its own release page and app file, each the complete https address
    /// under the repository the file names (not another repository, host, port, user, query or fragment), no
    /// entry needs more iOS than the project, the file's block is of the format the reader reads, the entries
    /// are newest first, the newest is not newer than the built version and build (it may be older: the file is
    /// updated after a release is published), and the entry for the built build, when there is one, is the built
    /// version with the iOS the project needs.
    private static func problems(in root: [String: Any], project: Project) -> [String] {
        guard let apps = root["apps"] as? [[String: Any]], apps.count == 1, let app = apps.first,
            app["bundleIdentifier"] as? String == project.identifier,
            let entries = app["versions"] as? [[String: Any]], !entries.isEmpty
        else { return ["the file has no list of versions for the application"] }
        let block = (((root["kernariumUpdates"] as? [String: Any])?["apps"] as? [String: Any])?[project.identifier]
            as? [String: Any])?["versions"] as? [String: Any] ?? [:]
        var found: [String] = []
        if (root["kernariumUpdates"] as? [String: Any])?["format"] as? Int != UpdateFile.format {
            found.append("kernariumUpdates.format is not \(UpdateFile.format)")
        }
        let target = UpdateOSVersion(project.deploymentTarget)
        var previous: (build: Int, version: [Int])?
        var builds: [Int] = []
        for (index, entry) in entries.enumerated() {
            let label = "entry \(index)"
            guard let version = entry["version"] as? String, let number = numbers(version) else {
                found.append("\(label): version is not a dotted number"); continue
            }
            guard let buildText = entry["buildVersion"] as? String, let build = Int(buildText), build > 0 else {
                found.append("\(label): buildVersion is not a string of a number"); continue
            }
            builds.append(build)
            if (entry["size"] as? Int).map({ $0 > 0 }) != true { found.append("\(label): size is not a whole number of bytes") }
            if (entry["date"] as? String).flatMap(UpdateDay.init) == nil { found.append("\(label): date is not ISO 8601") }
            if let minimum = (entry["minOSVersion"] as? String).flatMap(UpdateOSVersion.init) {
                // An older release never needs more than the project does.
                if let target, minimum > target { found.append("\(label): minOSVersion is above the iOS \(project.deploymentTarget) the project needs") }
            } else {
                found.append("\(label): minOSVersion is no iOS version")
            }
            let name = "Andarium-\(version)-\(build).ipa"
            if let text = entry["downloadURL"] as? String, URL(string: text)?.scheme == "https" {
                if text != "\(releases)/releases/download/andarium-\(version)/\(name)" {
                    found.append("\(label): downloadURL is not the app file \(name) of release andarium-\(version) in the repository")
                }
            } else {
                found.append("\(label): downloadURL is no https address")
            }
            let page = (block[String(build)] as? [String: Any])?["notesURL"] as? String
            if let page, URL(string: page)?.scheme != "https" {
                found.append("\(label): the release page of build \(build) is no https address")
            } else if page != "\(releases)/releases/tag/andarium-\(version)" {
                found.append("\(label): the release page of build \(build) is not the tag andarium-\(version) of the repository")
            }
            if let previous, previous.build <= build || isNewer(number, than: previous.version) {
                found.append("\(label): the entries are not newest first")
            }
            previous = (build, number)
            // The entry for the built build is the project's.
            if build == Int(project.build) {
                if version != project.version { found.append("\(label): the built build is version \(version), not \(project.version)") }
                if entry["minOSVersion"] as? String != project.deploymentTarget {
                    found.append("\(label): the built build needs another iOS than \(project.deploymentTarget)")
                }
            }
        }
        // The file trails the build, or is it: never newer.
        if let first = entries.first, let text = first["version"] as? String, let number = numbers(text),
            let built = Int(project.build), let projectNumber = numbers(project.version) {
            if let build = builds.first, build > built { found.append("the newest entry is build \(build), newer than the built \(built)") }
            if isNewer(number, than: projectNumber) { found.append("the newest entry is version \(text), newer than the built \(project.version)") }
        }
        return found
    }

    /// The tracked file's entries, the way the contract reads them.
    private static func entries(of root: [String: Any]) throws -> [[String: Any]] {
        let apps = try #require(root["apps"] as? [[String: Any]])
        return try #require(apps.first?["versions"] as? [[String: Any]])
    }

    /// A copy of `root` whose entries are `entries`, with a release page for each of their builds as the file has
    /// them (an entry that the file does not have is given the page its tag names).
    private static func file(_ root: [String: Any], entries: [[String: Any]], project: Project) throws -> [String: Any] {
        var copy = root
        var apps = try #require(root["apps"] as? [[String: Any]])
        apps[0]["versions"] = entries
        copy["apps"] = apps
        var block: [String: Any] = [:]
        for entry in entries {
            // A malformed entry (a build that is no string) still has the page its own tag names.
            let version = entry["version"] as? String ?? "0"
            let build = entry["buildVersion"].map { "\($0)" } ?? "0"
            block[build] = ["notesURL": "\(releases)/releases/tag/andarium-\(version)"]
        }
        copy["kernariumUpdates"] = ["format": 1, "apps": [project.identifier: ["versions": block]]]
        return copy
    }

    /// An entry of the release `version` (`build`) as the project's own sets it.
    private static func entry(version: String, build: Int, project: Project) -> [String: Any] {
        [
            "version": version, "buildVersion": String(build), "date": "2026-12-01",
            "downloadURL": "\(releases)/releases/download/andarium-\(version)/Andarium-\(version)-\(build).ipa",
            "size": 1_000_000, "minOSVersion": project.deploymentTarget,
        ]
    }

    /// The tracked file with no entry for the built build or a later one, and with one for the built build: the
    /// two states the file passes through around a release.
    private static func variants(of root: [String: Any], project: Project) throws -> (trailing: [String: Any], published: [String: Any]) {
        let built = try #require(Int(project.build))
        let older = try Self.entries(of: root).filter { (Int($0["buildVersion"] as? String ?? "") ?? built) < built }
        try #require(!older.isEmpty, "the file has no release before the built one to trail with")
        let current = Self.entry(version: project.version, build: built, project: project)
        return (try file(root, entries: older, project: project), try file(root, entries: [current] + older, project: project))
    }

    @Test func theFileIsAsTheContractSaysForTheBuiltVersion() throws {
        let project = try Project.read()
        #expect(Self.problems(in: try Self.fileObject(), project: project) == [])
    }

    /// The file describes the application Release builds. A Release that came to carry a suffix on its
    /// identifier (a distribution's `BUNDLE_IDENTIFIER_SUFFIX`) builds another application, which the file
    /// does not name, so the test refuses it; a reference to a setting that is not defined fails the reading.
    @Test func aReleaseWhoseIdentifierCarriesASuffixIsNotTheApplicationTheFileDescribes() throws {
        let suffixed = try Project.read(releaseAppending: "BUNDLE_IDENTIFIER_SUFFIX = .pal")
        #expect(suffixed.identifier == (try Project.read().identifier) + ".pal")
        let found = Self.problems(in: try Self.fileObject(), project: suffixed)
        #expect(found == ["the file has no list of versions for the application"], "\(found)")
        #expect(throws: ProjectBuildSettings.Failure.undefined("NOT_A_SETTING")) {
            try Project.read(releaseAppending: "BUNDLE_IDENTIFIER_SUFFIX = $(NOT_A_SETTING)")
        }
    }

    /// The two states around a release are both a good file: before it is published the file trails the build,
    /// and after, its newest entry is the build.
    @Test func aFileThatTrailsTheBuildOrIsItIsAccepted() throws {
        let project = try Project.read()
        let states = try Self.variants(of: try Self.fileObject(), project: project)
        #expect(Self.problems(in: states.trailing, project: project) == [])
        #expect(Self.problems(in: states.published, project: project) == [])
    }

    @Test func aFileThatIsNewerThanTheBuildIsRefused() throws {
        let project = try Project.read()
        let root = try Self.fileObject()
        let build = try #require(Int(project.build))
        let older = try Self.entries(of: root)
        let next = Self.entry(version: project.version, build: build + 1, project: project)
        let major = try #require(Self.numbers(project.version)).first ?? 0
        let ahead = Self.entry(version: "\(major).99", build: build - 1, project: project)
        let newerBuild = Self.problems(in: try Self.file(root, entries: [next] + older, project: project), project: project)
        #expect(newerBuild.contains { $0.contains("newer than the built") }, "\(newerBuild)")
        let newerVersion = Self.problems(in: try Self.file(root, entries: [ahead] + older, project: project), project: project)
        #expect(newerVersion.contains { $0.contains("newer than the built") }, "\(newerVersion)")
    }

    @Test func anEntryForTheBuiltBuildThatDisagreesWithTheProjectIsRefused() throws {
        let project = try Project.read()
        let root = try Self.fileObject()
        let build = try #require(Int(project.build))
        let states = try Self.variants(of: root, project: project)
        let older = try Self.entries(of: states.trailing)
        func problems(_ change: (inout [String: Any]) -> Void) throws -> [String] {
            var current = Self.entry(version: project.version, build: build, project: project)
            change(&current)
            return Self.problems(in: try Self.file(states.trailing, entries: [current] + older, project: project), project: project)
        }
        let otherVersion = try problems { $0["version"] = "0.1" }
        #expect(otherVersion.contains { $0.contains("not \(project.version)") }, "\(otherVersion)")
        let otherFile = try problems { $0["downloadURL"] = "\(Self.releases)/releases/download/andarium-\(project.version)/Andarium.ipa" }
        #expect(otherFile.contains { $0.contains("downloadURL is not the app file") }, "\(otherFile)")
        let otherOS = try problems { $0["minOSVersion"] = "99.0" }
        #expect(otherOS.contains { $0.contains("needs another iOS") }, "\(otherOS)")
        // No release page for the build: the entry's notes are the entry's own.
        let withoutPage = Self.problems(
            in: {
                var root = states.published
                root["kernariumUpdates"] = ["format": 1, "apps": [project.identifier: ["versions": [String: Any]()]]]
                return root
            }(), project: project)
        #expect(withoutPage.contains { $0.contains("the release page of build") }, "\(withoutPage)")
    }

    @Test func aMalformedFileIsRefused() throws {
        let project = try Project.read()
        let root = try Self.fileObject()
        let states = try Self.variants(of: root, project: project)
        let older = try Self.entries(of: states.trailing)
        func refused(_ change: (inout [String: Any]) -> Void, _ expectation: String) throws {
            var first = older[0]
            change(&first)
            let found = Self.problems(
                in: try Self.file(root, entries: [first] + older.dropFirst(), project: project), project: project)
            #expect(found.contains { $0.contains(expectation) }, "\(expectation): \(found)")
        }
        try refused({ $0["buildVersion"] = 16 }, "buildVersion is not a string")
        try refused({ $0["buildVersion"] = "sixteen" }, "buildVersion is not a string")
        try refused({ $0["size"] = "big" }, "size is not a whole number")
        try refused({ $0["size"] = 0 }, "size is not a whole number")
        try refused({ $0["date"] = "28 November" }, "date is not ISO 8601")
        try refused({ $0["minOSVersion"] = "new" }, "minOSVersion is no iOS version")
        try refused({ $0["version"] = "one" }, "version is not a dotted number")
        try refused({ $0["downloadURL"] = Self.releases.replacingOccurrences(of: "https:", with: "http:") + "/releases/download/andarium-1.1/Andarium-1.1-16.ipa" }, "no https address")
        try refused({ $0.removeValue(forKey: "downloadURL") }, "no https address")
        // Oldest first is not newest first.
        let reversed = Self.problems(
            in: try Self.file(root, entries: Array(try Self.entries(of: states.published).reversed()), project: project), project: project)
        #expect(reversed.contains { $0.contains("newest first") }, "\(reversed)")
        // Neither is an empty list, or another application.
        var empty = root
        empty["apps"] = [["bundleIdentifier": project.identifier, "versions": [[String: Any]]()]]
        #expect(Self.problems(in: empty, project: project).contains { $0.contains("no list of versions") })
        var other = root
        other["apps"] = [["bundleIdentifier": "org.example.other", "versions": try Self.entries(of: root)]]
        #expect(Self.problems(in: other, project: project).contains { $0.contains("no list of versions") })
    }

    /// The release page and the app file are the repository's own complete addresses: another repository on the
    /// same host, a repository whose name only begins with this one's, the same path on another host, a port, a
    /// user, a query, a fragment, a trailing slash and plain http are each refused, for the app file and for the
    /// page.
    @Test func anAddressThatIsNotTheRepositorysOwnIsRefused() throws {
        let project = try Project.read()
        let root = try Self.fileObject()
        let states = try Self.variants(of: root, project: project)
        let older = try Self.entries(of: states.trailing)
        let version = try #require(older[0]["version"] as? String)
        let build = try #require(older[0]["buildVersion"] as? String)
        let repository = try #require(URL(string: Self.releases), "the file names no repository")
        let host = try #require(repository.host)
        let path = repository.path
        func found(download: String? = nil, notes: String? = nil) throws -> [String] {
            var first = older[0]
            if let download { first["downloadURL"] = download }
            var file = try Self.file(root, entries: [first] + older.dropFirst(), project: project)
            if let notes {
                file["kernariumUpdates"] = ["format": 1, "apps": [project.identifier: ["versions": [build: ["notesURL": notes]]]]]
            }
            return Self.problems(in: file, project: project)
        }
        // The file as it is passes both.
        #expect(try found() == [])
        let app = "/releases/download/andarium-\(version)/Andarium-\(version)-\(build).ipa"
        let page = "/releases/tag/andarium-\(version)"
        let bases = [
            "https://\(host)/example/other",
            Self.releases + "-fork",
            "https://example.com\(path)",
            "https://\(host):8443\(path)",
            "https://user@\(host)\(path)",
            Self.releases.replacingOccurrences(of: "https:", with: "http:"),
        ]
        for base in bases {
            let download = try found(download: base + app)
            #expect(download.contains { $0.contains("downloadURL") }, "the app file under \(base): \(download)")
            let notes = try found(notes: base + page)
            #expect(notes.contains { $0.contains("the release page of build") }, "the page under \(base): \(notes)")
        }
        for suffix in ["?x=1", "#top", "/"] {
            let download = try found(download: Self.releases + app + suffix)
            #expect(download.contains { $0.contains("downloadURL") }, "the app file with \(suffix): \(download)")
            let notes = try found(notes: Self.releases + page + suffix)
            #expect(notes.contains { $0.contains("the release page of build") }, "the page with \(suffix): \(notes)")
        }
        // The page must be https by itself, whatever else it has right.
        let http = try found(notes: "http:" + Self.releases.dropFirst("https:".count) + page)
        #expect(http.contains { $0.contains("no https address") }, "\(http)")
    }

    /// The reader reads the block of one format only, so the file must say it.
    @Test func aFileOfAnotherFormatOrWithoutOneIsRefused() throws {
        let project = try Project.read()
        let states = try Self.variants(of: try Self.fileObject(), project: project)
        func found(_ change: (inout [String: Any]) -> Void) -> [String] {
            var root = states.published
            var block = root["kernariumUpdates"] as? [String: Any] ?? [:]
            change(&block)
            root["kernariumUpdates"] = block
            return Self.problems(in: root, project: project)
        }
        #expect(found { _ in } == [])
        for (name, change) in [
            ("2", { (block: inout [String: Any]) in block["format"] = 2 }),
            ("a string", { (block: inout [String: Any]) in block["format"] = "1" }),
            ("none", { (block: inout [String: Any]) in block.removeValue(forKey: "format") }),
        ] as [(String, (inout [String: Any]) -> Void)] {
            #expect(found(change).contains { $0.contains("kernariumUpdates.format") }, "format \(name)")
        }
        var withoutBlock = states.published
        withoutBlock.removeValue(forKey: "kernariumUpdates")
        #expect(Self.problems(in: withoutBlock, project: project).contains { $0.contains("kernariumUpdates.format") })
    }

    /// No entry needs more iOS than the project does, the older ones included; one that needs less is as good.
    @Test func anOlderEntryThatNeedsMoreIOSThanTheProjectIsRefused() throws {
        let project = try Project.read()
        let root = try Self.fileObject()
        let states = try Self.variants(of: root, project: project)
        let older = try Self.entries(of: states.trailing)
        let target = try #require(UpdateOSVersion(project.deploymentTarget))
        func found(minimumOS: String) throws -> [String] {
            var first = older[0]
            first["minOSVersion"] = minimumOS
            return Self.problems(in: try Self.file(root, entries: [first] + older.dropFirst(), project: project), project: project)
        }
        let above = try found(minimumOS: "\(target.major).\(target.minor + 1)")
        #expect(above.contains { $0.contains("minOSVersion is above") }, "\(above)")
        let far = try found(minimumOS: "99.0")
        #expect(far.contains { $0.contains("minOSVersion is above") }, "\(far)")
        #expect(try found(minimumOS: project.deploymentTarget) == [])
        #expect(try found(minimumOS: "\(max(target.major - 1, 0)).0") == [])
    }

    // MARK: What the application's own reader makes of the file

    /// A build that has the file's newest entry, or is past it, is offered nothing, however it got there: the
    /// built build reading a file that trails it (1.2 reading the 1.1 file) is told of no update.
    @Test func theBuiltBuildIsOfferedNothingWhetherTheFileTrailsItOrHasIt() throws {
        let project = try Project.read()
        let build = try #require(Int(project.build))
        let root = try Self.fileObject()
        let states = try Self.variants(of: root, project: project)
        for (name, state) in [("trailing", states.trailing), ("published", states.published)] {
            let data = try JSONSerialization.data(withJSONObject: state)
            for installed in [build, build + 1] {
                #expect(try Self.read(installedBuild: installed, project: project, data: data) == .read(nil), "\(name) at \(installed)")
            }
        }
        let tracked = try Self.read(installedBuild: build, project: project)
        #expect(tracked == .read(nil))
        #expect(try Self.read(installedBuild: build + 1, project: project) == .read(nil))
    }

    /// The reader's link rule is the repository's host, not the one the file under test names: an app file on
    /// another host is no version, so a file edited to name one offers nothing.
    @Test func theReaderOffersNothingFromAFileWhoseAppFileIsOnAnotherHost() throws {
        let project = try Project.read()
        let build = try #require(Int(project.build))
        var published = try Self.variants(of: try Self.fileObject(), project: project).published
        let offered = try Self.read(installedBuild: build - 1, project: project, data: try JSONSerialization.data(withJSONObject: published))
        guard case .read(let version?) = offered, version.build == build else { Issue.record("the published file offers \(offered)"); return }
        var apps = try #require(published["apps"] as? [[String: Any]])
        var entries = try Self.entries(of: published)
        let download = try #require(entries[0]["downloadURL"] as? String)
        let repository = try #require(URL(string: Self.releases))
        let host = try #require(repository.host)
        entries[0]["downloadURL"] = download.replacingOccurrences(of: host, with: "example.com")
        apps[0]["versions"] = entries
        published["apps"] = apps
        let data = try JSONSerialization.data(withJSONObject: published)
        #expect(try Self.read(installedBuild: build - 1, project: project, data: data) == .read(nil))
    }

    /// A build before the built one, which the published file offers: 1.1 reading the file that has 1.2 is offered
    /// 1.2. In the state before the release it is offered the file's own newest release, the one it already is.
    @Test func aBuildBeforeThePublishedBuildIsOfferedIt() throws {
        let project = try Project.read()
        let build = try #require(Int(project.build))
        let states = try Self.variants(of: try Self.fileObject(), project: project)
        let published = try JSONSerialization.data(withJSONObject: states.published)
        let older = try Self.entries(of: states.trailing).compactMap { Int($0["buildVersion"] as? String ?? "") }
        for installed in older {
            let reading = try Self.read(installedBuild: installed, project: project, data: published)
            guard case .read(let version?) = reading else { Issue.record("build \(installed) is offered nothing: \(reading)"); continue }
            #expect(version.version == project.version && version.build == build, "\(version.label)")
            #expect(version.appFile.lastPathComponent == "Andarium-\(project.version)-\(project.build).ipa")
            #expect(version.minimumOS == UpdateOSVersion(project.deploymentTarget) && version.maximumOS == nil)
            let notes = try #require(version.notes, "the release page is not offered")
            #expect(notes.path.hasSuffix("/releases/tag/andarium-\(project.version)") && notes.host == version.appFile.host)
        }
        // A file that trails offers a build below its newest entry that entry, and none to the build that has it.
        let trailing = try JSONSerialization.data(withJSONObject: states.trailing)
        let newest = try #require(older.max())
        let below = try Self.read(installedBuild: newest - 1, project: project, data: trailing)
        guard case .read(let version?) = below else { Issue.record("no version for build \(newest - 1): \(below)"); return }
        #expect(version.build == newest)
        #expect(try Self.read(installedBuild: newest, project: project, data: trailing) == .read(nil))
    }

    /// The tracked file itself, whichever state it is in: its newest entry is offered to a build below it, with
    /// the file and the page its tag names, and to no build at or above it.
    @Test func theTrackedFilesNewestEntryIsOfferedToTheBuildsBelowIt() throws {
        let project = try Project.read()
        let root = try Self.fileObject()
        let entries = try Self.entries(of: root)
        let newest = try #require(entries.first)
        let version = try #require(newest["version"] as? String)
        let minimumOS = try #require(newest["minOSVersion"] as? String)
        let buildText = try #require(newest["buildVersion"] as? String)
        let build = try #require(Int(buildText))
        for installed in entries.dropFirst().compactMap({ Int($0["buildVersion"] as? String ?? "") }) + [build - 1] {
            let reading = try Self.read(installedBuild: installed, project: project)
            guard case .read(let offered?) = reading else { Issue.record("build \(installed) is offered nothing: \(reading)"); continue }
            #expect(offered.version == version && offered.build == build)
            #expect(offered.sizeBytes > 0)
            #expect(offered.minimumOS == UpdateOSVersion(minimumOS) && offered.maximumOS == nil)
            let name = "Andarium-\(version)-\(build).ipa"
            #expect(offered.appFile.lastPathComponent == name)
            #expect(offered.appFile.path.hasSuffix("/releases/download/andarium-\(version)/\(name)"))
            let notes = try #require(offered.notes, "the release page is not offered")
            #expect(notes.path.hasSuffix("/releases/tag/andarium-\(version)") && notes.host == offered.appFile.host)
        }
        #expect(try Self.read(installedBuild: build, project: project) == .read(nil))
    }

    /// Foundation reads a trailing comma and a comment without complaint, so the
    /// bytes are checked for what AltStore and SideStore refuse: the file is
    /// plain JSON, outside its strings no comment, no single quote and no comma
    /// before a closing bracket.
    @Test func theFileIsPlainJSON() throws {
        let text = try #require(String(data: Self.fileData(), encoding: .utf8))
        var inString = false
        var escaped = false
        var previous: Character = " "
        for character in text {
            if inString {
                if escaped { escaped = false } else if character == "\\" { escaped = true } else if character == "\"" { inString = false }
                continue
            }
            switch character {
            case "\"": inString = true
            case "/", "'": Issue.record("a comment or a single quote outside a string")
            case "}", "]": #expect(previous != ",", "a comma before a closing bracket")
            default: break
            }
            if !character.isWhitespace { previous = character }
        }
        #expect(!inString)
    }

    @Test func theFileIsOfTheRequiredShape() throws {
        let project = try Project.read()
        let data = try Self.fileData()
        #expect(data.count < UpdateFile.largestBytes)
        let root = try Self.fileObject()
        for key in ["name", "identifier", "sourceURL", "apps"] { #expect(root[key] != nil, "the source has no \(key)") }
        // The repository every release address lies under is the one the source's own address and its website name.
        #expect(!Self.releases.isEmpty, "the source's address is not a raw file of a repository")
        #expect(root["website"] as? String == Self.releases, "the website is not the repository")
        let apps = try #require(root["apps"] as? [[String: Any]])
        #expect(apps.count == 1)
        let app = try #require(apps.first)
        #expect(app["bundleIdentifier"] as? String == project.identifier)
        for key in ["name", "developerName", "localizedDescription", "iconURL"] {
            #expect(app[key] as? String != nil, "the app has no \(key)")
        }
        // Every entry's own fields: the version and the build are the entry's, not the project's, because the
        // file is updated after a release is published (`problems`).
        let versions = try #require(app["versions"] as? [[String: Any]])
        for entry in versions {
            #expect(entry["version"] as? String != nil)
            #expect(entry["buildVersion"] as? String != nil, "buildVersion must be a string")
            #expect(entry["minOSVersion"] as? String != nil)
            #expect(entry["size"] as? Int != nil, "size must be a whole number of bytes")
            let date = try #require(entry["date"] as? String)
            #expect(UpdateDay(date) != nil, "date is not ISO 8601")
            #expect(entry["downloadURL"] as? String != nil)
        }
        #expect(Self.problems(in: root, project: project) == [])
    }

    /// The icon the app's page names is a tracked file: an address on the
    /// branch the source is served from is the same path in this repository.
    @Test func theIconTheAppNamesIsInTheRepository() throws {
        let root = try Self.fileObject()
        let apps = try #require(root["apps"] as? [[String: Any]])
        let text = try #require(apps.first?["iconURL"] as? String)
        let url = try #require(URL(string: text))
        // /<account>/<repository>/<branch>/<path in the repository>
        let path = url.pathComponents.dropFirst(4).joined(separator: "/")
        #expect(path.hasPrefix("sideload/") && path.hasSuffix(".png"), "the icon is not a png of the sideload directory: \(path)")
        #expect(FileManager.default.fileExists(atPath: Self.repositoryFile(path).path), "\(path) is not tracked")
    }

    @Test func everyAddressInTheFileIsHTTPS() throws {
        func addresses(_ value: Any, key: String) -> [(String, String)] {
            switch value {
            case let text as String where key.hasSuffix("URL") || key == "website": return [(key, text)]
            case let object as [String: Any]: return object.flatMap { addresses($0.value, key: $0.key) }
            case let list as [Any]: return list.flatMap { addresses($0, key: key) }
            default: return []
            }
        }
        let found = addresses(try Self.fileObject(), key: "")
        #expect(found.count >= 5)
        for (key, text) in found {
            let url = try #require(URL(string: text), "\(key) is no address")
            #expect(url.scheme == "https", "\(key) is not https")
            #expect(url.user == nil && url.port == nil, "\(key) names a user or a port")
        }
    }

    @Test func theFileNamesTheAddressTheReadmeTellsPeopleToAdd() throws {
        let readme = try String(contentsOf: Self.repositoryFile("README.md"), encoding: .utf8)
        let root = try Self.fileObject()
        let address = try #require(root["sourceURL"] as? String)
        #expect(readme.contains("\n\(address)\n"), "the README does not give the source's own address")
        // The address is what a build is given as a host and a path.
        let url = try #require(URL(string: address))
        #expect(UpdateConfiguration.address(host: url.host ?? "", path: url.path)?.absoluteString == address)
    }

    /// The file the repository serves lists a release only after it is published: each release it lists has the
    /// tag its release page names.
    @Test(.enabled(if: SideloadSourceTests.inCheckout, "the tags are those of a Git checkout"))
    func everyReleaseTheTrackedFileListsHasItsTag() throws {
        let missing = try Self.listedWithoutTag(Self.repositoryFile("sideload/source.json"), in: Self.repositoryFile(""))
        #expect(missing == [], "the file lists releases whose tag the repository does not have: \(missing)")
    }

    /// The same rule against a repository of its own: a committed release without its tag is refused, one with
    /// it is not, and the entry a release cut swaps in before it commits anything is not asked for a tag.
    @Test(.enabled(if: SideloadSourceTests.gitRuns, "Git runs"))
    func aReleaseListedBeforeItsTagIsRefusedAndTheEntryOfACutIsNot() throws {
        let repository = FileManager.default.temporaryDirectory.appending(path: "sideload-tags-\(UUID().uuidString)")
        let file = repository.appending(path: "sideload/source.json")
        try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: repository) }
        func list(_ versions: [String]) throws {
            let entries = versions.map { ["version": $0] }
            let object: [String: Any] = ["apps": [["versions": entries]]]
            try JSONSerialization.data(withJSONObject: object).write(to: file)
        }
        func run(_ arguments: String...) throws {
            let identity = ["-c", "user.name=Test", "-c", "user.email=test@example.invalid", "-c", "commit.gpgsign=false"]
            let result = try #require(Self.git(identity + arguments, in: repository))
            try #require(result.status == 0, "git \(arguments) failed")
        }
        func missing() throws -> [String] { try Self.listedWithoutTag(file, in: repository) }

        try run("-c", "init.templateDir=", "init", "-q")
        // Nothing is committed yet: nothing is asked for.
        try list(["1.2", "1.1"])
        #expect(try missing() == [])
        try run("add", "sideload/source.json")
        try run("commit", "-q", "-m", "list 1.2 and 1.1")
        // Both are committed and neither has its tag.
        #expect(try missing() == ["1.2", "1.1"])
        try run("tag", "andarium-1.1")
        #expect(try missing() == ["1.2"])
        try run("tag", "andarium-1.2")
        #expect(try missing() == [])
        // The cut swaps in the entry it is about to add: no tag has it, and the committed ones still do.
        try list(["1.3", "1.2", "1.1"])
        #expect(try missing() == [])
        try run("tag", "-d", "andarium-1.1")
        #expect(try missing() == ["1.1"])
        // Committed without its tag, the entry is refused; with it, it is not.
        try run("tag", "andarium-1.1")
        try run("commit", "-q", "-a", "-m", "list 1.3")
        #expect(try missing() == ["1.3"])
        try run("tag", "andarium-1.3")
        #expect(try missing() == [])
        // A committed version that is no dotted number has no tag to look for: the other rules refuse it.
        try list(["one", "1.3"])
        try run("commit", "-q", "-a", "-m", "list one")
        #expect(try missing() == [])
    }
}

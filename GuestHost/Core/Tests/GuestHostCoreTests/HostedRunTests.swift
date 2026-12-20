// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import GuestHostCore

/// Whether the application runs inside another application, which application
/// that is, and where the system's two paths are read from: the decisions over
/// paths and the files behind them, with no host.
struct HostedRunTests {
    private static let installs = "/private/var/containers/Bundle/Application"
    private static let installed = "\(installs)/9F1C2D3E-0001/Andarium.app"
    private static let host = "\(installs)/7A7A7A7A-0002/LiveContainer.app"
    /// Where a container app keeps the bundle it loads: in its own data.
    private static let hostedBundle =
        "/private/var/mobile/Containers/Data/Application/55555555-0003/Documents/Applications/Andarium.app"

    // MARK: Hosted or not

    @Test func anInstalledApplicationHoldsItsExecutableAndIsNotHosted() {
        #expect(!HostedRun.isHosted(executablePath: "\(Self.installed)/Andarium", mainBundlePath: Self.installed))
        // The executable of a bundle that nests it (a macOS layout).
        #expect(
            !HostedRun.isHosted(
                executablePath: "\(Self.installed)/Contents/MacOS/Andarium", mainBundlePath: Self.installed))
    }

    @Test func aProcessWhoseExecutableIsAnotherBundlesIsHosted() {
        #expect(HostedRun.isHosted(executablePath: "\(Self.host)/LiveContainer", mainBundlePath: Self.hostedBundle))
        // An application extension of the host runs the bundle too.
        #expect(
            HostedRun.isHosted(
                executablePath: "\(Self.host)/PlugIns/LiveProcess.appex/LiveProcess", mainBundlePath: Self.hostedBundle))
        // Whichever of the two paths is the longer.
        #expect(
            HostedRun.isHosted(
                executablePath: "\(Self.host)/LiveContainer", mainBundlePath: "/var/mobile/Documents/Andarium.app"))
        #expect(
            HostedRun.isHosted(
                executablePath: "\(Self.host)/PlugIns/LiveProcess.appex/LiveProcess",
                mainBundlePath: "/var/mobile/Documents/Andarium.app"))
        #expect(HostedRun.isHosted(executablePath: "/a/b/Host.app/Host", mainBundlePath: "/a/b/Andarium.app"))
    }

    /// A path is the same place however it is spelled, and a bundle that only
    /// shares a prefix of the name is another one.
    @Test func theSameBundleSpelledAnotherWayIsStillTheSameBundle() {
        let executable = "\(Self.installed)/Andarium"
        for spelling in [
            "/var/containers/Bundle/Application/9F1C2D3E-0001/Andarium.app",
            "/var/containers/Bundle/Application/9F1C2D3E-0001/Andarium.app/",
            "/var//containers/./Bundle/Application/9F1C2D3E-0001/Andarium.app",
            "/var/containers/Bundle/Application/x/../9F1C2D3E-0001/Andarium.app",
            "/var/containers/Bundle/Application/9f1c2d3e-0001/ANDARIUM.APP",
        ] {
            #expect(!HostedRun.isHosted(executablePath: executable, mainBundlePath: spelling), "\(spelling)")
        }
        #expect(
            !HostedRun.isHosted(
                executablePath: "/var/containers/Bundle/Application/9F1C2D3E-0001/Andarium.app/Andarium",
                mainBundlePath: Self.installed))
        #expect(HostedRun.isHosted(executablePath: "/x/Andarium.app2/Andarium", mainBundlePath: "/x/Andarium.app"))
        #expect(HostedRun.isHosted(executablePath: "/x/Andarium.app", mainBundlePath: "/x/Andarium.app"))
        #expect(HostedRun.isHosted(executablePath: "/x/Andarium", mainBundlePath: "/x/Andarium.app"))
    }

    /// Where the application cannot tell, it is an ordinary install: nothing
    /// that is not read hides or shows anything.
    @Test func aPathThatIsMissingOrNotAbsoluteIsNoHost() {
        let executable = "\(Self.host)/LiveContainer"
        #expect(!HostedRun.isHosted(executablePath: nil, mainBundlePath: Self.hostedBundle))
        #expect(!HostedRun.isHosted(executablePath: executable, mainBundlePath: nil))
        #expect(!HostedRun.isHosted(executablePath: nil, mainBundlePath: nil))
        #expect(!HostedRun.isHosted(executablePath: "", mainBundlePath: Self.hostedBundle))
        #expect(!HostedRun.isHosted(executablePath: executable, mainBundlePath: ""))
        #expect(
            !HostedRun.isHosted(executablePath: "LiveContainer.app/LiveContainer", mainBundlePath: Self.hostedBundle))
        #expect(!HostedRun.isHosted(executablePath: executable, mainBundlePath: "Documents/Andarium.app"))
        #expect(!HostedRun.isHosted(executablePath: executable, mainBundlePath: "/"))
    }

    // MARK: The host's bundle

    @Test func theHostIsTheNearestApplicationThatHoldsTheExecutable() {
        let host = "/var/containers/Bundle/Application/7A7A7A7A-0002/LiveContainer.app"
        #expect(HostedRun.hostBundlePath(executablePath: "\(Self.host)/LiveContainer") == host)
        // An extension resolves to the application it belongs to.
        #expect(
            HostedRun.hostBundlePath(executablePath: "\(Self.host)/PlugIns/LiveProcess.appex/LiveProcess") == host)
        // The nearest of two nested applications.
        #expect(
            HostedRun.hostBundlePath(executablePath: "/a/Outer.app/Watch/Inner.app/Inner")
                == "/a/Outer.app/Watch/Inner.app")
        // The executable's own name is not a bundle, and a bare suffix is none.
        #expect(HostedRun.hostBundlePath(executablePath: "/a/b/tool.app") == nil)
        #expect(HostedRun.hostBundlePath(executablePath: "/a/.app/x") == nil)
        #expect(HostedRun.hostBundlePath(executablePath: "/a/b/tool") == nil)
        #expect(HostedRun.hostBundlePath(executablePath: "relative/Host.app/Host") == nil)
        #expect(HostedRun.hostBundlePath(executablePath: "") == nil)
    }

    private func scratch() throws -> URL {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("hosted-run-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        return directory
    }

    private func makeHost(in directory: URL, plist: [String: Any]?) throws -> String {
        let bundle = directory.appendingPathComponent("Host.app", isDirectory: true)
        try FileManager.default.createDirectory(at: bundle, withIntermediateDirectories: true)
        if let plist {
            let data = try PropertyListSerialization.data(fromPropertyList: plist, format: .binary, options: 0)
            try data.write(to: bundle.appendingPathComponent("Info.plist"))
        }
        return bundle.appendingPathComponent("Host").path
    }

    @Test func theHostsIdentifierIsReadFromTheInfoPlistOfItsBundle() throws {
        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        let executable = try makeHost(
            in: directory, plist: ["CFBundleIdentifier": "com.example.host.TEAM1", "CFBundleName": "Host"])
        #expect(HostedRun.hostIdentifier(executablePath: executable) == "com.example.host.TEAM1")
    }

    /// Where the host's identifier cannot be read the caller keeps its own, so
    /// each way it cannot be read answers nil and nothing else.
    @Test func aHostWhoseIdentifierCannotBeReadHasNone() throws {
        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        // No Info.plist at all.
        let executable = try makeHost(in: directory, plist: nil)
        #expect(HostedRun.hostIdentifier(executablePath: executable) == nil)
        let info = URL(fileURLWithPath: executable).deletingLastPathComponent().appendingPathComponent("Info.plist")
        // One that names no identifier, an empty one, and one that is not text.
        for plist: [String: Any] in [["CFBundleName": "Host"], ["CFBundleIdentifier": ""], ["CFBundleIdentifier": 7]] {
            let data = try PropertyListSerialization.data(fromPropertyList: plist, format: .binary, options: 0)
            try data.write(to: info)
            #expect(HostedRun.hostIdentifier(executablePath: executable) == nil, "\(plist)")
        }
        // An executable that is in no application.
        #expect(HostedRun.hostIdentifier(executablePath: directory.appendingPathComponent("tool").path) == nil)
        // A file that is no property list.
        try Data("not a property list".utf8).write(to: info)
        #expect(HostedRun.hostIdentifier(executablePath: executable) == nil)
        // A link in its place.
        let good = try PropertyListSerialization.data(
            fromPropertyList: ["CFBundleIdentifier": "com.example.host"], format: .xml, options: 0)
        let elsewhere = directory.appendingPathComponent("elsewhere.plist")
        try good.write(to: elsewhere)
        try FileManager.default.removeItem(at: info)
        try FileManager.default.createSymbolicLink(at: info, withDestinationURL: elsewhere)
        #expect(HostedRun.hostIdentifier(executablePath: executable) == nil)
        // One longer than the cap, which would otherwise read: trailing space is no part of a list.
        try FileManager.default.removeItem(at: info)
        try (good + Data(repeating: 0x20, count: HostedRun.infoPlistLimit)).write(to: info)
        #expect(HostedRun.identifier(infoPlist: good + Data(repeating: 0x20, count: 16)) == "com.example.host")
        #expect(HostedRun.hostIdentifier(executablePath: executable) == nil)
        // The same file within the cap reads.
        try good.write(to: info)
        #expect(HostedRun.hostIdentifier(executablePath: executable) == "com.example.host")
    }

    @Test func anIdentifierIsReadFromEitherFormOfPropertyListAndOnlyWhenItIsReasonable() throws {
        let plist: [String: Any] = ["CFBundleIdentifier": "com.example.host", "CFBundleVersion": "1"]
        for format in [PropertyListSerialization.PropertyListFormat.binary, .xml] {
            let data = try PropertyListSerialization.data(fromPropertyList: plist, format: format, options: 0)
            #expect(HostedRun.identifier(infoPlist: data) == "com.example.host")
        }
        let tooLong = try PropertyListSerialization.data(
            fromPropertyList: ["CFBundleIdentifier": String(repeating: "a", count: 256)], format: .binary, options: 0)
        #expect(HostedRun.identifier(infoPlist: tooLong) == nil)
        let array = try PropertyListSerialization.data(fromPropertyList: ["a", "b"], format: .binary, options: 0)
        #expect(HostedRun.identifier(infoPlist: array) == nil)
        #expect(HostedRun.identifier(infoPlist: Data()) == nil)
    }

    // MARK: The host's name

    private func infoPlist(_ plist: [String: Any], format: PropertyListSerialization.PropertyListFormat = .binary)
        throws -> Data
    {
        try PropertyListSerialization.data(fromPropertyList: plist, format: format, options: 0)
    }

    /// The name a person sees under the host's icon is `CFBundleDisplayName`,
    /// and `CFBundleName` where there is none; either form of list reads.
    @Test func aHostsNameIsItsDisplayNameAndFailingThatItsBundleName() throws {
        for format in [PropertyListSerialization.PropertyListFormat.binary, .xml] {
            let both = try infoPlist(
                ["CFBundleDisplayName": "Live Container", "CFBundleName": "LiveContainer"], format: format)
            #expect(HostedRun.displayName(infoPlist: both) == "Live Container")
            let nameOnly = try infoPlist(["CFBundleName": "LiveContainer"], format: format)
            #expect(HostedRun.displayName(infoPlist: nameOnly) == "LiveContainer")
        }
        // A display name that holds no name leaves the bundle name to say it.
        for empty in ["", "   ", "\u{200F}\u{2068}\u{2069}", "\n"] {
            let data = try infoPlist(["CFBundleDisplayName": empty, "CFBundleName": "LiveContainer"])
            #expect(HostedRun.displayName(infoPlist: data) == "LiveContainer", "\(empty.unicodeScalars.map(\.value))")
        }
    }

    @Test func aNameIsOneRunOfWordsWhateverTheHostWrote() throws {
        func name(_ raw: String) throws -> String? {
            HostedRun.displayName(infoPlist: try infoPlist(["CFBundleDisplayName": raw]))
        }
        // Spaces around and inside are one space; a line break is a space.
        #expect(try name("  Live \t Container \n") == "Live Container")
        #expect(try name("Live\u{2028}Container\u{2029}App") == "Live Container App")
        // Control marks and the isolates and marks of text direction are no part of a name, so a host
        // cannot change how the sentence around it reads.
        #expect(try name("\u{202E}Live\u{200F}Container\u{2066}\u{2069}\u{0007}") == "LiveContainer")
        // Names in other scripts are names.
        #expect(try name("コンテナ") == "コンテナ")
        #expect(try name("حاوية") == "حاوية")
        // A name of reasonable length is read whole; a longer one is no name.
        let longest = String(repeating: "a", count: HostedRun.displayNameLimit)
        #expect(try name(longest) == longest)
        #expect(try name(longest + "a") == nil)
    }

    private func shown(_ raw: String) throws -> String? {
        HostedRun.displayName(infoPlist: try infoPlist(["CFBundleDisplayName": raw]))
    }

    /// The zero-width non-joiner is part of Persian names (and of other scripts'): it stays, and a mark of
    /// text direction beside it still goes.
    @Test func aNameKeepsItsZeroWidthNonJoiner() throws {
        let persian = "می\u{200C}خواهم"
        #expect(try shown(persian) == persian)
        #expect(try shown("\u{200F}\(persian)\u{2069}") == persian)
        #expect(try shown("Café\u{200C}Lab") == "Café\u{200C}Lab")
    }

    /// The zero-width joiner is part of Indic names and of emoji sequences: it stays, with the same rule.
    @Test func aNameKeepsItsZeroWidthJoiner() throws {
        let indic = "क\u{200D}ष Lab"
        #expect(try shown(indic) == indic)
        let emoji = "👩\u{200D}💻 Lab"
        #expect(try shown(emoji) == emoji)
        #expect(try shown("\u{202E}\(emoji)\u{200F}") == emoji)
    }

    /// A joiner draws nothing by itself, so a name of joiners (with or without the other invisible
    /// characters) is no name, and the bundle name says it instead.
    @Test func aNameOfJoinersAloneIsNoName() throws {
        for raw in ["\u{200C}", "\u{200D}", "\u{200C}\u{200D} \u{200F}", "\u{200D}\u{200B}"] {
            #expect(try shown(raw) == nil, "\(raw.unicodeScalars.map(\.value))")
            let data = try infoPlist(["CFBundleDisplayName": raw, "CFBundleName": "LiveContainer"])
            #expect(HostedRun.displayName(infoPlist: data) == "LiveContainer")
        }
    }

    @Test func aHostWithNoNameInItsInfoPlistHasNone() throws {
        #expect(HostedRun.displayName(infoPlist: Data()) == nil)
        #expect(HostedRun.displayName(infoPlist: Data("not a property list".utf8)) == nil)
        let array = try PropertyListSerialization.data(fromPropertyList: ["a", "b"], format: .binary, options: 0)
        #expect(HostedRun.displayName(infoPlist: array) == nil)
        for plist: [String: Any] in [
            ["CFBundleIdentifier": "com.example.host"], ["CFBundleDisplayName": 7, "CFBundleName": ["a"]],
            ["CFBundleDisplayName": "", "CFBundleName": ""],
            [
                "CFBundleDisplayName": String(repeating: "a", count: 65),
                "CFBundleName": String(repeating: "b", count: 65),
            ],
        ] {
            #expect(HostedRun.displayName(infoPlist: try infoPlist(plist)) == nil, "\(plist)")
        }
    }

    @Test func theHostsNameIsReadFromTheInfoPlistOfItsBundleAndOnlyThere() throws {
        let directory = try scratch()
        defer { try? FileManager.default.removeItem(at: directory) }
        let executable = try makeHost(
            in: directory,
            plist: ["CFBundleIdentifier": "com.example.host.TEAM1", "CFBundleDisplayName": "Example Host"])
        #expect(HostedRun.hostDisplayName(executablePath: executable) == "Example Host")
        #expect(HostedRun.hostIdentifier(executablePath: executable) == "com.example.host.TEAM1")
        let info = URL(fileURLWithPath: executable).deletingLastPathComponent().appendingPathComponent("Info.plist")
        // A property list with an identifier and no name, one that is no list, a link in its place, and no file.
        try infoPlist(["CFBundleIdentifier": "com.example.host"]).write(to: info)
        #expect(HostedRun.hostDisplayName(executablePath: executable) == nil)
        try Data("not a property list".utf8).write(to: info)
        #expect(HostedRun.hostDisplayName(executablePath: executable) == nil)
        let elsewhere = directory.appendingPathComponent("elsewhere.plist")
        try infoPlist(["CFBundleDisplayName": "Elsewhere"]).write(to: elsewhere)
        try FileManager.default.removeItem(at: info)
        try FileManager.default.createSymbolicLink(at: info, withDestinationURL: elsewhere)
        #expect(HostedRun.hostDisplayName(executablePath: executable) == nil)
        try FileManager.default.removeItem(at: info)
        #expect(HostedRun.hostDisplayName(executablePath: executable) == nil)
        // An executable that is in no application.
        #expect(HostedRun.hostDisplayName(executablePath: directory.appendingPathComponent("tool").path) == nil)
    }

    // MARK: The kernel's path

    /// What `sysctl(KERN_PROCARGS2)` returns: the argument count, the path the
    /// process was started from, padding, then the arguments.
    private func processArguments(path: String, padding: Int = 3) -> [UInt8] {
        var count = Int32(1)
        var bytes = withUnsafeBytes(of: &count) { Array($0) }
        bytes += Array(path.utf8) + [0] + Array(repeating: 0, count: padding) + Array("argv0".utf8) + [0]
        return bytes
    }

    @Test func theKernelsPathIsTheFirstStringAfterTheArgumentCount() {
        let path = "\(Self.host)/LiveContainer"
        #expect(HostedRun.executablePath(fromProcessArguments: processArguments(path: path)) == path)
        #expect(HostedRun.executablePath(fromProcessArguments: processArguments(path: path, padding: 0)) == path)
    }

    @Test func aBufferThatDoesNotHoldAPathHasNone() {
        #expect(HostedRun.executablePath(fromProcessArguments: []) == nil)
        #expect(HostedRun.executablePath(fromProcessArguments: [1, 0, 0, 0]) == nil)
        // The count and no path, an empty path, and a path with no end.
        #expect(HostedRun.executablePath(fromProcessArguments: [1, 0, 0, 0, 0]) == nil)
        #expect(HostedRun.executablePath(fromProcessArguments: processArguments(path: "")) == nil)
        #expect(HostedRun.executablePath(fromProcessArguments: [1, 0, 0, 0] + Array("/a/b".utf8)) == nil)
        // Bytes that are not text.
        #expect(HostedRun.executablePath(fromProcessArguments: [1, 0, 0, 0, 0xFF, 0xFE, 0]) == nil)
    }
}

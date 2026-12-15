// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

/// The reading of the project's build settings that the tests of the sideload source rely on
/// (`ProjectBuildSettings`): it resolves a setting the way the build does for one configuration, and fails on
/// anything it does not follow.
struct ProjectBuildSettingsTests {
    private static let folder = "/virtual/Config"

    /// The settings of `configuration` for a project with the target's settings `target`, the project's
    /// `project`, and the configuration files `files` (by name, in a folder that exists only here), the
    /// configuration's file being `Release.xcconfig`.
    private static func settings(
        _ files: [String: String], configuration: String = "Release", target: [String: String] = [:],
        project: [String: String] = [:]
    ) throws -> ProjectBuildSettings {
        try ProjectBuildSettings(
            configuration: configuration, target: target, project: project,
            file: URL(fileURLWithPath: "\(folder)/Release.xcconfig"),
            read: { files[$0.lastPathComponent] })
    }

    private static let identifier = ["PRODUCT_BUNDLE_IDENTIFIER": "com.example.app$(BUNDLE_IDENTIFIER_SUFFIX)"]

    @Test func aSuffixOfTheBaseFileThatIsEmptyLeavesTheIdentifierPlain() throws {
        let settings = try Self.settings(
            ["Release.xcconfig": "#include \"Base.xcconfig\"\n", "Base.xcconfig": "BUNDLE_IDENTIFIER_SUFFIX =\n"],
            target: Self.identifier)
        #expect(try settings.value(of: "PRODUCT_BUNDLE_IDENTIFIER") == "com.example.app")
    }

    /// An assignment after the include overrides the included file's, as the build reads the lines in order,
    /// and one of the including file's own before it does not.
    @Test func aSuffixTheConfigurationFileSetsAfterItsIncludeIsAppended() throws {
        let after = try Self.settings(
            [
                "Release.xcconfig": "#include \"Base.xcconfig\"\nBUNDLE_IDENTIFIER_SUFFIX = .pal\n",
                "Base.xcconfig": "BUNDLE_IDENTIFIER_SUFFIX =\n",
            ], target: Self.identifier)
        #expect(try after.value(of: "PRODUCT_BUNDLE_IDENTIFIER") == "com.example.app.pal")
        let before = try Self.settings(
            [
                "Release.xcconfig": "BUNDLE_IDENTIFIER_SUFFIX = .pal\n#include \"Base.xcconfig\"\n",
                "Base.xcconfig": "BUNDLE_IDENTIFIER_SUFFIX =\n",
            ], target: Self.identifier)
        #expect(try before.value(of: "PRODUCT_BUNDLE_IDENTIFIER") == "com.example.app")
    }

    @Test func aSettingForAnotherConfigurationIsLeftOutAndOneForThisConfigurationWinsWhereverItIs() throws {
        let files = [
            "Release.xcconfig": """
            BUNDLE_IDENTIFIER_SUFFIX[config=Release] = .rel
            BUNDLE_IDENTIFIER_SUFFIX[config=Debug] = .dbg
            BUNDLE_IDENTIFIER_SUFFIX = .any
            """
        ]
        let release = try Self.settings(files, target: Self.identifier)
        #expect(try release.value(of: "PRODUCT_BUNDLE_IDENTIFIER") == "com.example.app.rel")
        let debug = try Self.settings(files, configuration: "Debug", target: Self.identifier)
        #expect(try debug.value(of: "PRODUCT_BUNDLE_IDENTIFIER") == "com.example.app.dbg")
        let other = try Self.settings(files, configuration: "AltStore", target: Self.identifier)
        #expect(try other.value(of: "PRODUCT_BUNDLE_IDENTIFIER") == "com.example.app.any")
    }

    @Test func aCommentEndsALineAndAValueMayHoldAnEqualsSign() throws {
        let settings = try Self.settings(
            ["Release.xcconfig": "A = x=y // not this\n// B = no\nC[config=Release] = $(A)\n"])
        #expect(try settings.value(of: "C") == "x=y")
        #expect(throws: ProjectBuildSettings.Failure.undefined("B")) { try settings.value(of: "B") }
    }

    /// A setting that is defined nowhere is an error here, where the build would take it as empty, so that a
    /// misspelt suffix cannot pass for an empty one.
    @Test func aReferenceToASettingThatIsDefinedNowhereFailsLoudly() throws {
        let settings = try Self.settings(
            ["Release.xcconfig": "OTHER = x\n"], target: ["PRODUCT_BUNDLE_IDENTIFIER": "com.example.app$(NOPE)"])
        #expect(throws: ProjectBuildSettings.Failure.undefined("NOPE")) {
            try settings.value(of: "PRODUCT_BUNDLE_IDENTIFIER")
        }
        #expect(throws: ProjectBuildSettings.Failure.undefined("PRODUCT_NAME")) {
            try settings.value(of: "PRODUCT_NAME")
        }
    }

    @Test func aReferenceThePartsOfWhichTheReadingDoesNotFollowFailsLoudly() throws {
        let files = [
            "Release.xcconfig": """
            MODIFIED = $(NAME:default=x)
            NESTED = $(PREFIX_$(NAME))
            UNCLOSED = $(NAME
            NAME = x
            """
        ]
        let settings = try Self.settings(files)
        for name in ["MODIFIED", "NESTED", "UNCLOSED"] {
            #expect(throws: ProjectBuildSettings.Failure.self, "\(name)") { try settings.value(of: name) }
        }
        let conditional = try Self.settings(["Release.xcconfig": "SUFFIX[sdk=iphoneos*] = .device\nSUFFIX =\n"])
        #expect(throws: ProjectBuildSettings.Failure.unsupported("SUFFIX[sdk=iphoneos*]")) {
            try conditional.value(of: "SUFFIX")
        }
    }

    @Test func inheritedIsTheValueOfTheLevelBelow() throws {
        let settings = try Self.settings(
            ["Release.xcconfig": "FLAGS = c\n"], target: ["FLAGS": "$(inherited) a"],
            project: ["FLAGS": "$(inherited) b"])
        #expect(try settings.value(of: "FLAGS") == "c b a")
        let alone = try Self.settings(["Release.xcconfig": "OTHER = x\n"], target: ["LONE": "$(inherited)"])
        #expect(throws: ProjectBuildSettings.Failure.undefined("LONE")) { try alone.value(of: "LONE") }
    }

    @Test func theTargetsSettingsAreAboveTheProjectsAndTheConfigurationFileIsBelowBoth() throws {
        let settings = try Self.settings(
            ["Release.xcconfig": "A = file\nB = file\nC = file\n"], target: ["A": "target"],
            project: ["A": "project", "B": "project"])
        #expect(try settings.value(of: "A") == "target")
        #expect(try settings.value(of: "B") == "project")
        #expect(try settings.value(of: "C") == "file")
    }

    @Test func aRequiredIncludeThatIsMissingFailsAndAnOptionalOneDoesNot() throws {
        #expect(throws: ProjectBuildSettings.Failure.missingFile("/virtual/Config/Base.xcconfig")) {
            try Self.settings(["Release.xcconfig": "#include \"Base.xcconfig\"\n"])
        }
        let optional = try Self.settings(["Release.xcconfig": "#include? \"Local.xcconfig\"\nA = x\n"])
        #expect(try optional.value(of: "A") == "x")
        #expect(throws: ProjectBuildSettings.Failure.missingFile("/virtual/Config/Release.xcconfig")) {
            try Self.settings([:])
        }
    }

    @Test func aSettingThatRefersToItselfFailsRatherThanLooping() throws {
        let settings = try Self.settings(["Release.xcconfig": "A = $(B)\nB = $(A)\n"])
        #expect(throws: ProjectBuildSettings.Failure.self) { try settings.value(of: "A") }
        let includes = try? Self.settings(["Release.xcconfig": "#include \"Release.xcconfig\"\n"])
        #expect(includes == nil)
    }

    // MARK: The repository's project

    /// The identifier follows the configuration: Debug and Release are the plain one and AltStore is Release's
    /// with its suffix.
    @Test func theProjectsConfigurationsResolveToTheirOwnIdentifiers() throws {
        func identifier(_ configuration: String) throws -> String {
            try ProjectBuildSettings.read(configuration: configuration).value(of: "PRODUCT_BUNDLE_IDENTIFIER")
        }
        let release = try identifier("Release")
        #expect(!release.isEmpty && !release.contains("$") && !release.hasSuffix("."), "\(release)")
        #expect(try identifier("Debug") == release)
        #expect(try identifier("AltStore") == release + ".pal")
    }
}

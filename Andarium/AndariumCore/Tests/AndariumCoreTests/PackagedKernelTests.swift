// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore

struct PackagedKernelTests {
    /// What the start of a kernel image holds around its banner: the format
    /// string that also starts "Linux version ", then the banner itself.
    private func image(_ banner: String) -> Data {
        Data("\u{7f}ELF Linux version %s (%s)\0\0\(banner)\0tail".utf8)
    }

    @Test func readsTheReleaseOfTheBanner() {
        let banner = "Linux version 6.18.67-gc7cdb70f3102 (kernarium@kernarium) (clang) #1 SMP"
        #expect(PackagedKernel.release(in: image(banner)) == "6.18.67-gc7cdb70f3102")
        #expect(PackagedKernel.release(in: Data("Linux version 6.18 (a@b)".utf8)) == "6.18")
    }

    @Test func aBannerThatNamesNoReleaseIsNone() {
        for text in [
            "", "Linux version ", "Linux version %s (%s)", "Linux version v6 (a@b)",
            "Linux version 6.18.67", "Linux version 6.18.67 ", "Linux version 6.18.67 gcc", "Linux versio",
        ] {
            #expect(PackagedKernel.release(in: Data(text.utf8)) == nil, "\(text)")
        }
    }

    /// The application's `Frameworks` directory with each named framework, whose
    /// executable holds a kernel of that release.
    private func frameworks(_ releases: [String: String]) throws -> ScratchDirectory {
        let directory = try ScratchDirectory("frameworks-")
        for (name, release) in releases {
            let framework = directory.url.appendingPathComponent("\(name).framework", isDirectory: true)
            try FileManager.default.createDirectory(at: framework, withIntermediateDirectories: true)
            let info = try PropertyListSerialization.data(
                fromPropertyList: ["CFBundleExecutable": name, "CFBundleIdentifier": "test.\(UUID().uuidString)"],
                format: .xml, options: 0)
            try info.write(to: framework.appendingPathComponent("Info.plist"))
            try image("Linux version \(release) (a@b)").write(to: framework.appendingPathComponent(name))
        }
        return directory
    }

    @Test func readsTheAndroidRuntimeAsTheLoaderChoosesIt() throws {
        let directory = try frameworks([
            "KRuntime_Android_6_18_4K": "6.18.99-gfeedface0000",
            "KRuntime_6_18_4K": "6.18.1-g1111111",
            "KRuntime_X86_64_6_18_4K": "6.18.2-g2222222",
            "MesaEGL": "6.18.3-g3333333",
        ])
        #expect(PackagedKernel.release(inFrameworks: directory.url) == "6.18.99-gfeedface0000")
    }

    @Test func noFrameworkOrTwoNameNoKernel() throws {
        #expect(PackagedKernel.release(inFrameworks: nil) == nil)
        #expect(try PackagedKernel.release(inFrameworks: frameworks([:]).url) == nil)
        let other = try frameworks(["KRuntime_6_18_4K": "6.18.1-g1111111"])
        #expect(PackagedKernel.release(inFrameworks: other.url) == nil)
        let two = try frameworks([
            "KRuntime_Android_6_18_4K": "6.18.99-gfeedface0000",
            "KRuntime_Android_6_19_4K": "6.19.1-g1111111",
        ])
        #expect(PackagedKernel.release(inFrameworks: two.url) == nil)
    }
}

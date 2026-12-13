// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The system Andarium carries, as the Info screen and the boot screens name
/// it. The live app reads it from the release manifest the packaging step
/// stages beside the system image, and the kernel from the one its runtime
/// carries (`PackagedKernel`).
public struct SystemInfo: Equatable, Sendable {
    /// The system's version number as the screens say it ("17").
    public var version: String
    /// The release identifier, which names this build everywhere. A screen
    /// shows its `ReleaseLabel` instead; the ID itself is what reports,
    /// records and logs carry.
    public var release: String
    /// The system's own build identifier.
    public var buildID: String?
    /// The security patch level as the Info screen words it ("1 October
    /// 2026"); shown only where the manifest has one.
    public var securityPatch: String?
    /// The kernel the application runs, as the screens say it ("Linux 6.18.67").
    public var kernel: String
    public var architecture: String
    /// The application binary interfaces the image enables ("arm64-v8a",
    /// "armeabi-v7a", "armeabi"), as the release records them
    /// (`android.abi_list`); empty for a release that records none.
    public var abis: [String]
    /// The highest version of the display edges protocol the image's helper
    /// speaks (`android.display_edges`, 1 to 9); 0 for a release that records
    /// none, whose image has no helper to tell the cutouts to. The whole
    /// screen's edges are told to Android only where it is above 0.
    public var displayEdges: Int
    /// The version of the media bridge protocol the image's reader tool speaks
    /// (`android.media_bridge`), nil for an image that has no reader tool: the
    /// host passes Android's media through only where it is present
    /// (`MediaPassthrough`).
    public var mediaBridge: Int?
    /// The version of the host speech protocol offered by the Android release.
    public var speech: Int?
    public var supportsHostSpeech: Bool { speech == 1 }
    public var appVersion: String

    public init(
        version: String, release: String, buildID: String? = nil,
        securityPatch: String? = nil, kernel: String, architecture: String,
        abis: [String] = [], displayEdges: Int = 0, mediaBridge: Int? = nil, speech: Int? = nil, appVersion: String
    ) {
        self.version = version
        self.release = release
        self.buildID = buildID
        self.securityPatch = securityPatch
        self.kernel = kernel
        self.architecture = architecture
        self.abis = abis
        self.displayEdges = displayEdges
        self.mediaBridge = mediaBridge
        self.speech = speech
        self.appVersion = appVersion
    }

    /// "arm64, 4 KiB pages": the CPU architecture and the page size the guest kernel runs with.
    public static func architecture(pageKiB: Int) -> String {
        String(
            localized: "arm64, \(pageKiB) KiB pages", bundle: .module,
            comment: "The architecture row of the Info sheet: the CPU architecture, then the size of a memory page, as in arm64, 4 KiB pages.")
    }

    /// "2026-10-01" as the system writes the day in `locale` ("1 October 2026"
    /// in British English, "2026年10月1日" in Japanese); nil for anything else.
    public static func patchLevel(_ text: String, locale: Locale = .current) -> String? {
        let parts = text.split(separator: "-", omittingEmptySubsequences: false).map { Int($0) }
        guard parts.count == 3, let year = parts[0], let month = parts[1], let day = parts[2], year >= 2000
        else { return nil }
        var calendar = Calendar(identifier: .gregorian)
        calendar.timeZone = TimeZone(identifier: "UTC") ?? .gmt
        let components = DateComponents(year: year, month: month, day: day)
        // A day the month does not have rolls over in a calendar; it is no date here.
        guard let date = calendar.date(from: components),
              calendar.dateComponents([.year, .month, .day], from: date) == components
        else { return nil }
        let style = Date.FormatStyle(date: .long, time: .omitted, locale: locale, calendar: calendar, timeZone: calendar.timeZone)
        return date.formatted(style)
    }

    /// A protocol version the manifest records (an integer from 1 to 9); nil
    /// for a field that is absent or is anything else, which the host reads as
    /// no such feature.
    static func protocolVersion(_ value: Any?) -> Int? {
        guard let number = value as? NSNumber, CFGetTypeID(number) != CFBooleanGetTypeID() else { return nil }
        let version = number.intValue
        guard Double(version) == number.doubleValue, (1...9).contains(version) else { return nil }
        return version
    }

    public enum ManifestError: Error, Equatable {
        case malformed
        case missing(String)
    }

    /// Reads a `release-manifest.json`. `packagedKernel` is the release of the
    /// kernel the application carries, which it names; the manifest's is the
    /// kernel the image was qualified with, named only where the application's
    /// own is not known.
    public init(manifest: Data, appVersion: String, packagedKernel: String? = nil, locale: Locale = .current) throws {
        guard let root = try? JSONSerialization.jsonObject(with: manifest) as? [String: Any] else {
            throw ManifestError.malformed
        }
        func string(_ object: [String: Any]?, _ key: String, _ path: String) throws -> String {
            guard let value = object?[key] as? String, !value.isEmpty else { throw ManifestError.missing(path) }
            return value
        }
        let android = root["android"] as? [String: Any]
        let kernel = root["kernel"] as? [String: Any]
        let family = try string(root, "product_family", "product_family")
        let release = try string(root, "release_id", "release_id")
        guard let major = android?["major"] as? Int else { throw ManifestError.missing("android.major") }
        let kernelRelease = try string(kernel, "release", "kernel.release")
        guard let pageSize = kernel?["page_size"] as? Int, pageSize > 0 else {
            throw ManifestError.missing("kernel.page_size")
        }

        // The family "lineage-24-mainline-6.18-4k" is the one release line the app carries.
        let parts = family.split(separator: "-")
        guard parts.count >= 2, parts[0] == "lineage", Int(parts[1]) != nil else {
            throw ManifestError.missing("product_family")
        }
        self.init(
            version: String(major), release: release,
            buildID: android?["build_id"] as? String,
            securityPatch: (android?["security_patch"] as? String).flatMap { Self.patchLevel($0, locale: locale) },
            kernel: Self.kernelName(release: packagedKernel ?? kernelRelease),
            architecture: Self.architecture(pageKiB: pageSize / 1024),
            abis: (android?["abi_list"] as? [Any])?.compactMap { $0 as? String }.filter { !$0.isEmpty } ?? [],
            displayEdges: Self.displayEdgesVersion(android?["display_edges"]),
            mediaBridge: Self.protocolVersion(android?["media_bridge"]),
            speech: Self.protocolVersion(android?["speech"]),
            appVersion: appVersion
        )
    }

    /// A kernel release as the screens say it: "6.18.54-g4bcc3653b86a" is
    /// "Linux 6.18.54".
    public static func kernelName(release: String) -> String {
        "Linux \(release.split(separator: "-", maxSplits: 1).first.map(String.init) ?? release)"
    }

    /// The helper's version from the manifest's JSON value: an integer from 1 to
    /// 9. A boolean, a fraction, a string or anything else is no helper.
    private static func displayEdgesVersion(_ value: Any?) -> Int {
        guard let number = value as? NSNumber, CFGetTypeID(number) != CFBooleanGetTypeID(),
              let version = value as? Int, (1...9).contains(version) else { return 0 }
        return version
    }
}

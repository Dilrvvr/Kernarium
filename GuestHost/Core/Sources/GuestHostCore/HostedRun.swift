// SPDX-License-Identifier: GPL-2.0-or-later
import Foundation

/// Whether the application's bundle runs inside another application (a host,
/// such as a container app that loads the bundle into its own process), and
/// which application that is. The host's bundle is the one that holds the
/// process's executable; the bundle the process reports as its main bundle
/// (`Bundle.main`) is then the hosted application's own, whose Info.plist the
/// system never read. Everything here is a decision over paths, so that a test
/// drives it without a host; the application reads the two paths from the
/// system (`GuestHost/Sources/HostedRunLive.swift`).
public enum HostedRun {
    /// Whether the executable at `executablePath` is outside the bundle at
    /// `mainBundlePath`: the process was started from another bundle than the
    /// one the application reports. An ordinary install holds its executable
    /// in its own bundle, so it is never hosted. A path that is missing or not
    /// absolute says nothing and is no host: the application then behaves as
    /// an ordinary install does.
    public static func isHosted(executablePath: String?, mainBundlePath: String?) -> Bool {
        guard let executable = executablePath.flatMap(components), let bundle = mainBundlePath.flatMap(components),
            !bundle.isEmpty
        else { return false }
        guard executable.count > bundle.count else { return true }
        // The same place is spelled with and without `/private` and in any
        // letter case on the volumes that ignore it, so those are no
        // difference.
        return !zip(bundle, executable).allSatisfy { $0.caseInsensitiveCompare($1) == .orderedSame }
    }

    /// The application bundle that holds the executable at `executablePath`:
    /// its nearest enclosing directory named `.app`. An extension inside an
    /// application (`.appex`) resolves to that application.
    public static func hostBundlePath(executablePath: String) -> String? {
        guard let parts = components(executablePath), parts.count > 1,
            let index = parts.dropLast().lastIndex(where: { $0.count > 4 && $0.lowercased().hasSuffix(".app") })
        else { return nil }
        return "/" + parts[...index].joined(separator: "/")
    }

    /// The bundle identifier of the application that holds the executable at
    /// `executablePath`, read from the Info.plist at the root of its bundle;
    /// nil when there is none or it cannot be read. The file is read directly,
    /// so that nothing a host does to `Bundle` can change the answer.
    public static func hostIdentifier(executablePath: String) -> String? {
        hostInfoPlist(executablePath: executablePath).flatMap { identifier(infoPlist: $0) }
    }

    /// The name the application that holds the executable at `executablePath`
    /// shows for itself (`displayName(infoPlist:)` of its Info.plist, read
    /// the way `hostIdentifier` reads it); nil when there is none or it cannot
    /// be read. The name is for showing to the person who uses the
    /// application, and goes nowhere else.
    public static func hostDisplayName(executablePath: String) -> String? {
        hostInfoPlist(executablePath: executablePath).flatMap { displayName(infoPlist: $0) }
    }

    /// The Info.plist at the root of the bundle that holds the executable.
    private static func hostInfoPlist(executablePath: String) -> Data? {
        guard let bundle = hostBundlePath(executablePath: executablePath),
            let data = BoundedFile.readRegular(
                URL(fileURLWithPath: bundle).appendingPathComponent("Info.plist"), limit: infoPlistLimit),
            data.count <= infoPlistLimit
        else { return nil }
        return data
    }

    /// The longest Info.plist read: an application's holds a few kilobytes.
    static let infoPlistLimit = 1 << 20

    /// `CFBundleIdentifier` of an Info.plist's bytes; nil when they are not a
    /// property list that names one.
    public static func identifier(infoPlist data: Data) -> String? {
        guard
            let list = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil)
                as? [String: Any],
            let identifier = list["CFBundleIdentifier"] as? String, !identifier.isEmpty, identifier.utf8.count <= 255
        else { return nil }
        return identifier
    }

    /// The longest name shown for a host, in characters: an application's
    /// name is a few words, and a longer one is no name to put in a sentence.
    static let displayNameLimit = 64

    /// The name an Info.plist's bytes show people: `CFBundleDisplayName`, and
    /// where that is missing or holds no name, `CFBundleName`. Control and
    /// format characters (a right-to-left mark or an isolate among them) are
    /// no part of a name, and line breaks become spaces, so that whatever a
    /// host writes there reads as one run of words. The two joiners stay: the
    /// names of some scripts and of emoji sequences are written with them, and
    /// they do not change the direction of the text around them. Nil when the
    /// bytes are not a property list, neither key holds a name (a name of
    /// joiners alone is none), or the name is longer than `displayNameLimit`.
    public static func displayName(infoPlist data: Data) -> String? {
        guard
            let list = try? PropertyListSerialization.propertyList(from: data, options: [], format: nil)
                as? [String: Any]
        else { return nil }
        for key in ["CFBundleDisplayName", "CFBundleName"] {
            if let name = (list[key] as? String).flatMap(plainName) { return name }
        }
        return nil
    }

    /// The zero-width non-joiner and the zero-width joiner, which a name keeps.
    private static let joiners: Set<Unicode.Scalar> = ["\u{200C}", "\u{200D}"]

    /// `raw` as one run of words, or nil when nothing is left of it or it is
    /// longer than `displayNameLimit`.
    private static func plainName(_ raw: String) -> String? {
        var text = String.UnicodeScalarView()
        for scalar in raw.unicodeScalars {
            switch scalar.properties.generalCategory {
            case .format: if joiners.contains(scalar) { text.append(scalar) }
            case .surrogate, .privateUse, .unassigned: continue
            case .control, .lineSeparator, .paragraphSeparator: text.append(" ")
            default: text.append(scalar)
            }
        }
        let name = String(text).split(whereSeparator: \.isWhitespace).joined(separator: " ")
        // A joiner draws nothing by itself: a name of joiners alone says nothing.
        guard name.unicodeScalars.contains(where: { !joiners.contains($0) }) else { return nil }
        return name.count > displayNameLimit ? nil : name
    }

    /// The path the kernel recorded when it started the process, from the
    /// bytes `sysctl(KERN_PROCARGS2)` returns for it: an argument count, then
    /// the path with its terminator. Unlike the path the process's own
    /// libraries report, no host can have changed it.
    public static func executablePath(fromProcessArguments bytes: [UInt8]) -> String? {
        let countSize = MemoryLayout<Int32>.size
        guard bytes.count > countSize, let end = bytes[countSize...].firstIndex(of: 0), end > countSize else {
            return nil
        }
        return String(validating: bytes[countSize..<end], as: UTF8.self)
    }

    /// The places a path names, as a list of directory names; nil unless the
    /// path is absolute.
    private static func components(_ path: String) -> [String]? {
        guard path.hasPrefix("/") else { return nil }
        var parts: [String] = []
        for part in path.split(separator: "/", omittingEmptySubsequences: true) {
            switch part {
            case ".": continue
            case "..": if !parts.isEmpty { parts.removeLast() }
            default: parts.append(String(part))
            }
        }
        if parts.count > 1, parts[0] == "private", ["var", "tmp", "etc"].contains(parts[1]) {
            parts.removeFirst()
        }
        return parts
    }
}

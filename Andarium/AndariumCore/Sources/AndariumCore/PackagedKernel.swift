// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The Linux kernel the application carries: the one inside its Android runtime
/// framework, which the framework boots. It can be newer than the kernel the
/// system image was qualified with (the release manifest's `kernel.release`),
/// so it is the one the screens and reports name. The framework's Info.plist
/// records its release (`Kernarium/README.md`).
public enum PackagedKernel {
    /// The Info.plist key under which a runtime framework records the release
    /// (Kernarium/Runtime/Info.plist.in).
    static let releaseKey = "KernariumKernelRelease"

    /// The release of the kernel in the Android runtime framework embedded in
    /// `frameworks` ("6.18.67-gc7cdb70f3102"); nil where the directory does not
    /// hold exactly one such framework, or it names no kernel. The framework is
    /// chosen as the runtime loader chooses it (KernariumRuntimeLoader.mm).
    public static func release(inFrameworks frameworks: URL?) -> String? {
        guard let frameworks,
            let entries = try? FileManager.default.contentsOfDirectory(
                at: frameworks, includingPropertiesForKeys: nil, options: .skipsHiddenFiles)
        else { return nil }
        let runtimes = entries.filter {
            $0.lastPathComponent.hasPrefix("KRuntime_Android_") && $0.lastPathComponent.hasSuffix("_4K.framework")
        }
        guard runtimes.count == 1, let runtime = Bundle(url: runtimes[0]) else { return nil }
        if let recorded = runtime.object(forInfoDictionaryKey: releaseKey) as? String, !recorded.isEmpty {
            return recorded
        }
        // For a framework packaged before it recorded the release: read the
        // kernel's own banner. This and `release(in:)` can be removed once no
        // build can embed such a framework; packaging and the archive check
        // already refuse one, which leaves XCFrameworks packaged earlier.
        // Mapped: a framework is tens of megabytes, of which the search touches the pages before the banner.
        guard let executable = runtime.executableURL,
            let image = try? Data(contentsOf: executable, options: .alwaysMapped)
        else { return nil }
        return release(in: image)
    }

    /// The release the first Linux banner in `image` names, "Linux version
    /// <release> (", as `scripts/check-embedded-artifacts.py` reads it; nil for
    /// none.
    public static func release(in image: Data) -> String? {
        let banner = Array("Linux version ".utf8)
        return image.withUnsafeBytes { bytes -> String? in
            guard let base = bytes.baseAddress else { return nil }
            var from = 0
            // memchr for the first letter: a byte-by-byte search of a runtime takes ten times as long.
            while from + banner.count <= bytes.count,
                let hit = memchr(base + from, Int32(banner[0]), bytes.count - banner.count + 1 - from)
            {
                let at = base.distance(to: UnsafeRawPointer(hit))
                from = at + 1
                guard memcmp(hit, banner, banner.count) == 0 else { continue }
                let start = at + banner.count
                var end = start
                while end < bytes.count, isReleaseByte(bytes[end]) { end += 1 }
                guard end > start, (UInt8(ascii: "0")...UInt8(ascii: "9")).contains(bytes[start]),
                    end + 1 < bytes.count, bytes[end] == UInt8(ascii: " "), bytes[end + 1] == UInt8(ascii: "(")
                else { continue }
                return String(decoding: bytes[start..<end], as: UTF8.self)
            }
            return nil
        }
    }

    private static func isReleaseByte(_ byte: UInt8) -> Bool {
        switch byte {
        case UInt8(ascii: "0")...UInt8(ascii: "9"), UInt8(ascii: "A")...UInt8(ascii: "Z"),
            UInt8(ascii: "a")...UInt8(ascii: "z"), UInt8(ascii: "."), UInt8(ascii: "_"), UInt8(ascii: "+"),
            UInt8(ascii: "~"), UInt8(ascii: "-"):
            true
        default:
            false
        }
    }
}

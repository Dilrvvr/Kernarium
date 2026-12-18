// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What the Android release this copy carries says its start can take beyond
/// the ordinary one: the manifest's optional `android.boot_options`, a list of
/// distinct names the publisher derives from the image. A release made before
/// an option has no such list, and the application offers nothing for it.
public struct ReleaseBootOptions: Equatable, Sendable {
    /// The release turns the host's one-shot safe-mode argument
    /// (`androidboot.kernarium.safe_mode=1`) into Android's own safe mode, in
    /// which Magisk keeps its modules and Zygisk off: the application offers
    /// "Start in safe mode" only then.
    public var safeMode: Bool

    /// The release's framework takes the shape of the screen's edges at boot
    /// (`androidboot.kernarium.edges`, runtime API 53), so that the guest lays
    /// itself out in its final area from the first frame: the application
    /// passes the value only then, and a release without the name is told the
    /// shape after boot, as before.
    public var edges: Bool

    /// The release can start clipboard sync with androidboot.kernarium.clipboard=1.
    public var clipboard: Bool

    /// The release carries the fingerprint sensor, which runs only for the biometric SKU
    /// (`KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC`): the application offers Face ID in Android only then, and
    /// an image made before the sensor does not name it.
    public var biometric: Bool

    /// The release's composer takes wide colour (`androidboot.kernarium.wide_colour=1`,
    /// `KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR`, runtime API 69) and asks for a
    /// 10-bit client target with it: the application offers wide colour only
    /// then, and an image made before it does not name it.
    public var wideColour: Bool

    /// The names in android.boot_options.
    public static let safeModeName = "safe_mode"
    public static let edgesName = "edges"
    public static let clipboardName = "clipboard"
    public static let biometricName = "biometric"
    public static let wideColourName = "wide_colour"

    /// The most names a list holds.
    static let limit = 8

    public init(
        safeMode: Bool = false, edges: Bool = false, clipboard: Bool = false, biometric: Bool = false,
        wideColour: Bool = false
    ) {
        self.safeMode = safeMode
        self.edges = edges
        self.clipboard = clipboard
        self.biometric = biometric
        self.wideColour = wideColour
    }

    /// The options the manifest's `android.boot_options` names. A name this
    /// reader does not know is ignored, as a release may carry options of a
    /// later application. A list that is no list of 1 to 8 distinct strings
    /// states nothing: a malformed list is no support.
    public init(manifest: Data) {
        guard let object = try? JSONSerialization.jsonObject(with: manifest) as? [String: Any],
            let android = object["android"] as? [String: Any],
            let names = android["boot_options"] as? [Any],
            (1...Self.limit).contains(names.count)
        else {
            self.init()
            return
        }
        var seen: Set<String> = []
        for name in names {
            guard let name = name as? String, seen.insert(name).inserted else {
                self.init()
                return
            }
        }
        self.init(
            safeMode: seen.contains(Self.safeModeName),
            edges: seen.contains(Self.edgesName), clipboard: seen.contains(Self.clipboardName),
            biometric: seen.contains(Self.biometricName), wideColour: seen.contains(Self.wideColourName))
    }
}

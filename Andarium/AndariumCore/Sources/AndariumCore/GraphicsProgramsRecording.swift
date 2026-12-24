// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The recording of the graphics programs Android draws with, which the
/// application carries beside its system (`Andarium/scripts/
/// stage-system-image.py` stages it where the release has one), and the ID of
/// that system's release, which the recording has to name to be used.
public struct GraphicsProgramsRecording: Equatable, Sendable {
    /// The recording's file in the system directory.
    public static let file = "prewarm.jsonl"
    static let manifest = "release-manifest.json"

    public var url: URL
    public var releaseID: String

    /// Nil where `systemFolder` holds no recording, or no manifest that names
    /// its release.
    public init?(systemFolder: URL) {
        let recording = systemFolder.appendingPathComponent(Self.file)
        guard FileManager.default.fileExists(atPath: recording.path),
            let data = try? Data(contentsOf: systemFolder.appendingPathComponent(Self.manifest)),
            let object = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
            let releaseID = object["release_id"] as? String, !releaseID.isEmpty
        else { return nil }
        url = recording
        self.releaseID = releaseID
    }
}

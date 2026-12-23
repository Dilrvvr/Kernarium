// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// Which system folders give the application a recording of graphics programs
/// to prepare, and under which release ID.
struct GraphicsProgramsRecordingTests {
    private func folder(manifest: String?, recording: Bool) throws -> URL {
        let folder = FileManager.default.temporaryDirectory
            .appendingPathComponent("graphics-programs-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        if let manifest {
            try Data(manifest.utf8).write(to: folder.appendingPathComponent("release-manifest.json"))
        }
        if recording {
            try Data("{}\n".utf8).write(to: folder.appendingPathComponent(GraphicsProgramsRecording.file))
        }
        return folder
    }

    @Test func aRecordingBesideAManifestIsOfThatRelease() throws {
        let folder = try folder(manifest: #"{"release_id": "20261223-los24-r43"}"#, recording: true)
        defer { try? FileManager.default.removeItem(at: folder) }
        let found = try #require(GraphicsProgramsRecording(systemFolder: folder))
        #expect(found.releaseID == "20261223-los24-r43")
        #expect(found.url.lastPathComponent == "prewarm.jsonl")
        #expect(found.url.deletingLastPathComponent().standardizedFileURL == folder.standardizedFileURL)
    }

    @Test(
        arguments: [
            (manifest: #"{"release_id": "20261223-los24-r43"}"#, recording: false),
            (manifest: nil, recording: true),
            (manifest: "not JSON", recording: true),
            (manifest: #"{"acceptance": "accepted"}"#, recording: true),
            (manifest: #"{"release_id": ""}"#, recording: true),
            (manifest: #"{"release_id": 43}"#, recording: true),
        ] as [(manifest: String?, recording: Bool)])
    func aFolderWithoutBothGivesNone(manifest: String?, recording: Bool) throws {
        let folder = try folder(manifest: manifest, recording: recording)
        defer { try? FileManager.default.removeItem(at: folder) }
        #expect(GraphicsProgramsRecording(systemFolder: folder) == nil)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Observation
import SwiftUI
import Testing
import UIKit
@testable import Andarium

/// The notes sheet keeps the releases it was opened with, every entry in them, and asks the model which of
/// the entries the device shows each time it draws (`WhatsNewModel.shown`). An entry about a feature that
/// waits for the scene's first reading of the screen (Screen area) is therefore in a sheet that was opened
/// before the reading, as soon as the reading comes, and the ribbon's going away does not take it out.
@MainActor
struct WhatsNewSheetTests {
    private static let host = HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
        freeStorageBytes: 40_000_000_000, idiom: .phone, hasHaptics: true, hasCompass: false, hasCamera: true,
        memoryEntitlements: .notApplicable, installation: .standalone)

    /// A model that has launched build 19's notes for an update from build 16, with no reading of the screen
    /// yet, as the launch finds it.
    private func updatedModel() -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: Self.host), host: Self.host,
            system: SystemInfo(
                version: "17", release: "test", kernel: "Linux", architecture: "arm64", speech: 1,
                appVersion: "1.2 (19)"),
            capabilities: .device, createRequirementBytes: 1)
        model.whatsNew.launch(
            releases: WhatsNewCatalog.load(), record: WhatsNewRecord(seenBuild: 16), currentBuild: 19,
            hasGuest: true, offers: { _ in true })
        return model
    }

    private static func ids(_ releases: [WhatsNewRelease]) -> [String] { releases.flatMap { $0.entries.map(\.id) } }

    /// What the sheet is handed: the launch's releases, with every entry.
    @Test func theSheetsListFollowsTheDeviceAndSurvivesTheRibbonGoingAway() {
        let model = updatedModel()
        let opened = model.whatsNew.pending
        #expect(Self.ids(opened).contains("screen-area"), "the sheet is handed every entry")
        #expect(model.screen == nil)
        #expect(!Self.ids(model.whatsNew.shown(opened)).contains("screen-area"), "before the reading")
        #expect(Self.ids(model.whatsNew.shown(opened)).contains("jit"))
        // A draw that watches what it reads hears the reading.
        let heard = Heard()
        withObservationTracking {
            _ = model.whatsNew.shown(opened)
        } onChange: {
            heard.count += 1
        }
        model.screen = ScreenFixtures.island()
        #expect(heard.count == 1, "the sheet's draw hears the first reading")
        #expect(Self.ids(model.whatsNew.shown(opened)).first == "screen-area")
        // The ribbon goes while the notes show: the sheet's own releases stay as they were opened.
        model.whatsNew.putAway()
        #expect(model.whatsNew.pending.isEmpty && model.whatsNew.announced.isEmpty)
        #expect(Self.ids(model.whatsNew.shown(opened)).first == "screen-area")
        // And a screen that has no row takes the entry out again.
        var mac = ScreenFixtures.pad()
        mac.device = .mac
        model.screen = mac
        #expect(!Self.ids(model.whatsNew.shown(opened)).contains("screen-area"))
    }

    private nonisolated final class Heard: @unchecked Sendable { var count = 0 }

    private func nodes(in node: NSObject) -> [NSObject] { ScreenTree.nodes(in: node) }

    /// The identifiers of the entries drawn under `root` (`whats-new-<id>`).
    private func entryIDs(in root: NSObject) -> [String] {
        nodes(in: root).compactMap { node -> String? in
            guard node.responds(to: NSSelectorFromString("accessibilityIdentifier")),
                let identifier = node.value(forKey: "accessibilityIdentifier") as? String,
                identifier.hasPrefix("whats-new-"), identifier != "whats-new-done"
            else { return nil }
            return String(identifier.dropFirst("whats-new-".count))
        }
    }

    /// Waits up to ten seconds for `look` to find something.
    private func eventually<Found>(_ look: () -> Found?) async -> Found? {
        let deadline = ContinuousClock.now + .seconds(10)
        while ContinuousClock.now < deadline {
            if let found = look() { return found }
            try? await Task.sleep(for: .milliseconds(50))
        }
        return look()
    }

    /// What a device shows of the features that 1.4's notes ask about: at most one of them, and none
    /// otherwise.
    private nonisolated enum Showing: CaseIterable {
        case nothing, faceID, faceIDNotEnrolled, insideAnotherApp, wideColor, keyBar

        /// The made-up entry that the note has because of it.
        var entry: String? {
            switch self {
            case .nothing, .insideAnotherApp: nil
            case .faceID, .faceIDNotEnrolled: "made-up-face"
            case .wideColor: "made-up-colour"
            case .keyBar: "made-up-keys"
            }
        }
    }

    /// Made-up notes, an entry for each of the three features and one for every device.
    private static let madeUpNotes = """
        [{"build": 23, "version": "1.4 (23)", "entries": [
            {"id": "made-up-face", "title": "A", "text": "B", "symbol": "star", "requirement": {"feature": "faceID"}},
            {"id": "made-up-colour", "title": "C", "text": "D", "symbol": "star",
             "requirement": {"feature": "wideColor"}},
            {"id": "made-up-keys", "title": "E", "text": "F", "symbol": "star", "requirement": {"feature": "keyBar"}},
            {"id": "made-up-plain", "title": "G", "text": "H", "symbol": "star"}]}]
        """

    /// A model in the state that `showing` names, set where each feature itself reads it.
    private func model(_ showing: Showing) -> AppModel {
        let model = AppModel(
            guest: Guest.fresh(on: Self.host), host: Self.host,
            system: SystemInfo(
                version: "17", release: "test", kernel: "Linux", architecture: "arm64", appVersion: "1.4 (23)"),
            capabilities: .device, createRequirementBytes: 1)
        // None of the three: no sensor and no wide colour in the release, and a display that folds.
        model.fold = ScreenFixtures.inner().fold
        switch showing {
        case .nothing: break
        case .faceID, .faceIDNotEnrolled, .insideAnotherApp:
            model.faceID.offered = true
            model.faceID.biometry = .faceID
            model.faceID.availability =
                showing == .faceID ? .ready : showing == .faceIDNotEnrolled ? .notEnrolled : .install
        case .wideColor:
            model.versionOffersWideColour = true
            model.releaseOffersWideColour = true
            model.wideColourHostIsSimulator = false
            model.screenDidChange(nativeScale: 3, displayGamutIsP3: true)
        case .keyBar:
            model.fold = nil
        }
        return model
    }

    /// The made-up entries that `view` draws once it is mounted.
    private func mounted(_ view: some View) async throws -> [String] {
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(rootView: view)
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let found = await eventually { () -> [String]? in
            let ids = entryIDs(in: controller.view)
            return ids.contains("made-up-plain") ? ids : nil
        }
        let ids = try #require(found, "the notes are up: is application accessibility on in this Simulator?")
        return ids.reduce(into: []) { if !$0.contains($1) { $0.append($1) } }
    }

    /// The ribbon and its notes have an entry about Face ID, wide color or VoiceOver's keys only where the device
    /// shows the feature; Info's history lists all of them on every device.
    @Test(arguments: Showing.allCases)
    private func theNoteAndTheHistoryShowTheEntriesOfTheDevicesFeatures(_ showing: Showing) async throws {
        let model = model(showing)
        model.whatsNew.launch(
            releases: try WhatsNewCatalog.decode(Data(Self.madeUpNotes.utf8)),
            record: WhatsNewRecord(seenBuild: 22), currentBuild: 23, hasGuest: true, offers: { _ in true })
        let told = (showing.entry.map { [$0] } ?? []) + ["made-up-plain"]
        #expect(model.whatsNew.pendingEntries.map(\.id) == told, "the ribbon")
        let sheet = try await mounted(WhatsNewSheet(opening: model.whatsNew).environment(model))
        #expect(sheet == told, "the note")
        let history = try await mounted(WhatsNewHistoryPage().environment(model))
        #expect(history == ["made-up-face", "made-up-colour", "made-up-keys", "made-up-plain"], "the history")
    }

    /// Info's history page as it is mounted draws an entry for each feature the build has, and none for a
    /// feature it lacks: the JIT's and the update notice's are left out of a build without them (the
    /// AltStore configuration), which still draws the entries that a device decides, as written.
    @Test func theHistoryPageDrawsNoEntryAboutAFeatureTheBuildLacks() async throws {
        func drawn(lacking: Set<WhatsNewFeature>) async throws -> [String] {
            let model = updatedModel()
            let rule = model.whatsNew.showsFeature
            model.whatsNew.showsFeature = { lacking.contains($0) ? false : rule($0) }
            let lease = try await HostWindow.take()
            defer { lease.give() }
            let controller = UIHostingController(rootView: WhatsNewHistoryPage().environment(model))
            lease.window.rootViewController = controller
            controller.view.layoutIfNeeded()
            let found = await eventually { () -> [String]? in
                let ids = entryIDs(in: controller.view)
                return ids.contains("build-19-fixes") ? ids : nil
            }
            return try #require(found, "the page is up: is application accessibility on in this Simulator?")
        }
        let full = try await drawn(lacking: [])
        #expect(full.contains("jit") && full.contains("jit-status") && full.contains("update-notice"), "\(full)")
        let without = try await drawn(lacking: [.jit, .updateNotice])
        #expect(
            !without.contains("jit") && !without.contains("jit-status") && !without.contains("update-notice"),
            "\(without)")
        #expect(
            without == full.filter { $0 != "jit" && $0 != "jit-status" && $0 != "update-notice" }, "\(without)")
        for id in ["send-feedback", "keep-media-playing", "add-to-home-screen", "build-16-fixes"] {
            #expect(without.contains(id), Comment(rawValue: id))
        }
    }

    /// The sheet as it is mounted, opened before the scene's first reading: it shows the rest of the release,
    /// then Screen area when the reading comes, with no new sheet.
    @Test func aSheetOpenedBeforeTheSceneReadsTheScreenShowsScreenAreaWhenItComes() async throws {
        let model = updatedModel()
        let lease = try await HostWindow.take()
        defer { lease.give() }
        let controller = UIHostingController(
            rootView: WhatsNewSheet(opening: model.whatsNew).environment(model))
        lease.window.rootViewController = controller
        controller.view.layoutIfNeeded()
        let before = await eventually { () -> [String]? in
            let ids = entryIDs(in: controller.view)
            return ids.contains("jit") ? ids : nil
        }
        let opened = try #require(before, "the sheet is up: is application accessibility on in this Simulator?")
        #expect(!opened.contains("screen-area"), "before the reading: \(opened)")
        model.screen = ScreenFixtures.island()
        let after = await eventually { () -> [String]? in
            let ids = entryIDs(in: controller.view)
            return ids.contains("screen-area") ? ids : nil
        }
        let shown = try #require(after, "the reading came and the sheet still shows \(entryIDs(in: controller.view))")
        #expect(shown.first == "screen-area" && shown.contains("jit"), "\(shown)")
    }
}

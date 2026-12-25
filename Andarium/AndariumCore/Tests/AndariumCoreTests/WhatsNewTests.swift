// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing
@testable import AndariumCore
import AndariumCoreTestSupport

/// A defaults database of its own for one test, removed after it.
private func withDefaults<Result>(_ body: (UserDefaults) throws -> Result) rethrows -> Result {
    let directory = FileManager.default.temporaryDirectory
        .appendingPathComponent("andarium-whatsnew-\(UUID().uuidString)")
    try? FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
    let name = directory.appendingPathComponent("defaults").path
    let defaults = UserDefaults(suiteName: name)!
    defer {
        defaults.removePersistentDomain(forName: name)
        try? FileManager.default.removeItem(at: directory)
    }
    return try body(defaults)
}

private func release(_ build: Int, _ ids: [String]) -> WhatsNewRelease {
    WhatsNewRelease(
        build: build, version: "1.0 (\(build))",
        entries: ids.map { WhatsNewEntry(id: $0, title: $0, text: "T", symbol: "star") })
}

/// Releases 4 and 5 stand for earlier ones, 7 for a later one, and 4 for one
/// with nothing to announce.
private let releases = [release(6, ["a", "b", "c"]), release(5, ["d"]), release(4, []), release(7, ["z"])]
private let all: @Sendable (WhatsNewEntry) -> Bool = { _ in true }

private func host(maximumMiB: Int, hasCompass: Bool = false, hasCamera: Bool = false) -> HostDevice {
    HostDevice(
        name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [maximumMiB]),
        freeStorageBytes: 40_000_000_000, hasCompass: hasCompass, hasCamera: hasCamera)
}

private func device(_ idiom: HostDevice.Idiom, hasHaptics: Bool = false) -> HostDevice {
    HostDevice(
        name: "\(idiom)", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [3072]),
        freeStorageBytes: 40_000_000_000, idiom: idiom, hasHaptics: hasHaptics, hasCompass: false, hasCamera: false,
        memoryEntitlements: .notApplicable, installation: .standalone)
}

private let iPhone = device(.phone, hasHaptics: true)
private let iPhoneWithoutHaptics = device(.phone)
private let iPad = device(.pad)
/// An iPad application running on a Mac.
private let mac = device(.mac)

struct WhatsNewRulesTests {
    @Test func aNewInstallAnnouncesNothingAndRecordsThisBuild() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: nil, currentBuild: 6, hasGuest: false, offers: all)
        #expect(launch.pending.isEmpty)
        #expect(launch.record == WhatsNewRecord(seenBuild: 6))
    }

    @Test func anInstallWithAGuestAndNoRecordIsAnUpdateFromTheLastBuildBeforeRecords() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: nil, currentBuild: 6, hasGuest: true, offers: all)
        #expect(WhatsNewRules.buildBeforeRecords == 5)
        #expect(launch.pending.map(\.build) == [6])
        #expect(launch.record == WhatsNewRecord(seenBuild: 5, ribbonBuild: 6, ribbonLaunches: 1))
    }

    @Test func skippedUpdatesAreGatheredNewestFirstWithoutEmptyOrLaterReleases() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: WhatsNewRecord(seenBuild: 3), currentBuild: 6, hasGuest: true, offers: all)
        #expect(launch.pending.map(\.build) == [6, 5])
    }

    @Test func notesWrittenForALaterBuildWaitForItAndTheRecordMovesOn() {
        let later = [release(12, ["x", "y"])]
        let eleven = WhatsNewRules.launch(
            releases: later, record: WhatsNewRecord(seenBuild: 5), currentBuild: 11, hasGuest: true, offers: all)
        #expect(eleven.pending.isEmpty)
        #expect(eleven.record == WhatsNewRecord(seenBuild: 11))

        // Build 12 then offers them, after build 11 and straight from build 5.
        let afterEleven = WhatsNewRules.launch(
            releases: later, record: eleven.record, currentBuild: 12, hasGuest: true, offers: all)
        #expect(afterEleven.pending.map(\.build) == [12])
        #expect(afterEleven.pending.first?.entries.map(\.id) == ["x", "y"])
        #expect(afterEleven.record == WhatsNewRecord(seenBuild: 11, ribbonBuild: 12, ribbonLaunches: 1))
        let fromFive = WhatsNewRules.launch(
            releases: later, record: nil, currentBuild: 12, hasGuest: true, offers: all)
        #expect(fromFive.pending.map(\.build) == [12])
        #expect(fromFive.record == WhatsNewRecord(seenBuild: 5, ribbonBuild: 12, ribbonLaunches: 1))
    }

    @Test func theRibbonIsOfferedOnThreeLaunchesThenGoesAsIfPutAway() {
        var record = WhatsNewRecord(seenBuild: 5)
        for number in 1...4 {
            let launch = WhatsNewRules.launch(
                releases: releases, record: record, currentBuild: 6, hasGuest: true, offers: all)
            record = launch.record
            #expect(launch.pending.isEmpty == (number > WhatsNewRules.ribbonLaunchLimit), "launch \(number)")
        }
        #expect(WhatsNewRules.ribbonLaunchLimit == 3)
        #expect(record == WhatsNewRecord(seenBuild: 6))
    }

    /// A list with no release announces nothing on any install. (The
    /// application keeps no record for it either: `AppEntry.announceWhatsNew`.)
    @Test func notesWithNoReleaseAnnounceNothing() {
        let installs: [(WhatsNewRecord?, Bool)] = [
            (nil, false), (nil, true), (WhatsNewRecord(seenBuild: 5), true),
            (WhatsNewRecord(seenBuild: 9, ribbonBuild: 12, ribbonLaunches: 2), true),
        ]
        for (record, hasGuest) in installs {
            let launch = WhatsNewRules.launch(
                releases: [], record: record, currentBuild: 12, hasGuest: hasGuest, offers: all)
            #expect(launch.pending.isEmpty)
        }
    }

    /// Without a record, an install that has a guest is an update from the
    /// first public release, so notes that come to a track later reach an
    /// install that ran its earlier, empty builds.
    @Test func aTrackThatGainsNotesLaterOffersThemToAnInstallThatKeptNoRecord() {
        let later = [release(14, ["a"])]
        let launch = WhatsNewRules.launch(
            releases: later, record: nil, currentBuild: 14, hasGuest: true, offers: all)
        #expect(launch.pending.map(\.build) == [14])
        #expect(launch.record == WhatsNewRecord(seenBuild: 5, ribbonBuild: 14, ribbonLaunches: 1))
        // A build numbered below the notes offers none of them yet.
        let before = WhatsNewRules.launch(
            releases: later, record: nil, currentBuild: 13, hasGuest: true, offers: all)
        #expect(before.pending.isEmpty)
        #expect(before.record == WhatsNewRecord(seenBuild: 13))
    }

    @Test func aBuildOlderThanTheLastSeenAnnouncesNothingAndKeepsTheRecord() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: WhatsNewRecord(seenBuild: 6), currentBuild: 5, hasGuest: true, offers: all)
        #expect(launch.pending.isEmpty)
        #expect(launch.record == WhatsNewRecord(seenBuild: 6))
    }

    @Test func theSameBuildAgainAfterItsNotesWereSeenAnnouncesNothing() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: WhatsNewRecord(seenBuild: 6), currentBuild: 6, hasGuest: true, offers: all)
        #expect(launch.pending.isEmpty)
        #expect(launch.record == WhatsNewRecord(seenBuild: 6))
    }

    @Test func aNewBuildCountsItsLaunchesAgain() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: WhatsNewRecord(seenBuild: 5, ribbonBuild: 6, ribbonLaunches: 2),
            currentBuild: 7, hasGuest: true, offers: all)
        #expect(launch.pending.map(\.build) == [7, 6])
        #expect(launch.record.ribbonLaunches == 1)
    }

    @Test func whenNoEntryFitsTheDeviceNothingIsAnnouncedAndTheRecordMovesOn() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: WhatsNewRecord(seenBuild: 5), currentBuild: 6, hasGuest: true,
            offers: { $0.id == "none" })
        #expect(launch.pending.isEmpty)
        #expect(launch.record == WhatsNewRecord(seenBuild: 6))
    }

    @Test func onlyTheEntriesTheDeviceOffersAreAnnounced() {
        let launch = WhatsNewRules.launch(
            releases: releases, record: WhatsNewRecord(seenBuild: 5), currentBuild: 6, hasGuest: true,
            offers: { $0.id != "b" })
        #expect(launch.pending.first?.entries.map(\.id) == ["a", "c"])
    }

    @Test func aRequirementOfMemoryNeedsMoreThanThatManyMiBAtTheVCPUCount() {
        let requirement = WhatsNewRequirement(memoryAboveMiB: 4096)
        #expect(!requirement.isMet(by: host(maximumMiB: 4096), vCPUs: 6))
        #expect(requirement.isMet(by: host(maximumMiB: 4608), vCPUs: 6))
        #expect(WhatsNewRequirement(memoryAboveMiB: 4096).isMet(by: host(maximumMiB: 8192), vCPUs: 1))
    }

    @Test func aPadRequirementIsMetByAnIPadAndNothingElse() {
        let requirement = WhatsNewRequirement(device: .pad)
        #expect(requirement.isMet(by: iPad, vCPUs: 6))
        #expect(!requirement.isMet(by: iPhone, vCPUs: 6))
        #expect(!requirement.isMet(by: iPhoneWithoutHaptics, vCPUs: 6))
        #expect(!requirement.isMet(by: mac, vCPUs: 6))
    }

    @Test func aHapticsRequirementIsMetByADeviceThatReportsHaptics() {
        let requirement = WhatsNewRequirement(device: .haptics)
        #expect(requirement.isMet(by: iPhone, vCPUs: 6))
        #expect(!requirement.isMet(by: iPhoneWithoutHaptics, vCPUs: 6))
        #expect(!requirement.isMet(by: iPad, vCPUs: 6))
        #expect(!requirement.isMet(by: mac, vCPUs: 6))
    }

    @Test func aRequirementOfSeveralThingsNeedsAllOfThem() {
        let requirement = WhatsNewRequirement(memoryAboveMiB: 4096, device: .pad)
        #expect(!requirement.isMet(by: iPad, vCPUs: 6))
        #expect(!requirement.isMet(by: device(.phone, hasHaptics: true), vCPUs: 6))
        var big = iPad
        big.memory = MemoryPolicy(maximumsMiB: [8192])
        #expect(requirement.isMet(by: big, vCPUs: 6))
        var bigPhone = iPhone
        bigPhone.memory = MemoryPolicy(maximumsMiB: [8192])
        #expect(!requirement.isMet(by: bigPhone, vCPUs: 6))
    }

    @Test func aDeviceTheNotesDoNotNameIsOfferedAnEntryWithoutARequirement() {
        let entry = WhatsNewEntry(id: "a", title: "A", text: "T", symbol: "star")
        for host in [iPhone, iPhoneWithoutHaptics, iPad, mac] {
            #expect(entry.requirement?.isMet(by: host, vCPUs: 6) ?? true)
        }
    }

    /// An update from build 8: each device is told its own entries, in the
    /// order they are written, and never another kind's.
    @Test func eachKindOfDeviceIsAnnouncedItsOwnEntries() {
        let entries = [
            WhatsNewEntry(id: "everyone", title: "E", text: "T", symbol: "star"),
            WhatsNewEntry(
                id: "pad", title: "P", text: "T", symbol: "star", requirement: WhatsNewRequirement(device: .pad)),
            WhatsNewEntry(
                id: "haptics", title: "H", text: "T", symbol: "star",
                requirement: WhatsNewRequirement(device: .haptics)),
            WhatsNewEntry(id: "last", title: "L", text: "T", symbol: "star"),
        ]
        let notes = [WhatsNewRelease(build: 9, version: "1.0 (9)", entries: entries)]
        func announced(to host: HostDevice) -> [String] {
            WhatsNewRules.launch(
                releases: notes, record: WhatsNewRecord(seenBuild: 8), currentBuild: 9, hasGuest: true,
                offers: { $0.requirement?.isMet(by: host, vCPUs: 6) ?? true }
            ).pending.flatMap { $0.entries.map(\.id) }
        }
        #expect(announced(to: iPhone) == ["everyone", "haptics", "last"])
        #expect(announced(to: iPad) == ["everyone", "pad", "last"])
        #expect(announced(to: iPhoneWithoutHaptics) == ["everyone", "last"])
        #expect(announced(to: mac) == ["everyone", "last"])
    }
}

struct WhatsNewRequirementTests {
    @Test func aRequirementOfACameraIsMetOnlyWhereTheDeviceHasOne() {
        let requirement = WhatsNewRequirement(camera: true)
        func device(hasCamera: Bool) -> HostDevice {
            HostDevice(
                name: "d", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
                freeStorageBytes: 40_000_000_000, hasCamera: hasCamera)
        }
        #expect(requirement.isMet(by: device(hasCamera: true), vCPUs: 6))
        #expect(!requirement.isMet(by: device(hasCamera: false), vCPUs: 6))
        // A device has no camera unless it says so.
        #expect(!requirement.isMet(by: host(maximumMiB: 8192), vCPUs: 6))
        // Every requirement must hold: a camera is not a compass.
        let both = WhatsNewRequirement(compass: true, camera: true)
        #expect(!both.isMet(by: device(hasCamera: true), vCPUs: 6))
        #expect(both.isMet(by: host(maximumMiB: 4096, hasCompass: true, hasCamera: true), vCPUs: 6))
    }

    /// An entry about a feature is left out where the application's own rule for
    /// the feature does not offer it. The rule is asked of the application each
    /// time the notes are drawn, so a launch's question (`isMet`) does not
    /// include it.
    @Test func aFeatureRequirementIsAskedWhenTheNotesAreDrawnAndNotWhenALaunchDecides() {
        let requirement = WhatsNewRequirement(feature: .addToHomeScreen)
        for host in [iPhone, iPhoneWithoutHaptics, iPad, mac] { #expect(requirement.isMet(by: host, vCPUs: 6)) }
        #expect(requirement.isShown(by: { $0 == .addToHomeScreen }))
        #expect(!requirement.isShown(by: { _ in false }))
        // A requirement that names no feature is shown whatever the features say.
        #expect(WhatsNewRequirement(device: .pad).isShown(by: { _ in false }))
        // The device and the feature each have their say.
        let both = WhatsNewRequirement(device: .pad, feature: .addToHomeScreen)
        #expect(both.isMet(by: iPad, vCPUs: 6) && !both.isMet(by: iPhone, vCPUs: 6))
        #expect(both.isShown(by: { $0 == .addToHomeScreen }) && !both.isShown(by: { _ in false }))
    }

    /// Info's history lists every entry as written but the ones about a feature
    /// the build lacks: the JIT's, the update notice's, the speech engine's and Clipboard's. The ones
    /// about a feature the device or the settings decide stay, as written.
    @Test func theHistoryLeavesOutTheEntriesAboutAFeatureTheBuildLacks() {
        let built = Set(WhatsNewFeature.allCases.filter(\.decidedByBuild))
        #expect(built == [.jit, .updateNotice, .hostSpeech, .clipboard])
        for feature in WhatsNewFeature.allCases {
            let requirement = WhatsNewRequirement(feature: feature)
            #expect(requirement.isListed(by: { _ in true }), "\(feature)")
            #expect(requirement.isListed(by: { _ in false }) == !feature.decidedByBuild, "\(feature)")
            // Only the feature's own answer counts.
            #expect(requirement.isListed(by: { $0 != feature }) == !feature.decidedByBuild, "\(feature)")
        }
        // An entry that names no feature is listed whatever the features say.
        #expect(WhatsNewRequirement(device: .pad).isListed(by: { _ in false }))
        let both = WhatsNewRequirement(device: .pad, feature: .jit)
        #expect(!both.isListed(by: { _ in false }) && both.isListed(by: { _ in true }))
    }

    /// The ribbon's launch keeps an entry about a feature, whatever the device
    /// is: only the notes drawn later leave it out.
    @Test func theEntryAboutSendFeedbackIsShownOnlyWhereTheApplicationOffersIt() {
        let requirement = WhatsNewRequirement(feature: .sendFeedback)
        // Whatever the device, a launch keeps it; the notes drawn later ask the application.
        for host in [iPhone, iPhoneWithoutHaptics, iPad, mac] { #expect(requirement.isMet(by: host, vCPUs: 6)) }
        #expect(requirement.isShown(by: { $0 == .sendFeedback }))
        #expect(!requirement.isShown(by: { $0 == .addToHomeScreen }), "another feature's answer is no answer")
        #expect(!requirement.isShown(by: { _ in false }))
    }

    @Test func aLaunchKeepsAnEntryAboutAFeatureOnEveryKindOfDevice() {
        let entries = [
            WhatsNewEntry(id: "everyone", title: "E", text: "T", symbol: "star"),
            WhatsNewEntry(
                id: "feature", title: "F", text: "T", symbol: "star",
                requirement: WhatsNewRequirement(feature: .addToHomeScreen)),
        ]
        let notes = [WhatsNewRelease(build: 9, version: "1.0 (9)", entries: entries)]
        for host in [iPhone, iPad, mac] {
            let launch = WhatsNewRules.launch(
                releases: notes, record: WhatsNewRecord(seenBuild: 8), currentBuild: 9, hasGuest: true,
                offers: { $0.requirement?.isMet(by: host, vCPUs: 6) ?? true })
            #expect(launch.pending.flatMap { $0.entries.map(\.id) } == ["everyone", "feature"])
        }
    }

    @Test func aRequirementOfACompassIsMetOnlyWhereTheDeviceCanGiveOne() {
        let requirement = WhatsNewRequirement(compass: true)
        #expect(requirement.isMet(by: host(maximumMiB: 4096, hasCompass: true), vCPUs: 6))
        #expect(!requirement.isMet(by: host(maximumMiB: 4096, hasCompass: false), vCPUs: 6))
        // A device is not given a compass unless it says so.
        #expect(!requirement.isMet(by: host(maximumMiB: 8192), vCPUs: 6))
        // Both requirements must hold.
        let both = WhatsNewRequirement(memoryAboveMiB: 4096, compass: true)
        #expect(both.isMet(by: host(maximumMiB: 8192, hasCompass: true), vCPUs: 6))
        #expect(!both.isMet(by: host(maximumMiB: 4096, hasCompass: true), vCPUs: 6))
        #expect(!both.isMet(by: host(maximumMiB: 8192, hasCompass: false), vCPUs: 6))
    }
}

struct WhatsNewStoreTests {
    @Test func theRecordIsKeptAcrossLaunches() {
        withDefaults { defaults in
            #expect(WhatsNewStore(defaults: defaults).record == nil)
            let record = WhatsNewRecord(seenBuild: 5, ribbonBuild: 6, ribbonLaunches: 2)
            WhatsNewStore(defaults: defaults).keep(record)
            #expect(WhatsNewStore(defaults: defaults).record == record)
            WhatsNewStore(defaults: defaults).keep(WhatsNewRecord(seenBuild: 6))
            #expect(WhatsNewStore(defaults: defaults).record == WhatsNewRecord(seenBuild: 6))
        }
    }

    @Test func aRecordThatCannotBeReadIsNoRecord() {
        withDefaults { defaults in
            defaults.set(Data("not a record".utf8), forKey: WhatsNewStore.key)
            #expect(WhatsNewStore(defaults: defaults).record == nil)
        }
    }
}

struct WhatsNewCatalogTests {
    private func decode(_ json: String) throws -> [WhatsNewRelease] {
        try WhatsNewCatalog.decode(Data(json.utf8))
    }

    private func notes(
        build: Int = 6, date: String? = nil, entry: String = #""id": "a", "title": "A", "text": "T", "symbol": "star""#
    ) -> String {
        let day = date.map { #", "date": "\#($0)""# } ?? ""
        return #"[{"build": \#(build), "version": "1.0 (\#(build))"\#(day), "entries": [{\#(entry)}]}]"#
    }

    @Test func aReleaseDecodesWithItsEntriesPlaceAndRequirement() throws {
        let decoded = try decode(
            notes(
                date: "2026-11-12",
                entry: #"""
                    "id": "file-browser", "title": "File browser", "text": "T", "symbol": "folder.fill",
                    "place": "sessionSettings", "requirement": {"memoryAboveMiB": 4096}
                    """#))
        let release = try #require(decoded.first)
        #expect(release.build == 6 && release.version == "1.0 (6)" && release.date == "2026-11-12")
        #expect(release.entries.first?.title == "File browser")
        #expect(release.entries.first?.place == .sessionSettings)
        #expect(release.entries.first?.requirement == WhatsNewRequirement(memoryAboveMiB: 4096))
    }

    private let entry = #""id": "a", "title": "A", "text": "T", "symbol": "star""#

    @Test func aDeviceRequirementDecodesAlone() throws {
        for (word, device) in [("pad", WhatsNewDevice.pad), ("haptics", .haptics)] {
            let decoded = try decode(notes(entry: entry + #", "requirement": {"device": "\#(word)"}"#))
            #expect(decoded.first?.entries.first?.requirement == WhatsNewRequirement(device: device))
        }
    }

    @Test func aDeviceRequirementDecodesBesideMemory() throws {
        let decoded = try decode(
            notes(entry: entry + #", "requirement": {"memoryAboveMiB": 4096, "device": "pad"}"#))
        #expect(
            decoded.first?.entries.first?.requirement == WhatsNewRequirement(memoryAboveMiB: 4096, device: .pad))
    }

    /// A requirement the code does not know refuses the notes: a feature it
    /// does not have is one.
    @Test func aRequirementFieldTheCodeDoesNotKnowRefusesTheNotes() {
        #expect(throws: (any Error).self) {
            try decode(notes(entry: entry + #", "requirement": {"feature": "emailDeveloper"}"#))
        }
        #expect(throws: (any Error).self) {
            try decode(notes(entry: entry + #", "requirement": {"device": "pad", "mail": true}"#))
        }
    }

    @Test func aFeatureRequirementDecodesAloneOrBesideAnotherAndOnlyAsAKnownFeature() throws {
        let alone = try decode(notes(entry: entry + #", "requirement": {"feature": "addToHomeScreen"}"#))
        #expect(alone.first?.entries.first?.requirement == WhatsNewRequirement(feature: .addToHomeScreen))
        let beside = try decode(
            notes(entry: entry + #", "requirement": {"device": "pad", "feature": "addToHomeScreen"}"#))
        #expect(
            beside.first?.entries.first?.requirement
                == WhatsNewRequirement(device: .pad, feature: .addToHomeScreen))
        let mail = try decode(notes(entry: entry + #", "requirement": {"feature": "sendFeedback"}"#))
        #expect(mail.first?.entries.first?.requirement == WhatsNewRequirement(feature: .sendFeedback))
        let area = try decode(notes(entry: entry + #", "requirement": {"feature": "screenArea"}"#))
        #expect(area.first?.entries.first?.requirement == WhatsNewRequirement(feature: .screenArea))
        let jit = try decode(notes(entry: entry + #", "requirement": {"feature": "jit"}"#))
        #expect(jit.first?.entries.first?.requirement == WhatsNewRequirement(feature: .jit))
        let update = try decode(notes(entry: entry + #", "requirement": {"feature": "updateNotice"}"#))
        #expect(update.first?.entries.first?.requirement == WhatsNewRequirement(feature: .updateNotice))
        let copy = try decode(notes(entry: entry + #", "requirement": {"feature": "clipboard"}"#))
        #expect(copy.first?.entries.first?.requirement == WhatsNewRequirement(feature: .clipboard))
        // A word that is not a feature, and one that no longer is, refuse the notes.
        for feature in [
            #""Pad""#, #""120Hz""#, #""highRefresh""#, #""""#, "3", "null", #"["addToHomeScreen"]"#, "true",
        ] {
            #expect(throws: (any Error).self, "\(feature)") {
                try decode(notes(entry: entry + #", "requirement": {"feature": \#(feature)}"#))
            }
        }
    }

    /// A key that is present holds a value, or the notes are refused: `null`
    /// beside another field would otherwise drop the requirement unseen.
    @Test func aRequirementFieldSetToNullIsRefused() {
        for requirement in [
            #"{"memoryAboveMiB": 4096, "device": null}"#, #"{"device": "pad", "memoryAboveMiB": null}"#,
            #"{"device": null}"#, #"{"memoryAboveMiB": null}"#,
        ] {
            #expect(throws: (any Error).self, "\(requirement)") {
                try decode(notes(entry: entry + #", "requirement": \#(requirement)"#))
            }
        }
    }

    /// The notes file, where the application keeps it (and the files of the
    /// notes only some builds bundle, `WhatsNewBackground` and `WhatsNewJIT`).
    private func notesFile(_ name: String = "WhatsNew") -> URL {
        URL(fileURLWithPath: #filePath)
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent().appendingPathComponent("Andarium/Shared/\(name).json")
    }

    /// The notes of a build that has every feature: the file of every build
    /// and the ones of the background modes and the JIT, in the order the
    /// application sets them (`WhatsNewCatalog.additionNames` in the application).
    private func bundledNotes() throws -> [WhatsNewRelease] {
        try WhatsNewCatalog.decode(
            Data(contentsOf: notesFile()),
            additions: ["WhatsNewBackground", "WhatsNewJIT"].map { try Data(contentsOf: notesFile($0)) })
    }

    /// The application's own notes, read where they are, so a mistake in them
    /// fails `swift test` and does not wait for the hosted run: a release
    /// archive runs no test, and unreadable notes show no ribbon and an empty
    /// Info.
    @Test func theBundledNotesDecode() throws {
        let releases = try bundledNotes()
        #expect(releases.map(\.build) == releases.map(\.build).sorted(by: >))
        #expect(releases.allSatisfy { !$0.entries.isEmpty })
        // Every device the notes name is one the code knows: that is what
        // decoding them proves.
        let named = releases.flatMap(\.entries).compactMap(\.requirement)
        #expect(named.contains { $0.device == .pad })
        // The entry about a feature that only some devices show. Every feature
        // has one but wide color, which this version does not offer.
        let unwritten: Set<WhatsNewFeature> = [.wideColor]
        #expect(Set(named.compactMap(\.feature)) == Set(WhatsNewFeature.allCases).subtracting(unwritten))
    }

    /// The file of every build holds no word of the JIT: a build without the
    /// JIT's file (the AltStore configuration) carries notes that name none, and
    /// the entry about the update notice declares the feature it is about.
    @Test func theNotesOfEveryBuildHoldNoWordOfTheJit() throws {
        let releases = try WhatsNewCatalog.decode(Data(contentsOf: notesFile()))
        let words = releases.flatMap(\.entries).flatMap { [$0.id, $0.title, $0.text ?? ""] + $0.points }
        for word in ["JIT", "StikDebug"] {
            #expect(!words.contains { $0.localizedCaseInsensitiveContains(word) }, Comment(rawValue: word))
        }
        #expect(!releases.flatMap(\.entries).contains { $0.requirement?.feature == .jit })
        let update = try #require(releases.flatMap(\.entries).first { $0.id == "update-notice" })
        #expect(update.requirement == WhatsNewRequirement(feature: .updateNotice))
        // With the file, the entry is where it was: after Screen area, before Keep media playing.
        let current = try #require(bundledNotes().first { $0.build == 19 })
        let ids = current.entries.map(\.id)
        let jit = try #require(ids.firstIndex(of: "jit"))
        #expect(ids[jit - 1] == "screen-area" && ids[jit + 1] == "keep-media-playing")
    }

    /// The file of every build holds no word of the background modes: a build
    /// without their file (the AltStore configuration) carries notes that
    /// name neither mode, and the entries sit in the place they have with it.
    @Test func theNotesOfEveryBuildHoldNoWordOfTheBackgroundModes() throws {
        let releases = try WhatsNewCatalog.decode(Data(contentsOf: notesFile()))
        let entries = releases.flatMap(\.entries)
        #expect(!entries.contains { ["keep-media-playing", "picture-in-picture"].contains($0.id) })
        let words = entries.flatMap { [$0.id, $0.title, $0.text ?? ""] + $0.points }
        for word in ["Keep media playing", "Picture in Picture", "Lock Screen", "Dynamic Island", "Background on Home"]
        {
            #expect(!words.contains { $0.localizedCaseInsensitiveContains(word) }, Comment(rawValue: word))
        }
        let current = try #require(releases.first { $0.build == 19 })
        #expect(current.entries.map(\.id) == ["screen-area", "send-feedback", "build-19-fixes"])
    }

    /// Build 19 (version 1.2) offers the two background modes (Keep media
    /// playing and Picture in Picture), and says so in two entries of its own,
    /// after the JIT's and before Send feedback's. No earlier build's notes
    /// name them.
    @Test func versionOnePointTwoNamesTheTwoBackgroundModes() throws {
        let releases = try bundledNotes()
        let current = try #require(releases.first { $0.build == 19 })
        #expect(current.version.hasPrefix("1.2"))
        #expect(
            current.entries.map(\.id) == [
                "screen-area", "jit", "keep-media-playing", "picture-in-picture", "send-feedback", "build-19-fixes",
            ])
        let media = try #require(current.entries.first { $0.id == "keep-media-playing" })
        #expect(media.title == "Keep media playing" && media.symbol == "music.note")
        #expect(media.text?.contains("Lock Screen") == true && media.text?.contains("Dynamic Island") == true)
        let window = try #require(current.entries.first { $0.id == "picture-in-picture" })
        #expect(window.title == "Picture in Picture" && window.symbol == "pip.fill")
        #expect(media.requirement == nil && window.requirement == nil)
        let earlier = releases.filter { $0.build < 19 }
        let words = earlier.flatMap(\.entries).flatMap { [$0.title, $0.text ?? ""] + $0.points }
        for word in ["Keep media playing", "Picture in Picture", "Lock Screen", "Dynamic Island"] {
            let named = words.contains { $0.localizedCaseInsensitiveContains(word) }
            #expect(!named, Comment(rawValue: word))
        }
    }

    /// Build 20 (version 1.3) names its eight features and its fixes, and the JIT's status follows Apple Pencil
    /// where the JIT's file is bundled and is not in the file of every build. The 1.1 note about 120 Hz sends
    /// people to Display, where the switch is.
    @Test func versionOnePointThreeNamesItsFeaturesAndPointsHighRefreshAtDisplay() throws {
        let current = try #require(bundledNotes().first { $0.build == 20 })
        #expect(current.version == "1.3 (20)")
        #expect(
            current.entries.map(\.id) == [
                "profiles", "display", "performance", "clipboard", "port-forwarding", "host-speech", "apple-pencil",
                "jit-status", "security-patch", "build-20-fixes",
            ])
        let everyBuild = try WhatsNewCatalog.decode(Data(contentsOf: notesFile()))
        #expect(
            try #require(everyBuild.first { $0.build == 20 }).entries.map(\.id) == [
                "profiles", "display", "performance", "clipboard", "port-forwarding", "host-speech", "apple-pencil",
                "security-patch", "build-20-fixes",
            ])
        // One performance entry in each build, in the same place: the JIT's file words it for the builds that
        // bundle it, in place of the one the file of every build holds.
        for (release, text) in [
            (try #require(everyBuild.first { $0.build == 20 }), "Apps open up to 20% faster than in 1.2."),
            (
                current,
                "Apps open up to 20% faster than in 1.2. With JIT, they open up to 51% faster, and 32-bit apps run up to 91% faster."
            ),
        ] {
            let performance = release.entries.filter { $0.id == "performance" }
            #expect(performance.map(\.text) == [text])
            #expect(performance.allSatisfy { $0.title == "Performance" && $0.requirement == nil })
        }
        // The speech engine's entry is asked of the Android release, so a release without the engine shows none.
        let speech = try #require(current.entries.first { $0.id == "host-speech" })
        #expect(speech.requirement == WhatsNewRequirement(feature: .hostSpeech))
        #expect(speech.requirement?.isShown(by: { $0 == .hostSpeech }) == true)
        #expect(speech.requirement?.isShown(by: { _ in false }) == false)
        let highRefresh = try #require(
            bundledNotes().first { $0.build == 16 }?.entries.first { $0.id == "high-refresh" })
        #expect(highRefresh.text?.hasSuffix("turn it on in Display on Home.") == true)
    }

    @Test func anEmptyListIsNotes() throws {
        #expect(try decode("[]").isEmpty)
    }

    /// Notes and the code that reads them ship in one build, so a device the
    /// code does not know cannot come from a newer build. It is a mistake in
    /// the notes, caught by the test that reads the bundled file: the notes are
    /// refused whole, as for any field the code does not know. (The application
    /// leaves out that entry alone: `WhatsNewConditionTests`.)
    @Test func aDeviceTheCodeDoesNotKnowRefusesTheNotes() {
        for device in [#""watch""#, #""Pad""#, #""""#, "3", "null", #"["pad"]"#] {
            #expect(throws: (any Error).self, "\(device)") {
                try decode(notes(entry: entry + #", "requirement": {"device": \#(device)}"#))
            }
        }
        let other = #""id": "b", "title": "B", "text": "T", "symbol": "star", "requirement": {"device": "watch"}"#
        #expect(throws: (any Error).self) {
            try decode(#"[{"build": 6, "version": "1.0 (6)", "entries": [{\#(entry)}, {\#(other)}]}]"#)
        }
    }

    @Test func anEntryHasTextPointsOrBoth() throws {
        let entry = #""id": "a", "title": "A", "symbol": "star""#
        let text = try #require(decode(notes(entry: entry + #", "text": "T""#)).first?.entries.first)
        #expect(text.text == "T" && text.points.isEmpty)
        let points = try #require(decode(notes(entry: entry + #", "points": ["One", "Two"]"#)).first?.entries.first)
        #expect(points.text == nil && points.points == ["One", "Two"])
        let both = try #require(
            decode(notes(entry: entry + #", "text": "T", "points": ["One"]"#)).first?.entries.first)
        #expect(both.text == "T" && both.points == ["One"])
    }

    @Test func anEntryWithNeitherTextNorPointsIsRefused() {
        #expect(throws: (any Error).self) { try decode(notes(entry: #""id": "a", "title": "A", "symbol": "star""#)) }
    }

    @Test func anEmptyStringIsRefusedInEveryField() {
        func entry(id: String = "a", title: String = "A", text: String = "T", symbol: String = "s", more: String = "")
            -> String
        {
            #""id": "\#(id)", "title": "\#(title)", "text": "\#(text)", "symbol": "\#(symbol)"\#(more)"#
        }
        #expect(throws: Never.self) { try decode(notes(entry: entry())) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry(id: ""))) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry(title: ""))) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry(text: ""))) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry(symbol: ""))) }
        // An empty text is no text, even beside points.
        #expect(throws: (any Error).self) { try decode(notes(entry: entry(text: "", more: #", "points": ["One"]"#))) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry(more: #", "points": ["One", ""]"#))) }
    }

    @Test func aListOfPointsThatStatesNothingIsRefused() {
        let entry = #""id": "a", "title": "A", "symbol": "star""#
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "points": []"#)) }
        // Not even beside text.
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "text": "T", "points": []"#)) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "points": "One""#)) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "points": [1]"#)) }
    }

    @Test func theDayIsOptional() throws {
        let release = try #require(decode(notes()).first)
        #expect(release.date == nil && release.day == nil)
    }

    @Test func theDayIsAGregorianDayWhateverTheReadersCalendar() throws {
        let release = try #require(decode(notes(date: "2026-11-12")).first)
        let parts = Calendar(identifier: .gregorian).dateComponents(
            [.year, .month, .day], from: try #require(release.day))
        #expect(parts.year == 2026 && parts.month == 11 && parts.day == 12)
    }

    @Test func aDayThatIsNotADayIsRefused() {
        for date in ["2026-13-01", "2026-02-30", "11-12-2026", "2026-1-2", "soon"] {
            #expect(throws: (any Error).self, "\(date)") { try decode(notes(date: date)) }
        }
    }

    @Test func aFieldTheCodeDoesNotKnowIsRefusedWhereverItIs() {
        let entry = #""id": "a", "title": "A", "text": "T", "symbol": "star""#
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "action": "editSystem""#)) }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "requirement": {"diskGiB": 8}"#)) }
        #expect(throws: (any Error).self) {
            try decode(notes(entry: entry + #", "requirement": {"memoryAboveMiB": 4096, "diskGiB": 8}"#))
        }
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "place": "home""#)) }
        #expect(throws: (any Error).self) {
            try decode(#"[{"build": 6, "version": "1.0 (6)", "summary": "x", "entries": [{\#(entry)}]}]"#)
        }
    }

    @Test func aCompassRequirementDecodesAloneOrWithMemoryAndOnlyAsABoolean() throws {
        let entry = #""id": "a", "title": "A", "text": "T", "symbol": "star""#
        let alone = try decode(notes(entry: entry + #", "requirement": {"compass": true}"#))
        #expect(alone.first?.entries.first?.requirement == WhatsNewRequirement(compass: true))
        let both = try decode(notes(entry: entry + #", "requirement": {"memoryAboveMiB": 4096, "compass": true}"#))
        #expect(both.first?.entries.first?.requirement == WhatsNewRequirement(memoryAboveMiB: 4096, compass: true))
        #expect(throws: (any Error).self) {
            try decode(notes(entry: entry + #", "requirement": {"compass": "yes"}"#))
        }
        #expect(throws: (any Error).self) {
            try decode(notes(entry: entry + #", "requirement": {"compass": true, "gyroscope": true}"#))
        }
    }

    @Test func aCompassRequirementOfFalseIsRefusedLikeAnyOtherInvalidOne() {
        // `false` would read as "only on a device without a compass": no entry says that.
        let entry = #""id": "a", "title": "A", "text": "T", "symbol": "star""#
        #expect(throws: (any Error).self) {
            try decode(notes(entry: entry + #", "requirement": {"compass": false}"#))
        }
        #expect(throws: (any Error).self) {
            try decode(notes(entry: entry + #", "requirement": {"memoryAboveMiB": 4096, "compass": false}"#))
        }
    }

    @Test func aCameraRequirementDecodesLikeACompassOneAndFalseOrNullIsRefused() throws {
        let entry = #""id": "a", "title": "A", "text": "T", "symbol": "star""#
        let alone = try decode(notes(entry: entry + #", "requirement": {"camera": true}"#))
        #expect(alone.first?.entries.first?.requirement == WhatsNewRequirement(camera: true))
        let both = try decode(notes(entry: entry + #", "requirement": {"memoryAboveMiB": 4096, "camera": true}"#))
        #expect(both.first?.entries.first?.requirement == WhatsNewRequirement(memoryAboveMiB: 4096, camera: true))
        for requirement in [
            #"{"camera": false}"#, #"{"camera": "yes"}"#, #"{"camera": null}"#, #"{"compass": null}"#,
            #"{"memoryAboveMiB": 4096, "camera": null}"#, #"{"camera": true, "microphone": true}"#,
        ] {
            #expect(throws: (any Error).self, "\(requirement)") {
                try decode(notes(entry: entry + #", "requirement": \#(requirement)"#))
            }
        }
    }

    @Test func aRequirementThatStatesNothingIsRefused() {
        let entry = #""id": "a", "title": "A", "text": "T", "symbol": "star""#
        #expect(throws: (any Error).self) { try decode(notes(entry: entry + #", "requirement": {}"#)) }
    }

    @Test func aMissingFieldIsRefused() {
        #expect(throws: (any Error).self) { try decode(notes(entry: #""id": "a", "text": "T", "symbol": "star""#)) }
        #expect(throws: (any Error).self) { try decode(notes(entry: #""title": "A", "text": "T", "symbol": "star""#)) }
        #expect(throws: (any Error).self) { try decode(notes(entry: #""id": "a", "title": "A", "text": "T""#)) }
    }

    @Test func noReleaseAtOrBeforeTheLastBuildWithoutARecordHasNotes() throws {
        for build in [1, 4, 5] {
            #expect(throws: WhatsNewCatalog.Problem.releaseBeforeNotes(build: build)) {
                try decode(notes(build: build))
            }
        }
        #expect(try decode(notes(build: 6)).count == 1)
    }

    @Test func aBuildAnEntryAndAReleaseAreWrittenOnce() {
        let entry = #"{"id": "a", "title": "A", "text": "T", "symbol": "star"}"#
        let other = #"{"id": "b", "title": "B", "text": "T", "symbol": "star"}"#
        func release(_ build: Int, _ entries: String) -> String {
            #"{"build": \#(build), "version": "v", "entries": [\#(entries)]}"#
        }
        #expect(throws: WhatsNewCatalog.Problem.duplicateBuild(6)) {
            try decode("[\(release(6, entry)), \(release(6, other))]")
        }
        #expect(throws: WhatsNewCatalog.Problem.duplicateEntry("a")) {
            try decode("[\(release(6, entry)), \(release(7, entry))]")
        }
        #expect(throws: WhatsNewCatalog.Problem.duplicateEntry("a")) {
            try decode("[\(release(6, entry + ", " + entry))]")
        }
        #expect(throws: WhatsNewCatalog.Problem.emptyRelease(build: 6)) { try decode("[\(release(6, ""))]") }
    }

    @Test func theNotesAreNotAnArray() {
        #expect(throws: (any Error).self) { try decode("{}") }
    }

    private func release(_ build: Int, _ ids: [String]) -> String {
        let entries = ids.map { #"{"id": "\#($0)", "title": "T\#($0)", "text": "T", "symbol": "star"}"# }
        return #"{"build": \#(build), "version": "v", "entries": [\#(entries.joined(separator: ", "))]}"#
    }

    private func addition(_ build: Int, after: String?, _ ids: [String]) -> Data {
        let entries = ids.map { #"{"id": "\#($0)", "title": "T\#($0)", "text": "T", "symbol": "bolt"}"# }
        let place = after.map { #""after": "\#($0)", "# } ?? ""
        return Data(#"[{"build": \#(build), \#(place)"entries": [\#(entries.joined(separator: ", "))]}]"#.utf8)
    }

    private func replacement(_ build: Int, of replaced: String, _ ids: [String]) -> Data {
        let entries = ids.map { #"{"id": "\#($0)", "title": "N\#($0)", "text": "T", "symbol": "bolt"}"# }
        return Data(
            #"[{"build": \#(build), "replaces": "\#(replaced)", "entries": [\#(entries.joined(separator: ", "))]}]"#
                .utf8)
    }

    /// A file of entries for a feature that only some builds carry sets them
    /// after the entry it names, first, or in the place of an entry, in the
    /// release of its build; a build without the file has the release as the
    /// notes write it.
    @Test func anAdditionSetsItsEntriesWhereItSays() throws {
        let base = Data("[\(release(6, ["a", "b"])), \(release(7, ["c"]))]".utf8)
        func ids(_ file: Data?, build: Int = 6) throws -> [String] {
            let releases = try WhatsNewCatalog.decode(base, additions: file.map { [$0] } ?? [])
            return try #require(releases.first { $0.build == build }).entries.map(\.id)
        }
        #expect(try ids(nil) == ["a", "b"])
        #expect(try ids(addition(6, after: "a", ["x"])) == ["a", "x", "b"])
        #expect(try ids(addition(6, after: "b", ["x", "y"])) == ["a", "b", "x", "y"])
        #expect(try ids(addition(6, after: nil, ["x"])) == ["x", "a", "b"])
        #expect(try ids(addition(6, after: "a", ["x"]), build: 7) == ["c"])
        // In the place of an entry: the release holds the new ones where it was, and not it.
        #expect(try ids(replacement(6, of: "a", ["x"])) == ["x", "b"])
        #expect(try ids(replacement(6, of: "b", ["x", "y"])) == ["a", "x", "y"])
        #expect(try ids(replacement(6, of: "a", ["a"])) == ["a", "b"])
    }

    @Test func anAdditionThatCannotJoinTheNotesRefusesThem() {
        let base = Data("[\(release(6, ["a"]))]".utf8)
        #expect(throws: WhatsNewCatalog.Problem.additionToNoRelease(build: 9)) {
            try WhatsNewCatalog.decode(base, additions: [addition(9, after: nil, ["x"])])
        }
        #expect(throws: WhatsNewCatalog.Problem.additionAfterNoEntry("z")) {
            try WhatsNewCatalog.decode(base, additions: [addition(6, after: "z", ["x"])])
        }
        #expect(throws: WhatsNewCatalog.Problem.duplicateEntry("a")) {
            try WhatsNewCatalog.decode(base, additions: [addition(6, after: "a", ["a"])])
        }
        #expect(throws: WhatsNewCatalog.Problem.additionReplacesNoEntry("z")) {
            try WhatsNewCatalog.decode(base, additions: [replacement(6, of: "z", ["x"])])
        }
        // An entry that takes a place may not repeat an id the release keeps.
        let two = Data("[\(release(6, ["a", "b"]))]".utf8)
        #expect(throws: WhatsNewCatalog.Problem.duplicateEntry("b")) {
            try WhatsNewCatalog.decode(two, additions: [replacement(6, of: "a", ["b"])])
        }
        let entry = #"{"id": "x", "title": "T", "text": "T", "symbol": "bolt"}"#
        for place in [#""after": "a", "replaces": "a""#, #""replaces": null"#] {
            #expect(throws: (any Error).self, Comment(rawValue: place)) {
                try WhatsNewCatalog.decode(
                    base, additions: [Data(#"[{"build": 6, \#(place), "entries": [\#(entry)]}]"#.utf8)])
            }
        }
        #expect(throws: (any Error).self) {
            try WhatsNewCatalog.decode(
                base, additions: [Data(#"[{"build": 6, "entries": []}]"#.utf8)])
        }
        #expect(throws: (any Error).self) {
            try WhatsNewCatalog.decode(
                base, additions: [Data(#"[{"build": 6, "later": "a", "entries": []}]"#.utf8)])
        }
    }
}

/// The conditions an entry names by feature, and what the notes do with a name
/// this build does not have.
struct WhatsNewConditionTests {
    /// One release of three entries, the middle one with `requirement`.
    private func notes(_ requirement: String, build: Int = 6) -> String {
        func entry(_ id: String, _ more: String = "") -> String {
            #"{"id": "\#(id)", "title": "T\#(id)", "text": "T", "symbol": "star"\#(more)}"#
        }
        let entries = [entry("a"), entry("b", #", "requirement": \#(requirement)"#), entry("c")]
        return #"{"build": \#(build), "version": "v", "entries": [\#(entries.joined(separator: ", "))]}"#
    }

    private func decode(_ json: String, leavingOutUnknown: Bool = false) throws -> [WhatsNewRelease] {
        try WhatsNewCatalog.decode(Data(json.utf8), leavingOutUnknown: leavingOutUnknown)
    }

    private func ids(_ releases: [WhatsNewRelease]) -> [[String]] {
        releases.map { $0.entries.map(\.id) }
    }

    /// The conditions of 1.4 are written by name, shown only by their own
    /// answer, and decide neither a launch's offer nor Info's history.
    @Test(arguments: [
        ("faceID", WhatsNewFeature.faceID), ("wideColor", .wideColor), ("keyBar", .keyBar),
    ])
    func aConditionOfADeviceHidesItsEntryFromTheNoteAlone(word: String, feature: WhatsNewFeature) throws {
        let releases = try decode("[\(notes(#"{"feature": "\#(word)"}"#))]")
        let requirement = try #require(releases.first?.entries[1].requirement)
        #expect(requirement == WhatsNewRequirement(feature: feature))
        // On and off, by the feature's own answer and no other's.
        #expect(requirement.isShown(by: { $0 == feature }))
        #expect(!requirement.isShown(by: { $0 != feature }))
        // A launch keeps it on every kind of device, and Info lists it even where the answer is no.
        for host in [iPhone, iPhoneWithoutHaptics, iPad, mac] { #expect(requirement.isMet(by: host, vCPUs: 6)) }
        #expect(!feature.decidedByBuild)
        #expect(requirement.isListed(by: { _ in false }))
    }

    /// A feature, a device or a field the code does not have: the read of the
    /// bundled files' tests, which is the default, refuses the notes and names
    /// what it does not know.
    @Test(arguments: [
        (#"{"feature": "telepathy"}"#, "telepathy"),
        (#"{"feature": "wideColour"}"#, "wideColour"),
        (#"{"device": "watch"}"#, "watch"),
        (#"{"diskGiB": 8}"#, "diskGiB"),
        (#"{"device": "pad", "diskGiB": 8}"#, "diskGiB"),
        (#"{"feature": "telepathy", "compass": true}"#, "telepathy"),
    ])
    func anUnknownConditionRefusesTheNotesByDefault(requirement: String, name: String) {
        #expect(throws: WhatsNewCatalog.Problem.unknownRequirement(entry: "b", name: name)) {
            try decode("[\(notes(requirement))]")
        }
    }

    /// The application's read leaves out that entry alone, so it is not shown
    /// without what it meant, and the rest of the notes stay.
    @Test(arguments: [
        #"{"feature": "telepathy"}"#, #"{"feature": ""}"#, #"{"device": "watch"}"#, #"{"diskGiB": 8}"#,
        #"{"device": "pad", "diskGiB": 8}"#, #"{"feature": "telepathy", "compass": true}"#,
    ])
    func theApplicationsReadLeavesOutOnlyTheEntryWithAnUnknownCondition(requirement: String) throws {
        #expect(ids(try decode("[\(notes(requirement))]", leavingOutUnknown: true)) == [["a", "c"]])
    }

    /// A condition the build knows is read as it is by either read.
    @Test func aKnownConditionIsKeptByTheApplicationsRead() throws {
        let releases = try decode("[\(notes(#"{"feature": "keyBar"}"#))]", leavingOutUnknown: true)
        #expect(ids(releases) == [["a", "b", "c"]])
        #expect(releases.first?.entries[1].requirement == WhatsNewRequirement(feature: .keyBar))
    }

    /// A release with nothing else goes with its entry; a release the notes
    /// write with no entry is still refused.
    @Test func aReleaseLeftEmptyIsLeftOutAndTheOthersStay() throws {
        let only =
            #"{"build": 7, "version": "v", "entries": [{"id": "z", "title": "Z", "text": "T", "symbol": "star", "requirement": {"feature": "telepathy"}}]}"#
        #expect(
            ids(try decode("[\(only), \(notes(#"{"device": "pad"}"#))]", leavingOutUnknown: true)) == [["a", "b", "c"]])
        #expect(try decode("[\(only)]", leavingOutUnknown: true).isEmpty)
        #expect(throws: WhatsNewCatalog.Problem.emptyRelease(build: 7)) {
            try decode(#"[{"build": 7, "version": "v", "entries": []}]"#, leavingOutUnknown: true)
        }
    }

    /// Leaving out is for names alone: a value that is a mistake refuses the
    /// notes in the application too.
    @Test(arguments: [
        "{}", #"{"feature": null}"#, #"{"feature": 3}"#, #"{"feature": ["keyBar"]}"#, #"{"device": null}"#,
        #"{"memoryAboveMiB": null}"#, #"{"compass": false}"#, #"{"diskGiB": 8, "camera": false}"#,
    ])
    func aMistakeInAValueRefusesTheNotesInTheApplicationToo(requirement: String) {
        #expect(throws: DecodingError.self) { try decode("[\(notes(requirement))]", leavingOutUnknown: true) }
    }

    @Test func theOtherChecksOfTheNotesHoldInTheApplicationToo() {
        #expect(throws: WhatsNewCatalog.Problem.duplicateEntry("a")) {
            try decode(
                "[\(notes(#"{"device": "pad"}"#)), \(notes(#"{"device": "pad"}"#, build: 7))]", leavingOutUnknown: true)
        }
        #expect(throws: DecodingError.self) {
            try decode(#"[{"build": 6, "version": "v", "later": 1, "entries": []}]"#, leavingOutUnknown: true)
        }
    }

    // MARK: The additions

    private func addition(_ place: String, _ entries: [(id: String, title: String, requirement: String?)]) -> Data {
        let listed = entries.map { entry in
            let more = entry.requirement.map { #", "requirement": \#($0)"# } ?? ""
            return #"{"id": "\#(entry.id)", "title": "\#(entry.title)", "text": "T", "symbol": "bolt"\#(more)}"#
        }
        return Data(#"[{"build": 6, \#(place) "entries": [\#(listed.joined(separator: ", "))]}]"#.utf8)
    }

    private func titles(_ addition: Data, to base: String) throws -> [String] {
        let releases = try WhatsNewCatalog.decode(Data(base.utf8), additions: [addition], leavingOutUnknown: true)
        return releases.flatMap { $0.entries.map(\.title) }
    }

    /// An addition that takes an entry's place with nothing the build can read
    /// takes nobody's: the entry stays as the notes of every build write it.
    @Test func anAdditionTheBuildCannotReadTakesNoEntrysPlace() throws {
        let base = "[\(notes(#"{"device": "pad"}"#))]"
        let unknown = #"{"feature": "telepathy"}"#
        #expect(try titles(addition(#""replaces": "b","#, [("b", "N", unknown)]), to: base) == ["Ta", "Tb", "Tc"])
        #expect(
            try titles(addition(#""replaces": "b","#, [("b", "N", unknown), ("d", "D", nil)]), to: base)
                == ["Ta", "D", "Tc"])
        #expect(try titles(addition(#""after": "a","#, [("d", "D", unknown)]), to: base) == ["Ta", "Tb", "Tc"])
        // The default read refuses an addition's unknown name as it does the notes'.
        #expect(throws: WhatsNewCatalog.Problem.unknownRequirement(entry: "d", name: "telepathy")) {
            try WhatsNewCatalog.decode(Data(base.utf8), additions: [addition(#""after": "a","#, [("d", "D", unknown)])])
        }
    }

    /// An entry left out still has its place: what an addition sets after it
    /// lands there, and what takes its place takes it.
    @Test func anAdditionMayNameAnEntryThatIsLeftOut() throws {
        let base = "[\(notes(#"{"feature": "telepathy"}"#))]"
        #expect(try titles(addition(#""after": "b","#, [("d", "D", nil)]), to: base) == ["Ta", "D", "Tc"])
        #expect(try titles(addition(#""replaces": "b","#, [("b", "N", nil)]), to: base) == ["Ta", "N", "Tc"])
    }

    /// The JIT's words take the place of an entry under an id new in its
    /// release, which the release before words under an id of its own.
    @Test func aBuildWithAFeatureReplacesAnEntryWhoseIdIsNewInItsRelease() throws {
        func release(_ build: Int, _ id: String) -> String {
            #"{"build": \#(build), "version": "v", "entries": [{"id": "\#(id)", "title": "Performance", "text": "old \#(build)", "symbol": "star"}]}"#
        }
        func jit(_ build: Int, _ id: String, as written: String) -> String {
            #"{"build": \#(build), "replaces": "\#(id)", "entries": [{"id": "\#(written)", "title": "Performance", "text": "JIT \#(build)", "symbol": "star"}]}"#
        }
        let base = Data("[\(release(23, "performance-1-4")), \(release(20, "performance"))]".utf8)
        func decode(_ additions: String) throws -> [WhatsNewRelease] {
            try WhatsNewCatalog.decode(base, additions: [Data("[\(additions)]".utf8)])
        }
        let both = try decode(
            "\(jit(20, "performance", as: "performance")), \(jit(23, "performance-1-4", as: "performance-1-4"))")
        #expect(both.map { $0.entries.map(\.id) } == [["performance-1-4"], ["performance"]])
        #expect(both.map { $0.entries.map(\.text) } == [["JIT 23"], ["JIT 20"]])
        // The new release has no entry under the old id, and may not write one.
        #expect(throws: WhatsNewCatalog.Problem.additionReplacesNoEntry("performance")) {
            try decode(jit(23, "performance", as: "performance"))
        }
        #expect(throws: WhatsNewCatalog.Problem.duplicateEntry("performance")) {
            try decode(jit(23, "performance-1-4", as: "performance"))
        }
    }
}

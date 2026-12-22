// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// What a launch says of a problem it finds before anything can start: a copy of Andarium with no system (C02,
/// card K01) and a virtual machine whose settings cannot be read (C03, card K03, the alert with Repair, Erase
/// and Not Now). The rows pin what else each leaves behind, so that a change of words or routing shows. The
/// real launch runs on a folder and a defaults database of the test's own.
@Suite(.serialized)
@MainActor
final class LaunchProblemTests {
    private let root: URL
    private let suite = "andarium-launch-problem-\(UUID().uuidString)"
    private let defaults: UserDefaults
    private let store: VirtualMachineStore

    // A model of a named virtual machine puts its own cache in the hub the tests of Add to Home Screen
    // share: these take turns with them (`AndroidAppsHubLock`).
    init() async throws {
        await AndroidAppsHubLock.shared.acquire()
        root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
            .appendingPathComponent("andarium-launch-problem-\(UUID().uuidString)", isDirectory: true)
        defaults = try #require(UserDefaults(suiteName: suite))
        store = VirtualMachineStore(root: root.appendingPathComponent("Guests"))
    }

    deinit {
        try? FileManager.default.removeItem(at: root)
        defaults.removePersistentDomain(forName: suite)
        Task { await AndroidAppsHubLock.shared.release() }
    }

    /// The launch of a virtual machine of the person's, named so that its folder is the test's.
    private func launch() throws -> (AppEntry, VirtualMachine) {
        let machine = try store.create(name: "Work")
        VirtualMachineChoice(defaults: defaults).choose(machine.id)
        return (AppEntry.fromArguments(environment: [:], defaults: defaults, store: store), machine)
    }

    private static let title = "Andarium is incomplete"

    // MARK: C02: no system

    private static let missingFiles =
        "This copy of Andarium is missing files it needs to start. Install Andarium again to fix it. Your virtual machine is erased if you delete Andarium first."

    @Test func aCopyWithNoSystemFolderSaysItIsMissingFilesAndOffersNoStart() throws {
        let (entry, _) = try launch()
        let model = entry.makeModel(systemFolder: nil)
        #expect(model.alert?.title == Self.title)
        #expect(model.alert?.message == Self.missingFiles)
        #expect(model.carriesNoSystem, "Start and Set up virtual machine are off")
        #expect(model.driver == nil, "no runtime was made")
    }

    @Test func aCopyWhoseSystemCannotBeReadSaysTheSameAndOffersNoStart() throws {
        let (entry, _) = try launch()
        let empty = root.appendingPathComponent("empty-system", isDirectory: true)
        try FileManager.default.createDirectory(at: empty, withIntermediateDirectories: true)
        let model = entry.makeModel(systemFolder: empty)
        #expect(model.alert?.title == Self.title)
        #expect(model.alert?.message == Self.missingFiles)
        #expect(model.carriesNoSystem)
        #expect(model.driver == nil)
    }

    @Test func aCopyWithItsSystemRaisesNoAlertAndOffersTheStart() throws {
        let (entry, _) = try launch()
        let model = entry.makeModel()
        #expect(model.alert == nil, "\(String(describing: model.alert))")
        #expect(!model.carriesNoSystem)
        #expect(model.driver is LiveRuntime)
    }

    // MARK: C03: settings that cannot be read

    private func brokenSettings(_ machine: VirtualMachine) throws {
        try FileManager.default.createDirectory(at: machine.directory, withIntermediateDirectories: true)
        try Data("{ not settings".utf8).write(to: GuestLocations(directory: machine.directory).settings)
    }

    private func holds(_ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(10)
        while !condition() && ContinuousClock.now < deadline { try? await Task.sleep(for: .milliseconds(20)) }
        return condition()
    }

    @Test func aVirtualMachineWhoseSettingsCannotBeReadOffersRepairAndErase() throws {
        let (entry, machine) = try launch()
        try brokenSettings(machine)
        let model = entry.makeModel()
        #expect(model.alert == nil, "\(String(describing: model.alert))")
        #expect(
            model.incompleteStorage
                == IncompleteStorage(refusal: .unreadableSettings, guest: Guest.fresh(on: model.host)))
        #expect(model.guest == nil, "no settings, no virtual machine yet")
        #expect(!model.carriesNoSystem, "the system is there: only the settings are not")
        #expect(model.driver is LiveRuntime)
    }

    /// Repair writes new settings and opens Home, and the next launch finds them.
    @Test func repairingUnreadableSettingsOpensTheVirtualMachineAgain() async throws {
        let (entry, machine) = try launch()
        try brokenSettings(machine)
        let model = entry.makeModel()
        let pending = try #require(model.incompleteStorage)
        model.repairIncompleteStorage(pending)
        #expect(await holds { model.guest != nil && model.busy == nil }, "\(String(describing: model.alert))")
        #expect(model.incompleteStorage == nil)
        #expect(model.alert == nil, "\(String(describing: model.alert))")
        let again = entry.makeModel()
        #expect(again.incompleteStorage == nil)
        #expect(again.guest != nil, "the new settings are read")
    }

    @Test func erasingFromUnreadableSettingsAsksFirst() async throws {
        let (entry, machine) = try launch()
        try brokenSettings(machine)
        let model = entry.makeModel()
        model.eraseIncompleteStorage()
        #expect(await holds { model.confirmingErase })
        #expect(model.incompleteStorage == nil)
    }
}

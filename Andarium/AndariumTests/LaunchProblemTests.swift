// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// What a launch says of a problem it finds before anything can start: a copy of Andarium with no system (C02)
/// and a virtual machine whose settings cannot be read (C03). Both open with the same alert today; the rows
/// pin what else each leaves behind, so that a change of words or routing shows. The real launch runs on a
/// folder and a defaults database of the test's own.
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

    @Test func aCopyWithNoSystemFolderSaysItCarriesNoSystemAndOffersNoStart() throws {
        let (entry, _) = try launch()
        let model = entry.makeModel(systemFolder: nil)
        #expect(model.alert?.title == Self.title)
        #expect(model.alert?.message == "This copy of Andarium does not carry a system.")
        #expect(model.carriesNoSystem, "Start and Set up virtual machine are off")
        #expect(model.driver == nil, "no runtime was made")
    }

    @Test func aCopyWhoseSystemCannotBeReadSaysWhatIsWrongAndOffersNoStart() throws {
        let (entry, _) = try launch()
        let empty = root.appendingPathComponent("empty-system", isDirectory: true)
        try FileManager.default.createDirectory(at: empty, withIntermediateDirectories: true)
        let model = entry.makeModel(systemFolder: empty)
        #expect(model.alert?.title == Self.title)
        let message = try #require(model.alert?.message)
        #expect(message.hasPrefix("This copy of Andarium does not carry a usable system: "), "\(message)")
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

    @Test func aVirtualMachineWhoseSettingsCannotBeReadOpensWithTheIncompleteAlertAndNoGuest() throws {
        let (entry, machine) = try launch()
        let settings = GuestLocations(directory: machine.directory).settings
        try FileManager.default.createDirectory(at: machine.directory, withIntermediateDirectories: true)
        try Data("{ not settings".utf8).write(to: settings)
        let model = entry.makeModel()
        #expect(model.alert?.title == Self.title)
        let message = try #require(model.alert?.message)
        #expect(message.hasPrefix("The virtual machine’s settings could not be read: "), "\(message)")
        #expect(model.guest == nil, "Welcome follows, whose Set up repairs the settings")
        #expect(!model.carriesNoSystem, "the system is there: only the settings are not")
        #expect(model.driver is LiveRuntime)
    }
}

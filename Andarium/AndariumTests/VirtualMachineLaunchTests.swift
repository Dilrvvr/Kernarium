// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import Foundation
import Testing
@testable import Andarium

/// Which virtual machine a launch runs and what belongs to it: a person's launch
/// follows the choice, a harness's or a test's never reads it and runs the
/// ordinary one, and what is derived from the virtual machine (the folder, the
/// adb key, the sender) is its own. The real resolution runs on a folder and a
/// defaults database of the test's own.
@Suite(.serialized)
@MainActor
final class VirtualMachineLaunchTests {
    private let root: URL
    private let suite = "andarium-launch-test-\(UUID().uuidString)"
    private let defaults: UserDefaults
    private let store: VirtualMachineStore

    // A model of a named virtual machine puts its own cache in the hub the tests of Add to
    // Home Screen share: these take turns with them (`AndroidAppsHubLock`).
    init() async throws {
        await AndroidAppsHubLock.shared.acquire()
        root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
            .appendingPathComponent("andarium-launch-test-\(UUID().uuidString)", isDirectory: true)
        defaults = try #require(UserDefaults(suiteName: suite))
        store = VirtualMachineStore(root: root.appendingPathComponent("Guests"))
    }

    deinit {
        try? FileManager.default.removeItem(at: root)
        defaults.removePersistentDomain(forName: suite)
        Task { await AndroidAppsHubLock.shared.release() }
    }

    private func entry(_ environment: [String: String] = [:], store override: VirtualMachineStore? = nil) -> AppEntry {
        AppEntry.fromArguments(environment: environment, defaults: defaults, store: override ?? store)
    }

    private var stored: String? { defaults.string(forKey: VirtualMachineChoice.key) }

    // MARK: A person's launch

    @Test func aPersonsLaunchRunsTheVirtualMachineTheyChoseWithItsOwnFolderAndKey() throws {
        let work = try store.create(name: "Work")
        VirtualMachineChoice(defaults: defaults).choose(work.id)
        let entry = entry()
        #expect(entry.target == .named(work))
        #expect(entry.machineStore != nil)
        #expect(entry.announcesWhatsNew)
        #expect(entry.guestFolder == work.directory)
        #expect(entry.adbKeyStore.tag == "\(AdbKeyStore.defaultTag).machine.\(work.id.rawValue)")
        #expect(entry.adbKeyStore.tag != AdbKeyStore.defaultTag)
        #expect(AppEntry.appsDirectory(in: work.directory).lastPathComponent == "AndroidApps")
    }

    @Test func anInstallThatNeverChoseRunsTheOrdinaryVirtualMachineAsMainDid() throws {
        _ = try store.create(name: "Work")
        let entry = entry()
        #expect(entry.target == .ordinary)
        #expect(entry.guestFolder == AppEntry.guestDirectory())
        #expect(entry.guestFolder.lastPathComponent == "Guest")
        #expect(entry.adbKeyStore.tag == AdbKeyStore.defaultTag)
        #expect(stored == nil)
        // The switcher is offered to a person's launch only.
        #expect(entry.machineStore != nil)
    }

    @Test func aChoiceThatCannotBeKeptStartsTheOrdinaryOneAndIsRemoved() throws {
        let work = try store.create(name: "Work")
        VirtualMachineChoice(defaults: defaults).choose(work.id)
        try FileManager.default.removeItem(at: work.directory)
        let entry = entry()
        #expect(entry.target == .ordinary)
        #expect(entry.guestFolder == AppEntry.guestDirectory())
        #expect(stored == nil)
    }

    // MARK: A harness's or a test's launch

    @Test func aHarnessLaunchWithoutAnInstanceRunsTheOrdinaryOneAndNeverReadsTheChoice() throws {
        let work = try store.create(name: "Work")
        VirtualMachineChoice(defaults: defaults).choose(work.id)
        let launches: [[String: String]] = [
            ["ANDARIUM_START": "normal"], ["ANDARIUM_START": "recovery"], ["KERNARIUM_ANDROID_BOOT_MODE": "recovery"],
            ["ANDARIUM_ERASE": "1"], ["ANDARIUM_ERASE": "1", "ANDARIUM_START": "normal"],
            ["KERNARIUM_VCPU_COUNT": "2"], ["ANDARIUM_STATS": "1"], ["ANDARIUM_THERMAL_STATE": "serious"],
            ["XCTestConfigurationFilePath": "/nowhere.xctestconfiguration"], ["ANDARIUM_INPUT_PROBE": "1"],
            // The settings a harness or a developer states besides the launch settings: the JIT, the
            // engine, the debugger that serves it and the haptics make a launch no person's either.
            ["ANDARIUM_JIT_DEBUGGER": "1"], ["ANDARIUM_JIT_DEBUGGER": "0"], ["ANDARIUM_JIT": "0"],
            ["KERNARIUM_EXECUTION_ENGINE": "gadgets"], ["ANDARIUM_HAPTICS": "0"],
            // A setting that is malformed ends in no override, and is still a harness's.
            ["ANDARIUM_GUEST_INSTANCE": "not valid!"], ["ANDARIUM_START": "later"],
        ]
        for environment in launches {
            let entry = entry(environment)
            #expect(entry.target == .ordinary, "\(environment)")
            #expect(entry.machineStore == nil, "\(environment)")
            #expect(entry.guestFolder == AppEntry.guestDirectory(), "\(environment)")
            #expect(entry.adbKeyStore.tag == AdbKeyStore.defaultTag, "\(environment)")
            #expect(stored == work.id.rawValue, "the choice is untouched by \(environment)")
        }
    }

    @Test func anEraseAtLaunchActsOnTheOrdinaryVirtualMachineNotTheOneChosen() throws {
        let work = try store.create(name: "Work")
        VirtualMachineChoice(defaults: defaults).choose(work.id)
        try Data("data".utf8).write(to: work.directory.appendingPathComponent("data.img"))
        let launch = entry(["ANDARIUM_ERASE": "1", "ANDARIUM_START": "normal"])
        #expect(launch.overrides.erase && launch.overrides.start == .normal)
        // The folder the erase is taken to is the ordinary guest's, never the chosen one's.
        #expect(launch.guestFolder == AppEntry.guestDirectory())
        #expect(launch.guestFolder != work.directory)
        #expect(FileManager.default.fileExists(atPath: work.directory.appendingPathComponent("data.img").path))
    }

    @Test func anInstanceIsItsOwnGuestWhateverWasChosen() throws {
        let work = try store.create(name: "Work")
        VirtualMachineChoice(defaults: defaults).choose(work.id)
        for person in [[String: String](), ["ANDARIUM_START": "normal"]] {
            var environment = person
            environment["ANDARIUM_GUEST_INSTANCE"] = "run-1"
            let entry = entry(environment)
            #expect(entry.target == .isolated("run-1"))
            #expect(entry.machineStore == nil)
            #expect(entry.guestFolder == AppEntry.guestDirectory(instance: "run-1"))
            #expect(entry.adbKeyStore.tag == "\(AdbKeyStore.defaultTag).instance.run-1")
            #expect(stored == work.id.rawValue)
        }
    }

    @Test func aLaunchWithNoLibraryRunsTheOrdinaryOneAndOffersNoSwitcher() {
        let entry = AppEntry.fromArguments(environment: [:], defaults: defaults, store: nil)
        #expect(entry.target == .ordinary)
        #expect(entry.machineStore == nil)
    }

    @Test func aTestBuiltEntryHasNoSwitcherAndTheOrdinaryTarget() {
        let entry = AppEntry(overrides: LaunchOverrides())
        #expect(entry.target == .ordinary && entry.machineStore == nil)
        #expect(entry.guestFolder == AppEntry.guestDirectory())
        let model = AppModel(
            guest: nil, host: HostDevice(
                name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 1),
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
        #expect(entry.makeSwitcher(for: model) == nil)
        #expect(model.machines == nil)
    }

    // MARK: The start's own housekeeping

    private func model() -> AppModel {
        AppModel(
            guest: nil, host: HostDevice(
                name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 1),
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
    }

    @Test func aStartFinishesTheDeleteTheLastProcessLeftAndForgetsTheSender() async throws {
        let work = try store.create(name: "Work")
        let leftover = try store.create(name: "Leftover")
        GuestSms.SenderMemory(defaults: defaults, owner: leftover.id).keep("Bank")
        GuestSms.SenderMemory(defaults: defaults, owner: work.id).keep("Mum")
        // A delete that ended before its last step: the folder was renamed, the record remains.
        try FileManager.default.moveItem(
            at: leftover.directory,
            to: store.root.appendingPathComponent(leftover.id.rawValue + VirtualMachineStore.pendingSuffix))
        // A folder a kill left between its creation and its record.
        let bare = store.root.appendingPathComponent(VirtualMachineID().rawValue)
        try FileManager.default.createDirectory(at: bare, withIntermediateDirectories: true)

        let entry = entry()
        let switcher = try #require(entry.makeSwitcher(for: model()))
        await switcher.recovery?.value
        #expect(switcher.machines == [work])
        let names = try FileManager.default.contentsOfDirectory(atPath: store.root.path)
        #expect(names == [work.id.rawValue], "\(names)")
        #expect(GuestSms.SenderMemory(defaults: defaults, owner: leftover.id).sender == nil)
        #expect(GuestSms.SenderMemory(defaults: defaults, owner: work.id).sender == "Mum")
    }

    /// The file system whose removals wait at a gate, and say which thread asked.
    private final class GatedDisk: VirtualMachineDisk, @unchecked Sendable {
        private let base = SystemVirtualMachineDisk()
        private let gate = DispatchSemaphore(value: 0)
        private let lock = NSLock()
        private var onMain: [Bool] = []

        /// Whether each removal was asked on the main thread.
        var removalsOnMain: [Bool] { lock.withLock { onMain } }
        func open() { for _ in 0..<8 { gate.signal() } }

        func entries(in directory: URL) throws -> [VirtualMachineDiskEntry] { try base.entries(in: directory) }
        func facts(of url: URL) throws -> (kind: VirtualMachineDiskEntry.Kind, size: UInt64)? { try base.facts(of: url) }
        func makeDirectory(_ url: URL, intermediates: Bool) throws { try base.makeDirectory(url, intermediates: intermediates) }
        func read(_ url: URL) throws -> Data { try base.read(url) }
        func write(_ data: Data, to url: URL) throws { try base.write(data, to: url) }
        func move(_ url: URL, to destination: URL) throws { try base.move(url, to: destination) }
        func removeEmptyDirectory(_ url: URL) throws { try base.removeEmptyDirectory(url) }
        func excludeFromBackup(_ url: URL) throws { try base.excludeFromBackup(url) }

        func remove(_ url: URL) throws {
            lock.withLock { onMain.append(Thread.isMainThread) }
            // A removal on the main thread would wait here with nothing to open the gate.
            _ = gate.wait(timeout: .now() + 5)
            try base.remove(url)
        }
    }

    /// A delete an earlier process left half done is finished off the main actor, which a
    /// start does not wait for, and the free space is read again once it has.
    @Test func aStartFinishesAnEarlierDeleteOffTheMainActorAndReadsTheFreeSpaceAgain() async throws {
        let disk = GatedDisk()
        let gated = VirtualMachineStore(root: root.appendingPathComponent("Guests"), disk: disk)
        let leftover = try gated.create(name: "Leftover")
        try Data("disk".utf8).write(to: leftover.directory.appendingPathComponent("data.img"))
        let pending = gated.root.appendingPathComponent(leftover.id.rawValue + VirtualMachineStore.pendingSuffix)
        try FileManager.default.moveItem(at: leftover.directory, to: pending)

        let model = model()
        let entry = entry(store: gated)
        let started = ContinuousClock.now
        let switcher = try #require(entry.makeSwitcher(for: model, freeSpace: { 7_777 }))
        // The start came back while the removal waits at the gate: nothing ran on the main actor.
        #expect(ContinuousClock.now - started < .seconds(4))
        #expect(switcher.isDeleting)
        #expect(model.host.freeStorageBytes == 1)
        #expect(FileManager.default.fileExists(atPath: pending.path))

        disk.open()
        await switcher.recovery?.value
        #expect(!disk.removalsOnMain.isEmpty && disk.removalsOnMain.allSatisfy { !$0 })
        #expect(!FileManager.default.fileExists(atPath: pending.path))
        #expect(!switcher.isDeleting)
        // What the deletion freed is what Home and Set Up judge by.
        #expect(model.host.freeStorageBytes == 7_777)
    }

    @Test func aStartWithNothingToFinishLeavesTheFreeSpaceAsItWas() async throws {
        _ = try store.create(name: "Work")
        let model = model()
        let switcher = try #require(entry().makeSwitcher(for: model, freeSpace: { 7_777 }))
        await switcher.recovery?.value
        #expect(!switcher.isDeleting)
        #expect(model.host.freeStorageBytes == 1)
    }

    @Test func theSwitcherOfAPersonsLaunchKnowsTheOneInUseAndTheChoice() throws {
        let made = [try store.create(name: "Work"), try store.create(name: "Games")]
        let choice = VirtualMachineChoice(defaults: defaults)
        choice.choose(made[0].id)
        let entry = entry()
        let switcher = try #require(entry.makeSwitcher(for: model()))
        #expect(switcher.inUse == made[0] && switcher.chosenID == made[0].id && !switcher.isChangePending)
        // Another is chosen while this process runs: the entry is not run again, and the one in use stays.
        switcher.choose(made[1].id)
        #expect(switcher.inUse == made[0] && switcher.isChangePending)
        #expect(entry.target == .named(made[0]))
        #expect(stored == made[1].id.rawValue)
        // The next launch is the one chosen.
        #expect(self.entry().target == .named(made[1]))
    }

    // MARK: What each virtual machine keeps for itself

    /// A guest as Set Up leaves it, in a virtual machine's folder.
    private func saveGuest(in machine: VirtualMachine, rooted: Bool) throws {
        var guest = Guest(cores: 2, memoryMiB: 1536, capacityGiB: 8)
        guest.root.on = rooted
        try JSONEncoder().encode(guest).write(to: GuestLocations(directory: machine.directory).settings)
    }

    private func savedGuest(in machine: VirtualMachine) throws -> Guest {
        try JSONDecoder().decode(Guest.self, from: Data(contentsOf: GuestLocations(directory: machine.directory).settings))
    }

    @Test func aNamedVirtualMachinesModelHasItsOwnSenderCacheAndRecordFolders() throws {
        let work = try store.create(name: "Work")
        VirtualMachineChoice(defaults: defaults).choose(work.id)
        defaults.set("Bank", forKey: "andarium.textMessageSender")
        let named = entry()
        let model = named.makeModel()
        // The sender memory the model reads is the named one's, empty for it.
        #expect(model.smsSender.sender == nil)
        model.smsSender.keep("Mum")
        #expect(defaults.string(forKey: "andarium.textMessageSender") == "Bank")
        #expect(defaults.string(forKey: "andarium.textMessageSender.\(work.id.rawValue)") == "Mum")
        // The erase of this virtual machine forgets this one's only.
        model.smsSender.forget()
        #expect(defaults.string(forKey: "andarium.textMessageSender") == "Bank")
        #expect(defaults.string(forKey: "andarium.textMessageSender.\(work.id.rawValue)") == nil)
        // Its apps are kept beside its disks, and are its own to the system.
        let hub = AndroidAppsHub.shared
        #expect(hub.owner == work.id && !hub.isIsolated)
        #expect(hub.store.directory == AppEntry.appsDirectory(in: work.directory))
        // The records of its runs are its own; MetricKit's reports and the camera's colour data are the install's.
        #expect(model.diagnosticsDirectory == work.directory)
        #expect(model.metricKitDirectory == AppEntry.supportDirectory())
        // The runtime ends its sessions into the virtual machine's folder, and the start record beside it.
        let runtime = try #require(model.driver as? LiveRuntime)
        #expect(runtime.sessionRecord == work.directory.appendingPathComponent(BugReportAttachments.sessionRecord))
        // The marker of a boot that told the edges, and did not complete, is the virtual machine's too.
        let edges = try #require(model.edgesBootMarker)
        #expect(edges.url == work.directory.appendingPathComponent("edges-boot.json"))
        // A second model for the same launch finds the cache where it is.
        let cache = hub.store
        _ = named.makeModel()
        #expect(hub.store === cache)
    }

    @Test func anIsolatedInstancesModelIsIsolatedForTheSystemAndKeepsItsRecordsInItsFolder() throws {
        let instance = "vmtest-\(UUID().uuidString.prefix(8).lowercased())"
        let folder = AppEntry.guestDirectory(instance: instance)
        defer { try? FileManager.default.removeItem(at: folder) }
        let model = entry(["ANDARIUM_GUEST_INSTANCE": instance]).makeModel()
        let hub = AndroidAppsHub.shared
        #expect(hub.owner == nil && hub.isIsolated)
        #expect(hub.store.directory == AppEntry.appsDirectory(in: folder))
        #expect(model.diagnosticsDirectory == folder && model.metricKitDirectory == folder)
        #expect(AppEntry.hubLocation(for: .isolated(instance)).isolated)
        #expect(!AppEntry.hubLocation(for: .ordinary).isolated)
        #expect(AppEntry.hubLocation(for: .ordinary).owner == nil)
    }

    /// The ordinary virtual machine keeps its records where earlier versions put them, so a record
    /// from before there were several is its own.
    @Test func theOrdinaryVirtualMachineKeepsItsRecordsInApplicationSupportAsBefore() {
        let folder = URL(fileURLWithPath: "/nowhere/Guests/x", isDirectory: true)
        #expect(AppEntry.recordsDirectory(instance: nil, machine: nil, guestFolder: folder) == AppEntry.supportDirectory())
        #expect(AppEntry.recordsDirectory(instance: nil, machine: VirtualMachineID(), guestFolder: folder) == folder)
        #expect(AppEntry.recordsDirectory(instance: "run-1", machine: nil, guestFolder: folder) == folder)
    }

    enum End: CaseIterable, Sendable {
        /// iOS ended Andarium out of the foreground: a pause marker and a record of a run that never ended.
        case closedInBackground
        /// A start with root that panicked before Android booted.
        case failedRootedStart
        /// The process ended with no word: a record of a run that never ended, and no marker.
        case crash
    }

    private func isSessionEnded(_ notice: HomeNotice?) -> Bool {
        if case .sessionEnded = notice { return true }
        return false
    }

    /// The runs of one virtual machine are not another's: the person chooses Games while Work
    /// runs, and Work's run ends. The next launch is Games, which reads none of Work's records
    /// (no notice, no crash card, no change of its root settings); Work's own are still there
    /// when Work is opened later, and give it its notice and its root fallback.
    @Test(arguments: End.allCases)
    func oneVirtualMachinesRecordsNeverDriveAnothersNoticeOrRootFallback(end: End) throws {
        let work = try store.create(name: "Work")
        let games = try store.create(name: "Games")
        try saveGuest(in: work, rooted: true)
        try saveGuest(in: games, rooted: true)
        let gamesSettings = try Data(contentsOf: GuestLocations(directory: games.directory).settings)
        func launch(_ machine: VirtualMachine) -> AppModel {
            VirtualMachineChoice(defaults: defaults).choose(machine.id)
            return entry().makeModel()
        }

        // The person runs Work, and chooses Games for the next start.
        let running = launch(work)
        let records = try #require(running.diagnosticsDirectory)
        // Where Work's run leaves its records is Work's folder, whatever else is installed.
        try #require(records == work.directory)
        VirtualMachineChoice(defaults: defaults).choose(games.id)
        switch end {
        case .closedInBackground:
            try Data("uml-session 8\nstate running\nend running\nstatus 0\npid 7\nboot completed\n".utf8)
                .write(to: records.appendingPathComponent(BugReportAttachments.sessionRecord))
            try #require(PauseMarker(url: records.appendingPathComponent("pause.json")).arm())
        case .failedRootedStart:
            try Data(
                "uml-session 8\nstate ended\nend guest-panic\nstatus 0\npid 1\nboot unfinished\nrestarts 0\nramdisk root\n".utf8
            ).write(to: records.appendingPathComponent(BugReportAttachments.sessionRecord))
        case .crash:
            try Data("uml-session 8\nstate running\nend running\nstatus 0\npid 7\nboot completed\n".utf8)
                .write(to: records.appendingPathComponent(BugReportAttachments.sessionRecord))
        }

        // The next launch is Games.
        let next = launch(games)
        #expect(next.diagnosticsDirectory == games.directory)
        #expect(next.notice == nil, "\(String(describing: next.notice))")
        #expect(next.guest?.root.attention == nil && next.guest?.root.on == true)
        #expect(try savedGuest(in: games).root.attention == nil)
        #expect(try Data(contentsOf: GuestLocations(directory: games.directory).settings) == gamesSettings)
        // What Work left is still Work's to read.
        #expect(FileManager.default.fileExists(atPath: records.appendingPathComponent(BugReportAttachments.sessionRecord).path))
        #expect(FileManager.default.fileExists(atPath: records.appendingPathComponent("pause.json").path) == (end == .closedInBackground))

        // Work is opened later: it has its own notice and its own fallback.
        let again = launch(work)
        switch end {
        case .closedInBackground:
            #expect(again.notice == .closedInBackground)
        case .crash:
            #expect(isSessionEnded(again.notice), "\(String(describing: again.notice))")
        case .failedRootedStart:
            #expect(again.guest?.root.attention == .failedStart && again.guest?.root.startRooted == false)
            // Saved with the guest once the driver exists (a copy without the system has none).
            if again.driver != nil { #expect(try savedGuest(in: work).root.attention == .failedStart) }
        }
        // Games is as it was.
        #expect(try Data(contentsOf: GuestLocations(directory: games.directory).settings) == gamesSettings)
    }
}

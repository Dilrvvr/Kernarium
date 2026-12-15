// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import AndariumCoreTestSupport
import CoreSpotlight
import Foundation
import os
import Testing
@testable import Andarium

/// Which virtual machine a Home Screen icon, a Shortcuts action and a Spotlight
/// entry belongs to: the entity's identifier carries it, the icons of the
/// ordinary virtual machine made before there were several stay valid, the
/// lists hold the apps of the one in use only, an icon of another virtual
/// machine opens nothing and says whose app it is, and a query the system runs
/// before any model exists reads the launch the entry will.
@Suite(.serialized)
@MainActor
final class AndroidAppIdentityHubTests {
    init() async { await AndroidAppsHubLock.shared.acquire() }
    deinit { Task { await AndroidAppsHubLock.shared.release() } }

    private let comet = ScriptedAndroidApps.installedApps[0]
    private let inkleaf = ScriptedAndroidApps.installedApps[1]

    private func directory() -> URL {
        FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-identity-test-\(UUID().uuidString)", isDirectory: true)
    }

    /// A cache of its own, owned by `owner`, holding the played list.
    private func configure(owner: VirtualMachineID?) throws {
        let hub = AndroidAppsHub.shared
        hub.configure(directory: directory(), owner: owner)
        hub.hostOffers = true
        try hub.store.apply(
            AndroidAppList(apps: ScriptedAndroidApps.sampleApps, digest: "d1"), at: Date())
    }

    private func model() -> AppModel {
        AppModel(
            guest: nil, host: HostDevice(
                name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]), freeStorageBytes: 1),
            system: SystemInfo(version: "17", release: "r2", kernel: "Linux", architecture: "arm64", appVersion: "1"),
            capabilities: .device, createRequirementBytes: 1)
    }

    // MARK: Entities

    @available(iOS 27.0, *)
    @Test func theOrdinaryVirtualMachinesEntitiesAreTheIdentifiersEveryEarlierVersionMade() async throws {
        try configure(owner: nil)
        let hub = AndroidAppsHub.shared
        let entities = hub.entities()
        #expect(entities.count == ScriptedAndroidApps.sampleApps.count)
        #expect(entities.map(\.id) == ScriptedAndroidApps.sampleApps.map(\.id))
        let entity = try #require(entities.first { $0.name == "Comet Hop" })
        #expect(entity.id == "com.example.comethop/com.example.comethop.MainActivity")
        // An icon made before there were several resolves to its app.
        let found = try await AndroidAppQuery().entities(for: [entity.id])
        #expect(found.map(\.name) == ["Comet Hop"])
        #expect(hub.ownership(of: entity.id) == .ours(entity.id))
    }

    @available(iOS 27.0, *)
    @Test func aNamedVirtualMachinesEntitiesCarryItsIdentifierAndFindTheirAppsInItsCache() async throws {
        let work = VirtualMachineID()
        try configure(owner: work)
        let hub = AndroidAppsHub.shared
        let entities = hub.entities()
        #expect(entities.count == ScriptedAndroidApps.sampleApps.count)
        let entity = try #require(entities.first { $0.name == "Comet Hop" })
        #expect(entity.id == "\(work.rawValue):com.example.comethop/com.example.comethop.MainActivity")
        #expect(entity.cacheID == comet.id)
        let found = try await AndroidAppQuery().entities(for: [entity.id])
        #expect(found.map(\.id) == [entity.id] && found.map(\.name) == ["Comet Hop"])
        #expect(try await AndroidAppQuery().suggestedEntities().map(\.id) == entities.map(\.id))
        #expect(hub.ownership(of: entity.id) == .ours(comet.id))
        // The same app's bare identifier is the ordinary virtual machine's, not this one's.
        #expect(hub.ownership(of: comet.id) == .another(id: nil, name: VirtualMachineWords.defaultName))
    }

    @available(iOS 27.0, *)
    @Test func theQueryNeverReadsAnotherVirtualMachinesCacheAndAnIdentityOfNoOneIsNoEntity() async throws {
        let work = VirtualMachineID()
        let games = VirtualMachineID()
        try configure(owner: work)
        let query = AndroidAppQuery()
        let foreign = "\(games.rawValue):\(comet.id)"
        let resolved = try await query.entities(for: [foreign, comet.id])
        // They resolve so that the icon can answer, under the package's name, not the label this cache holds.
        #expect(resolved.map(\.id) == [foreign, comet.id])
        #expect(resolved.map(\.name) == ["com.example.comethop", "com.example.comethop"])
        for malformed in ["", "nothing", "\(work.rawValue.uppercased()):\(comet.id)", "Work:\(comet.id)", "\(work.rawValue):"] {
            #expect(try await query.entities(for: [malformed]).isEmpty, "\(malformed)")
        }
    }

    @available(iOS 27.0, *)
    @Test func theListsHoldTheAppsOfTheVirtualMachineInUseOnly() async throws {
        let work = VirtualMachineID()
        try configure(owner: work)
        let hub = AndroidAppsHub.shared
        #expect(hub.listedApps().count == ScriptedAndroidApps.sampleApps.count)
        #expect(hub.entities().allSatisfy { $0.id.hasPrefix(work.rawValue + ":") })
        // Another virtual machine's process offers its own: here, none of Work's.
        let games = VirtualMachineID()
        hub.configure(directory: directory(), owner: games)
        #expect(hub.listedApps().isEmpty && hub.entities().isEmpty)
        #expect(try await AndroidAppQuery().allEntities().isEmpty)
    }

    // MARK: An erase of the virtual machine in use

    @available(iOS 27.0, *)
    @Test func theAppsEraseOfAVirtualMachineKeepsWhoseIconsTheyAreAndTheRecordOfEachIcon() async throws {
        let work = VirtualMachineID()
        try configure(owner: work)
        let hub = AndroidAppsHub.shared
        let model = model()
        hub.attach(model)
        model.androidApps.store = hub.store
        model.androidApps.adoptCache()
        let icon = "\(work.rawValue):\(comet.id)"
        #expect(hub.store.record(forID: comet.id) != nil)
        model.androidAppsErased()
        // Nothing of Android is offered any more; the icons are still this virtual machine's.
        #expect(hub.store.catalog() == nil)
        #expect(hub.entities().isEmpty)
        #expect(hub.ownership(of: icon) == .ours(comet.id))
        // An icon made earlier still says what app it was, so that it can say the app is not in Android now.
        #expect(hub.store.record(forID: comet.id)?.label == "Comet Hop")
        #expect(hub.owner == work)
        // Android is set up again and the app is installed again: the same icon is the app's.
        try hub.store.apply(AndroidAppList(apps: ScriptedAndroidApps.sampleApps, digest: "d2"), at: Date())
        #expect(hub.entities().map(\.id).contains(icon))
        #expect(hub.ownership(of: icon) == .ours(comet.id))
    }

    // MARK: Spotlight

    @Test func theSpotlightFingerprintIsTheOrdinaryOnesAsBeforeAndDiffersForEachVirtualMachine() throws {
        try configure(owner: nil)
        let hub = AndroidAppsHub.shared
        let apps = hub.listedApps()
        let before = AndroidAppsIndexWriter.key(of: apps, store: hub.store)
        #expect(AndroidAppsIndexWriter.key(of: apps, store: hub.store, owner: nil) == before)
        let work = AndroidAppsIndexWriter.key(of: apps, store: hub.store, owner: VirtualMachineID())
        let games = AndroidAppsIndexWriter.key(of: apps, store: hub.store, owner: VirtualMachineID())
        #expect(Set([before, work, games]).count == 3)
    }

    @Test func aSwitchOfVirtualMachineWritesSpotlightAgain() async throws {
        try configure(owner: nil)
        let hub = AndroidAppsHub.shared
        let index = RecordingAppsIndex()
        hub.searchIndex = index
        hub.preference = AndroidAppSearchPreference(
            defaults: try #require(UserDefaults(suiteName: "andarium-identity-test-\(UUID().uuidString)")))
        hub.preference.keep(true)
        await hub.writer.reconcile()
        #expect(index.offered.count == 1)
        await hub.writer.reconcile()
        #expect(index.offered.count == 1, "nothing changed")
        // The same cache under another owner (what the next process would see) is another offer.
        hub.configure(directory: hub.store.directory, owner: VirtualMachineID())
        hub.searchIndex = index
        await hub.writer.reconcile()
        #expect(index.offered.count == 2)
    }

    // MARK: Artwork

    /// An entity of another virtual machine, or of one that no longer exists, never shows the
    /// artwork of the app of the same name in this one: the cache here is not its.
    @available(iOS 27.0, *)
    @Test func anEntityOfAnotherVirtualMachineShowsNoArtworkOfThisOnes() throws {
        let work = VirtualMachineID()
        let games = VirtualMachineID()
        try configure(owner: work)
        let hub = AndroidAppsHub.shared
        let app = try #require(hub.store.catalog()?.app(withID: comet.id))
        let png = try #require(ScriptedAppIcons.png(for: app))
        #expect(hub.store.setIcon(png, for: app))

        let own = AndroidAppEntity(id: "\(work.rawValue):\(comet.id)", name: "Comet Hop")
        #expect(own.iconData == png)
        #expect(own.attributeSet.thumbnailData == png)
        _ = own.displayRepresentation
        // Another virtual machine's, a deleted one's, the ordinary one's and none: the fallback artwork.
        for foreign in ["\(games.rawValue):\(comet.id)", "\(VirtualMachineID().rawValue):\(comet.id)", comet.id, "nothing"] {
            let entity = AndroidAppEntity(id: foreign, name: "Comet Hop")
            #expect(entity.iconData == nil, "\(foreign)")
            #expect(entity.attributeSet.thumbnailData == nil, "\(foreign)")
            _ = entity.displayRepresentation
        }

        // In the ordinary virtual machine's process, its own bare identifier has the artwork and another's has none.
        try configure(owner: nil)
        let ordinary = try #require(hub.store.catalog()?.app(withID: comet.id))
        #expect(hub.store.setIcon(png, for: ordinary))
        #expect(AndroidAppEntity(id: comet.id, name: "Comet Hop").iconData == png)
        #expect(AndroidAppEntity(id: "\(work.rawValue):\(comet.id)", name: "Comet Hop").iconData == nil)
    }

    // MARK: An isolated instance

    /// A harness's isolated instance has no owner, as the ordinary virtual machine has none: its apps
    /// would be taken for the person's. It offers none to the system, writes nothing to Spotlight and
    /// opens no icon, the ordinary one's included.
    @available(iOS 27.0, *)
    @Test func anIsolatedInstanceOffersOpensAndWritesNothingToTheSystem() async throws {
        try configure(owner: nil)
        let hub = AndroidAppsHub.shared
        hub.configure(directory: directory(), owner: nil, isolated: true)
        try hub.store.apply(AndroidAppList(apps: ScriptedAndroidApps.sampleApps, digest: "d1"), at: Date())
        let model = model()
        hub.attach(model)
        hub.hostOffers = true
        let index = RecordingAppsIndex()
        hub.searchIndex = index
        hub.preference = AndroidAppSearchPreference(
            defaults: try #require(UserDefaults(suiteName: "andarium-identity-test-\(UUID().uuidString)")))
        hub.preference.keep(true)

        #expect(hub.isIsolated && !hub.publishes)
        #expect(hub.listedApps().isEmpty && hub.entities().isEmpty)
        #expect(try await AndroidAppQuery().allEntities().isEmpty)
        #expect(try await AndroidAppQuery().suggestedEntities().isEmpty)
        #expect(try await AndroidAppQuery().entities(for: [comet.id]).isEmpty)
        #expect(hub.ownership(of: comet.id) == .unknown)

        // The ordinary virtual machine's icon, opened while the instance runs, opens nothing.
        let icon = AndroidAppEntity(id: comet.id, name: "Comet Hop")
        #expect(await thrown { try await OpenAndroidAppIntent(target: icon).perform() }?.reason == .notAnApp)
        #expect(model.androidApps.opening == nil && model.androidApps.open.pending == nil)

        // Every way to Spotlight stays shut: the switch, the system's own requests, a withdrawal.
        await hub.writer.reconcile()
        try await hub.writer.reindex(nil)
        try await hub.writer.reindex([comet.id])
        hub.preference.keep(false)
        await hub.writer.reconcile()
        #expect(index.events.isEmpty, "\(index.events)")
    }

    // MARK: Two writers

    /// A scene that configures the place the hub already holds (a Shortcuts query read the same
    /// launch before the scene existed) keeps its store and its writer: a reindex that waits on
    /// Spotlight is not overtaken by the withdrawal of a second writer, which the first would
    /// then undo with the offer it still holds.
    @Test func aSceneThatConfiguresThePlaceTheHubHoldsKeepsItsStoreAndItsWriter() async throws {
        let hub = AndroidAppsHub()
        let work = VirtualMachineID()
        let cache = directory()
        hub.locate = { AndroidAppsHub.Location(directory: cache, owner: work) }
        hub.hostOffers = true
        let index = RecordingAppsIndex()
        hub.searchIndex = index
        hub.preference = AndroidAppSearchPreference(
            defaults: try #require(UserDefaults(suiteName: "andarium-identity-test-\(UUID().uuidString)")))
        hub.preference.keep(true)
        // The cold lookup, as a query the system runs before any scene.
        let store = hub.store
        try store.apply(AndroidAppList(apps: ScriptedAndroidApps.sampleApps, digest: "d1"), at: Date())
        let first = hub.writer

        index.holdsNextOffer = true
        let reindex = Task { try await first.reindex(nil) }
        for _ in 0..<500 where !index.events.contains("offer-started") { try await Task.sleep(for: .milliseconds(10)) }
        try #require(index.events.contains("offer-started"))

        // The scene's own configuration names the place the hub holds.
        hub.configure(directory: cache, owner: work)
        #expect(hub.store === store)
        #expect(hub.writer === first)
        // Search is turned off while the offer waits: the withdrawal queues behind it.
        hub.preference.keep(false)
        let withdrawal = Task { await hub.writer.reconcile() }
        try await Task.sleep(for: .milliseconds(100))
        #expect(!index.events.contains("withdraw"), "the withdrawal overtook the offer: \(index.events)")
        index.letGo()
        try await reindex.value
        await withdrawal.value
        let offer = try #require(index.events.firstIndex(of: "offer"))
        let withdraw = try #require(index.events.firstIndex(of: "withdraw"))
        #expect(offer < withdraw, "\(index.events)")
        // Search is off, and what Spotlight is recorded to hold is the withdrawal.
        #expect(hub.preference.indexed == "off")

        // Another place, or another owner, is another cache.
        hub.configure(directory: cache, owner: VirtualMachineID())
        #expect(hub.store !== store)
        #expect(hub.writer !== first)
    }

    // MARK: The intent

    @available(iOS 27.0, *)
    @Test func anIconOfAnotherVirtualMachineOpensNothingAndNamesTheOneItBelongsTo() async throws {
        let work = VirtualMachineID()
        let games = VirtualMachineID()
        try configure(owner: work)
        let hub = AndroidAppsHub.shared
        hub.machineLookup = { $0 == games ? .named("Games") : .gone }
        let model = model()
        let suite = "andarium-identity-test-\(UUID().uuidString)"
        let defaults = try #require(UserDefaults(suiteName: suite))
        let machines = VirtualMachineSwitcher(
            store: VirtualMachineStore(root: directory()), choice: VirtualMachineChoice(defaults: defaults),
            inUse: nil, forget: { _ in true })
        model.machines = machines
        hub.attach(model)
        defer {
            hub.machineLookup = AndroidAppsHub.lookUpMachine
            defaults.removePersistentDomain(forName: suite)
        }

        let other = AndroidAppEntity(id: "\(games.rawValue):\(comet.id)", name: "Comet Hop")
        let error = await thrown { try await OpenAndroidAppIntent(target: other).perform() }
        #expect(error?.reason == .inMachine("Games"))
        // Nothing was asked of Android, started or handed to the model.
        #expect(model.androidApps.opening == nil && model.androidApps.open.pending == nil)
        // Home's card gets the app and the profile, by its identifier.
        #expect(machines.elsewhere == .init(app: "Comet Hop", id: games, profile: "Games"))

        // The ordinary virtual machine's icon, made before there were several, names the ordinary one.
        let old = AndroidAppEntity(id: comet.id, name: "Comet Hop")
        #expect(await thrown { try await OpenAndroidAppIntent(target: old).perform() }?.reason
            == .inMachine(VirtualMachineWords.defaultName))
        #expect(machines.elsewhere == .init(app: "Comet Hop", id: nil, profile: VirtualMachineWords.defaultName))

        // The virtual machine was deleted: there is nothing to choose, so no card.
        machines.elsewhere = nil
        let gone = AndroidAppEntity(id: "\(VirtualMachineID().rawValue):\(comet.id)", name: "Comet Hop")
        #expect(await thrown { try await OpenAndroidAppIntent(target: gone).perform() }?.reason == .machineRemoved)
        #expect(machines.elsewhere == nil)

        // An identifier that is none, or whose virtual machine cannot be looked up, keeps main's words.
        hub.machineLookup = { _ in .unknown }
        let unknown = AndroidAppEntity(id: "\(games.rawValue):\(comet.id)", name: "Comet Hop")
        #expect(await thrown { try await OpenAndroidAppIntent(target: unknown).perform() }?.reason == .notAnApp)
        let malformed = AndroidAppEntity(id: "nothing", name: "x")
        #expect(await thrown { try await OpenAndroidAppIntent(target: malformed).perform() }?.reason == .notAnApp)
        #expect(model.androidApps.opening == nil)
    }

    @available(iOS 27.0, *)
    @Test func theErrorsCarryTheNameAsTheLanguageWritesIt() {
        let named = AndroidAppRequestError(reason: .inMachine("Games"))
        #expect(String(localized: named.localizedStringResource).contains("Games"))
        #expect(String(localized: AndroidAppRequestError(reason: .machineRemoved).localizedStringResource)
            != String(localized: AndroidAppRequestError().localizedStringResource))
    }

    @available(iOS 27.0, *)
    private func thrown<Result>(_ body: () async throws -> Result) async -> AndroidAppRequestError? {
        do {
            _ = try await body()
            return nil
        } catch {
            return error as? AndroidAppRequestError
        }
    }

    // MARK: The cold query

    @Test func aHubThatNothingConfiguredReadsTheLaunchTheEntryReads() async {
        let cold = AndroidAppsHub()
        // The process under test is a test launch: the ordinary virtual machine and its cache.
        #expect(cold.owner == nil)
        #expect(cold.store.directory == AndroidAppsHub.defaultDirectory())
        let location = await Task.detached { AppEntry.hubLocation() }.value
        #expect(location.owner == nil && location.directory == AndroidAppsHub.defaultDirectory())
        // The same answer from the main thread.
        let main = AppEntry.hubLocation()
        #expect(main.owner == location.owner && main.directory == location.directory)
    }

    /// A query asks the hub on a thread of its own, and the launch is read on the
    /// main thread, which takes the hub's lock too: the hub holds none while it asks.
    @Test func theHubHoldsNoLockWhileItAsksWhereTheCacheIs() {
        let hub = AndroidAppsHub()
        let cache = directory()
        let answered = OSAllocatedUnfairLock(initialState: false)
        hub.locate = { [unowned hub] in
            let taken = DispatchSemaphore(value: 0)
            DispatchQueue.global(qos: .userInteractive).async {
                _ = hub.hostOffers
                taken.signal()
            }
            let came = taken.wait(timeout: .now() + 5) == .success
            answered.withLock { $0 = came }
            return AndroidAppsHub.Location(directory: cache, owner: nil)
        }
        #expect(hub.store.directory == cache)
        #expect(answered.withLock { $0 }, "another thread could not take the hub's lock")
    }
}

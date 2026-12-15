// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The profiles of the Simulator preview: they are folders of a temporary root
/// and the choice is a defaults database of its own, both made again at each
/// launch, so the screens show the real switcher on made-up data and nothing of
/// the person's. "-machines" states them ("," for the ordinary one alone), and
/// these screens open what is about them: "profiles" the Profiles sheet,
/// "profiles-many" with a long list for the one in use, "profiles-none" with no
/// snapshot anywhere, "profiles-take-refused" where none can be taken now,
/// "profiles-deleting" where a delete of another profile's snapshot never ends,
/// and "profiles-icon" Home after an icon of another profile's app.
@MainActor
enum MachinesPreview {
    static let suite = "andarium-machines-preview"

    /// Gives the model the profiles the launch states, and the snapshots of
    /// those not in use.
    static func apply(
        machines: String?, inUse: String?, next: String?, screen: String, to model: AppModel
    ) {
        model.machines = switcher(machines: machines, inUse: inUse, next: next)
        guard let switcher = model.machines else { return }
        let others = switcher.options.map(\.id).filter { $0 != switcher.inUse?.id }
        model.profiles.source = PreviewProfileSnapshots(
            screen == "profiles-none" ? [] : others, deletesEnd: screen != "profiles-deleting")
    }

    /// What a screen opens once Home is up.
    static func applyDeferred(screen: String, to model: AppModel) {
        switch screen {
        case "profiles", "profiles-many", "profiles-none", "profiles-take-refused", "profiles-deleting":
            model.sheet = .profiles
        case "profiles-icon":
            guard let switcher = model.machines,
                  let other = switcher.options.last(where: { $0.id != switcher.inUse?.id }) else { return }
            switcher.elsewhere = VirtualMachineSwitcher.Elsewhere(app: "Maps", id: other.id, profile: other.name)
        default:
            break
        }
    }

    /// nil where the launch states no virtual machines (nothing of them is drawn).
    static func switcher(machines: String?, inUse: String?, next: String?) -> VirtualMachineSwitcher? {
        guard let machines else { return nil }
        let root = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-machines-\(UUID().uuidString)", isDirectory: true)
            .appendingPathComponent("Guests", isDirectory: true)
        let store = VirtualMachineStore(root: root)
        let made = machines.split(separator: ",").compactMap { try? store.create(name: String($0)) }
        let defaults = UserDefaults(suiteName: suite) ?? .standard
        defaults.removePersistentDomain(forName: suite)
        let choice = VirtualMachineChoice(defaults: defaults)
        func machine(named name: String?) -> VirtualMachine? { made.first { $0.name == name } }
        if let next, next != "Default" { choice.choose(machine(named: next)?.id) }
        return VirtualMachineSwitcher(store: store, choice: choice, inUse: machine(named: inUse), forget: { _ in true })
    }
}

/// The snapshots of the profiles not in use, held in memory: the first of them
/// has two, the second five, so that its tree folds, and the rest none.
actor PreviewProfileSnapshots: ProfileSnapshots {
    private var listings: [VirtualMachineID?: SnapshotFolderListing] = [:]
    /// False keeps a delete under way, for a picture of it.
    private let deletesEnd: Bool

    @MainActor
    init(_ others: [VirtualMachineID?], deletesEnd: Bool = true) {
        self.deletesEnd = deletesEnd
        let items = PreviewSnapshotSeed.sample().items
        var listings: [VirtualMachineID?: SnapshotFolderListing] = [:]
        for (machine, count) in zip(others, [2, 5]) {
            listings[machine] = SnapshotFolderListing(items: Array(items.prefix(count)), hasUnfinishedRestore: false)
        }
        self.listings = listings
    }

    func listing(of machine: VirtualMachineID?) -> SnapshotFolderListing {
        listings[machine] ?? SnapshotFolderListing()
    }

    func delete(_ snapshot: SnapshotID, of machine: VirtualMachineID?) async {
        if !deletesEnd { try? await Task.sleep(for: .seconds(3600)) }
        listings[machine]?.items.removeAll { $0.id == snapshot }
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Observation

/// The snapshots of a virtual machine other than the one in use, in its own
/// folder: they are read, and deleted one at a time. Taking and restoring one
/// belong to the machine in use (`SnapshotsModel`).
protocol ProfileSnapshots: Sendable {
    /// nil is the ordinary virtual machine.
    func listing(of machine: VirtualMachineID?) async -> SnapshotFolderListing
    func delete(_ snapshot: SnapshotID, of machine: VirtualMachineID?) async throws
}

/// The folders on this device, read and written off the main actor.
struct FolderProfileSnapshots: ProfileSnapshots {
    /// Where a machine's guest is.
    let directory: @Sendable (VirtualMachineID?) -> URL

    func listing(of machine: VirtualMachineID?) async -> SnapshotFolderListing {
        let folder = SnapshotFolder(directory: directory(machine))
        return await Task.detached(priority: .userInitiated) { folder.listing() }.value
    }

    func delete(_ snapshot: SnapshotID, of machine: VirtualMachineID?) async throws {
        let folder = SnapshotFolder(directory: directory(machine))
        try await Task.detached(priority: .userInitiated) { try folder.delete(snapshot) }.value
    }
}

/// A profile in a list; nil is the ordinary one.
struct ProfileKey: Hashable {
    let id: VirtualMachineID?
}

/// A profile as the Profiles sheet draws it: its root, and its snapshots
/// below, newest first.
struct ProfileTree: Identifiable, Equatable {
    enum Standing: Equatable {
        case inUse
        /// The one the next start runs, while it is not the one in use.
        case chosen
        case other
    }

    let id: ProfileKey
    let name: String
    let standing: Standing
    /// nil before they are read.
    let snapshots: [SnapshotSummary]?

    var isInUse: Bool { standing == .inUse }

    /// The snapshots a tree shows: the one in use up to eight, and otherwise
    /// six; any other up to three, and otherwise one. An unfolded tree shows
    /// all of them.
    static func shown(of count: Int, inUse: Bool, unfolded: Bool) -> Int {
        let (most, folded) = inUse ? (8, 6) : (3, 1)
        return unfolded || count <= most ? count : folded
    }

    /// What the root says of the profile under its name: where it stands, and
    /// its snapshots once they are read. `total` is what the snapshots of the
    /// profile in use take, which is the only one measured.
    private func facts(total: SnapshotFigure?) -> [String] {
        var facts: [String] = []
        switch standing {
        case .inUse: facts.append(VirtualMachineWords.inUse)
        case .chosen: facts.append(VirtualMachineWords.chosenForNextStart)
        case .other: break
        }
        if let snapshots {
            facts.append(ProfileWords.snapshots(snapshots.count, total: isInUse ? total : nil))
        }
        return facts
    }

    /// The line under the root's name; empty while there is nothing to say.
    func line(total: SnapshotFigure?) -> String {
        let facts = facts(total: total)
        return facts.dropFirst().reduce(facts.first ?? "") { ProfileWords.joined($0, $1) }
    }

    /// The line under the root that says why it has no delete: only the profile
    /// chosen for the next start has one. The one in use says "In use" and
    /// carries its reason as the root's hint.
    var reason: String? {
        standing == .chosen ? ProfileWords.chosenCannotBeDeleted : nil
    }

    /// What VoiceOver reads for the root. It reads the reason too, as the
    /// root's hint does not.
    func spoken(total: SnapshotFigure?, locale: Locale = .current) -> String {
        ([name] + facts(total: total) + (reason.map { [$0] } ?? [])).joined(separator: VirtualMachineWords.joint(locale))
    }
}

/// What Home's Profiles row says.
struct ProfilesSummary {
    /// The one in use.
    let inUse: String
    /// Its snapshots, or nil before they are read.
    let snapshots: String?
    /// The choice for the next start, when it is another one.
    let next: String?
    let isReadable: Bool

    /// The line under the title; it holds its height while nothing is read.
    var line: String {
        snapshots.map { ProfileWords.joined(inUse, $0) } ?? "\u{00A0}"
    }

    /// The second line: a list that cannot be read says so rather than name
    /// a choice.
    var note: SystemRowNote? {
        guard isReadable else { return SystemRowNote(text: VirtualMachineWords.unreadable) }
        return next.map { SystemRowNote(text: VirtualMachineWords.nextStart($0), accented: true) }
    }

    /// What VoiceOver reads for the row.
    func spoken(locale: Locale = .current) -> String {
        let said = [ProfileWords.title] + (snapshots == nil ? [] : [line]) + (note.map { [$0.text] } ?? [])
        return said.joined(separator: VirtualMachineWords.joint(locale))
    }
}

/// What the actions of a profile's root offer, and what they say.
struct ProfileActions: Equatable {
    /// "Choose for next start".
    var use = false
    /// The virtual machine "Delete profile\u{2026}" asks about; nil offers none.
    var delete: VirtualMachine?
    var message: String?

    /// Whether there is anything to do: a root that offers nothing opens no
    /// dialog; the one in use says why as its hint, the one chosen in its line.
    var offersAnything: Bool { use || delete != nil }
}

/// A snapshot of a profile that is not in use.
struct OtherSnapshot: Equatable {
    let profile: ProfileKey
    let profileName: String
    let item: SnapshotSummary
}

/// The words of the Profiles sheet that are not the virtual machines' own
/// (`VirtualMachineWords`) or the snapshots' (`SnapshotWords`).
enum ProfileWords {
    static var title: String { String(localized: "Profiles") }
    static var manage: String { String(localized: "Manage profiles and snapshots") }
    static var eachHasItsOwn: String { String(localized: "Each profile has its own apps, accounts and files.") }
    static var noSnapshots: String { String(localized: "No snapshots") }
    static func showAll(_ count: Int) -> String { String(localized: "Show all \(count) snapshots") }
    static func otherSnapshots(of name: String) -> String {
        String(localized: "Snapshots of \u{201C}\(name)\u{201D} can be taken and restored when it is the profile in use.")
    }
    static func isElsewhere(app: String, profile: String) -> String {
        String(
            localized: "\u{201C}\(app)\u{201D} is in \u{201C}\(profile)\u{201D}",
            comment: "The title of a card on Home: the first argument is an app's name, the second a profile's.")
    }
    static func chooseThenReopen(_ name: String) -> String {
        String(localized: "Choose \u{201C}\(name)\u{201D} for the next start, then close and reopen Andarium.")
    }
    static func choose(_ name: String) -> String { String(localized: "Choose \u{201C}\(name)\u{201D}") }
    static var chooseForNextStart: String {
        String(localized: "Choose for next start", comment: "The action that chooses this profile for the next start.")
    }
    static var deleteProfile: String { String(localized: "Delete profile\u{2026}") }
    static var inUseStays: String { String(localized: "The profile in use can\u{2019}t be deleted.") }
    /// Under the root of the profile chosen for the next start, which has no
    /// action: the choice is taken back first, by choosing another.
    static var chosenCannotBeDeleted: String {
        String(localized: "Can\u{2019}t be deleted while chosen. Choose another profile first.")
    }
    /// The text of the card of an icon whose profile is chosen already, under
    /// the title that names the app and the profile (`isElsewhere`). The card
    /// has no button then, so it says what is left: to reopen.
    static var alreadyChosen: String {
        String(localized: "Already chosen for the next start. Close and reopen Andarium.")
    }
    /// The question before a snapshot of another profile is deleted: the
    /// snapshot's name (or its date where it has none), then the profile's.
    static func deleteSnapshot(_ item: SnapshotSummary, from profile: String) -> String {
        String(
            localized: "Delete \u{201C}\(SnapshotWords.title(of: item))\u{201D} from \u{201C}\(profile)\u{201D}?",
            comment: "The first argument is a snapshot's name, or the date it was taken where it has none; the second is the name of the profile it is in.")
    }
    static var deleting: String {
        String(localized: "Deleting", comment: "A row whose profile is being deleted, as VoiceOver reads it.")
    }

    /// "No snapshots", "5 snapshots", or "5 snapshots \u{00B7} 1.24 GiB".
    static func snapshots(_ count: Int, total: SnapshotFigure?) -> String {
        count == 0 ? noSnapshots : SnapshotWords.homeSubtitle(count: count, total: total)
    }

    /// Two parts of one line. The dot stays with the part before it, as in
    /// `Resolution.joined`, so that a line never starts with it; Chinese and
    /// Japanese break between any two characters and keep the plain space
    /// (`WhatsNewRibbon.separator`).
    static func joined(_ first: String, _ second: String, language: String = WhatsNewRibbon.appLanguage) -> String {
        [first, second].joined(separator: WhatsNewRibbon.separator(inLanguage: language))
    }
}

/// What the Profiles sheet shows beyond the choice of profiles
/// (`VirtualMachineSwitcher`) and the snapshots of the one in use
/// (`SnapshotsModel`): the snapshots of the others and which trees are
/// unfolded.
@MainActor @Observable
final class ProfilesModel {
    @ObservationIgnored weak var app: AppModel?
    @ObservationIgnored var source: (any ProfileSnapshots)?

    /// The root whose actions are up.
    var actions: ProfileKey?
    /// The snapshot of another profile whose actions are up, and the one its
    /// delete asks about.
    var picked: OtherSnapshot?
    var deleteTarget: OtherSnapshot?
    /// The snapshot whose delete is under way: its row waits, and nothing else
    /// of its profile is deleted meanwhile.
    private(set) var deletingSnapshot: OtherSnapshot?

    /// The snapshots of the profiles not in use, as last read.
    private(set) var others: [ProfileKey: SnapshotFolderListing] = [:]
    /// Trees that show all their snapshots, while the sheet is open.
    private(set) var unfolded: Set<ProfileKey> = []

    /// The trees: the profile in use first, then the others in the order of
    /// the choices. One being deleted has no tree. Where the list of profiles
    /// could not be read, only the one in use is known.
    var trees: [ProfileTree] {
        guard let app, let switcher = app.machines else { return [] }
        let inUse = switcher.inUse?.id
        let mine = ProfileTree(
            id: ProfileKey(id: inUse), name: switcher.inUseName, standing: .inUse,
            snapshots: app.snapshots.listing?.items)
        guard switcher.isReadable else { return [mine] }
        let others = switcher.options.filter { $0.id != inUse && ($0.id == nil || $0.id != switcher.deleting?.id) }
        return [mine] + others.map { option in
            let key = ProfileKey(id: option.id)
            return ProfileTree(
                id: key, name: option.name, standing: option.isChosen ? .chosen : .other,
                snapshots: self.others[key]?.items)
        }
    }

    /// Reads the snapshots of every profile not in use.
    func load() async {
        guard let switcher = app?.machines, let source, switcher.isReadable else { return }
        for option in switcher.options where option.id != switcher.inUse?.id {
            others[ProfileKey(id: option.id)] = await source.listing(of: option.id)
        }
    }

    /// What the actions of `tree`'s root offer. The ordinary virtual machine
    /// is never deleted, and no delete starts while another runs.
    func actions(for tree: ProfileTree) -> ProfileActions {
        guard let switcher = app?.machines else { return ProfileActions() }
        switch tree.standing {
        case .inUse:
            // Choosing the one in use takes a pending choice back.
            return ProfileActions(use: switcher.isChangePending, message: ProfileWords.inUseStays)
        case .chosen:
            // Its root says why itself (`ProfileTree.reason`).
            return ProfileActions()
        case .other:
            let busy = switcher.isDeleting || deletingSnapshot?.profile == tree.id
            return ProfileActions(use: true, delete: busy ? nil : switcher.machines.first { $0.id == tree.id.id })
        }
    }

    /// Whether a snapshot of another profile can be deleted now: not while a
    /// profile is being deleted or a snapshot is, and not while its folder has
    /// a restore that did not finish.
    func canDeleteSnapshot(of key: ProfileKey) -> Bool {
        guard let switcher = app?.machines, !switcher.isDeleting, deletingSnapshot == nil, let listing = others[key]
        else { return false }
        return !listing.hasUnfinishedRestore
    }

    /// The confirmed delete of a snapshot of another profile, then its folder
    /// is read again. The snapshot is `deletingSnapshot` until then.
    func delete(_ target: OtherSnapshot) async {
        guard let app, let source, canDeleteSnapshot(of: target.profile) else { return }
        deletingSnapshot = target
        defer { deletingSnapshot = nil }
        do {
            try await source.delete(target.item.id, of: target.profile.id)
        } catch {
            app.snapshots.tellDeleteFailure(error, of: target.item)
        }
        others[target.profile] = await source.listing(of: target.profile.id)
        app.machines?.storageChanged()
    }

    func unfold(_ key: ProfileKey) {
        unfolded.insert(key)
    }

    /// The sheet closed: the trees fold again and nothing is asked.
    func closed() {
        unfolded = []
        actions = nil
        picked = nil
        deleteTarget = nil
    }
}

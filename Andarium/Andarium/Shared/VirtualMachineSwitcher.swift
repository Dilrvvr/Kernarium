// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Observation

/// The words of Home's Virtual machines section and of its dialogs.
nonisolated enum VirtualMachineWords {
    /// The ordinary virtual machine, the one Andarium always had.
    static var defaultName: String {
        String(localized: "Default", comment: "The name of the virtual machine Andarium always had, which is there before any other is made.")
    }
    static var inUse: String {
        String(localized: "In use", comment: "Under the name of the virtual machine this session runs; also under the one in the Delete menu that cannot be deleted for it.")
    }
    static func nextStart(_ name: String) -> String {
        String(localized: "Next start: \(name)", comment: "A line under the name of the virtual machine in use, once the person has chosen another for the next start: the argument is the name of that one.")
    }
    static var chosenForNextStart: String {
        String(localized: "Chosen for next start", comment: "The state of the profile that the next start runs, under its name in the Profiles sheet.")
    }
    static func reopen(to name: String) -> String { String(localized: "Close and reopen Andarium to start “\(name)”.") }
    static func alertMessage(next: String, inUse: String) -> String {
        String(
            localized: "“\(next)” starts the next time Andarium opens. Until then, Andarium keeps using “\(inUse)”.",
            comment: "Both arguments are names of virtual machines, as the person gave them: first the one chosen for the next start, then the one in use now.")
    }
    static var exists: String { String(localized: "A profile with that name already exists.") }
    /// The message of the name dialog (a message cannot change while the dialog is up), and the
    /// reason a name that is too long is refused.
    static var tooLong: String { String(localized: "A name can have up to 24 characters.") }
    static var unreadable: String { String(localized: "The list of profiles could not be read.") }

    /// What VoiceOver reads for the row: the name, that it is in use, and the
    /// choice for the next start when it is another.
    static func spoken(inUse: String, next: String?, locale: Locale = .current) -> String {
        ([inUse, Self.inUse] + (next.map { [nextStart($0)] } ?? [])).joined(separator: joint(locale))
    }

    /// What separates the parts VoiceOver reads of one element.
    static func joint(_ locale: Locale = .current) -> String {
        switch locale.language.languageCode?.identifier {
        case "ja", "zh": "\u{3001}"
        case "ar": "\u{060C} "
        default: ", "
        }
    }

    /// What a failed step says besides its title: the reason where there is one of ours, and
    /// nothing otherwise. The system's own sentence is never shown: it names the folder and
    /// the identifier of the virtual machine, which no person has seen. A name never appears in it.
    static func message(for error: any Error) -> String {
        switch error as? VirtualMachineError {
        case .unreadable: unreadable
        case .refused(.exists): exists
        case .refused(.tooLong): tooLong
        default: ""
        }
    }
}

/// The virtual machines of this install as Home shows them: which one this
/// process runs, which one the next start runs, and the steps that make,
/// delete and choose. One process runs one virtual machine for its whole life;
/// choosing another is stored and takes effect when Andarium is opened again.
///
/// The dialogs' state lives here, not in the section's view: the layout of
/// Home changes while the keyboard is up, which recreates the section but not
/// the model.
@MainActor @Observable
final class VirtualMachineSwitcher {
    /// What the alert after choosing says.
    struct Choice: Equatable {
        let next: String
        let inUse: String
    }

    struct Failure: Equatable {
        let title: String
        /// Empty where the title says all there is to say.
        let message: String
    }

    /// An app of another virtual machine whose icon was opened.
    struct Elsewhere: Equatable {
        let app: String
        /// nil is the ordinary virtual machine.
        let id: VirtualMachineID?
        let profile: String
    }

    /// One row of the menu of choices.
    struct Option: Identifiable, Equatable {
        /// nil is the ordinary virtual machine.
        let id: VirtualMachineID?
        let name: String
        let isChosen: Bool
        var key: String { id?.rawValue ?? "" }
    }

    @ObservationIgnored private let store: VirtualMachineStore
    @ObservationIgnored private let choice: VirtualMachineChoice
    @ObservationIgnored private let forget: @Sendable (VirtualMachineID) -> Bool
    /// What a delete changed outside of this: the free space.
    @ObservationIgnored var storageChanged: @MainActor () -> Void = {}

    /// The virtual machine this process runs; nil is the ordinary one.
    let inUse: VirtualMachine?

    private(set) var machines: [VirtualMachine] = []
    /// False where the folder of virtual machines could not be read: nothing
    /// is offered, as it is not known what is there.
    private(set) var isReadable = true
    /// The virtual machine the next start runs; nil is the ordinary one.
    private(set) var chosenID: VirtualMachineID?
    /// A delete is under way: one the person confirmed, or one an earlier
    /// process left half done that this start is finishing.
    private(set) var isDeleting = false
    /// The one the person confirmed, while it is being removed.
    private(set) var deleting: VirtualMachine?
    /// The recovery this start began (`finishPendingDeletes`); a test waits for it.
    @ObservationIgnored private(set) var recovery: Task<Void, Never>?

    /// What Home's card about such an icon says, until it is closed.
    var elsewhere: Elsewhere?
    var creating = false
    /// What the name field holds. A character no field shows is dropped; a name
    /// that is too long stays as typed, which turns Create off, as a field that
    /// cuts its text does not show the cut.
    var draft = "" {
        didSet {
            let stripped = VirtualMachineName.stripped(draft)
            if stripped != draft { draft = stripped }
        }
    }
    /// The one last made, which the Profiles sheet scrolls to.
    private(set) var lastMade: VirtualMachineID?
    var pendingDelete: VirtualMachine?
    var choiceAlert: Choice?
    var failure: Failure?

    init(
        store: VirtualMachineStore, choice: VirtualMachineChoice, inUse: VirtualMachine?,
        forget: @escaping @Sendable (VirtualMachineID) -> Bool
    ) {
        self.store = store
        self.choice = choice
        self.inUse = inUse
        self.forget = forget
        chosenID = choice.next
        refresh()
    }

    // MARK: Reading

    var inUseName: String { inUse?.name ?? VirtualMachineWords.defaultName }
    var nextName: String { name(of: chosenID) }
    /// The choice for the next start is not the virtual machine in use.
    var isChangePending: Bool { chosenID != inUse?.id }

    func name(of id: VirtualMachineID?) -> String {
        guard let id else { return VirtualMachineWords.defaultName }
        return machines.first { $0.id == id }?.name ?? VirtualMachineWords.defaultName
    }

    /// Every virtual machine, the ordinary one first, with the one chosen marked.
    var options: [Option] {
        [Option(id: nil, name: VirtualMachineWords.defaultName, isChosen: chosenID == nil)]
            + machines.map { Option(id: $0.id, name: $0.name, isChosen: chosenID == $0.id) }
    }

    /// What VoiceOver reads for the row.
    var spoken: String {
        VirtualMachineWords.spoken(inUse: inUseName, next: isChangePending ? nextName : nil)
    }

    /// Reads the folder again. A choice whose virtual machine is gone is
    /// removed, as a start would remove it, so that every surface agrees.
    func refresh() {
        do {
            machines = try store.list()
            isReadable = true
            if let id = elsewhere?.id, !machines.contains(where: { $0.id == id }) { elsewhere = nil }
            if let chosenID, !machines.contains(where: { $0.id == chosenID }) {
                choice.choose(nil)
                self.chosenID = nil
            }
        } catch {
            machines = []
            isReadable = false
        }
    }

    /// The names a new one may not take: the ordinary one's, in English and in
    /// the language shown, and those of the others.
    private var reservedNames: [String] { [VirtualMachineWords.defaultName, "Default"] }

    // MARK: Making

    func beginCreate() {
        guard isReadable else { return }
        creating = true
    }

    func cancelCreate() {
        creating = false
        draft = ""
    }

    /// Drops the questions that wait to be shown (the name of a new profile,
    /// the confirmation of a delete, the note after a choice), for the sheet
    /// that held them is gone. What was typed stays for the next time.
    func endQuestions() {
        creating = false
        pendingDelete = nil
        choiceAlert = nil
    }

    private var draftCheck: VirtualMachineName.Refusal? {
        VirtualMachineName.refusal(draft, among: reservedNames + machines.map(\.name))
    }

    /// Why the name typed so far cannot be used, said as it is typed; nothing
    /// is said of a name not yet typed.
    var draftRefusal: String? {
        switch draftCheck {
        case .exists: VirtualMachineWords.exists
        case .tooLong: VirtualMachineWords.tooLong
        case .empty, .unusable, nil: nil
        }
    }

    /// The name typed so far is too long, in characters or in bytes: the counter
    /// of characters alone would not say it.
    var isDraftTooLong: Bool { draftCheck == .tooLong }

    /// Whether Create is on. The store checks the name again, and a Create it
    /// refuses says so in an alert and keeps the name.
    var canCreate: Bool {
        isReadable && draftCheck == nil
    }

    func create() {
        guard canCreate else { return }
        creating = false
        do {
            let machine = try store.create(name: draft, reserved: reservedNames)
            draft = ""
            refresh()
            didCreate(machine)
        } catch {
            // The name stays in the field for the next try.
            failure = Failure(
                title: String(localized: "The profile could not be created"),
                message: VirtualMachineWords.message(for: error))
            refresh()
        }
    }

    /// The step after Create: the new one is chosen for the next start, as a
    /// person's choice is. Nothing starts or changes in this process.
    private func didCreate(_ machine: VirtualMachine) {
        choose(machine.id)
        lastMade = machine.id
    }

    // MARK: Choosing

    /// Stores the choice for the next start. Choosing the one in use takes the
    /// choice back; choosing another says to close and reopen Andarium.
    func choose(_ id: VirtualMachineID?) {
        guard id != chosenID else { return }
        if let id, store.machine(id) == nil {
            refresh()
            return
        }
        choice.choose(id)
        chosenID = id
        if isChangePending {
            choiceAlert = Choice(next: name(of: id), inUse: inUseName)
        }
    }

    // MARK: Deleting

    /// Finishes the deletes an earlier process left half done, off the main
    /// actor: they remove whole disks and snapshots. The free space is read
    /// again once they end, as it is after a delete the person made, and a
    /// step that still fails is told without a name and tried again at the
    /// next start. Delete is off while it runs.
    func finishPendingDeletes() {
        guard !isDeleting else { return }
        isDeleting = true
        let store = store
        let forget = forget
        recovery = Task {
            let outcome = await Task.detached(priority: .utility) { store.finishPendingDeletes(forget: forget) }.value
            isDeleting = false
            if outcome.unfinished > 0 {
                print("Andarium: \(outcome.unfinished) deleted virtual machine(s) still wait to be removed")
            }
            if outcome.finished + outcome.unfinished > 0 { storageChanged() }
        }
    }

    /// Why a virtual machine cannot be deleted now: it is the one in use, or
    /// the one chosen for the next start. nil where it can.
    func deleteBlock(_ machine: VirtualMachine) -> String? {
        if machine.id == inUse?.id { return VirtualMachineWords.inUse }
        if machine.id == chosenID { return VirtualMachineWords.chosenForNextStart }
        return nil
    }

    func requestDelete(_ machine: VirtualMachine) {
        guard deleteBlock(machine) == nil, !isDeleting else { return }
        pendingDelete = machine
    }

    func confirmDelete() {
        guard let machine = pendingDelete, deleteBlock(machine) == nil, !isDeleting else {
            pendingDelete = nil
            return
        }
        pendingDelete = nil
        isDeleting = true
        deleting = machine
        let store = store
        let forget = forget
        let inUse = inUse?.id
        let chosen = chosenID
        Task {
            let result = await Task.detached(priority: .userInitiated) {
                Result { try store.delete(machine.id, inUse: inUse, chosenForNextStart: chosen, forget: forget) }
            }.value
            switch result {
            case .success(.finished):
                break
            case .success(.unfinished):
                // The virtual machine is gone from every list; what is left is
                // removed at a later start. No name is written.
                print("Andarium: the deletion of a virtual machine is not finished; the next start finishes it")
            case let .failure(error):
                failure = Failure(
                    title: String(localized: "The profile could not be deleted"),
                    message: VirtualMachineWords.message(for: error))
            }
            refresh()
            isDeleting = false
            deleting = nil
            storageChanged()
        }
    }
}

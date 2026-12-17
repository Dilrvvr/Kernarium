// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import Testing
@testable import Andarium

/// The virtual machines of Home as the model plays them: which one is in use
/// and which is chosen for the next start, what choosing says, what cannot be
/// deleted and why, the name field, and the words VoiceOver reads. Each test
/// has a folder and a defaults database of its own.
@Suite(.serialized)
@MainActor
final class VirtualMachineSwitcherTests {
    private let root: URL
    private let suite = "andarium-machines-test-\(UUID().uuidString)"
    private let defaults: UserDefaults
    let forgotten = ForgetRecord()

    init() throws {
        root = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
            .appendingPathComponent("andarium-machines-test-\(UUID().uuidString)", isDirectory: true)
        defaults = try #require(UserDefaults(suiteName: suite))
    }

    deinit {
        try? FileManager.default.removeItem(at: root)
        defaults.removePersistentDomain(forName: suite)
    }

    /// What `forget` was asked, in order; a test sets whether it says it all went.
    final class ForgetRecord: @unchecked Sendable {
        private let lock = NSLock()
        private var asked: [VirtualMachineID] = []
        var succeeds = true

        var ids: [VirtualMachineID] { lock.withLock { asked } }

        func callAsFunction(_ id: VirtualMachineID) -> Bool {
            lock.withLock { asked.append(id) }
            return succeeds
        }
    }

    private var store: VirtualMachineStore { VirtualMachineStore(root: root.appendingPathComponent("Guests")) }

    private func switcher(
        inUse: VirtualMachine? = nil, store override: VirtualMachineStore? = nil
    ) -> VirtualMachineSwitcher {
        let record = forgotten
        return VirtualMachineSwitcher(
            store: override ?? store, choice: VirtualMachineChoice(defaults: defaults), inUse: inUse,
            forget: { record($0) })
    }

    private func make(_ names: String...) throws -> [VirtualMachine] {
        try names.map { try store.create(name: $0) }
    }

    private var storedChoice: String? { defaults.string(forKey: VirtualMachineChoice.key) }

    // MARK: Which one

    @Test func theOrdinaryVirtualMachineInUseHasNoChoicePending() throws {
        _ = try make("Work")
        let machines = switcher()
        #expect(machines.inUse == nil)
        #expect(machines.inUseName == VirtualMachineWords.defaultName)
        #expect(!machines.isChangePending)
        #expect(machines.options.map(\.name) == [VirtualMachineWords.defaultName, "Work"])
        #expect(machines.options.map(\.isChosen) == [true, false])
        #expect(storedChoice == nil)
        // Reading and showing it stores nothing: an install with one virtual machine has no key.
        machines.refresh()
        #expect(storedChoice == nil)
    }

    @Test func choosingAnotherStoresTheChoiceAndTellsTheTwoNamesToReopen() throws {
        let work = try make("Work")[0]
        let machines = switcher()
        machines.choose(work.id)
        #expect(storedChoice == work.id.rawValue)
        #expect(machines.isChangePending)
        #expect(machines.nextName == "Work")
        #expect(machines.inUseName == VirtualMachineWords.defaultName)
        #expect(machines.choiceAlert == VirtualMachineSwitcher.Choice(next: "Work", inUse: VirtualMachineWords.defaultName))
        #expect(machines.options.map(\.isChosen) == [false, true])
        // The process keeps what it started with: nothing it holds changed.
        #expect(machines.inUse == nil)
        // What the alert says, as the words put it together.
        let words = VirtualMachineWords.alertMessage(next: "Work", inUse: VirtualMachineWords.defaultName)
        #expect(words.contains("Work") && words.contains(VirtualMachineWords.defaultName))
        #expect(VirtualMachineWords.reopen(to: "Work").contains("Work"))
    }

    @Test func choosingTheOneInUseTakesTheChoiceBackAndSaysNothing() throws {
        let work = try make("Work")[0]
        let machines = switcher()
        machines.choose(work.id)
        machines.choiceAlert = nil
        machines.choose(nil)
        #expect(storedChoice == nil)
        #expect(!machines.isChangePending)
        #expect(machines.choiceAlert == nil)
        #expect(machines.options.map(\.isChosen) == [true, false])
    }

    @Test func aVirtualMachineInUseCanBeLeftForTheOrdinaryOneAndForAnother() throws {
        let made = try make("Work", "Games")
        let work = made[0]
        let games = made[1]
        let machines = switcher(inUse: work)
        #expect(machines.inUseName == "Work")
        #expect(machines.chosenID == nil, "nothing stored is the ordinary one")
        // Nothing is stored, and the next start is the ordinary one, which is not the one in use.
        #expect(machines.isChangePending && machines.nextName == VirtualMachineWords.defaultName)
        machines.choose(games.id)
        #expect(storedChoice == games.id.rawValue)
        #expect(machines.choiceAlert == VirtualMachineSwitcher.Choice(next: "Games", inUse: "Work"))
        machines.choiceAlert = nil
        machines.choose(work.id)
        // The one in use is chosen again: the next start is what this one is.
        #expect(storedChoice == work.id.rawValue)
        #expect(machines.chosenID == work.id)
        #expect(!machines.isChangePending)
        #expect(machines.choiceAlert == nil)
    }

    @Test func aChoiceOfAVirtualMachineThatIsGoneIsRefusedAndStoresNothing() throws {
        let work = try make("Work")[0]
        let machines = switcher()
        try FileManager.default.removeItem(at: work.directory)
        machines.choose(work.id)
        #expect(storedChoice == nil)
        #expect(machines.choiceAlert == nil)
        #expect(!machines.isChangePending)
        #expect(machines.options.map(\.name) == [VirtualMachineWords.defaultName], "the list was read again")
    }

    @Test func aChoiceWhoseVirtualMachineIsGoneIsRemovedWhenTheListIsRead() throws {
        let work = try make("Work")[0]
        defaults.set(work.id.rawValue, forKey: VirtualMachineChoice.key)
        let machines = switcher()
        #expect(machines.chosenID == work.id)
        try FileManager.default.removeItem(at: work.directory)
        machines.refresh()
        #expect(machines.chosenID == nil)
        #expect(storedChoice == nil)
    }

    @Test func theRowIsReadAsItsWordsSayItWithTheChoiceWhenItIsAnother() throws {
        let made = try make("Work", "Games")
        let machines = switcher(inUse: made[0])
        machines.choose(made[1].id)
        let spoken = machines.spoken
        #expect(spoken.contains("Work") && spoken.contains(VirtualMachineWords.inUse) && spoken.contains("Games"))
        #expect(spoken.contains(VirtualMachineWords.nextStart("Games")))
        // With no other chosen, the choice is not read.
        machines.choose(made[0].id)
        #expect(!machines.spoken.contains("Games"))
        // The joint is the language's.
        #expect(VirtualMachineWords.spoken(inUse: "Work", next: "Games", locale: Locale(identifier: "en"))
            .hasPrefix("Work, "))
        for language in ["ja", "zh-Hans", "zh-Hant"] {
            #expect(VirtualMachineWords.spoken(inUse: "仕事", next: "ゲーム", locale: Locale(identifier: language))
                .hasPrefix("仕事\u{3001}"), "\(language)")
        }
        #expect(
            VirtualMachineWords.spoken(inUse: "Work", next: "Games", locale: Locale(identifier: "ar"))
                .hasPrefix("Work\u{060C} "))
    }

    // MARK: Delete

    @Test func theOneInUseAndTheOneChosenCannotBeDeletedAndTheRowsSayWhy() throws {
        let made = try make("Work", "Games", "Music")
        let machines = switcher(inUse: made[0])
        machines.choose(made[1].id)
        machines.choiceAlert = nil
        #expect(machines.deleteBlock(made[0]) == VirtualMachineWords.inUse)
        #expect(machines.deleteBlock(made[1]) == VirtualMachineWords.chosenForNextStart)
        #expect(machines.deleteBlock(made[2]) == nil)
        machines.requestDelete(made[0])
        machines.requestDelete(made[1])
        #expect(machines.pendingDelete == nil)
        machines.requestDelete(made[2])
        #expect(machines.pendingDelete == made[2])
        // Taking the choice back frees the one chosen for another to be deleted.
        machines.pendingDelete = nil
        machines.choose(made[0].id)
        #expect(machines.deleteBlock(made[1]) == nil)
        // The ordinary one has no delete at all: it is not among the machines.
        #expect(machines.machines.map(\.name).sorted() == ["Games", "Music", "Work"])
    }

    @Test func aDeleteRemovesTheFolderForgetsTheIdentityAndReadsTheFreeSpace() async throws {
        let made = try make("Work", "Games")
        let machines = switcher(inUse: made[0])
        let space = Counter()
        machines.storageChanged = { space.add() }
        machines.requestDelete(made[1])
        machines.confirmDelete()
        #expect(machines.pendingDelete == nil && machines.isDeleting)
        #expect(await eventually { !machines.isDeleting })
        #expect(machines.machines.map(\.name) == ["Work"])
        #expect(!FileManager.default.fileExists(atPath: made[1].directory.path))
        #expect(forgotten.ids == [made[1].id])
        #expect(space.value == 1)
        #expect(machines.failure == nil)
        // The one in use is as it was.
        #expect(FileManager.default.fileExists(atPath: made[0].directory.path))
    }

    @Test func aDeleteThatFailsShowsAnAlertAndKeepsTheVirtualMachine() async throws {
        let failing = FailingDisk(failing: ["move"])
        let guests = VirtualMachineStore(root: root.appendingPathComponent("Guests"), disk: failing)
        let made = try guests.create(name: "Games")
        let machines = switcher(store: guests)
        machines.requestDelete(made)
        machines.confirmDelete()
        #expect(await eventually { !machines.isDeleting })
        let failure = try #require(machines.failure)
        #expect(failure.title == String(localized: "The profile could not be deleted"))
        // The title says it: the system's sentence names the folder and an identifier no person has seen.
        #expect(failure.message.isEmpty, "\(failure.message)")
        #expect(machines.machines.map(\.name) == ["Games"])
        #expect(forgotten.ids.isEmpty)
    }

    @Test func aCreateThatFailsShowsTheTitleAloneNotTheSystemsSentence() throws {
        for step in ["makeDirectory", "write"] {
            let guests = VirtualMachineStore(root: root.appendingPathComponent("Guests-\(step)"), disk: FailingDisk(failing: [step]))
            let machines = switcher(store: guests)
            machines.beginCreate()
            machines.draft = "Games"
            machines.create()
            let failure = try #require(machines.failure, Comment(rawValue: step))
            #expect(failure.title == String(localized: "The profile could not be created"), Comment(rawValue: step))
            #expect(failure.message.isEmpty, Comment(rawValue: "\(step): \(failure.message)"))
        }
    }

    @Test func theWordsOfAFailureAreOursOrNone() {
        #expect(VirtualMachineWords.message(for: VirtualMachineError.unreadable) == VirtualMachineWords.unreadable)
        #expect(VirtualMachineWords.message(for: VirtualMachineError.refused(.exists)) == VirtualMachineWords.exists)
        #expect(VirtualMachineWords.message(for: VirtualMachineError.refused(.tooLong)) == VirtualMachineWords.tooLong)
        let raw = "\u{201C}e97c3ce1\u{201D} couldn\u{2019}t be moved because you don\u{2019}t have permission to access \u{201C}Guests\u{201D}."
        #expect(VirtualMachineWords.message(for: VirtualMachineError.failed(raw)).isEmpty)
        #expect(VirtualMachineWords.message(for: VirtualMachineError.notFound).isEmpty)
        #expect(VirtualMachineWords.message(for: NSError(domain: NSCocoaErrorDomain, code: 513)).isEmpty)
    }

    @Test func aDeleteThatCannotFinishIsGoneFromTheListAndAsksNoAlert() async throws {
        let made = try make("Games")[0]
        forgotten.succeeds = false
        let machines = switcher()
        machines.requestDelete(made)
        machines.confirmDelete()
        #expect(await eventually { !machines.isDeleting })
        #expect(machines.machines.isEmpty && machines.failure == nil)
        // The next start finishes it, and the key is asked for again.
        forgotten.succeeds = true
        #expect(store.finishPendingDeletes { self.forgotten($0) } == (1, 0))
        #expect(forgotten.ids == [made.id, made.id])
    }

    // MARK: Make

    @Test func createIsOffForAnEmptyOrTooLongNameAndTheFieldDropsWhatNoFieldShows() throws {
        _ = try make("Work")
        let machines = switcher()
        machines.beginCreate()
        #expect(machines.creating && !machines.canCreate)
        machines.draft = "   "
        #expect(!machines.canCreate, "an empty name is nothing to create")
        // A name that is too long stays as typed (the field shows it), turns Create off and is not cut.
        machines.draft = String(repeating: "n", count: VirtualMachineName.maximumLength)
        #expect(machines.canCreate)
        machines.draft = String(repeating: "n", count: VirtualMachineName.maximumLength + 1)
        #expect(machines.draft.count == VirtualMachineName.maximumLength + 1)
        #expect(!machines.canCreate)
        machines.draft = "a\nb"
        #expect(machines.draft == "ab")
        machines.draft = "工作"
        #expect(machines.canCreate)
    }

    @Test func aTakenOrReservedNameTurnsCreateOffAndSaysWhyAsItIsTyped() throws {
        _ = try make("Work")
        let machines = switcher()
        machines.beginCreate()
        for taken in ["work", "WORK", " Work ", "Default", "default", VirtualMachineWords.defaultName.uppercased()] {
            machines.draft = taken
            #expect(!machines.canCreate && machines.draftRefusal == VirtualMachineWords.exists, "\(taken)")
            machines.create()
            #expect(machines.creating && machines.draft == taken && machines.failure == nil, "\(taken)")
        }
        // Nothing is said of a name not yet typed.
        machines.draft = " "
        #expect(!machines.canCreate && machines.draftRefusal == nil)
        machines.draft = String(repeating: "n", count: VirtualMachineName.maximumLength + 1)
        #expect(!machines.canCreate && machines.draftRefusal == VirtualMachineWords.tooLong)
        machines.draft = "Games"
        #expect(machines.canCreate && machines.draftRefusal == nil)
        #expect(machines.machines.map(\.name) == ["Work"])
    }

    @Test func aNameTakenSinceTheListWasReadIsRefusedByTheStoreAndStaysInTheField() throws {
        let machines = switcher()
        _ = try make("Work")
        machines.beginCreate()
        machines.draft = "work"
        #expect(machines.canCreate)
        machines.create()
        let failure = try #require(machines.failure)
        #expect(failure.title == String(localized: "The profile could not be created"))
        #expect(failure.message == VirtualMachineWords.exists)
        #expect(!machines.creating && machines.draft == "work", "the name was thrown away")
        #expect(machines.machines.map(\.name) == ["Work"] && machines.choiceAlert == nil)
    }

    @Test func aCreateMakesTheVirtualMachineAndAFailedOneKeepsTheNameInTheField() throws {
        let machines = switcher()
        machines.beginCreate()
        machines.draft = "  Games  "
        machines.create()
        #expect(!machines.creating && machines.draft.isEmpty && machines.failure == nil)
        #expect(machines.machines.map(\.name) == ["Games"])
        machines.choiceAlert = nil

        let blocker = root.appendingPathComponent("Guests")
        try FileManager.default.removeItem(at: blocker)
        try Data("x".utf8).write(to: blocker)
        machines.refresh()
        #expect(!machines.isReadable && machines.machines.isEmpty)
        machines.beginCreate()
        #expect(!machines.creating, "nothing is offered where the list cannot be read")
        machines.draft = "Music"
        machines.create()
        #expect(machines.draft == "Music" && machines.failure == nil, "create is off, not failed")
        #expect(!machines.canCreate)
    }

    @Test func aCreateChoosesTheNewOneForTheNextStartAndAsksToReopenOnce() throws {
        let machines = switcher()
        machines.beginCreate()
        machines.draft = "Games"
        machines.create()
        let made = try #require(machines.machines.first)
        #expect(storedChoice == made.id.rawValue)
        #expect(machines.isChangePending && machines.nextName == "Games" && machines.lastMade == made.id)
        // Nothing starts or changes in this process.
        #expect(machines.inUse == nil)
        let alert = try #require(machines.choiceAlert)
        #expect(alert == VirtualMachineSwitcher.Choice(next: "Games", inUse: VirtualMachineWords.defaultName))
        machines.choiceAlert = nil
        machines.refresh()
        #expect(machines.choiceAlert == nil, "the alert came back")
    }

    @Test func aCreateWhileAnotherChoiceIsPendingReplacesThatChoice() throws {
        let work = try make("Work")[0]
        let machines = switcher()
        machines.choose(work.id)
        machines.choiceAlert = nil
        machines.beginCreate()
        machines.draft = "Games"
        machines.create()
        let made = try #require(machines.machines.first { $0.name == "Games" })
        #expect(storedChoice == made.id.rawValue)
        #expect(machines.choiceAlert?.next == "Games")
        #expect(machines.options.filter(\.isChosen).map(\.name) == ["Games"])
    }

    @Test func aCreateThatFailsChoosesNothing() throws {
        let work = try make("Work")[0]
        let failing = VirtualMachineStore(root: store.root, disk: FailingDisk(failing: ["write"]))
        let machines = switcher(store: failing)
        // Neither with no choice made nor with one pending.
        for chosen in [nil, work.id] {
            if let chosen { machines.choose(chosen) }
            machines.choiceAlert = nil
            let before = storedChoice
            machines.beginCreate()
            machines.draft = "Games"
            machines.create()
            #expect(machines.failure != nil && machines.choiceAlert == nil && machines.lastMade == nil)
            #expect(storedChoice == before)
            machines.failure = nil
        }
    }

    @Test func anUnreadableFolderOffersNothingAndChoosesNothing() throws {
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        try Data("x".utf8).write(to: root.appendingPathComponent("Guests"))
        let machines = switcher()
        #expect(!machines.isReadable)
        #expect(machines.options.map(\.name) == [VirtualMachineWords.defaultName])
        let someone = VirtualMachineID()
        machines.choose(someone)
        #expect(storedChoice == nil && machines.choiceAlert == nil)
    }

    // MARK: Helpers

    private func eventually(_ seconds: Double = 10, _ condition: () -> Bool) async -> Bool {
        let deadline = ContinuousClock.now + .seconds(seconds)
        while ContinuousClock.now < deadline {
            if condition() { return true }
            try? await Task.sleep(for: .milliseconds(5))
        }
        return condition()
    }

    final class Counter: @unchecked Sendable {
        private let lock = NSLock()
        private var count = 0
        func add() { lock.withLock { count += 1 } }
        var value: Int { lock.withLock { count } }
    }
}

/// The file system with named steps that fail.
final class FailingDisk: VirtualMachineDisk, @unchecked Sendable {
    private let base = SystemVirtualMachineDisk()
    private let failing: Set<String>

    init(failing: Set<String>) { self.failing = failing }

    private func check(_ step: String) throws {
        // The system's own sentence names the folder, as the real ones do.
        if failing.contains(step) {
            throw NSError(
                domain: NSPOSIXErrorDomain, code: Int(EIO),
                userInfo: [NSLocalizedDescriptionKey: "A system sentence naming \u{201C}Guests\u{201D} and a folder."])
        }
    }

    func entries(in directory: URL) throws -> [VirtualMachineDiskEntry] {
        try check("entries")
        return try base.entries(in: directory)
    }

    func facts(of url: URL) throws -> (kind: VirtualMachineDiskEntry.Kind, size: UInt64)? {
        try check("facts")
        return try base.facts(of: url)
    }

    func makeDirectory(_ url: URL, intermediates: Bool) throws {
        try check("makeDirectory")
        try base.makeDirectory(url, intermediates: intermediates)
    }

    func read(_ url: URL) throws -> Data {
        try check("read")
        return try base.read(url)
    }

    func write(_ data: Data, to url: URL) throws {
        try check("write")
        try base.write(data, to: url)
    }

    func move(_ url: URL, to destination: URL) throws {
        try check("move")
        try base.move(url, to: destination)
    }

    func remove(_ url: URL) throws {
        try check("remove")
        try base.remove(url)
    }

    func removeEmptyDirectory(_ url: URL) throws {
        try check("removeEmptyDirectory")
        try base.removeEmptyDirectory(url)
    }

    func excludeFromBackup(_ url: URL) throws { try base.excludeFromBackup(url) }
}

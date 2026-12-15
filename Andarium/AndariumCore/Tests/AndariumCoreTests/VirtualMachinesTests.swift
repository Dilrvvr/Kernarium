// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

// Several virtual machines: the identifier, the names, the owned record and
// the folder `Guests/`, delete and its recovery, the choice for the next start,
// the target a launch runs, and what each app entry and the remembered text
// message sender belong to. Every test works in a temporary folder and in
// private defaults.

/// A folder of the test's own, removed at its end.
private final class Library: @unchecked Sendable {
    let url: URL

    init() {
        url = FileManager.default.temporaryDirectory.resolvingSymlinksInPath()
            .appendingPathComponent("VirtualMachinesTests-\(UUID().uuidString)", isDirectory: true)
        try? FileManager.default.createDirectory(at: url, withIntermediateDirectories: true)
    }

    deinit { try? FileManager.default.removeItem(at: url) }

    var guests: URL { url.appendingPathComponent("Guests", isDirectory: true) }
    var ordinary: URL { url.appendingPathComponent("Guest", isDirectory: true) }

    func store(disk: any VirtualMachineDisk = SystemVirtualMachineDisk()) -> VirtualMachineStore {
        VirtualMachineStore(root: guests, disk: disk)
    }

    func write(_ text: String, to relative: String, in base: URL? = nil) throws {
        let file = (base ?? url).appendingPathComponent(relative)
        try FileManager.default.createDirectory(at: file.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data(text.utf8).write(to: file)
    }

    func exists(_ url: URL) -> Bool {
        (try? FileManager.default.attributesOfItem(atPath: url.path)) != nil
    }

    /// Every path under `base` with its kind and size, to tell that nothing changed.
    func tree(_ base: URL) -> [String] {
        let manager = FileManager.default
        let paths = (try? manager.subpathsOfDirectory(atPath: base.path)) ?? []
        return paths.map { path in
            let attributes = try? manager.attributesOfItem(atPath: base.appendingPathComponent(path).path)
            let type = (attributes?[.type] as? FileAttributeType)?.rawValue ?? "?"
            return "\(path) \(type) \((attributes?[.size] as? NSNumber)?.intValue ?? -1)"
        }.sorted()
    }
}

private func defaultsSuite() throws -> (UserDefaults, () -> Void) {
    let suite = "VirtualMachinesTests-\(UUID().uuidString)"
    let defaults = try #require(UserDefaults(suiteName: suite))
    return (defaults, { defaults.removePersistentDomain(forName: suite) })
}

/// The file system with steps that fail on request.
private final class FaultyDisk: VirtualMachineDisk, @unchecked Sendable {
    enum Operation: Hashable { case entries, facts, makeDirectory, read, write, move, remove, removeEmptyDirectory, excludeFromBackup }

    private let base = SystemVirtualMachineDisk()
    private let lock = NSLock()
    private var failing: [Operation: @Sendable (URL) -> Bool] = [:]

    func fail(_ operation: Operation, when match: @escaping @Sendable (URL) -> Bool = { _ in true }) {
        lock.withLock { failing[operation] = match }
    }

    func heal() { lock.withLock { failing = [:] } }

    private func check(_ operation: Operation, _ url: URL) throws {
        let match = lock.withLock { failing[operation] }
        if let match, match(url) { throw NSError(domain: NSPOSIXErrorDomain, code: Int(EIO)) }
    }

    func entries(in directory: URL) throws -> [VirtualMachineDiskEntry] {
        try check(.entries, directory)
        return try base.entries(in: directory)
    }

    func facts(of url: URL) throws -> (kind: VirtualMachineDiskEntry.Kind, size: UInt64)? {
        try check(.facts, url)
        return try base.facts(of: url)
    }

    func makeDirectory(_ url: URL, intermediates: Bool) throws {
        try check(.makeDirectory, url)
        try base.makeDirectory(url, intermediates: intermediates)
    }

    func read(_ url: URL) throws -> Data {
        try check(.read, url)
        return try base.read(url)
    }

    func write(_ data: Data, to url: URL) throws {
        try check(.write, url)
        try base.write(data, to: url)
    }

    func move(_ url: URL, to destination: URL) throws {
        try check(.move, url)
        try base.move(url, to: destination)
    }

    func remove(_ url: URL) throws {
        try check(.remove, url)
        try base.remove(url)
    }

    func removeEmptyDirectory(_ url: URL) throws {
        try check(.removeEmptyDirectory, url)
        try base.removeEmptyDirectory(url)
    }

    func excludeFromBackup(_ url: URL) throws {
        try check(.excludeFromBackup, url)
        try base.excludeFromBackup(url)
    }
}

struct VirtualMachineIdentifierTests {
    @Test func onlyACanonicalLowercaseUUIDIsAnIdentifier() {
        let good = "0f8fad5b-d9cb-469f-a165-70867728950e"
        #expect(VirtualMachineID(good)?.rawValue == good)
        #expect(VirtualMachineID(good.uppercased()) == nil)
        #expect(VirtualMachineID(good.replacingOccurrences(of: "-", with: "")) == nil)
        #expect(VirtualMachineID("{\(good)}") == nil)
        #expect(VirtualMachineID(" \(good)") == nil)
        #expect(VirtualMachineID(String(good.dropLast())) == nil)
        #expect(VirtualMachineID(good + "0") == nil)
        #expect(VirtualMachineID("../" + good) == nil)
        #expect(VirtualMachineID("") == nil)
        #expect(VirtualMachineID("0f8fad5b-d9cb-469f-a165-70867728950g") == nil)
    }

    @Test func aNewIdentifierIsCanonicalAndNeverTheSame() {
        let first = VirtualMachineID()
        let second = VirtualMachineID()
        #expect(VirtualMachineID(first.rawValue) == first)
        #expect(first != second)
    }

    @Test func aRecordWithoutACanonicalIdentifierDoesNotDecode() throws {
        let decoder = JSONDecoder()
        #expect(throws: DecodingError.self) { try decoder.decode(VirtualMachineID.self, from: Data("\"Work\"".utf8)) }
        let good = try decoder.decode(VirtualMachineID.self, from: Data("\"0f8fad5b-d9cb-469f-a165-70867728950e\"".utf8))
        #expect(good.rawValue == "0f8fad5b-d9cb-469f-a165-70867728950e")
    }
}

struct VirtualMachineNameTests {
    private func refusal(_ typed: String, among names: [String] = []) -> VirtualMachineName.Refusal? {
        VirtualMachineName.refusal(typed, among: names)
    }

    @Test func theLengthBoundariesAreOneAndTwentyFourCharacters() {
        #expect(refusal("") == .empty)
        #expect(refusal("   \n\t ") == .empty)
        #expect(refusal("a") == nil)
        #expect(refusal(String(repeating: "a", count: 24)) == nil)
        #expect(refusal(String(repeating: "a", count: 25)) == .tooLong)
        // The count is of characters a person sees, in any script.
        #expect(refusal(String(repeating: "工", count: 24)) == nil)
        #expect(refusal(String(repeating: "工", count: 25)) == .tooLong)
        #expect(refusal(String(repeating: "😀", count: 24)) == nil)
        #expect(refusal("👨‍👩‍👧") == nil)
        // Spaces around a name are not part of it.
        #expect(refusal("  " + String(repeating: "a", count: 24) + " ") == nil)
        // A name that is few characters and many bytes is refused.
        #expect(refusal(String(repeating: "e\u{301}\u{302}\u{303}\u{304}\u{305}\u{306}\u{307}\u{308}", count: 24)) == .tooLong)
    }

    @Test func anyLanguageIsAName() {
        for name in ["工作", "仕事", "Trabajo", "Café", "Работа", "عمل", "My phone 2", "a-b_c", "-", "_"] {
            #expect(refusal(name) == nil, "\(name)")
        }
    }

    @Test func controlAndFormatCharactersAreRefused() {
        #expect(refusal("a\nb") == .unusable)
        #expect(refusal("a\tb") == .unusable)
        #expect(refusal("a\u{0}b") == .unusable)
        #expect(refusal("a\u{7F}b") == .unusable)
        // Bidirectional overrides and marks make a name read as another.
        #expect(refusal("a\u{202E}b") == .unusable)
        #expect(refusal("a\u{200F}b") == .unusable)
        #expect(refusal("a\u{FEFF}b") == .unusable)
        #expect(refusal("a\u{E000}b") == .unusable)
        #expect(refusal("a\u{2028}b") == .unusable)
        // The joiners that emoji and some scripts need stay.
        #expect(refusal("a\u{200D}b") == nil)
        #expect(refusal("a\u{200C}b") == nil)
    }

    @Test func namesThatDifferOnlyInCaseWidthOrCompositionAreOneName() {
        #expect(refusal("work", among: ["Work"]) == .exists)
        #expect(refusal("WORK", among: ["Work"]) == .exists)
        #expect(refusal("  Work ", among: ["Work"]) == .exists)
        #expect(refusal("\u{FF37}ork", among: ["Work"]) == .exists)
        #expect(refusal("Caf\u{E9}", among: ["Cafe\u{301}"]) == .exists)
        #expect(refusal("stra\u{DF}e", among: ["STRASSE"]) == .exists)
        #expect(refusal("Works", among: ["Work"]) == nil)
        #expect(refusal("Café", among: ["Cafe"]) == nil)
        #expect(refusal("が", among: ["か"]) == nil)
    }

    @Test func theOrdinaryVirtualMachinesNamesAreReservedInEveryCase() {
        for typed in ["Default", "default", "DEFAULT", "默认", "ＤＥＦＡＵＬＴ"] {
            #expect(refusal(typed, among: ["Default", "默认"]) == .exists, "\(typed)")
        }
    }

    @Test func typingKeepsTheUsableCharactersAndLeavesTheLengthToTheRefusal() {
        #expect(VirtualMachineName.stripped("ab\ncd\u{202E}ef") == "abcdef")
        #expect(VirtualMachineName.stripped("  Work ") == "  Work ")
        #expect(VirtualMachineName.stripped("工作😀") == "工作😀")
        let long = String(repeating: "x", count: 40)
        #expect(VirtualMachineName.stripped(long) == long)
        #expect(refusal(long) == .tooLong)
    }
}

struct VirtualMachineStoreTests {
    private func names(_ store: VirtualMachineStore) throws -> [String] { try store.list().map(\.name) }

    @Test func aFolderThatIsNotThereHasNoVirtualMachinesAndNothingIsMadeForIt() throws {
        let library = Library()
        let store = library.store()
        #expect(try store.list().isEmpty)
        #expect(store.machine(VirtualMachineID()) == nil)
        #expect(store.finishPendingDeletes { _ in true } == (0, 0))
        #expect(store.removeEmptyUnclaimedFolders() == 0)
        #expect(!library.exists(library.guests))
    }

    @Test func aCreatedVirtualMachineHasAFolderOfItsIdAndARecordOfItsOwn() throws {
        let library = Library()
        let store = library.store()
        let made = try store.create(name: "  Work  ", reserved: ["Default"])
        #expect(made.name == "Work")
        #expect(made.directory == library.guests.appendingPathComponent(made.id.rawValue, isDirectory: true))
        #expect(VirtualMachineID(made.id.rawValue) == made.id)
        #expect(try store.list() == [made])
        #expect(store.machine(made.id) == made)
        let record = try Data(contentsOf: made.directory.appendingPathComponent(VirtualMachineStore.recordName))
        let object = try #require(JSONSerialization.jsonObject(with: record) as? [String: Any])
        #expect(object["id"] as? String == made.id.rawValue)
        #expect(object["name"] as? String == "Work")
        #expect(object["schema"] as? Int == 1)
        // A new guest is out of backups until Set Up applies the person's choice.
        let excluded = try made.directory.resourceValues(forKeys: [.isExcludedFromBackupKey]).isExcludedFromBackup
        #expect(excluded == true)
    }

    @Test func theNamesAreListedInOrderAndRefusedWhenTaken() throws {
        let library = Library()
        let store = library.store()
        for name in ["beta", "Alpha", "item 10", "item 2"] { _ = try store.create(name: name) }
        #expect(try names(store) == ["Alpha", "beta", "item 2", "item 10"])
        #expect(throws: VirtualMachineError.refused(.exists)) { try store.create(name: "ALPHA") }
        #expect(throws: VirtualMachineError.refused(.exists)) { try store.create(name: "Default", reserved: ["Default"]) }
        #expect(throws: VirtualMachineError.refused(.empty)) { try store.create(name: " ") }
        #expect(throws: VirtualMachineError.refused(.tooLong)) { try store.create(name: String(repeating: "n", count: 25)) }
        #expect(throws: VirtualMachineError.refused(.unusable)) { try store.create(name: "a\nb") }
        #expect(try store.list().count == 4)
    }

    @Test func nothingBesidesAVirtualMachineIsListedEnteredOrDeleted() throws {
        let library = Library()
        let store = library.store()
        let mine = try store.create(name: "Mine")
        let other = URL(fileURLWithPath: library.url.appendingPathComponent("elsewhere").path)
        try library.write("x", to: "elsewhere/data.img")
        // A foreign folder with files, and a regular file, under names of every kind.
        try library.write("x", to: "Archive/photo.jpg", in: library.guests)
        try library.write("x", to: "\(VirtualMachineID().rawValue)", in: library.guests)
        // A link named like a virtual machine, to a folder that holds a record.
        let linked = VirtualMachineID()
        try library.write(try recordText(id: linked, name: "Linked"), to: VirtualMachineStore.recordName, in: other)
        try FileManager.default.createSymbolicLink(
            at: library.guests.appendingPathComponent(linked.rawValue), withDestinationURL: other)
        // A folder named in capitals, with a record of its own name.
        let capitals = VirtualMachineID()
        try library.write(
            try recordText(id: capitals, name: "Capitals"), to: VirtualMachineStore.recordName,
            in: library.guests.appendingPathComponent(capitals.rawValue.uppercased()))
        // A folder whose record names another identifier, or a name that cannot stand, or is no file.
        let mismatched = VirtualMachineID()
        try library.write(
            try recordText(id: VirtualMachineID(), name: "Mismatch"), to: VirtualMachineStore.recordName,
            in: library.guests.appendingPathComponent(mismatched.rawValue))
        let unfit = VirtualMachineID()
        try library.write(
            try recordText(id: unfit, name: "bad\nname"), to: VirtualMachineStore.recordName,
            in: library.guests.appendingPathComponent(unfit.rawValue))
        let padded = VirtualMachineID()
        try library.write(
            try recordText(id: padded, name: " padded"), to: VirtualMachineStore.recordName,
            in: library.guests.appendingPathComponent(padded.rawValue))
        let asLink = VirtualMachineID()
        try library.write(try recordText(id: asLink, name: "RecordLink"), to: "target.json", in: other)
        let asLinkFolder = library.guests.appendingPathComponent(asLink.rawValue)
        try FileManager.default.createDirectory(at: asLinkFolder, withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(
            at: asLinkFolder.appendingPathComponent(VirtualMachineStore.recordName),
            withDestinationURL: other.appendingPathComponent("target.json"))
        let huge = VirtualMachineID()
        try library.write(
            String(repeating: " ", count: 10_000) + (try recordText(id: huge, name: "Huge")),
            to: VirtualMachineStore.recordName, in: library.guests.appendingPathComponent(huge.rawValue))
        let before = library.tree(library.guests) + library.tree(other)
        #expect(before.count > 14, "\(before)")

        #expect(try store.list() == [mine])
        for id in [linked, capitals, mismatched, unfit, padded, asLink, huge] {
            #expect(store.machine(id) == nil)
            #expect(throws: VirtualMachineError.notFound) {
                try store.delete(id, inUse: nil, chosenForNextStart: nil) { _ in true }
            }
        }
        #expect(store.finishPendingDeletes { _ in true } == (0, 0))
        // Only an empty folder is ever removed, and none of these is empty.
        #expect(store.removeEmptyUnclaimedFolders() == 0)
        #expect(library.tree(library.guests) + library.tree(other) == before)
    }

    private func recordText(id: VirtualMachineID, name: String) throws -> String {
        let object: [String: Any] = ["schema": 1, "id": id.rawValue, "name": name, "created": "2026-12-01T00:00:00Z"]
        return String(decoding: try JSONSerialization.data(withJSONObject: object), as: UTF8.self)
    }

    @Test func aFolderOfVirtualMachinesThatIsAFileOrALinkIsUnreadableAndNothingIsMade() throws {
        let file = Library()
        try file.write("x", to: "Guests")
        let fileStore = file.store()
        #expect(throws: VirtualMachineError.unreadable) { try fileStore.list() }
        #expect(throws: VirtualMachineError.unreadable) { try fileStore.create(name: "Work") }
        #expect(try String(contentsOf: file.guests, encoding: .utf8) == "x")

        let link = Library()
        let real = link.url.appendingPathComponent("real", isDirectory: true)
        try FileManager.default.createDirectory(at: real, withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(at: link.guests, withDestinationURL: real)
        let linkStore = link.store()
        #expect(throws: VirtualMachineError.unreadable) { try linkStore.list() }
        #expect(throws: VirtualMachineError.unreadable) { try linkStore.create(name: "Work") }
        #expect(link.tree(real).isEmpty)
    }

    /// A link in place of `Guests/` is refused on every path, as the listing refuses it: what
    /// resolves, deletes or sweeps would otherwise act on the folder behind the link.
    @Test func aFolderOfVirtualMachinesThatIsALinkIsRefusedOnEveryPathAndNothingBehindItIsTouched() throws {
        let library = Library()
        let behind = library.url.appendingPathComponent("behind", isDirectory: true)
        let machine = VirtualMachineID()
        let pending = VirtualMachineID()
        let empty = VirtualMachineID()
        try library.write(try recordText(id: machine, name: "Work"), to: "\(machine.rawValue)/virtual-machine.json", in: behind)
        try library.write("data", to: "\(machine.rawValue)/data.img", in: behind)
        try library.write(
            try recordText(id: pending, name: "Gone"), to: "\(pending.rawValue).deleting/virtual-machine.json", in: behind)
        try library.write("sentinel", to: "\(pending.rawValue).deleting/data.img", in: behind)
        try FileManager.default.createDirectory(
            at: behind.appendingPathComponent(empty.rawValue), withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(at: library.guests, withDestinationURL: behind)
        let before = library.tree(behind)
        let store = library.store()
        let log = ForgetLog()

        #expect(throws: VirtualMachineError.unreadable) { try store.list() }
        #expect(store.machine(machine) == nil)
        #expect(throws: VirtualMachineError.unreadable) {
            try store.delete(machine, inUse: nil, chosenForNextStart: nil, forget: forgetting(log))
        }
        #expect(throws: VirtualMachineError.unreadable) { try store.create(name: "New") }
        // Both sweeps a start runs.
        #expect(store.finishPendingDeletes(forget: forgetting(log)) == (0, 0))
        #expect(store.removeEmptyUnclaimedFolders() == 0)
        #expect(log.ids.isEmpty)
        #expect(library.tree(behind) == before, "something behind the link changed")
        #expect(library.exists(behind.appendingPathComponent("\(pending.rawValue).deleting/data.img")))
        #expect(library.exists(behind.appendingPathComponent(empty.rawValue)))

        // A choice of a virtual machine behind the link is not kept, and the ordinary one runs.
        let (defaults, cleanup) = try defaultsSuite()
        defer { cleanup() }
        let choice = VirtualMachineChoice(defaults: defaults)
        choice.choose(machine)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
        #expect(library.tree(behind) == before)
    }

    @Test func aListingThatFailsIsUnreadableNotEmpty() throws {
        let library = Library()
        let disk = FaultyDisk()
        let store = library.store(disk: disk)
        let made = try store.create(name: "Work")
        disk.fail(.entries)
        #expect(throws: VirtualMachineError.unreadable) { try store.list() }
        #expect(throws: VirtualMachineError.unreadable) { try store.create(name: "Other") }
        disk.heal()
        disk.fail(.facts) { $0 == library.guests }
        #expect(throws: VirtualMachineError.unreadable) { try store.list() }
        disk.heal()
        #expect(try store.list() == [made])
        #expect(try store.list().count == 1)
    }

    @Test func aCreateTakesAFolderExclusivelyAndNeverOneThatIsThere() throws {
        let library = Library()
        let taken = VirtualMachineID()
        let fresh = VirtualMachineID()
        let ids = IDSequence([taken, taken, fresh])
        let store = VirtualMachineStore(root: library.guests, makeID: { ids.next() })
        try library.write("data", to: "\(taken.rawValue)/data.img", in: library.guests)
        let made = try store.create(name: "Work")
        #expect(made.id == fresh)
        // What was there is as it was.
        #expect(try String(contentsOf: library.guests.appendingPathComponent("\(taken.rawValue)/data.img"), encoding: .utf8) == "data")

        let always = VirtualMachineStore(root: library.guests, makeID: { taken })
        #expect(throws: VirtualMachineError.self) { try always.create(name: "Second") }
        #expect(try String(contentsOf: library.guests.appendingPathComponent("\(taken.rawValue)/data.img"), encoding: .utf8) == "data")
        #expect(try store.list() == [made])
    }

    @Test func aCreateThatFailsLeavesNoFolder() throws {
        let library = Library()
        let disk = FaultyDisk()
        let store = library.store(disk: disk)
        _ = try store.create(name: "First")
        disk.fail(.write)
        #expect(throws: VirtualMachineError.self) { try store.create(name: "Second") }
        disk.heal()
        disk.fail(.makeDirectory) { $0.deletingLastPathComponent() == library.guests }
        #expect(throws: VirtualMachineError.self) { try store.create(name: "Third") }
        disk.heal()
        #expect(try names(store) == ["First"])
        #expect(try FileManager.default.contentsOfDirectory(atPath: library.guests.path).count == 1)
    }

    @Test func aCreateThatCannotKeepTheNewFolderOutOfBackupsFailsAndLeavesNothing() throws {
        let library = Library()
        let disk = FaultyDisk()
        let store = library.store(disk: disk)
        disk.fail(.excludeFromBackup)
        #expect(throws: VirtualMachineError.self) { try store.create(name: "Work") }
        disk.heal()
        #expect(try store.list().isEmpty)
        #expect(try FileManager.default.contentsOfDirectory(atPath: library.guests.path).isEmpty)
        // The same create succeeds once the exclusion can be set, and the folder is excluded.
        let made = try store.create(name: "Work")
        #expect(try made.directory.resourceValues(forKeys: [.isExcludedFromBackupKey]).isExcludedFromBackup == true)
    }

    @Test func aFolderLeftBetweenMakingItAndItsRecordIsRemovedOnlyWhileEmpty() throws {
        let library = Library()
        let store = library.store()
        let kept = try store.create(name: "Kept")
        let empty = VirtualMachineID()
        let holding = VirtualMachineID()
        try FileManager.default.createDirectory(at: library.guests.appendingPathComponent(empty.rawValue), withIntermediateDirectories: true)
        try library.write("data", to: "\(holding.rawValue)/data.img", in: library.guests)
        try library.write("x", to: "Archive/x", in: library.guests)
        try FileManager.default.createDirectory(at: library.guests.appendingPathComponent("EmptyForeign"), withIntermediateDirectories: true)
        #expect(store.removeEmptyUnclaimedFolders() == 1)
        #expect(!library.exists(library.guests.appendingPathComponent(empty.rawValue)))
        #expect(library.exists(library.guests.appendingPathComponent("\(holding.rawValue)/data.img")))
        #expect(library.exists(library.guests.appendingPathComponent("Archive/x")))
        #expect(library.exists(library.guests.appendingPathComponent("EmptyForeign")))
        #expect(try store.list() == [kept])
    }

    // MARK: Delete

    private func forgetting(_ log: ForgetLog, result: Bool = true) -> (VirtualMachineID) -> Bool {
        { id in
            log.add(id)
            return result
        }
    }

    @Test func aDeleteRemovesEverythingTheVirtualMachineStoredAndForgetsItsOwnIdentity() throws {
        let library = Library()
        let store = library.store()
        let work = try store.create(name: "Work")
        let personal = try store.create(name: "Personal")
        try library.write("disk", to: "data.img", in: work.directory)
        try library.write("snap", to: "Snapshots/one/data.img", in: work.directory)
        try library.write("apps", to: "AndroidApps/catalog.json", in: work.directory)
        let log = ForgetLog()
        let outcome = try store.delete(work.id, inUse: personal.id, chosenForNextStart: nil, forget: forgetting(log))
        #expect(outcome == .finished)
        #expect(log.ids == [work.id])
        #expect(try store.list() == [personal])
        #expect(try FileManager.default.contentsOfDirectory(atPath: library.guests.path) == [personal.id.rawValue])
    }

    @Test func theOneInUseAndTheOneChosenForTheNextStartAreNeverDeleted() throws {
        let library = Library()
        let store = library.store()
        let work = try store.create(name: "Work")
        let personal = try store.create(name: "Personal")
        try library.write("disk", to: "data.img", in: work.directory)
        let before = library.tree(library.guests)
        let log = ForgetLog()
        #expect(throws: VirtualMachineError.inUse) {
            try store.delete(work.id, inUse: work.id, chosenForNextStart: personal.id, forget: forgetting(log))
        }
        #expect(throws: VirtualMachineError.chosenForNextStart) {
            try store.delete(personal.id, inUse: work.id, chosenForNextStart: personal.id, forget: forgetting(log))
        }
        #expect(throws: VirtualMachineError.notFound) {
            try store.delete(VirtualMachineID(), inUse: nil, chosenForNextStart: nil, forget: forgetting(log))
        }
        #expect(log.ids.isEmpty)
        #expect(library.tree(library.guests) == before)
    }

    @Test func aRenameThatFailsLeavesTheVirtualMachineAsItWas() throws {
        let library = Library()
        let disk = FaultyDisk()
        let store = library.store(disk: disk)
        let work = try store.create(name: "Work")
        try library.write("disk", to: "data.img", in: work.directory)
        let before = library.tree(library.guests)
        disk.fail(.move)
        let log = ForgetLog()
        #expect(throws: VirtualMachineError.self) {
            try store.delete(work.id, inUse: nil, chosenForNextStart: nil, forget: forgetting(log))
        }
        #expect(log.ids.isEmpty)
        #expect(library.tree(library.guests) == before)
        #expect(try store.list() == [work])
    }

    @Test func theAppsOwnEraseKeepsTheVirtualMachineItsRecordItsNameAndItsAppRecords() throws {
        let library = Library()
        let store = library.store()
        let machine = try store.create(name: "Work")
        try library.write("disk", to: InstanceFiles.dataDisk, in: machine.directory)
        try library.write("state", to: InstanceFiles.stateFile, in: machine.directory)
        try library.write("snapshot", to: "\(InstanceFiles.snapshotPrefix)1", in: machine.directory)
        try library.write("{}", to: "AndroidApps/records.json", in: machine.directory)
        try InstanceFiles(directory: machine.directory).removeAll()
        // The guest's files are gone; the virtual machine, its name and the records of its icons are not.
        #expect(!FileManager.default.fileExists(atPath: machine.directory.appendingPathComponent(InstanceFiles.dataDisk).path))
        #expect(!FileManager.default.fileExists(atPath: machine.directory.appendingPathComponent(InstanceFiles.stateFile).path))
        #expect(try store.list() == [machine])
        #expect(FileManager.default.fileExists(atPath: machine.directory.appendingPathComponent("AndroidApps/records.json").path))
        // It is not an empty folder the next start sweeps away.
        #expect(store.removeEmptyUnclaimedFolders() == 0)
        #expect(try store.list() == [machine])
    }

    @Test func aDeleteThatCannotFinishIsGoneFromEveryListAndFinishesAtTheNextStart() throws {
        let library = Library()
        let disk = FaultyDisk()
        let store = library.store(disk: disk)
        let work = try store.create(name: "Work")
        try library.write("disk", to: "data.img", in: work.directory)
        try library.write("snap", to: "Snapshots/one/data.img", in: work.directory)
        disk.fail(.remove) { $0.lastPathComponent == "data.img" }
        let log = ForgetLog()
        let outcome = try store.delete(work.id, inUse: nil, chosenForNextStart: nil, forget: forgetting(log))
        #expect(outcome == .unfinished)
        // Out of the list, with its record kept for the next start.
        #expect(try store.list().isEmpty)
        #expect(store.machine(work.id) == nil)
        let pending = library.guests.appendingPathComponent(work.id.rawValue + ".deleting")
        #expect(library.exists(pending.appendingPathComponent(VirtualMachineStore.recordName)))
        #expect(library.exists(pending.appendingPathComponent("data.img")))
        #expect(!library.exists(pending.appendingPathComponent("Snapshots")))
        // A process that starts again, with the file system working, finishes it.
        disk.heal()
        let later = ForgetLog()
        #expect(store.finishPendingDeletes(forget: forgetting(later)) == (1, 0))
        #expect(later.ids == [work.id])
        #expect(try FileManager.default.contentsOfDirectory(atPath: library.guests.path).isEmpty)
        #expect(store.finishPendingDeletes(forget: forgetting(later)) == (0, 0))
    }

    @Test func aKeyThatCannotBeRemovedKeepsTheRecordAndIsTriedAgainAtEveryStart() throws {
        let library = Library()
        let store = library.store()
        let work = try store.create(name: "Work")
        try library.write("disk", to: "data.img", in: work.directory)
        let outcome = try store.delete(work.id, inUse: nil, chosenForNextStart: nil, forget: { _ in false })
        #expect(outcome == .unfinished)
        let pending = library.guests.appendingPathComponent(work.id.rawValue + ".deleting")
        // The data is gone at once; the record stays as the memory of the key.
        #expect(!library.exists(pending.appendingPathComponent("data.img")))
        #expect(library.exists(pending.appendingPathComponent(VirtualMachineStore.recordName)))
        #expect(store.finishPendingDeletes { _ in false } == (0, 1))
        #expect(store.finishPendingDeletes { _ in false } == (0, 1))
        #expect(library.exists(pending))
        #expect(store.finishPendingDeletes { _ in true } == (1, 0))
        #expect(!library.exists(pending))
    }

    @Test func aVirtualMachineMadeUnderTheNameOfADeletedOneInheritsNothingOfIt() throws {
        let library = Library()
        let store = library.store()
        let old = try store.create(name: "Work")
        try library.write("old disk", to: "data.img", in: old.directory)
        try library.write("old apps", to: "AndroidApps/catalog.json", in: old.directory)
        let log = ForgetLog()
        // The key could not be removed: its record still stands.
        #expect(try store.delete(old.id, inUse: nil, chosenForNextStart: nil, forget: forgetting(log, result: false)) == .unfinished)
        let recreated = try store.create(name: "Work")
        #expect(recreated.id != old.id)
        #expect(recreated.directory != old.directory)
        let files = try FileManager.default.contentsOfDirectory(atPath: recreated.directory.path)
        #expect(files == [VirtualMachineStore.recordName], "\(files)")
        // What is derived from the identifier is not the old one's.
        #expect(GuestSms.SenderMemory.key(owner: recreated.id) != GuestSms.SenderMemory.key(owner: old.id))
        #expect(AndroidAppIdentity(owner: recreated.id, component: component).identifier
            != AndroidAppIdentity(owner: old.id, component: component).identifier)
        #expect(store.finishPendingDeletes(forget: forgetting(log)) == (1, 0))
        #expect(log.ids == [old.id, old.id])
        #expect(try store.list() == [recreated])
    }

    @Test func aPendingFolderWithoutItsRecordIsNotOursUnlessItIsEmpty() throws {
        let library = Library()
        let store = library.store()
        let id = VirtualMachineID()
        let foreign = library.guests.appendingPathComponent(id.rawValue + ".deleting")
        try library.write("x", to: "data.img", in: foreign)
        let empty = library.guests.appendingPathComponent(VirtualMachineID().rawValue + ".deleting")
        try FileManager.default.createDirectory(at: empty, withIntermediateDirectories: true)
        let wrong = VirtualMachineID()
        try library.write(
            try recordText(id: VirtualMachineID(), name: "Other"), to: VirtualMachineStore.recordName,
            in: library.guests.appendingPathComponent(wrong.rawValue + ".deleting"))
        let log = ForgetLog()
        #expect(store.finishPendingDeletes(forget: forgetting(log)) == (0, 0))
        #expect(log.ids.isEmpty)
        #expect(library.exists(foreign.appendingPathComponent("data.img")))
        #expect(!library.exists(empty))
        #expect(library.exists(library.guests.appendingPathComponent(wrong.rawValue + ".deleting")))
    }

    private var component: AndroidComponent { AndroidComponent(packageName: "com.example.mail", activityClass: "com.example.Main")! }
}

private final class IDSequence: @unchecked Sendable {
    private let lock = NSLock()
    private var remaining: [VirtualMachineID]

    init(_ ids: [VirtualMachineID]) { remaining = ids }

    func next() -> VirtualMachineID { lock.withLock { remaining.isEmpty ? VirtualMachineID() : remaining.removeFirst() } }
}

private final class ForgetLog: @unchecked Sendable {
    private let lock = NSLock()
    private var recorded: [VirtualMachineID] = []

    func add(_ id: VirtualMachineID) { lock.withLock { recorded.append(id) } }

    var ids: [VirtualMachineID] { lock.withLock { recorded } }
}

struct VirtualMachineChoiceTests {
    @Test func anInstallThatNeverChoseStoresNothingAndRunsTheOrdinaryOne() throws {
        let (defaults, done) = try defaultsSuite()
        defer { done() }
        let library = Library()
        try library.write("disk", to: "data.img", in: library.ordinary)
        let before = library.tree(library.url)
        let choice = VirtualMachineChoice(defaults: defaults)
        #expect(choice.next == nil)
        let target = VirtualMachineTarget.resolve(
            instance: nil, isPersonsLaunch: true, store: library.store(), choice: choice)
        #expect(target == .ordinary)
        #expect(defaults.dictionaryRepresentation().keys.filter { $0.hasPrefix("nextVirtual") }.isEmpty)
        // Upgrade: nothing in the library was made, moved or changed, and the ordinary folder is as it was.
        #expect(library.tree(library.url) == before)
        #expect(!library.exists(library.guests))
    }

    @Test func aPersonsLaunchRunsTheVirtualMachineTheyChoseAndTakingTheChoiceBackRemovesIt() throws {
        let (defaults, done) = try defaultsSuite()
        defer { done() }
        let library = Library()
        let store = library.store()
        let work = try store.create(name: "Work")
        let choice = VirtualMachineChoice(defaults: defaults)
        choice.choose(work.id)
        #expect(defaults.string(forKey: "nextVirtualMachine") == work.id.rawValue)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .named(work))
        choice.choose(nil)
        #expect(defaults.object(forKey: "nextVirtualMachine") == nil)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
    }

    @Test func aHarnessOrTestLaunchRunsTheOrdinaryOneAndNeverReadsOrChangesTheChoice() throws {
        let (defaults, done) = try defaultsSuite()
        defer { done() }
        let library = Library()
        let store = library.store()
        let work = try store.create(name: "Work")
        let choice = VirtualMachineChoice(defaults: defaults)
        choice.choose(work.id)
        // No instance, not a person's: what a harness start or erase without an instance is.
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: false, store: store, choice: choice) == .ordinary)
        // An instance is its own folder, as on main.
        #expect(VirtualMachineTarget.resolve(instance: "run1", isPersonsLaunch: false, store: store, choice: choice) == .isolated("run1"))
        #expect(VirtualMachineTarget.resolve(instance: "run1", isPersonsLaunch: true, store: store, choice: choice) == .isolated("run1"))
        #expect(choice.next == work.id)
        // A choice that cannot be read is still not touched by a launch that is not the person's.
        defaults.set("not an identifier", forKey: "nextVirtualMachine")
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: false, store: store, choice: choice) == .ordinary)
        #expect(defaults.string(forKey: "nextVirtualMachine") == "not an identifier")
        // Nor is it where the feature has no folder.
        choice.choose(work.id)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: nil, choice: choice) == .ordinary)
        #expect(choice.next == work.id)
    }

    @Test func aChoiceThatCannotBeKeptIsRemovedAndTheOrdinaryOneRuns() throws {
        let (defaults, done) = try defaultsSuite()
        defer { done() }
        let library = Library()
        let disk = FaultyDisk()
        let store = library.store(disk: disk)
        let work = try store.create(name: "Work")
        let choice = VirtualMachineChoice(defaults: defaults)

        // The folder is gone.
        let gone = VirtualMachineID()
        choice.choose(gone)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
        #expect(defaults.object(forKey: "nextVirtualMachine") == nil)

        // The value is no identifier.
        for text in ["Work", "", work.id.rawValue.uppercased(), "../Guest"] {
            defaults.set(text, forKey: "nextVirtualMachine")
            #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
            #expect(defaults.object(forKey: "nextVirtualMachine") == nil, "\(text)")
        }

        // The folder cannot be read.
        choice.choose(work.id)
        disk.fail(.facts)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
        #expect(defaults.object(forKey: "nextVirtualMachine") == nil)
        disk.heal()

        // It is a folder that is not a virtual machine, or one that is being deleted.
        let foreign = VirtualMachineID()
        try library.write("x", to: "\(foreign.rawValue)/data.img", in: library.guests)
        choice.choose(foreign)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
        choice.choose(work.id)
        _ = try store.delete(work.id, inUse: nil, chosenForNextStart: nil) { _ in true }
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
        #expect(choice.next == nil)

        // A virtual machine made later under the same name is another one: the removed choice does not revive.
        let again = try store.create(name: "Work")
        #expect(again.id != work.id)
        #expect(VirtualMachineTarget.resolve(instance: nil, isPersonsLaunch: true, store: store, choice: choice) == .ordinary)
    }
}

struct AndroidAppIdentityTests {
    private let component = AndroidComponent(packageName: "com.example.mail", activityClass: "com.example.Main")!

    @Test func anEntryMadeBeforeThereWereSeveralBelongsToTheOrdinaryVirtualMachine() throws {
        let old = try #require(AndroidAppIdentity(identifier: "com.example.mail/com.example.Main"))
        #expect(old.owner == nil)
        #expect(old.component == component)
        // The identifier of an ordinary virtual machine's entry is the one every earlier version made.
        #expect(AndroidAppIdentity(owner: nil, component: component).identifier == component.identifier)
        #expect(old.identifier == "com.example.mail/com.example.Main")
    }

    @Test func anotherVirtualMachinesEntryCarriesItsIdentifierAndNeverEqualsTheSameAppElsewhere() throws {
        let work = VirtualMachineID()
        let personal = VirtualMachineID()
        let entry = AndroidAppIdentity(owner: work, component: component)
        #expect(entry.identifier == "\(work.rawValue):com.example.mail/com.example.Main")
        #expect(AndroidAppIdentity(identifier: entry.identifier) == entry)
        #expect(entry != AndroidAppIdentity(owner: personal, component: component))
        #expect(entry != AndroidAppIdentity(owner: nil, component: component))
        #expect(Set([entry, AndroidAppIdentity(owner: personal, component: component), AndroidAppIdentity(owner: nil, component: component)]).count == 3)
    }

    @Test func aMalformedIdentifierIsNoEntry() {
        let work = VirtualMachineID().rawValue
        for text in [
            "", ":", "com.example.mail", "com.example.mail/", "/com.example.Main", "a:b",
            ":com.example.mail/com.example.Main", "\(work):", "\(work):com.example.mail",
            "\(work.uppercased()):com.example.mail/com.example.Main",
            "\(work):\(work):com.example.mail/com.example.Main",
            "Work:com.example.mail/com.example.Main",
            "com.example.mail/com.example:Main",
            " \(work):com.example.mail/com.example.Main",
        ] {
            #expect(AndroidAppIdentity(identifier: text) == nil, "\(text)")
        }
    }
}

struct SenderScopeTests {
    @Test func theOrdinaryVirtualMachineKeepsTheValueEarlierVersionsStored() throws {
        let (defaults, done) = try defaultsSuite()
        defer { done() }
        defaults.set("My Bank", forKey: "andarium.textMessageSender")
        #expect(GuestSms.SenderMemory(defaults: defaults).sender == "My Bank")
        #expect(GuestSms.SenderMemory.key(owner: nil) == "andarium.textMessageSender")
        // Another virtual machine has none of it.
        #expect(GuestSms.SenderMemory(defaults: defaults, owner: VirtualMachineID()).sender == nil)
    }

    @Test func eachVirtualMachineRemembersAndForgetsOnlyItsOwnSender() throws {
        let (defaults, done) = try defaultsSuite()
        defer { done() }
        let work = GuestSms.SenderMemory(defaults: defaults, owner: VirtualMachineID())
        let personal = GuestSms.SenderMemory(defaults: defaults, owner: VirtualMachineID())
        let ordinary = GuestSms.SenderMemory(defaults: defaults)
        work.keep("Private Work")
        personal.keep("Mum")
        ordinary.keep("Bank")
        #expect(work.sender == "Private Work")
        #expect(personal.sender == "Mum")
        #expect(ordinary.sender == "Bank")
        personal.forget()
        #expect(personal.sender == nil)
        #expect(work.sender == "Private Work")
        #expect(ordinary.sender == "Bank")
        ordinary.forget()
        #expect(work.sender == "Private Work")
        work.forget()
        #expect(work.sender == nil)
        #expect(defaults.dictionaryRepresentation().keys.filter { $0.hasPrefix("andarium.textMessageSender") }.isEmpty)
    }
}

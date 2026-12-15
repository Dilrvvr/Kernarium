// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// Several virtual machines in one copy of Andarium. The ordinary one is the
// guest Andarium always had, in `Library/Guest/`, which nothing here moves,
// reads or changes. Each further one is a folder `Library/Guests/<id>/` named
// by a random identifier that is never made twice, holding an owned record
// with the name the person gave it. Everything that must belong to one virtual
// machine (its adb key, its remembered text-message sender, its apps and
// markers) is derived from that identifier, never from the name, so a virtual
// machine made after another was deleted inherits nothing of it.

/// What names a virtual machine besides the ordinary one: a lowercase UUID.
public struct VirtualMachineID: Hashable, Sendable, Codable, CustomStringConvertible {
    public let rawValue: String

    /// A new identifier: random, so no other virtual machine ever had it.
    public init() {
        rawValue = UUID().uuidString.lowercased()
    }

    /// The identifier a text names; nil unless it is a lowercase UUID in its
    /// canonical form (no other spelling reaches a folder, a key or a default).
    public init?(_ text: String) {
        guard Self.isCanonical(text) else { return nil }
        rawValue = text
    }

    public static func isCanonical(_ text: String) -> Bool {
        text.utf8.count == 36
            && text.wholeMatch(of: /[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}/) != nil
    }

    public init(from decoder: any Decoder) throws {
        let text = try decoder.singleValueContainer().decode(String.self)
        guard let id = Self(text) else {
            throw DecodingError.dataCorrupted(
                DecodingError.Context(codingPath: decoder.codingPath, debugDescription: "not a virtual machine identifier"))
        }
        self = id
    }

    public func encode(to encoder: any Encoder) throws {
        var container = encoder.singleValueContainer()
        try container.encode(rawValue)
    }

    public var description: String { rawValue }
}

/// A virtual machine besides the ordinary one, as its owned record and folder show it.
public struct VirtualMachine: Equatable, Sendable, Identifiable {
    public let id: VirtualMachineID
    /// What the person called it.
    public let name: String
    public let directory: URL

    public init(id: VirtualMachineID, name: String, directory: URL) {
        self.id = id
        self.name = name
        self.directory = directory
    }
}

// MARK: Names

/// The rules for what a person may call a virtual machine. A name is shown and
/// kept in the record and nowhere else: it is no path, no key tag and no kernel
/// argument, so it may be in any language.
public enum VirtualMachineName {
    public static let maximumLength = 24
    /// The most bytes a stored name takes: a name of 24 letters with marks on
    /// them stays small.
    static let maximumBytes = 160

    public enum Refusal: Equatable, Sendable {
        case empty
        case tooLong
        /// A control or format character, which no field shows.
        case unusable
        /// Another virtual machine, or the ordinary one, has the name.
        case exists
    }

    public static func trimmed(_ typed: String) -> String {
        typed.trimmingCharacters(in: .whitespacesAndNewlines)
    }

    /// What the field keeps while the person types: the characters a name may
    /// hold. The length is not cut here: a field that is cut shows what it was
    /// typed, and so `refusal` says it is too long.
    public static func stripped(_ typed: String) -> String {
        String(typed.filter { !$0.unicodeScalars.contains(where: isUnusable) })
    }

    /// Why `typed` cannot name a virtual machine next to those named `names`
    /// (the other virtual machines and the ordinary one), or nil.
    public static func refusal(_ typed: String, among names: [String]) -> Refusal? {
        let name = trimmed(typed)
        if name.isEmpty { return .empty }
        if name.count > maximumLength || name.utf8.count > maximumBytes { return .tooLong }
        if name.unicodeScalars.contains(where: isUnusable) { return .unusable }
        let key = foldedKey(name)
        if names.contains(where: { foldedKey($0) == key }) { return .exists }
        return nil
    }

    /// Whether a name read from a record can stand: the rules above apart from
    /// the comparison with other names.
    static func isStorable(_ name: String) -> Bool {
        let refused = refusal(name, among: [])
        return refused == nil && trimmed(name) == name
    }

    /// Names that differ only in case, width or composition are one name.
    public static func foldedKey(_ name: String) -> String {
        name.precomposedStringWithCanonicalMapping
            .folding(options: [.caseInsensitive, .widthInsensitive], locale: nil)
    }

    private static func isUnusable(_ scalar: Unicode.Scalar) -> Bool {
        switch scalar.properties.generalCategory {
        case .control, .surrogate, .privateUse, .unassigned, .lineSeparator, .paragraphSeparator:
            true
        case .format:
            // Joiners make emoji sequences and some scripts; the rest of the
            // format characters (bidirectional marks and overrides) can make a
            // name read as another.
            scalar.value != 0x200C && scalar.value != 0x200D
        default:
            false
        }
    }
}

// MARK: Errors

public enum VirtualMachineError: Error, Equatable, Sendable {
    /// The folder of virtual machines could not be read or is not a folder of ours:
    /// nothing in it is offered, made or deleted.
    case unreadable
    case refused(VirtualMachineName.Refusal)
    case notFound
    /// The virtual machine this process uses.
    case inUse
    /// The virtual machine chosen for the next start.
    case chosenForNextStart
    /// The system said no; the text is its own.
    case failed(String)
}

// MARK: Disk

/// What the store asks of the file system, so that a test can make any step fail.
public struct VirtualMachineDiskEntry: Equatable, Sendable {
    public enum Kind: Equatable, Sendable { case directory, file, link, other }
    public var name: String
    public var kind: Kind

    public init(name: String, kind: Kind) {
        self.name = name
        self.kind = kind
    }
}

public protocol VirtualMachineDisk: Sendable {
    /// The entries of a folder, each with its own kind (a link is a link).
    func entries(in directory: URL) throws -> [VirtualMachineDiskEntry]
    /// The kind and size of what is at `url`, a link not followed; nil where there is nothing.
    func facts(of url: URL) throws -> (kind: VirtualMachineDiskEntry.Kind, size: UInt64)?
    /// Makes a folder. Without `intermediates` it fails where the name is taken.
    func makeDirectory(_ url: URL, intermediates: Bool) throws
    func read(_ url: URL) throws -> Data
    func write(_ data: Data, to url: URL) throws
    /// Renames; fails where `destination` exists.
    func move(_ url: URL, to destination: URL) throws
    /// Removes a file, a link or a folder with everything in it.
    func remove(_ url: URL) throws
    /// Removes a folder only if it is empty.
    func removeEmptyDirectory(_ url: URL) throws
    func excludeFromBackup(_ url: URL) throws
}

public struct SystemVirtualMachineDisk: VirtualMachineDisk {
    public init() {}

    public func entries(in directory: URL) throws -> [VirtualMachineDiskEntry] {
        let manager = FileManager.default
        return try manager.contentsOfDirectory(atPath: directory.path).map { name in
            let attributes = try? manager.attributesOfItem(atPath: directory.appendingPathComponent(name).path)
            return VirtualMachineDiskEntry(name: name, kind: Self.kind(of: attributes?[.type] as? FileAttributeType))
        }
    }

    public func facts(of url: URL) throws -> (kind: VirtualMachineDiskEntry.Kind, size: UInt64)? {
        do {
            // `attributesOfItem` does not follow a link.
            let attributes = try FileManager.default.attributesOfItem(atPath: url.path)
            let size = (attributes[.size] as? NSNumber)?.uint64Value ?? 0
            return (Self.kind(of: attributes[.type] as? FileAttributeType), size)
        } catch where InstanceFiles.isNoSuchFile(error) {
            return nil
        }
    }

    private static func kind(of type: FileAttributeType?) -> VirtualMachineDiskEntry.Kind {
        switch type {
        case .typeDirectory?: .directory
        case .typeRegular?: .file
        case .typeSymbolicLink?: .link
        default: .other
        }
    }

    public func makeDirectory(_ url: URL, intermediates: Bool) throws {
        try FileManager.default.createDirectory(at: url, withIntermediateDirectories: intermediates)
    }

    public func read(_ url: URL) throws -> Data { try Data(contentsOf: url) }

    public func write(_ data: Data, to url: URL) throws { try data.write(to: url, options: .atomic) }

    public func move(_ url: URL, to destination: URL) throws {
        try FileManager.default.moveItem(at: url, to: destination)
    }

    public func remove(_ url: URL) throws { try FileManager.default.removeItem(at: url) }

    public func removeEmptyDirectory(_ url: URL) throws {
        guard rmdir(url.path) == 0 else {
            throw NSError(domain: NSPOSIXErrorDomain, code: Int(errno))
        }
    }

    public func excludeFromBackup(_ url: URL) throws {
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        var target = url
        try target.setResourceValues(values)
    }
}

// MARK: Store

/// The owned record of a virtual machine, inside its folder.
struct VirtualMachineRecord: Codable, Equatable {
    static let currentSchema = 1
    var schema: Int
    var id: VirtualMachineID
    var name: String
    var created: Date
}

/// What a delete came to once the virtual machine was out of the lists.
public enum VirtualMachineDeleteOutcome: Equatable, Sendable {
    /// Everything it stored is gone.
    case finished
    /// It is gone from every list and cannot come back; some of what it stored
    /// is still to be removed, and the next start tries again.
    case unfinished
}

/// The folder `Library/Guests/` and the virtual machines in it. An entry is a
/// virtual machine only if it is a real folder named by a canonical identifier
/// and holds a regular record file that says the same identifier and a name
/// that can stand. Everything else in the folder is somebody else's: never
/// listed, entered or deleted.
public struct VirtualMachineStore: Sendable {
    public static let recordName = "virtual-machine.json"
    public static let pendingSuffix = ".deleting"
    static let largestRecord: UInt64 = 4096

    public let root: URL
    private let disk: any VirtualMachineDisk
    private let makeID: @Sendable () -> VirtualMachineID

    public init(
        root: URL, disk: any VirtualMachineDisk = SystemVirtualMachineDisk(),
        makeID: @escaping @Sendable () -> VirtualMachineID = { VirtualMachineID() }
    ) {
        self.root = root
        self.disk = disk
        self.makeID = makeID
    }

    /// `Library/Guests/`; nil where the library folder cannot be found (the
    /// feature is then not offered: nothing falls back to a temporary folder).
    public static func standard() -> VirtualMachineStore? {
        guard let library = try? FileManager.default.url(
            for: .libraryDirectory, in: .userDomainMask, appropriateFor: nil, create: true)
        else { return nil }
        return VirtualMachineStore(root: library.appendingPathComponent("Guests", isDirectory: true))
    }

    public func directory(of id: VirtualMachineID) -> URL {
        root.appendingPathComponent(id.rawValue, isDirectory: true)
    }

    private func pendingDirectory(of id: VirtualMachineID) -> URL {
        root.appendingPathComponent(id.rawValue + Self.pendingSuffix, isDirectory: true)
    }

    // MARK: Reading

    /// The entries of `Guests/` where it is ours: a real folder. One that is
    /// not there has none; one that is a link or a file, or cannot be read,
    /// throws. Every path that reads or removes something in it asks here
    /// first, so that a link put in place of the folder is never followed.
    private func rootEntries() throws -> [VirtualMachineDiskEntry] {
        do {
            guard let facts = try disk.facts(of: root) else { return [] }
            guard facts.kind == .directory else { throw VirtualMachineError.unreadable }
            return try disk.entries(in: root)
        } catch let error as VirtualMachineError {
            throw error
        } catch where InstanceFiles.isNoSuchFile(error) {
            return []
        } catch {
            throw VirtualMachineError.unreadable
        }
    }

    /// The virtual machines, by name. A folder that is not there has none; a
    /// folder that cannot be read, or that is a link or a file, throws.
    public func list() throws -> [VirtualMachine] {
        try rootEntries()
            .compactMap { entry in
                entry.kind == .directory ? VirtualMachineID(entry.name).flatMap(readMachine) : nil
            }
            .sorted {
                let order = $0.name.localizedStandardCompare($1.name)
                return order == .orderedSame ? $0.id.rawValue < $1.id.rawValue : order == .orderedAscending
            }
    }

    /// The virtual machine with this identifier, or nil where there is no such
    /// folder, spelled so, with a record of its own. On a volume that does not
    /// tell letter cases apart a folder in capitals is the same path; it is not
    /// ours, and the listing's own spelling says so.
    public func machine(_ id: VirtualMachineID) -> VirtualMachine? {
        guard let entries = try? rootEntries(),
              entries.contains(where: { $0.name == id.rawValue && $0.kind == .directory })
        else { return nil }
        return readMachine(id)
    }

    private func readMachine(_ id: VirtualMachineID) -> VirtualMachine? {
        let folder = directory(of: id)
        guard let folderFacts = try? disk.facts(of: folder), folderFacts.kind == .directory,
              let record = readRecord(in: folder), record.id == id
        else { return nil }
        return VirtualMachine(id: id, name: record.name, directory: folder)
    }

    private func readRecord(in folder: URL) -> VirtualMachineRecord? {
        let url = folder.appendingPathComponent(Self.recordName)
        guard let facts = try? disk.facts(of: url), facts.kind == .file, facts.size <= Self.largestRecord,
              let data = try? disk.read(url)
        else { return nil }
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        guard let record = try? decoder.decode(VirtualMachineRecord.self, from: data),
              record.schema == VirtualMachineRecord.currentSchema, VirtualMachineName.isStorable(record.name)
        else { return nil }
        return record
    }

    // MARK: Creating

    /// Makes a virtual machine named `typed`. `reserved` are the names it may
    /// not take besides those of the others (the ordinary one's). The folder is
    /// made exclusively and the record is written before anything can see it as
    /// ready; a failure removes what was made.
    public func create(name typed: String, reserved: [String] = []) throws -> VirtualMachine {
        let existing = try list()
        let name = VirtualMachineName.trimmed(typed)
        if let refusal = VirtualMachineName.refusal(name, among: existing.map(\.name) + reserved) {
            throw VirtualMachineError.refused(refusal)
        }
        try prepareRoot()
        for _ in 0..<4 {
            let id = makeID()
            let folder = directory(of: id)
            do {
                try disk.makeDirectory(folder, intermediates: false)
            } catch where Self.isExists(error) {
                continue
            } catch {
                throw VirtualMachineError.failed(error.localizedDescription)
            }
            do {
                // New guests are out of backups until Set Up applies the person's
                // choice: a folder that cannot be excluded is not made.
                try disk.excludeFromBackup(folder)
                let encoder = JSONEncoder()
                encoder.dateEncodingStrategy = .iso8601
                encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
                let record = VirtualMachineRecord(
                    schema: VirtualMachineRecord.currentSchema, id: id, name: name, created: Date())
                try disk.write(try encoder.encode(record), to: folder.appendingPathComponent(Self.recordName))
            } catch {
                try? disk.remove(folder)
                throw VirtualMachineError.failed(error.localizedDescription)
            }
            return VirtualMachine(id: id, name: name, directory: folder)
        }
        throw VirtualMachineError.failed("no free identifier")
    }

    private func prepareRoot() throws {
        do {
            if let facts = try disk.facts(of: root) {
                guard facts.kind == .directory else { throw VirtualMachineError.unreadable }
            } else {
                try disk.makeDirectory(root, intermediates: true)
            }
        } catch let error as VirtualMachineError {
            throw error
        } catch {
            throw VirtualMachineError.failed(error.localizedDescription)
        }
    }

    private static func isExists(_ error: Error) -> Bool {
        let failure = error as NSError
        if failure.domain == NSCocoaErrorDomain, failure.code == NSFileWriteFileExistsError { return true }
        if failure.domain == NSPOSIXErrorDomain, failure.code == Int(EEXIST) { return true }
        return (error as? POSIXError)?.code == .EEXIST
    }

    // MARK: Deleting

    /// Deletes a virtual machine that is neither in use nor chosen for the next
    /// start. The rename of its folder is the commit: from then on it is in no
    /// list and no choice can name it, and what remains is removed here, or by
    /// `finishPendingDeletes` at a later start. `forget` removes what lives
    /// outside the folder (its key, its remembered sender) and says whether it
    /// all went. Nothing is removed before the rename, so a failure of it
    /// leaves the virtual machine as it was.
    public func delete(
        _ id: VirtualMachineID, inUse: VirtualMachineID?, chosenForNextStart: VirtualMachineID?,
        forget: (VirtualMachineID) -> Bool
    ) throws -> VirtualMachineDeleteOutcome {
        if id == inUse { throw VirtualMachineError.inUse }
        if id == chosenForNextStart { throw VirtualMachineError.chosenForNextStart }
        // A folder that is not ours is refused as it is for a listing, not as a missing virtual machine.
        _ = try rootEntries()
        guard machine(id) != nil else { throw VirtualMachineError.notFound }
        do {
            try disk.move(directory(of: id), to: pendingDirectory(of: id))
        } catch {
            throw VirtualMachineError.failed(error.localizedDescription)
        }
        return finishDelete(id, forget: forget)
    }

    /// The part of a delete after its commit. It can be run again: a step that
    /// is already done is not a failure. The record goes last, so that a
    /// failure keeps the folder in the form `finishPendingDeletes` recognises.
    func finishDelete(_ id: VirtualMachineID, forget: (VirtualMachineID) -> Bool) -> VirtualMachineDeleteOutcome {
        let pending = pendingDirectory(of: id)
        var complete = true
        do {
            for entry in try disk.entries(in: pending) where entry.name != Self.recordName {
                do { try disk.remove(pending.appendingPathComponent(entry.name)) } catch { complete = false }
            }
        } catch where InstanceFiles.isNoSuchFile(error) {
        } catch {
            complete = false
        }
        if !forget(id) { complete = false }
        guard complete else { return .unfinished }
        do {
            do { try disk.remove(pending.appendingPathComponent(Self.recordName)) } catch where InstanceFiles.isNoSuchFile(error) {}
            do { try disk.removeEmptyDirectory(pending) } catch where InstanceFiles.isNoSuchFile(error) {}
        } catch {
            return .unfinished
        }
        return .finished
    }

    /// Completes the deletes an earlier process began: each `<id>.deleting`
    /// folder that holds the record it was made with. Returns how many ended
    /// and how many still wait.
    @discardableResult
    public func finishPendingDeletes(forget: (VirtualMachineID) -> Bool) -> (finished: Int, unfinished: Int) {
        // A folder of virtual machines that is not ours is not swept.
        guard let entries = try? rootEntries() else { return (0, 0) }
        var finished = 0
        var unfinished = 0
        for entry in entries where entry.kind == .directory && entry.name.hasSuffix(Self.pendingSuffix) {
            let text = String(entry.name.dropLast(Self.pendingSuffix.count))
            guard let id = VirtualMachineID(text) else { continue }
            let folder = pendingDirectory(of: id)
            // A folder with no record of this identifier is not one of ours,
            // unless it is empty and nothing is left of what it held.
            guard let record = readRecord(in: folder), record.id == id else {
                if (try? disk.entries(in: folder))?.isEmpty == true { try? disk.removeEmptyDirectory(folder) }
                continue
            }
            switch finishDelete(id, forget: forget) {
            case .finished: finished += 1
            case .unfinished: unfinished += 1
            }
        }
        return (finished, unfinished)
    }

    /// Removes the empty folders a kill left between making a folder and writing
    /// its record. Only a folder with nothing in it is removed.
    @discardableResult
    public func removeEmptyUnclaimedFolders() -> Int {
        guard let entries = try? rootEntries() else { return 0 }
        var removed = 0
        for entry in entries where entry.kind == .directory && VirtualMachineID(entry.name) != nil {
            let folder = root.appendingPathComponent(entry.name, isDirectory: true)
            guard (try? disk.entries(in: folder))?.isEmpty == true else { continue }
            if (try? disk.removeEmptyDirectory(folder)) != nil { removed += 1 }
        }
        return removed
    }
}

// MARK: Choice

/// The virtual machine the next start runs: the one the person chose while
/// this process used another. Absent means the ordinary one, so an install that
/// never made a second virtual machine stores nothing.
public struct VirtualMachineChoice {
    public static let key = "nextVirtualMachine"

    private let defaults: UserDefaults

    public init(defaults: UserDefaults = .standard) {
        self.defaults = defaults
    }

    /// The identifier chosen; nil for the ordinary one and for a value that is no identifier.
    public var next: VirtualMachineID? {
        defaults.string(forKey: Self.key).flatMap(VirtualMachineID.init)
    }

    /// Whether anything is stored, an identifier or not.
    public var isStored: Bool { defaults.object(forKey: Self.key) != nil }

    public func choose(_ id: VirtualMachineID?) {
        if let id {
            defaults.set(id.rawValue, forKey: Self.key)
        } else {
            defaults.removeObject(forKey: Self.key)
        }
    }
}

/// What a process runs: fixed once, at its start.
public enum VirtualMachineTarget: Equatable, Sendable {
    case ordinary
    case named(VirtualMachine)
    /// A harness launch's separate guest (`Library/TestGuests/<instance>`).
    case isolated(String)

    public var machineID: VirtualMachineID? {
        if case let .named(machine) = self { return machine.id }
        return nil
    }

    /// The target of a launch. Only a person's own launch reads the choice; a
    /// harness, a test or a probe never does, and so never touches the virtual
    /// machine the person chose. A choice that cannot be kept (the virtual
    /// machine is gone or cannot be read, or the choice is no identifier) is
    /// removed and the ordinary one runs: identifiers are never made twice, so
    /// a removed choice cannot name another virtual machine later.
    public static func resolve(
        instance: String?, isPersonsLaunch: Bool, store: VirtualMachineStore?, choice: VirtualMachineChoice
    ) -> VirtualMachineTarget {
        if let instance { return .isolated(instance) }
        guard isPersonsLaunch, let store else { return .ordinary }
        guard let id = choice.next else {
            // A value that is no identifier is no choice.
            if choice.isStored { choice.choose(nil) }
            return .ordinary
        }
        guard let machine = store.machine(id) else {
            choice.choose(nil)
            return .ordinary
        }
        return .named(machine)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

/// The address and salt a run's controller has: the installation's, only when every rule of the runtime's own reader
/// holds, else values made for the run; and the rule for starting at all.
struct BluetoothControllerIdentityTests {
    private let serial = "a1b2c3d4e5f60718"
    private let address = "0a:51:62:73:84:95"
    private let salt = "3b9f0a41c67d52e8a1904cf7be2358d6f01a7c34e9b8d5026ac1f7e38b4d9065"

    private func directory() throws -> (InstanceFiles, () -> Void) {
        let directory = FileManager.default.temporaryDirectory
            .appendingPathComponent("andarium-controller-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: directory, withIntermediateDirectories: true)
        return (InstanceFiles(directory: directory), { try? FileManager.default.removeItem(at: directory) })
    }

    private func identity(serial owner: String? = nil) -> String {
        "{\n  \"ethernet_mac\": \"02:1a:2b:3c:4d:5e\",\n  \"schema\": 1,\n  \"serialno\": \"\(owner ?? serial)\"\n}\n"
    }

    private func bluetooth(
        schema: String = "1", owner: String? = nil, address: String? = nil, salt: String? = nil, extra: String = ""
    ) -> String {
        "{\n  \"bluetooth_address\": \"\(address ?? self.address)\",\n  \"bluetooth_salt\": \"\(salt ?? self.salt)\",\n  \"schema\": \(schema),\n"
            + "  \"serialno\": \"\(owner ?? serial)\"\(extra)\n}\n"
    }

    /// The lock a start leaves: a regular file beside the identity file.
    private func makeLock(_ files: InstanceFiles) throws {
        try Data().write(to: files.directory.appendingPathComponent("identity.lock"))
    }

    private func read(_ identityText: String?, _ bluetoothText: String?, lock: Bool = true) throws -> ControllerIdentity? {
        let (files, remove) = try directory()
        defer { remove() }
        if let identityText { try Data(identityText.utf8).write(to: files.identity) }
        if let bluetoothText { try Data(bluetoothText.utf8).write(to: files.bluetooth) }
        if lock { try makeLock(files) }
        return ControllerIdentity.reading(identityFile: files.identity)
    }

    // MARK: The file's values

    @Test func theFilesValuesAreTheRunsWhenEveryRuleHolds() throws {
        let values = try #require(try read(identity(), bluetooth()))
        #expect(values.fromFile)
        #expect(values.address == HciAddress(type: 0, text: address))
        #expect(values.addressOctets == [0x0a, 0x51, 0x62, 0x73, 0x84, 0x95])
        #expect(values.saltText == salt)
        #expect(values.salt.count == 32 && values.salt[0] == 0x3b && values.salt[31] == 0x65)
        // Either case, as the runtime's reader takes it.
        let upper = try #require(try read(identity(), bluetooth(address: address.uppercased(), salt: salt.uppercased())))
        #expect(upper.address == values.address && upper.salt == values.salt)
    }

    @Test func aFileThatIsAbsentOrWithoutItsSiblingGivesNothing() throws {
        #expect(try read(identity(), nil) == nil)
        #expect(try read(nil, bluetooth()) == nil)
        #expect(try read(nil, nil) == nil)
    }

    @Test func aFileOfMoreThanFourThousandNinetySixBytesGivesNothing() throws {
        let padding = String(repeating: " ", count: 4096)
        #expect(try read(identity() + padding, bluetooth()) == nil)
        #expect(try read(identity(), bluetooth() + padding) == nil)
        // Exactly the limit is read.
        let exact = bluetooth() + String(repeating: " ", count: 4096 - bluetooth().utf8.count)
        #expect(exact.utf8.count == 4096)
        #expect(try read(identity(), exact) != nil)
    }

    @Test func aNameThatIsNotARegularFileGivesNothing() throws {
        for kind in ["link", "pipe", "directory"] {
            for target in ["identity", "bluetooth"] {
                let (files, remove) = try directory()
                defer { remove() }
                try Data(identity().utf8).write(to: files.identity)
                try Data(bluetooth().utf8).write(to: files.bluetooth)
                try makeLock(files)
                let name = target == "identity" ? files.identity : files.bluetooth
                let elsewhere = files.directory.appendingPathComponent("elsewhere")
                try FileManager.default.moveItem(at: name, to: elsewhere)
                switch kind {
                case "link": try FileManager.default.createSymbolicLink(at: name, withDestinationURL: elsewhere)
                case "pipe": #expect(mkfifo(name.path, 0o600) == 0)
                default: try FileManager.default.createDirectory(at: name, withIntermediateDirectories: false)
                }
                #expect(ControllerIdentity.reading(identityFile: files.identity) == nil, "\(kind) at \(target)")
            }
        }
    }

    @Test func aFileOfAnotherSerialSchemaOrShapeGivesNothing() throws {
        #expect(try read(identity(), bluetooth(owner: "fedcba9876543210")) == nil)
        #expect(try read(identity(serial: "x"), bluetooth(owner: "x")) == nil)
        #expect(try read(identity(), bluetooth(schema: "2")) == nil)
        #expect(try read(identity(), bluetooth(schema: "true")) == nil)
        #expect(try read(identity(), bluetooth(schema: "\"1\"")) == nil)
        #expect(try read(identity(), bluetooth(extra: ",\n  \"extra\": \"x\"")) == nil)
        #expect(try read(identity(), "{\"schema\": 1, \"serialno\": \"\(serial)\", \"bluetooth_address\": \"\(address)\"}") == nil)
        #expect(try read(identity(), bluetooth().replacingOccurrences(of: "\"bluetooth_address\"", with: "\"bluetooth_adress\"")) == nil)
        #expect(try read(identity(), "[1]") == nil)
        #expect(try read(identity(), "not json") == nil)
        // A member of another kind.
        #expect(try read(identity(), "{\"schema\": 1, \"serialno\": 5, \"bluetooth_address\": \"\(address)\", \"bluetooth_salt\": \"\(salt)\"}") == nil)
        #expect(try read("{\"schema\": 1}", bluetooth()) == nil)
    }

    @Test func anAddressThatIsNotLocallyAdministeredAndUnicastGivesNothing() throws {
        for bad in [
            "00:51:62:73:84:95", "01:51:62:73:84:95", "03:51:62:73:84:95", "0b:51:62:73:84:95", "0f:51:62:73:84:95",
            "02:00:00:00:00:00".replacingOccurrences(of: "02", with: "00"),
            "0a-51-62-73-84-95", "0a:51:62:73:84", "0a:51:62:73:84:95:aa", "0a:51:62:73:84:9", "0a:51:62:73:84:gg",
            "+a:51:62:73:84:95", " 0a:51:62:73:84:95",
        ] {
            #expect(try read(identity(), bluetooth(address: bad)) == nil, "\(bad)")
        }
        // The address of no installation.
        #expect(try read(identity(), bluetooth(address: "02:00:00:00:00:00")) == nil)
        #expect(try read(identity(), bluetooth(address: "02:00:00:00:00:01")) != nil)
        for good in ["02:51:62:73:84:95", "06:51:62:73:84:95", "fe:51:62:73:84:95", "FA:51:62:73:84:95"] {
            #expect(try read(identity(), bluetooth(address: good)) != nil, "\(good)")
        }
    }

    @Test func aSaltThatIsNotSixtyFourDigitsOfAValueGivesNothing() throws {
        #expect(try read(identity(), bluetooth(salt: String(repeating: "0", count: 64))) == nil)
        #expect(try read(identity(), bluetooth(salt: String(salt.dropFirst()))) == nil)
        #expect(try read(identity(), bluetooth(salt: salt + "0")) == nil)
        #expect(try read(identity(), bluetooth(salt: String(repeating: "g", count: 64))) == nil)
        #expect(try read(identity(), bluetooth(salt: "-" + salt.dropFirst())) == nil)
        #expect(try read(identity(), bluetooth(salt: String(repeating: "0", count: 63) + "1")) != nil)
    }

    // MARK: Whether the start saved its identity

    @Test func aStartThatCouldNotTakeTheLockHasNotSavedItsValuesSoTheFilesAreNotTheStarts() throws {
        #expect(try read(identity(), bluetooth(), lock: true) != nil)
        // Valid files and nothing usable at the lock's name: the runtime took values it did not keep.
        #expect(try read(identity(), bluetooth(), lock: false) == nil)
        for kind in ["directory", "link", "pipe"] {
            let (files, remove) = try directory()
            defer { remove() }
            try Data(identity().utf8).write(to: files.identity)
            try Data(bluetooth().utf8).write(to: files.bluetooth)
            let lock = files.directory.appendingPathComponent("identity.lock")
            switch kind {
            case "directory": try FileManager.default.createDirectory(at: lock, withIntermediateDirectories: false)
            case "link":
                let target = files.directory.appendingPathComponent("elsewhere")
                try Data().write(to: target)
                try FileManager.default.createSymbolicLink(at: lock, withDestinationURL: target)
            default: #expect(mkfifo(lock.path, 0o600) == 0)
            }
            #expect(ControllerIdentity.reading(identityFile: files.identity) == nil, "\(kind) at the lock")
        }
    }

    // MARK: The runtime's grammar

    @Test func aMemberTwiceIsRefusedAsTheRuntimeRefusesIt() throws {
        let twice = "{\"schema\": 1, \"serialno\": \"\(serial)\", \"bluetooth_address\": \"\(address)\", "
        #expect(try read(identity(), twice + "\"bluetooth_salt\": \"\(salt)\", \"bluetooth_salt\": \"\(salt)\"}") == nil)
        #expect(try read(identity(), twice + "\"schema\": 1, \"bluetooth_salt\": \"\(salt)\"}") == nil)
        // Four members, one of them twice and one missing.
        #expect(try read(identity(), twice + "\"schema\": 1}") == nil)
        // The identity file the same: three members, one twice.
        let bluetoothFile = bluetooth()
        #expect(try read("{\"schema\": 1, \"schema\": 1, \"serialno\": \"\(serial)\"}", bluetoothFile) == nil)
        #expect(try read("{\"schema\": 1, \"serialno\": \"\(serial)\", \"serialno\": \"\(serial)\"}", bluetoothFile) == nil)
        #expect(
            try read(
                "{\"ethernet_mac\": \"02:1a:2b:3c:4d:5e\", \"schema\": 1, \"serialno\": \"\(serial)\", \"serialno\": \"zzzzzz\"}",
                bluetoothFile) == nil)
    }

    @Test func theIdentityFileMustBeWhatTheRuntimeAccepts() throws {
        func identity(
            schema: String = "1", serial owner: String? = nil, mac: String = "02:1a:2b:3c:4d:5e", extra: String = ""
        ) -> String {
            "{\"ethernet_mac\": \"\(mac)\", \"schema\": \(schema), \"serialno\": \"\(owner ?? serial)\"\(extra)}"
        }
        #expect(try read(identity(), bluetooth()) != nil)
        #expect(try read(identity(schema: "2"), bluetooth()) == nil)
        #expect(try read(identity(extra: ", \"other\": 1"), bluetooth()) == nil)
        // The serial: 6 to 20 letters and digits, and not "unknown".
        for bad in ["abc12", String(repeating: "a", count: 21), "abc-123", "unknown", "UnKnown"] {
            #expect(try read(identity(serial: bad), bluetooth(owner: bad)) == nil, "\(bad)")
        }
        #expect(try read(identity(serial: "abc123"), bluetooth(owner: "abc123")) != nil)
        // The ethernet address: unicast, locally administered, and none of the network's own.
        for bad in [
            "00:1a:2b:3c:4d:5e", "03:1a:2b:3c:4d:5e", "02:00:00:00:00:00", "52:54:00:12:34:56", "02:15:b2:00:00:00",
            "52:55:0a:00:02:01", "52:55:0a:00:02:ff", "02-1a-2b-3c-4d-5e",
        ] {
            #expect(try read(identity(mac: bad), bluetooth()) == nil, "\(bad)")
        }
        #expect(try read(identity(mac: "52:55:0a:00:03:01"), bluetooth()) != nil)
    }

    @Test func theFlatObjectGrammarIsTheRuntimesAndNoMore() {
        func parses(_ text: String) -> Bool { RuntimeIdentityFiles.parse(Data(text.utf8)) != nil }
        #expect(parses("{}"))
        #expect(parses(" \t\r\n{ \"a\" : 1 , \"b\" :\"c d\" } \n"))
        #expect(parses("{\"a\": 123456789}"))
        #expect(parses("{\"a\": 0}"))
        for bad in [
            "{\"a\": 1234567890}", "{\"a\": 01}", "{\"a\": -1}", "{\"a\": 1.5}", "{\"a\": 1e3}", "{\"a\": +1}", "{\"a\": true}",
            "{\"a\": null}", "{\"a\": \"\\u0041\"}", "{\"a\": \"x\\ny\"}", "{\"a\": \"\u{7f}\"}", "{\"a\": \"\u{e9}\"}",
            "{\"a\": \"tab\there\"}", "{\"a\": 1,}", "{,}", "{\"a\": 1} x", "{\"a\": 1}{", "{\"a\" 1}", "{a: 1}",
            "{\"a\": [1]}", "{\"a\": {}}", "[]", "", " ", "{\"a\": 1", "{\"a\": \"x", "/* c */ {}", "{\"a\": 1} // c",
            "{\"a\": \"x\u{0}y\"}",
        ] {
            #expect(!parses(bad), "\(bad)")
        }
        #expect(RuntimeIdentityFiles.parse(Data("{\"a\": \"x\", \"b\": 7}".utf8)) == [
            .init(key: "a", value: .text("x")), .init(key: "b", value: .number(7)),
        ])
    }

    // MARK: Values for the run alone

    @Test func theRunsOwnValuesAreUnicastLocallyAdministeredAndDifferBetweenRuns() {
        var seen: Set<[UInt8]> = []
        var salts: Set<[UInt8]> = []
        for _ in 0..<50 {
            let values = ControllerIdentity.runOnly()
            #expect(!values.fromFile)
            #expect(values.address.type == 0)
            let octets = values.addressOctets
            #expect(octets.count == 6 && (octets[0] & 0x03) == 0x02 && octets != [0x02, 0, 0, 0, 0, 0])
            #expect(values.salt.count == 32 && values.salt.contains { $0 != 0 })
            seen.insert(octets)
            salts.insert(values.salt)
        }
        #expect(seen.count == 50 && salts.count == 50)
        // A source that gives zeros gives no zero salt.
        let zeros = ControllerIdentity.runOnly(random: { [UInt8](repeating: 0, count: $0) })
        #expect(zeros.salt[0] == 1 && (zeros.addressOctets[0] & 0x03) == 0x02)
    }

    // MARK: The identifiers

    @Test func theRunsControllerValuesJoinTheStartLogsOnceAndTheFilesValuesStay() {
        var identifiers = GuestIdentifiers(
            hardwareAddresses: [[0x02, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e], [0x0a, 0x51, 0x62, 0x73, 0x84, 0x95]], bluetoothSalt: salt)
        identifiers.add(controllerAddress: [0x0a, 0x51, 0x62, 0x73, 0x84, 0x95], salt: salt.uppercased())
        #expect(identifiers.hardwareAddresses.count == 2 && identifiers.bluetoothSalts == [salt])
        identifiers.add(controllerAddress: [0x06, 1, 2, 3, 4, 5], salt: String(repeating: "ab", count: 32))
        #expect(identifiers.hardwareAddresses.count == 3)
        #expect(identifiers.bluetoothSalts == [salt, String(repeating: "ab", count: 32)])
        #expect(identifiers.bluetoothSalt == salt)
        identifiers.add(controllerAddress: [1, 2, 3], salt: "x")
        #expect(identifiers.hardwareAddresses.count == 3)
    }

    // MARK: Starting

    @Test func theBitIsAskedForOnlyWhenEveryConditionHolds() {
        var asked = 0
        for switchOn in [false, true] {
            for authorization in [BluetoothAuthorization.notDetermined, .restricted, .denied, .allowedAlways] {
                for offers in [false, true] {
                    for compiled in [false, true] {
                        for simulator in [false, true] {
                            let requested = BluetoothStart.requested(
                                switchOn: switchOn, authorization: authorization, releaseOffers: offers, compiledIn: compiled,
                                simulator: simulator, availability: .on)
                            let all = switchOn && authorization == .allowedAlways && offers && compiled && !simulator
                            #expect(requested == all)
                            if requested { asked += 1 }
                        }
                    }
                }
            }
        }
        #expect(asked == 1)
    }

    @Test func aGuestStoredBeforeTheSwitchExistedHasItOffAndTheChoiceIsKept() throws {
        let stored = Data(
            "{\"cores\":4,\"memoryMiB\":3072,\"capacityGiB\":16,\"microphone\":false,\"includeInBackups\":false}".utf8)
        #expect(try JSONDecoder().decode(Guest.self, from: stored).bluetooth == false)
        #expect(Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16).bluetooth == false)
        var guest = Guest(cores: 4, memoryMiB: 3072, capacityGiB: 16)
        guest.bluetooth = true
        let again = try JSONDecoder().decode(Guest.self, from: JSONEncoder().encode(guest))
        #expect(again.bluetooth && again == guest)
    }

    // MARK: Whether the start used the pair

    /// A start's preparation of the installation, as the test plays it: what the application saw before, and what the
    /// runtime then did to the files (it replaces a file, as it does, by a new file that takes the name).
    private struct StartRig {
        let files: InstanceFiles
        let remove: () -> Void
        var before: IdentityObservation?

        func put(_ text: String, at url: URL) throws {
            try Data(text.utf8).write(to: url, options: .atomic)
        }

        func choose() -> ControllerIdentity.Choice {
            ControllerIdentity.choose(identityFile: files.identity, before: before)
        }
    }

    private func installation(
        diskBefore: Bool, identityBefore: Bool = true, bluetoothBefore: Bool = true, look: Bool = true
    ) throws -> StartRig {
        let (files, remove) = try directory()
        if identityBefore { try Data(identity().utf8).write(to: files.identity) }
        if bluetoothBefore { try Data(bluetooth().utf8).write(to: files.bluetooth) }
        if diskBefore { try Data([0]).write(to: files.data) }
        try makeLock(files)
        var rig = StartRig(files: files, remove: remove)
        if look { rig.before = IdentityObservation.read(identityFile: files.identity) }
        return rig
    }

    /// What the runtime writes for a new identity: its own serial number and address, and Bluetooth values bound to it.
    private func replaceBoth(_ rig: StartRig, serial newSerial: String = "f9e8d7c6b5a40312") throws {
        try rig.put(identity(serial: newSerial), at: rig.files.identity)
        try rig.put(
            bluetooth(owner: newSerial, address: "0e:11:22:33:44:55", salt: String(repeating: "5a", count: 32)),
            at: rig.files.bluetooth)
    }

    /// What anything may do to a file without changing what it holds.
    private func touch(_ url: URL) throws {
        try FileManager.default.setAttributes([.modificationDate: Date(timeIntervalSince1970: 1_000_000)], ofItemAtPath: url.path)
        try FileManager.default.setAttributes([.posixPermissions: 0o640], ofItemAtPath: url.path)
    }

    private func expectNew(_ choice: ControllerIdentity.Choice, _ message: Comment) {
        guard case .installation(let values) = choice else {
            Issue.record(message)
            return
        }
        #expect(values.addressOctets == [0x0e, 0x11, 0x22, 0x33, 0x44, 0x55], message)
    }

    @Test func aDataDiskThatWasThereKeepsThePairThatIsStillThere() throws {
        let rig = try installation(diskBefore: true)
        defer { rig.remove() }
        guard case .installation(let values) = rig.choose() else {
            Issue.record("a healthy existing disk with an unchanged pair is the start's")
            return
        }
        #expect(values.addressOctets == [0x0a, 0x51, 0x62, 0x73, 0x84, 0x95])
        #expect(values.fromFile)
        // The start grew the disk, which makes it another file: the pair is still the one the start kept.
        try Data([0, 0]).write(to: rig.files.data, options: .atomic)
        #expect(rig.choose() == .installation(values))
        // Nothing else touched the files but their metadata.
        try touch(rig.files.identity)
        try touch(rig.files.bluetooth)
        #expect(rig.choose() == .installation(values))
    }

    @Test func aPairReplacedAfterTheRuntimeReadItHasNoControllerForTheStart() throws {
        // The runtime kept the pair that was there; another pair stands when the application reads.
        let rig = try installation(diskBefore: true)
        defer { rig.remove() }
        try replaceBoth(rig)
        #expect(rig.choose() == .unconfirmed)
        // The same values in new files are the same pair, but not the files the start read.
        let same = try installation(diskBefore: true)
        defer { same.remove() }
        try same.put(identity(), at: same.files.identity)
        #expect(same.choose() == .unconfirmed)
        // One file of the pair alone.
        let one = try installation(diskBefore: true)
        defer { one.remove() }
        try one.put(bluetooth(address: "0e:11:22:33:44:55"), at: one.files.bluetooth)
        #expect(one.choose() == .unconfirmed)
    }

    @Test func aPairReplacedBeforeTheApplicationLookedIsTheOneTheStartKept() throws {
        // The reversed order of the same two events: the replacement came first, the look saw it, the runtime kept it.
        let rig = try installation(diskBefore: true, look: false)
        defer { rig.remove() }
        try replaceBoth(rig)
        var observed = rig
        observed.before = IdentityObservation.read(identityFile: rig.files.identity)
        expectNew(observed.choose(), "the pair that stood at the look and still stands is the start's")
    }

    @Test func aNewDataDiskWhoseIdentityFileTheStartCouldNotReplaceHasNoControllerForTheStart() throws {
        // A usable pair of an earlier installation, a usable lock, and a start that made the disk and took new values
        // it could not save: the files are the old ones, and the guest must not read their address.
        let rig = try installation(diskBefore: false)
        defer { rig.remove() }
        try Data([0]).write(to: rig.files.data)
        #expect(ControllerIdentity.reading(identityFile: rig.files.identity) != nil)
        #expect(rig.choose() == .unconfirmed)
    }

    @Test func aChangeOfTheOldFilesMetadataOnlyIsNoEvidenceThatTheStartWroteThem() throws {
        // Before the failed replacement, after it, and both: the files hold what they held.
        for (before, after) in [(true, false), (false, true), (true, true)] {
            let rig = try installation(diskBefore: false)
            defer { rig.remove() }
            if before { try touch(rig.files.identity) }
            try Data([0]).write(to: rig.files.data)
            if after {
                try touch(rig.files.identity)
                try touch(rig.files.bluetooth)
            }
            #expect(rig.choose() == .unconfirmed, "before: \(before), after: \(after)")
        }
    }

    @Test func theSameValuesInNewFilesAreNoEvidenceThatTheStartWroteThem() throws {
        // Files that took the names again with what they held: the replacement is not the runtime's new identity.
        let rig = try installation(diskBefore: false)
        defer { rig.remove() }
        try Data([0]).write(to: rig.files.data)
        try rig.put(identity(), at: rig.files.identity)
        try rig.put(bluetooth(), at: rig.files.bluetooth)
        #expect(rig.choose() == .unconfirmed)
    }

    @Test func aNewDataDiskWhoseFilesTheStartReplacedGivesTheNewPair() throws {
        let rig = try installation(diskBefore: false)
        defer { rig.remove() }
        try Data([0]).write(to: rig.files.data)
        try replaceBoth(rig)
        expectNew(rig.choose(), "the new pair is the start's")
    }

    @Test func aNewDataDiskWithNoFilesBeforeAndANewPairAfterGivesTheNewPair() throws {
        let rig = try installation(diskBefore: false, identityBefore: false, bluetoothBefore: false)
        defer { rig.remove() }
        try Data([0]).write(to: rig.files.data)
        try replaceBoth(rig)
        expectNew(rig.choose(), "a usable pair the start wrote is the start's")
    }

    @Test func aNewDiskWhoseBluetoothFileAloneChangedIsNotTheStartsEither() throws {
        // The runtime makes a new identity for a new disk: a pair under the old identity file is not its work.
        let rig = try installation(diskBefore: false)
        defer { rig.remove() }
        try Data([0]).write(to: rig.files.data)
        try rig.put(bluetooth(address: "0e:11:22:33:44:55"), at: rig.files.bluetooth)
        #expect(rig.choose() == .unconfirmed)
    }

    @Test func aDiskThatWasThereWhoseBluetoothFileTheStartMadeGivesThePair() throws {
        let rig = try installation(diskBefore: true, bluetoothBefore: false)
        defer { rig.remove() }
        try rig.put(bluetooth(address: "0e:11:22:33:44:55"), at: rig.files.bluetooth)
        expectNew(rig.choose(), "the values the start made for the identity it kept are the start's")
        // And a damaged file it replaced.
        let damaged = try installation(diskBefore: true)
        defer { damaged.remove() }
        try damaged.put("{}", at: damaged.files.bluetooth)
        var again = damaged
        again.before = IdentityObservation.read(identityFile: damaged.files.identity)
        try again.put(bluetooth(address: "0e:11:22:33:44:55"), at: again.files.bluetooth)
        expectNew(again.choose(), "the replaced file is the start's")
    }

    @Test func aDirectoryThatCouldNotBeLookedAtBeforeTheStartGivesNoControllerForIt() throws {
        try #require(getuid() != 0)
        for diskBefore in [true, false] {
            let rig = try installation(diskBefore: diskBefore, look: false)
            defer { rig.remove() }
            let directory = rig.files.directory.path
            try FileManager.default.setAttributes([.posixPermissions: 0], ofItemAtPath: directory)
            var unreadable = rig
            unreadable.before = IdentityObservation.read(identityFile: rig.files.identity)
            try FileManager.default.setAttributes([.posixPermissions: 0o700], ofItemAtPath: directory)
            #expect(unreadable.before?.complete == false)
            #expect(unreadable.choose() == .unconfirmed, "disk before: \(diskBefore)")
        }
    }

    @Test func aFileThatCouldNotBeOpenedBeforeTheStartGivesNoControllerForIt() throws {
        try #require(getuid() != 0)
        let rig = try installation(diskBefore: true, look: false)
        defer { rig.remove() }
        try FileManager.default.setAttributes([.posixPermissions: 0], ofItemAtPath: rig.files.identity.path)
        var unreadable = rig
        unreadable.before = IdentityObservation.read(identityFile: rig.files.identity)
        try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: rig.files.identity.path)
        #expect(unreadable.before?.identity == .unknown)
        #expect(unreadable.choose() == .unconfirmed)
    }

    @Test func aDirectoryThatCannotBeLookedAtAfterTheStartHasTheRunsOwnValues() throws {
        try #require(getuid() != 0)
        let rig = try installation(diskBefore: true)
        defer { rig.remove() }
        let directory = rig.files.directory.path
        try FileManager.default.setAttributes([.posixPermissions: 0], ofItemAtPath: directory)
        defer { try? FileManager.default.setAttributes([.posixPermissions: 0o700], ofItemAtPath: directory) }
        #expect(rig.choose() == .runOnly)
    }

    @Test func noObservationBeforeTheStartIsNoEvidenceForAUsablePair() throws {
        let rig = try installation(diskBefore: true, look: false)
        defer { rig.remove() }
        #expect(rig.choose() == .unconfirmed)
    }

    @Test func aLookThatChangedWhileTheFilesWereReadIsNoEvidence() throws {
        let rig = try installation(diskBefore: true)
        defer { rig.remove() }
        var before = try #require(rig.before)
        before.stable = false
        #expect(!IdentityObservation.startUsedThePair(before: before, now: IdentityObservation.read(identityFile: rig.files.identity)))
        var now = IdentityObservation.read(identityFile: rig.files.identity)
        #expect(IdentityObservation.startUsedThePair(before: rig.before!, now: now))
        now.stable = false
        #expect(!IdentityObservation.startUsedThePair(before: rig.before!, now: now))
    }

    @Test func aPairThatIsNotUsableIsTheRunsOwnWhateverWasObserved() throws {
        let rig = try installation(diskBefore: false)
        defer { rig.remove() }
        try Data([0]).write(to: rig.files.data)
        try rig.put("{}", at: rig.files.bluetooth)
        #expect(rig.choose() == .runOnly)
        #expect(ControllerIdentity.choose(identityFile: rig.files.identity, before: nil) == .runOnly)
    }

    @Test func aNameThatCannotBeLookedAtIsUnknownAndAMissingOneIsAbsent() throws {
        let missing = URL(fileURLWithPath: "/nonexistent-\(UUID().uuidString)/identity.json")
        let observed = IdentityObservation.read(identityFile: missing)
        #expect(observed.dataDisk == .absent && observed.identity == .absent && observed.bluetooth == .absent)
        #expect(observed.pair == nil && observed.complete)
        // A start that makes the files of a directory that was not there before has written them.
        let rig = try installation(diskBefore: false, identityBefore: false, bluetoothBefore: false, look: false)
        defer { rig.remove() }
        try replaceBoth(rig)
        var fresh = rig
        fresh.before = observed
        expectNew(fresh.choose(), "a pair that the start made is the start's")
    }
}

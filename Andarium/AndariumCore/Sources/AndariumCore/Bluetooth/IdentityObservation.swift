// SPDX-License-Identifier: GPL-2.0-or-later

import Darwin
import Foundation

/// What the application saw of an installation's identity files and data disk, at a moment: before the runtime's start
/// prepared the installation, and after it, to tell whether the pair of files holds the values this start used.
///
/// The application cannot ask the runtime which values it used (`IdentityOutcome` in
/// `darwin/device/block/android_identity.cpp` stays in the runtime), so it infers them from the files and fails closed
/// where the files do not say:
/// - On a data disk that was there, a valid pair is kept: the start used the pair that was there, and it is the
///   start's if the files are still that pair (the same two files, the same values).
/// - Otherwise (a new disk, or no valid pair to keep) the runtime makes new values and writes them, or leaves the files
///   as they were when it cannot. Values that differ from what was there, in files that replaced the old ones, are
///   therefore the runtime's; the same values are another installation's, and nothing else tells them apart (not a
///   file's metadata, which anything can touch).
/// - Without a complete look at both moments (a name that could not be examined or opened, a file that changed while it
///   was read) the application cannot tell what the runtime read or wrote, and the start has no controller.
public struct IdentityObservation: Equatable, Sendable {
    /// What a look at a name found.
    public enum Look: Equatable, Sendable {
        case absent
        /// There, as this file: a file the runtime replaces is another file.
        case present(device: UInt64, inode: UInt64)
        /// Not looked at: the name could not be examined, or a file there could not be opened for reading.
        case unknown

        var isPresent: Bool { if case .present = self { true } else { false } }
    }

    public var dataDisk: Look
    public var identity: Look
    public var bluetooth: Look
    /// The values the two files hold when they satisfy the runtime's reader, the lock apart.
    public var pair: ControllerIdentity?
    /// The lock beside the identity file is a regular file (the runtime takes it for a start that saves).
    public var lockUsable: Bool
    /// The names looked the same before and after the files were read.
    public var stable: Bool

    public init(dataDisk: Look, identity: Look, bluetooth: Look, pair: ControllerIdentity?, lockUsable: Bool, stable: Bool = true) {
        self.dataDisk = dataDisk
        self.identity = identity
        self.bluetooth = bluetooth
        self.pair = pair
        self.lockUsable = lockUsable
        self.stable = stable
    }

    /// The values a controller may have from the files: those of a pair whose lock the runtime could take.
    var usablePair: ControllerIdentity? { lockUsable ? pair : nil }

    /// Every name was looked at and the files held still while they were read.
    var complete: Bool { stable && ![dataDisk, identity, bluetooth].contains(.unknown) }

    /// The files as they are now, as the runtime names them beside the identity file.
    public static func read(identityFile: URL) -> IdentityObservation {
        let directory = identityFile.deletingLastPathComponent()
        let disk = directory.appendingPathComponent(InstanceFiles.dataDisk)
        let sibling = directory.appendingPathComponent(InstanceFiles.bluetoothFile)
        func looks() -> [Look] { [look(disk, reading: false), look(identityFile, reading: true), look(sibling, reading: true)] }
        let first = looks()
        let pair = ControllerIdentity.filesHold(identityFile: identityFile)
        let lock = RuntimeIdentityFiles.lockUsable(besideIdentity: identityFile)
        let second = looks()
        return IdentityObservation(
            dataDisk: second[0], identity: second[1], bluetooth: second[2], pair: pair, lockUsable: lock, stable: first == second)
    }

    private static func look(_ file: URL, reading: Bool) -> Look {
        var details = stat()
        guard lstat(file.path, &details) == 0 else { return errno == ENOENT || errno == ENOTDIR ? .absent : .unknown }
        if reading, (details.st_mode & mode_t(S_IFMT)) == mode_t(S_IFREG) {
            let descriptor = open(file.path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)
            guard descriptor >= 0 else { return .unknown }
            close(descriptor)
        }
        return .present(device: UInt64(bitPattern: Int64(details.st_dev)), inode: UInt64(details.st_ino))
    }

    /// Whether the pair `now` is the one the start that began from `before` used.
    static func startUsedThePair(before: IdentityObservation, now: IdentityObservation) -> Bool {
        guard before.complete, now.complete, let pair = now.usablePair else { return false }
        if before.dataDisk.isPresent, let kept = before.pair {
            // The runtime keeps a valid pair of a disk that was there. A grown disk is another file: only that it is
            // there counts.
            return now.dataDisk.isPresent && now.identity == before.identity && now.bluetooth == before.bluetooth && pair == kept
        }
        // New values: the runtime wrote them, as files that replaced the old ones, or could not and left the files,
        // which then hold what they held. A new disk takes a new identity, so its identity file is one of them.
        guard pair != before.pair else { return false }
        if !before.dataDisk.isPresent { return now.identity != before.identity }
        return now.identity != before.identity || now.bluetooth != before.bluetooth
    }
}

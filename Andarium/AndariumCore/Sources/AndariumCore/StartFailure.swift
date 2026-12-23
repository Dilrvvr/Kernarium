// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

/// What a start that could not go on is known to have met, where the failure
/// screen says something of its own for it. The runtime says it with a result
/// of its own, or the application knows it from what failed. A memory the
/// device would not give is not one of these (`RunEnd.memoryRefusedMiB`).
public enum StartCause: Equatable, Sendable {
    /// This copy of Andarium could not load what it needs.
    case damagedApp
    /// The device has no space for the virtual machine's files.
    case noSpace
    /// The virtual machine's files could not be prepared or were not accepted.
    case unpreparedFiles
    /// The cameras and the virtual machine need more graphics memory than the
    /// device allows.
    case cameraMemory
    /// The release's root boot image is missing or damaged, which only a start
    /// with Root reads.
    case rootImage
    /// The device ran out of memory while starting, other than for the guest's
    /// own memory.
    case outOfMemory
    /// The virtual machine's setup for this boot failed.
    case setupFailed
    /// The engine does not take the setup this start asked for.
    case unsupportedSetup
    /// There was no display to start on.
    case screenNotReady
    /// The run failed before Android booted and nothing says why.
    case unexplained
}

/// Which words and buttons the failure screen has for a run's end.
public enum EndCard: Equatable, Sendable {
    /// This installation was signed without a capability its memory needs.
    case missingCapability(EntitlementNotice, refusedMiB: Int, canLowerMemory: Bool)
    /// No size of memory fits at all, and no capability is reported missing.
    case noMemoryRoom(offersHowToFix: Bool)
    /// The device would not give this size, and a smaller one is offered.
    case memoryRefused(miB: Int)
    /// The device would not give the smallest size offered.
    case memoryRefusedAtMinimum
    case damagedApp
    case unpreparedFiles
    case noSpace
    case cameraMemory
    case outOfMemory
    case setupFailed
    case unsupportedSetup
    case screenNotReady
    /// A start with Root failed, and Root is paused for the next start.
    case rootPaused
    /// Android kept restarting.
    case restartLoop
    /// The start failed, with no way out of its own but to start again.
    case couldNotStart
    case stoppedByUser
    case stoppedUnexpectedly

    /// The card for `end`. `leastOfferedMiB` is the bottom of the memory ruler
    /// (`MemoryPolicy.minimumMiB`).
    public init(_ end: RunEnd, leastOfferedMiB: Int, entitlements: MemoryEntitlements, installation: Installation) {
        if let refusedMiB = end.memoryRefusedMiB {
            let canLower = end.canLowerMemory(leastOfferedMiB: leastOfferedMiB)
            if let notice = EntitlementNotice.explaining(end, entitlements: entitlements) {
                self = .missingCapability(notice, refusedMiB: refusedMiB, canLowerMemory: canLower)
            } else if refusedMiB == 0 {
                // A signature that could not be read may still be the cause, which the notes on
                // sideloading say how to fix; they are not for an installation from AltStore PAL.
                let unread = MemoryCapability.allCases.contains { entitlements.status(of: $0) == .unknown }
                self = .noMemoryRoom(offersHowToFix: unread && installation != .altStorePAL)
            } else {
                self = canLower ? .memoryRefused(miB: refusedMiB) : .memoryRefusedAtMinimum
            }
            return
        }
        switch end.cause {
        case .damagedApp: self = .damagedApp
        case .noSpace: self = .noSpace
        case .unpreparedFiles: self = .unpreparedFiles
        case .cameraMemory: self = .cameraMemory
        case .rootImage: self = end.rootPaused ? .rootPaused : .couldNotStart
        case .outOfMemory: self = end.rootPaused ? .rootPaused : .outOfMemory
        case .setupFailed: self = end.rootPaused ? .rootPaused : .setupFailed
        case .unsupportedSetup: self = end.rootPaused ? .rootPaused : .unsupportedSetup
        case .screenNotReady: self = end.rootPaused ? .rootPaused : .screenNotReady
        case .unexplained, nil:
            if end.rootPaused {
                self = .rootPaused
            } else if end.restartedInALoop {
                self = .restartLoop
            } else if end.startFailure != nil || end.cause == .unexplained {
                self = .couldNotStart
            } else {
                self = end.stoppedByUser ? .stoppedByUser : .stoppedUnexpectedly
            }
        }
    }

    /// Whether the screen offers "How to fix", the notes on sideloading.
    public func offersHowToFix(installation: Installation) -> Bool {
        switch self {
        case .missingCapability: EntitlementNotice.offersHowToFix(installation: installation)
        case .noMemoryRoom(let offers): offers
        default: false
        }
    }
}

/// Whether `error` says the device has no room for a file, in the words of
/// whichever layer it came through.
public func isOutOfSpace(_ error: any Error) -> Bool {
    if let unfinished = error as? SnapshotRestoreUnfinished { return isOutOfSpace(unfinished.cause) }
    if let refusal = error as? SnapshotRefusal { return refusal == .notEnoughSpace }
    if let storage = error as? StorageError, case .notEnoughSpace = storage { return true }
    if let clone = error as? CloneFile.Failure { return clone.code == ENOSPC || clone.code == EDQUOT }
    let bridged = error as NSError
    if bridged.domain == NSCocoaErrorDomain, bridged.code == NSFileWriteOutOfSpaceError { return true }
    if bridged.domain == NSPOSIXErrorDomain, bridged.code == Int(ENOSPC) || bridged.code == Int(EDQUOT) { return true }
    if let underlying = bridged.userInfo[NSUnderlyingErrorKey] as? any Error { return isOutOfSpace(underlying) }
    return false
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore
import Testing

@testable import AndariumCore

/// Which card the failure screen has for each way a run can end, and what says
/// the device had no room for a file.
struct StartFailureTests {
    private static let unreadable = MemoryEntitlements(
        increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown)
    private static let halfRead = MemoryEntitlements(
        increasedMemoryLimit: .present, extendedVirtualAddressing: .unknown)
    private static let bothPresent = MemoryEntitlements(
        increasedMemoryLimit: .present, extendedVirtualAddressing: .present)
    private static let noLimit = MemoryEntitlements(
        increasedMemoryLimit: .missing, extendedVirtualAddressing: .notApplicable)

    private static func card(
        _ end: RunEnd, least: Int = 1536, entitlements: MemoryEntitlements = .notApplicable,
        installation: Installation = .standalone
    ) -> EndCard {
        EndCard(end, leastOfferedMiB: least, entitlements: entitlements, installation: installation)
    }

    /// The card of every cause the runtime or the application names.
    @Test(arguments: [
        (StartCause.damagedApp, EndCard.damagedApp),
        (.noSpace, .noSpace),
        (.unpreparedFiles, .unpreparedFiles),
        (.cameraMemory, .cameraMemory),
        (.outOfMemory, .outOfMemory),
        (.setupFailed, .setupFailed),
        (.unsupportedSetup, .unsupportedSetup),
        (.screenNotReady, .screenNotReady),
        (.unexplained, .couldNotStart),
    ])
    func eachCauseHasItsCard(cause: StartCause, card: EndCard) {
        #expect(Self.card(RunEnd(result: -1, cause: cause)) == card)
        // A start that ended before the runtime ran keeps the card of what it met.
        #expect(Self.card(RunEnd(result: -1, startFailure: "why", beforeRuntime: true, cause: cause)) == card)
    }

    /// A start with Root that paused it says so, whatever else it met.
    @Test(arguments: [StartCause.outOfMemory, .setupFailed, .unsupportedSetup, .screenNotReady])
    func aPausedRootComesBeforeTheWordsOfTheCause(cause: StartCause) {
        #expect(Self.card(RunEnd(result: -4, cause: cause, rootPaused: true)) == .rootPaused)
    }

    @Test func aStartThatEndedBeforeTheRuntimeWithNoCauseCouldNotStart() {
        #expect(Self.card(RunEnd(result: -1, startFailure: "the display is not ready")) == .couldNotStart)
    }

    /// The root image ends a start with Root, which pauses it: the card says so, and where nothing paused Root
    /// there is nothing to say of it.
    @Test func aBadRootImageSaysRootIsPaused() {
        #expect(Self.card(RunEnd(result: -107, cause: .rootImage, rootPaused: true)) == .rootPaused)
        #expect(Self.card(RunEnd(result: -107, cause: .rootImage)) == .couldNotStart)
    }

    @Test func aRestartLoopSaysSoUnlessItPausedRoot() {
        #expect(Self.card(RunEnd(result: -100, restartedInALoop: true)) == .restartLoop)
        #expect(Self.card(RunEnd(result: -100, restartedInALoop: true, rootPaused: true)) == .rootPaused)
        // A start with Root that paused it for another end (the kernel's own failure) says so too.
        #expect(Self.card(RunEnd(result: -4, cause: .unexplained, rootPaused: true)) == .rootPaused)
        #expect(Self.card(RunEnd(result: 1, rootPaused: true)) == .rootPaused)
    }

    @Test func otherEndsStayAsTheyWere() {
        #expect(Self.card(RunEnd(result: -5, stoppedByUser: true)) == .stoppedByUser)
        #expect(Self.card(RunEnd(result: 7)) == .stoppedUnexpectedly)
        #expect(Self.card(RunEnd(result: -11)) == .stoppedUnexpectedly)
    }

    /// The memory refusals come before any other cause: the missing capability, no room at all, a smaller size,
    /// and none smaller.
    @Test func aRefusalForMemoryHasItsOwnCards() {
        let refused = RunEnd(result: -101, memoryRefusedMiB: 2560, cause: .unexplained)
        #expect(Self.card(refused) == .memoryRefused(miB: 2560))
        #expect(Self.card(refused, least: 2560) == .memoryRefusedAtMinimum)
        #expect(Self.card(refused, least: 4096) == .memoryRefusedAtMinimum)
        #expect(
            Self.card(refused, entitlements: Self.noLimit)
                == .missingCapability(.increasedMemoryLimit, refusedMiB: 2560, canLowerMemory: true))
        #expect(
            Self.card(refused, least: 2560, entitlements: Self.noLimit)
                == .missingCapability(.increasedMemoryLimit, refusedMiB: 2560, canLowerMemory: false))
    }

    /// No size fits: How to fix only where the signature could not be read, and never from AltStore PAL.
    @Test func noRoomOffersHowToFixOnlyForASignatureThatCouldNotBeRead() {
        let none = RunEnd(result: -1, memoryRefusedMiB: 0)
        for installation in [Installation.standalone, .hosted] {
            #expect(
                Self.card(none, least: 0, entitlements: Self.unreadable, installation: installation)
                    == .noMemoryRoom(offersHowToFix: true), "\(installation)")
            #expect(
                Self.card(none, least: 0, entitlements: Self.halfRead, installation: installation)
                    == .noMemoryRoom(offersHowToFix: true), "\(installation)")
            #expect(
                Self.card(none, least: 0, entitlements: Self.bothPresent, installation: installation)
                    == .noMemoryRoom(offersHowToFix: false), "\(installation)")
            #expect(
                Self.card(none, least: 0, installation: installation) == .noMemoryRoom(offersHowToFix: false),
                "\(installation)")
        }
        #expect(
            Self.card(none, least: 0, entitlements: Self.unreadable, installation: .altStorePAL)
                == .noMemoryRoom(offersHowToFix: false))
    }

    @Test func howToFixIsOfferedWhereTheNotesApply() {
        let missing = EndCard.missingCapability(.increasedMemoryLimit, refusedMiB: 2560, canLowerMemory: true)
        #expect(missing.offersHowToFix(installation: .standalone))
        #expect(missing.offersHowToFix(installation: .hosted))
        #expect(!missing.offersHowToFix(installation: .altStorePAL))
        #expect(EndCard.noMemoryRoom(offersHowToFix: true).offersHowToFix(installation: .standalone))
        #expect(!EndCard.noMemoryRoom(offersHowToFix: false).offersHowToFix(installation: .standalone))
        for card in [
            EndCard.memoryRefused(miB: 1), .memoryRefusedAtMinimum, .damagedApp, .unpreparedFiles, .noSpace,
            .cameraMemory, .outOfMemory, .setupFailed, .unsupportedSetup, .screenNotReady, .rootPaused, .restartLoop,
            .couldNotStart, .stoppedByUser, .stoppedUnexpectedly,
        ] {
            #expect(!card.offersHowToFix(installation: .standalone), "\(card)")
        }
    }

    /// The words of a missing capability in another application and from AltStore PAL, on Home and on the
    /// failure screen.
    @Test func theNotesOfAMissingCapabilityFollowTheInstallation() {
        let iml = EntitlementNotice.increasedMemoryLimit
        let eva = EntitlementNotice.extendedVirtualAddressing
        #expect(iml.text(installation: .standalone) == iml.text)
        #expect(
            iml.text(installation: .hosted)
                == "The app running Andarium lacks this capability, so Android gets less memory. Install Andarium on its own, or sign the host app with it."
        )
        #expect(
            eva.text(installation: .hosted)
                == "The app running Andarium lacks this capability, leaving no room for the virtual machine. Install Andarium on its own, or sign the host app with it."
        )
        for notice in [iml, eva] {
            #expect(
                notice.text(installation: .altStorePAL)
                    == "Android may get less memory or fail to start. Update Andarium in AltStore PAL.")
            #expect(
                notice.refusalText(refusedMiB: 2560, canLowerMemory: false, installation: .hosted)
                    == "The app running Andarium lacks this capability, so the virtual machine couldn’t start. See How to fix to install Andarium on its own or sign the host app with it."
            )
            #expect(
                notice.refusalText(refusedMiB: 2560, canLowerMemory: true, installation: .hosted)
                    == "The virtual machine couldn’t get 2.5 GiB of memory inside this host app. See How to fix, or reopen the app and lower memory with Edit under Virtual machine."
            )
            for canLower in [false, true] {
                #expect(
                    notice.refusalText(refusedMiB: 2560, canLowerMemory: canLower, installation: .altStorePAL)
                        == "The virtual machine couldn’t get enough memory to start. Update Andarium in AltStore PAL, or install it again. Your virtual machine is erased if you delete Andarium first."
                )
            }
        }
        #expect(EntitlementNotice.offersHowToFix(installation: .standalone))
        #expect(EntitlementNotice.offersHowToFix(installation: .hosted))
        #expect(!EntitlementNotice.offersHowToFix(installation: .altStorePAL))
    }

    /// The disk refusals of every layer the preparation of a start can meet.
    @Test func aFullDeviceIsRecognisedThroughEveryLayer() {
        let full: [any Error] = [
            CloneFile.Failure(code: ENOSPC), CloneFile.Failure(code: EDQUOT), POSIXError(.ENOSPC),
            POSIXError(.EDQUOT), CocoaError(.fileWriteOutOfSpace), SnapshotRefusal.notEnoughSpace,
            StorageError.notEnoughSpace(neededBytes: 1),
            SnapshotRestoreUnfinished(cause: CloneFile.Failure(code: ENOSPC)),
            NSError(
                domain: NSCocoaErrorDomain, code: NSFileWriteUnknownError,
                userInfo: [NSUnderlyingErrorKey: POSIXError(.ENOSPC)]),
        ]
        for error in full {
            #expect(isOutOfSpace(error), "\(error)")
        }
        let other: [any Error] = [
            CloneFile.Failure(code: ENOTSUP), POSIXError(.EIO), CocoaError(.fileWriteUnknown),
            SnapshotRefusal.missing, SnapshotRestoreUnfinished(cause: POSIXError(.EIO)),
            InstanceError.cannotClone("why"), StorageError.settingsExist,
        ]
        for error in other {
            #expect(!isOutOfSpace(error), "\(error)")
        }
    }

    /// A clone of the data that failed for want of room keeps its number; any other says why it cannot clone.
    @Test func aCloneOfTheDataThatFoundNoRoomSaysSo() {
        #expect(
            InstanceFiles.cloneError(CloneFile.Failure(code: ENOSPC)) as? CloneFile.Failure
                == CloneFile.Failure(code: ENOSPC))
        #expect(
            InstanceFiles.cloneError(CloneFile.Failure(code: EDQUOT)) as? CloneFile.Failure
                == CloneFile.Failure(code: EDQUOT))
        #expect(
            InstanceFiles.cloneError(CloneFile.Failure(code: ENOTSUP)) as? InstanceError
                == .cannotClone(String(cString: strerror(ENOTSUP))))
    }
}

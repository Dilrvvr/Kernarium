// SPDX-License-Identifier: GPL-2.0-or-later
import AndariumCore
import Testing
@testable import Andarium

/// How a run's end reaches the failure screen: the runtime's result becomes
/// the end the model holds (`LiveRuntime.runEnd`), and the end becomes the
/// words the screen shows (`EndWords`). Neither needs a window.
@MainActor
struct RunEndScreenTests {
    private let refusal = Int32(KERNARIUM_RUNTIME_RESULT_MEMORY_REFUSED)
    private let loopResult = Int32(KERNARIUM_RUNTIME_RESULT_RESTART_LOOP)

    /// The end a result of a run that had reached `boot` becomes, at the preview's size.
    private func ended(
        _ result: Int32, memoryMiB: Int = 2560, stoppedByUser: Bool = false, boot: BootMilestone = .ready
    ) -> RunEnd {
        LiveRuntime.runEnd(result: result, memoryMiB: memoryMiB, stoppedByUser: stoppedByUser, boot: boot)
    }

    /// What the runtime's statuses say the start met: a status of its own for a full disk, a data disk that
    /// could not be made, camera memory, a root image and a damaged system; the loader's 126 only before the kernel
    /// ran; and the library's four statuses only before Android booted and with no stop asked for.
    @Test func theRuntimesStatusesNameWhatTheStartMet() {
        let named: [(Int32, StartCause)] = [
            (Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE), .noSpace),
            (Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE), .unpreparedFiles),
            (Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY), .cameraMemory),
            (Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE), .rootImage),
            (Int32(KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED), .damagedApp),
        ]
        for (status, cause) in named {
            for boot in [BootMilestone.starting, .androidStarting, .ready] {
                #expect(ended(status, boot: boot).cause == cause, "\(status) at \(boot)")
            }
        }
        #expect(ended(126, boot: .starting).cause == .damagedApp)
        for boot in [BootMilestone.kernelRunning, .androidStarting, .screenStarting, .ready] {
            #expect(ended(126, boot: boot).cause == nil, "126 at \(boot)")
        }
        let library: [(Int32, StartCause)] = [
            (-1, .unexplained), (-2, .outOfMemory), (-3, .unsupportedSetup), (-4, .setupFailed),
        ]
        for (status, cause) in library {
            for boot in [BootMilestone.starting, .kernelRunning, .screenStarting] {
                #expect(ended(status, boot: boot).cause == cause, "\(status) at \(boot)")
                #expect(ended(status, stoppedByUser: true, boot: boot).cause == nil, "\(status) stopped at \(boot)")
            }
            #expect(ended(status).cause == nil, "\(status) after Android booted")
        }
        for status: Int32 in [0, 1, 7, -5, -11, -12] {
            #expect(ended(status, boot: .starting).cause == nil, "\(status)")
        }
        #expect(ended(refusal, boot: .starting).cause == nil)
        #expect(ended(loopResult, boot: .starting).cause == nil)
    }

    /// The report of a status with a cause of its own says what it met, beside the number.
    @Test(arguments: [
        (Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE), "no room for the data disk"),
        (Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE), "the data disk could not be prepared"),
        (Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY), "the cameras leave no graphics memory"),
        (Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_ROOT_IMAGE), "the root boot image could not be used"),
        (Int32(KERNARIUM_RUNTIME_RESULT_SYSTEM_DAMAGED), "the system is missing or damaged"),
    ])
    func theReportSaysWhatAStatusWithACauseMet(status: Int32, met: String) {
        #expect(ended(status, boot: .starting).startFailure == "\(met): runtime result \(status)")
        #expect(ended(-1, boot: .starting).startFailure == nil, "another status is named by its number alone")
    }

    @Test func onlyTheRuntimesResultForARefusedMemoryNamesTheSize() {
        let refused = ended(refusal)
        #expect(refused.memoryRefusedMiB == 2560)
        #expect(refused.phase == .failed)
        // The library's own out-of-memory status, which a failed allocation of
        // its own returns too, is a failure and names no size.
        let bare = ended(-2)
        #expect(bare.memoryRefusedMiB == nil)
        #expect(bare.phase == .failed)
        // Neither is the loop guard's result, a person's stop or a power-off.
        let loop = ended(loopResult)
        #expect(loop.memoryRefusedMiB == nil)
        #expect(loop.restartedInALoop)
        let stopped = ended(-4, stoppedByUser: true)
        #expect(stopped.memoryRefusedMiB == nil)
        #expect(stopped.stoppedByUser)
        let poweredOff = ended(0)
        #expect(poweredOff.memoryRefusedMiB == nil)
        #expect(poweredOff.poweredOff)
    }

    @Test func theScreenSaysWhyForARefusalAStopAndAPlainFailure() {
        let refused = EndWords(ended(refusal), leastOfferedMiB: 1536)
        #expect(refused.headline == "The virtual machine could not start")
        #expect(
            refused.advice
                == "This device couldn’t give it 2.5 GiB of memory. Close Andarium in the App Switcher and reopen it, then lower the memory with Edit under Virtual machine."
        )
        let stopped = EndWords(ended(-4, stoppedByUser: true), leastOfferedMiB: 1536)
        #expect(stopped.headline == "You stopped the virtual machine")
        #expect(stopped.advice == "To start it again, close Andarium in the App Switcher and open it again.")
        let failed = EndWords(ended(-2), leastOfferedMiB: 1536)
        #expect(failed.headline == "The virtual machine stopped unexpectedly")
        #expect(failed.advice == stopped.advice)
        // The same status before Android booted is a start that failed.
        let never = EndWords(ended(-2, boot: .kernelRunning), leastOfferedMiB: 1536)
        #expect(never.headline == "The virtual machine could not start")
        #expect(
            never.advice
                == "This device ran out of memory while starting. Close other apps, then close Andarium in the App Switcher and open it again."
        )
    }

    /// A start that ended before the runtime ran the guest names no stop of a guest: whatever stopped it, the
    /// screen says the machine could not start, and the cause is in the report.
    @Test func aStartThatNeverReachedTheRuntimeSaysItCouldNotStartWhateverTheCause() {
        for reason in [
            "the disk could not be prepared: the file is damaged", "the display is not ready",
            "the runtime could not be loaded",
        ] {
            let end = RunEnd(result: -1, startFailure: reason, beforeRuntime: true)
            let words = EndWords(end, leastOfferedMiB: 1536)
            #expect(words.headline == "The virtual machine could not start", "\(reason)")
            #expect(words.advice == "To start it again, close Andarium in the App Switcher and open it again.")
            #expect(!words.howToFix)
            #expect(end.phase == .failed)
        }
    }

    /// The same words belong to no run that began: a crash and a kill keep theirs, and a restart loop says so.
    @Test func aRunThatBeganKeepsTheWordsOfAStoppedGuest() {
        for end in [RunEnd(result: -11), RunEnd(result: 1), RunEnd(result: 126)] {
            #expect(EndWords(end, leastOfferedMiB: 1536).headline == "The virtual machine stopped unexpectedly", "\(end)")
        }
        let loop = EndWords(ended(loopResult), leastOfferedMiB: 1536)
        #expect(loop.headline == "The virtual machine kept restarting")
        #expect(
            loop.advice
                == "Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
        )
        #expect(!loop.howToFix)
    }

    /// The words of the causes a person can act on, and the root image's where it paused Root.
    @Test func eachCauseSaysWhatTheScreenKnows() {
        let cases: [(RunEnd, String, String)] = [
            (
                ended(126, boot: .starting), "The virtual machine could not start",
                "This copy of Andarium couldn’t load what it needs. Installing Andarium again may help. Your virtual machine is erased if you delete Andarium first."
            ),
            (
                ended(Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_UNUSABLE)), "The virtual machine could not start",
                "Its files couldn’t be prepared. Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
            ),
            (
                ended(Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE)), "Not enough free space",
                "Free up space in Settings › General › iPhone Storage, then close Andarium in the App Switcher and open it again."
            ),
            (
                ended(Int32(KERNARIUM_RUNTIME_RESULT_ANDROID_CAMERA_GPU_MEMORY)), "The virtual machine could not start",
                "Camera and the virtual machine need more graphics memory than this device allows. Close Andarium in the App Switcher, reopen it and turn off Camera in Capabilities or lower memory with Edit under Virtual machine."
            ),
            (
                RunEnd(result: -107, cause: .rootImage, rootPaused: true), "The virtual machine could not start",
                "Root has been paused for the next start. Close Andarium in the App Switcher and open it again to choose how to start."
            ),
        ]
        for (end, headline, advice) in cases {
            let words = EndWords(end, leastOfferedMiB: 1536)
            #expect(words.headline == headline, "\(end)")
            #expect(words.advice == advice, "\(end)")
            #expect(!words.howToFix, "\(end)")
        }
        // The storage pane's row names the device.
        let pad = EndWords(
            ended(Int32(KERNARIUM_RUNTIME_RESULT_IMAGE_DATA_DISK_NO_SPACE)), leastOfferedMiB: 1536, deviceName: "iPad")
        #expect(pad.advice.contains("iPad Storage"))
    }

    private static let neitherCapability = MemoryEntitlements(
        increasedMemoryLimit: .missing, extendedVirtualAddressing: .missing)
    private static let noExtendedVirtualAddressing = MemoryEntitlements(
        increasedMemoryLimit: .present, extendedVirtualAddressing: .missing)

    /// The start the four reports ended with: the loader refuses the guest's zero MiB, and no smaller size
    /// exists. The installation is the cause, so the screen takes the Home card's title and offers its button.
    @Test func aStartWithNoRoomOnAnInstallationWithoutACapabilityNamesItAndOffersTheFix() {
        let end = RunEnd(
            result: -1, startFailure: MemoryRefusal.reason(memoryMiB: 0, ceilingMiB: 0), memoryRefusedMiB: 0)
        let words = EndWords(end, leastOfferedMiB: 0, entitlements: Self.neitherCapability)
        #expect(words.headline == "Installed without Increased Memory Limit")
        #expect(
            words.advice
                == "The virtual machine couldn’t get enough memory to start. See How to fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first."
        )
        #expect(words.howToFix)
        let space = EndWords(end, leastOfferedMiB: 0, entitlements: Self.noExtendedVirtualAddressing)
        #expect(space.headline == "Installed without Extended Virtual Addressing")
        #expect(space.advice == words.advice)
        #expect(space.howToFix)
    }

    /// Where no capability is missing and no size fits, the screen says so and how it might be helped; How to
    /// fix only where the signature could not be read, and never from AltStore PAL.
    @Test func aStartWithNoRoomAndNothingMissingSaysSo() {
        let end = RunEnd(
            result: -1, startFailure: MemoryRefusal.reason(memoryMiB: 0, ceilingMiB: 0), memoryRefusedMiB: 0)
        let unreadable = MemoryEntitlements(increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown)
        for (entitlements, installation, offers): (MemoryEntitlements, Installation, Bool) in [
            (.notApplicable, .standalone, false),
            (
                MemoryEntitlements(increasedMemoryLimit: .present, extendedVirtualAddressing: .present), .standalone,
                false
            ),
            (unreadable, .standalone, true), (unreadable, .hosted, true), (unreadable, .altStorePAL, false),
        ] {
            let words = EndWords(end, leastOfferedMiB: 0, entitlements: entitlements, installation: installation)
            #expect(words.headline == "The virtual machine could not start", "\(entitlements) \(installation)")
            #expect(
                words.advice
                    == "This device couldn’t make enough memory room for the virtual machine. Closing other apps or installing Andarium again with its memory capabilities may help. Your virtual machine is erased if you delete Andarium first.",
                "\(entitlements) \(installation)")
            #expect(words.howToFix == offers, "\(entitlements) \(installation)")
        }
    }

    /// Inside another application, and from AltStore PAL, the missing capability is worded for them, and
    /// PAL offers no How to fix.
    @Test func theRefusalsWordsFollowTheInstallation() {
        let refused = ended(refusal)
        let hosted = EndWords(
            refused, leastOfferedMiB: 1536, entitlements: Self.neitherCapability, installation: .hosted)
        #expect(hosted.headline == "Installed without Increased Memory Limit")
        #expect(
            hosted.advice
                == "The virtual machine couldn’t get 2.5 GiB of memory inside this host app. See How to fix, or reopen the app and lower memory with Edit under Virtual machine."
        )
        #expect(hosted.howToFix)
        let pal = EndWords(
            refused, leastOfferedMiB: 1536, entitlements: Self.neitherCapability, installation: .altStorePAL)
        #expect(pal.headline == "Installed without Increased Memory Limit")
        #expect(
            pal.advice
                == "The virtual machine couldn’t get enough memory to start. Update Andarium in AltStore PAL, or install it again. Your virtual machine is erased if you delete Andarium first."
        )
        #expect(!pal.howToFix)
    }

    /// Where a smaller size is offered the installation is still the cause, and lowering the memory stays
    /// the other way to a start.
    @Test func aRefusedSizeOnAnInstallationWithoutACapabilityOffersBothWays() {
        let end = ended(refusal)
        let words = EndWords(end, leastOfferedMiB: 1536, entitlements: Self.neitherCapability)
        #expect(words.headline == "Installed without Increased Memory Limit")
        #expect(words.advice.hasPrefix("The virtual machine couldn’t get 2.5 GiB of memory."))
        #expect(
            words.advice.contains(
                "lower memory with Edit under Virtual machine. Or see How to fix to install Andarium again with its memory capability."
            ))
        #expect(words.advice.hasSuffix("Your virtual machine is erased if you delete Andarium first."))
        #expect(words.howToFix)
        // At the least size the ruler offers there is nothing to lower.
        let least = EndWords(end, leastOfferedMiB: 2560, entitlements: Self.neitherCapability)
        #expect(!least.advice.contains("lower"))
        #expect(least.howToFix)
    }

    /// Only a refusal for memory is the installation's: a stop, a loop and a plain failure say what they
    /// said, whatever the installation lacks.
    @Test func anotherEndKeepsItsWordsOnAnInstallationWithoutACapability() {
        for end in [ended(-4, stoppedByUser: true), ended(-2), ended(loopResult)] {
            let words = EndWords(end, leastOfferedMiB: 1536, entitlements: Self.neitherCapability)
            #expect(words == EndWords(end, leastOfferedMiB: 1536))
            #expect(!words.howToFix)
        }
    }

    /// The advice to lower the memory is not given where it cannot be done: a
    /// refusal at the least size the ruler offers keeps its headline and says
    /// what else may help.
    @Test func theScreenDoesNotAdviseLoweringTheLeastSize() {
        let end = ended(refusal, memoryMiB: 1536)
        let words = EndWords(end, leastOfferedMiB: 1536)
        #expect(words.headline == "The virtual machine could not start")
        #expect(
            words.advice
                == "This device couldn’t give it enough memory. Closing other apps, or reopening Andarium and choosing fewer processors or turning off Camera, may help."
        )
        #expect(EndWords(end, leastOfferedMiB: 1024).advice.contains("lower the memory"))
    }
}

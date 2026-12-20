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

    @Test func onlyTheRuntimesResultForARefusedMemoryNamesTheSize() {
        let refused = LiveRuntime.runEnd(result: refusal, memoryMiB: 2560, stoppedByUser: false)
        #expect(refused.memoryRefusedMiB == 2560)
        #expect(refused.phase == .failed)
        // The library's own out-of-memory status, which a failed allocation of
        // its own returns too, is a failure and names no size.
        let bare = LiveRuntime.runEnd(result: -2, memoryMiB: 2560, stoppedByUser: false)
        #expect(bare.memoryRefusedMiB == nil)
        #expect(bare.phase == .failed)
        // Neither is the loop guard's result, a person's stop or a power-off.
        let loop = LiveRuntime.runEnd(
            result: Int32(KERNARIUM_RUNTIME_RESULT_RESTART_LOOP), memoryMiB: 2560, stoppedByUser: false)
        #expect(loop.memoryRefusedMiB == nil)
        #expect(loop.restartedInALoop)
        let stopped = LiveRuntime.runEnd(result: -4, memoryMiB: 2560, stoppedByUser: true)
        #expect(stopped.memoryRefusedMiB == nil)
        #expect(stopped.stoppedByUser)
        let poweredOff = LiveRuntime.runEnd(result: 0, memoryMiB: 2560, stoppedByUser: false)
        #expect(poweredOff.memoryRefusedMiB == nil)
        #expect(poweredOff.poweredOff)
    }

    @Test func theScreenSaysWhyForARefusalAStopAndAPlainFailure() {
        let refused = EndWords(
            LiveRuntime.runEnd(result: refusal, memoryMiB: 2560, stoppedByUser: false), leastOfferedMiB: 1536)
        #expect(refused.headline == "The virtual machine could not start")
        #expect(
            refused.advice
                == "This device couldn’t give it 2.5 GiB of memory. Close Andarium in the App Switcher and reopen it, then lower the memory with Edit under Virtual machine."
        )
        let stopped = EndWords(
            LiveRuntime.runEnd(result: -4, memoryMiB: 2560, stoppedByUser: true), leastOfferedMiB: 1536)
        #expect(stopped.headline == "You stopped the virtual machine")
        #expect(stopped.advice == "To start it again, close Andarium in the App Switcher and open it again.")
        let failed = EndWords(
            LiveRuntime.runEnd(result: -2, memoryMiB: 2560, stoppedByUser: false), leastOfferedMiB: 1536)
        #expect(failed.headline == "The virtual machine stopped unexpectedly")
        #expect(failed.advice == stopped.advice)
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
            #expect(words.fix == nil)
            #expect(end.phase == .failed)
        }
    }

    /// The same words belong to no run that began: a crash, a kill and a loop keep theirs.
    @Test func aRunThatBeganKeepsTheWordsOfAStoppedGuest() {
        for end in [
            RunEnd(result: -11), RunEnd(result: 1), RunEnd(result: 126),
            RunEnd(result: Int32(KERNARIUM_RUNTIME_RESULT_RESTART_LOOP), restartedInALoop: true),
        ] {
            #expect(EndWords(end, leastOfferedMiB: 1536).headline == "The virtual machine stopped unexpectedly", "\(end)")
        }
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
                == "The virtual machine couldn’t get enough memory to start. See How to fix to install Andarium again with this capability.")
        #expect(words.fix == .increasedMemoryLimit)
        let space = EndWords(end, leastOfferedMiB: 0, entitlements: Self.noExtendedVirtualAddressing)
        #expect(space.headline == "Installed without Extended Virtual Addressing")
        #expect(space.advice == words.advice)
        #expect(space.fix == .extendedVirtualAddressing)
        // Where nothing is missing the screen says what it always said, and offers nothing.
        for entitlements in [
            MemoryEntitlements.notApplicable,
            MemoryEntitlements(increasedMemoryLimit: .present, extendedVirtualAddressing: .present),
            MemoryEntitlements(increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown),
        ] {
            let plain = EndWords(end, leastOfferedMiB: 0, entitlements: entitlements)
            #expect(plain.headline == "The virtual machine could not start")
            #expect(plain.advice == "To start it again, close Andarium in the App Switcher and open it again.")
            #expect(plain.fix == nil)
            #expect(plain == EndWords(end, leastOfferedMiB: 0))
        }
    }

    /// Where a smaller size is offered the installation is still the cause, and lowering the memory stays
    /// the other way to a start.
    @Test func aRefusedSizeOnAnInstallationWithoutACapabilityOffersBothWays() {
        let end = LiveRuntime.runEnd(result: refusal, memoryMiB: 2560, stoppedByUser: false)
        let words = EndWords(end, leastOfferedMiB: 1536, entitlements: Self.neitherCapability)
        #expect(words.headline == "Installed without Increased Memory Limit")
        #expect(words.advice.hasPrefix("The virtual machine couldn’t get 2.5 GiB of memory."))
        #expect(words.advice.contains("See How to fix to install Andarium again with this capability."))
        #expect(words.advice.hasSuffix("lower memory with Edit under Virtual machine."))
        #expect(words.fix == .increasedMemoryLimit)
        // At the least size the ruler offers there is nothing to lower.
        let least = EndWords(end, leastOfferedMiB: 2560, entitlements: Self.neitherCapability)
        #expect(!least.advice.contains("lower"))
        #expect(least.fix == .increasedMemoryLimit)
    }

    /// Only a refusal for memory is the installation's: a stop, a loop and a plain failure say what they
    /// said, whatever the installation lacks.
    @Test func anotherEndKeepsItsWordsOnAnInstallationWithoutACapability() {
        for end in [
            LiveRuntime.runEnd(result: -4, memoryMiB: 2560, stoppedByUser: true),
            LiveRuntime.runEnd(result: -2, memoryMiB: 2560, stoppedByUser: false),
            LiveRuntime.runEnd(
                result: Int32(KERNARIUM_RUNTIME_RESULT_RESTART_LOOP), memoryMiB: 2560, stoppedByUser: false),
        ] {
            let words = EndWords(end, leastOfferedMiB: 1536, entitlements: Self.neitherCapability)
            #expect(words == EndWords(end, leastOfferedMiB: 1536))
            #expect(words.fix == nil)
        }
    }

    /// The advice to lower the memory is not given where it cannot be done: a
    /// refusal at the least size the ruler offers keeps its headline and takes
    /// the plain advice.
    @Test func theScreenDoesNotAdviseLoweringTheLeastSize() {
        let end = LiveRuntime.runEnd(result: refusal, memoryMiB: 1536, stoppedByUser: false)
        let words = EndWords(end, leastOfferedMiB: 1536)
        #expect(words.headline == "The virtual machine could not start")
        #expect(words.advice == "To start it again, close Andarium in the App Switcher and open it again.")
        #expect(EndWords(end, leastOfferedMiB: 1024).advice.contains("lower the memory"))
    }
}

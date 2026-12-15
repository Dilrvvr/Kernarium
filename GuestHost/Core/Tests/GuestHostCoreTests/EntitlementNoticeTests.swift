// SPDX-License-Identifier: GPL-2.0-or-later

import GuestHostCore
import Testing

struct EntitlementNoticeTests {
    private static let statuses: [EntitlementStatus] = [.notApplicable, .present, .missing, .unknown]

    /// Increased Memory Limit also brings the address space where it takes effect, so its card covers
    /// both; the card of Extended Virtual Addressing is the one of a space that holds no virtual machine.
    @Test func everyPairOfStatusesShowsTheNoticeOfWhatIsMissingAndNothingElse() {
        for memory in Self.statuses {
            for space in Self.statuses {
                let shown = EntitlementNotice.showing(
                    MemoryEntitlements(increasedMemoryLimit: memory, extendedVirtualAddressing: space))
                switch (memory == .missing, space == .missing) {
                case (true, _): #expect(shown == .increasedMemoryLimit, "\(memory) and \(space)")
                case (false, true): #expect(shown == .extendedVirtualAddressing, "\(memory) and \(space)")
                case (false, false): #expect(shown == nil, "\(memory) and \(space) show a notice")
                }
            }
        }
    }

    /// The two measured devices without either key, as the loader judges them
    /// (`platform-process-entitlements`): the iPad mini 6 has no use of Increased Memory Limit and its
    /// small address space holds a guest; the iPhone 15 Pro Max misses Increased Memory Limit alone.
    @Test func theMeasuredDevicesWithoutEitherKeyShowWhatTheyLack() {
        let ipad = MemoryEntitlements(increasedMemoryLimit: .notApplicable, extendedVirtualAddressing: .notApplicable)
        #expect(EntitlementNotice.showing(ipad) == nil)
        let phone = MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .notApplicable)
        #expect(EntitlementNotice.showing(phone) == .increasedMemoryLimit)
    }

    @Test func aSpaceThatHoldsNoVirtualMachineShowsTheExtendedVirtualAddressingCard() {
        for memory in [EntitlementStatus.notApplicable, .present, .unknown] {
            let none = MemoryEntitlements(increasedMemoryLimit: memory, extendedVirtualAddressing: .missing)
            #expect(EntitlementNotice.showing(none) == .extendedVirtualAddressing)
        }
    }

    @Test func aSimulatorAndAMacShowNothing() {
        #expect(EntitlementNotice.showing(.notApplicable) == nil)
    }

    @Test func anInstallationThatCannotBeJudgedShowsNothing() {
        let unknown = MemoryEntitlements(increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown)
        #expect(EntitlementNotice.showing(unknown) == nil)
    }
}

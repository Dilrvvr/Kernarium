// SPDX-License-Identifier: GPL-2.0-or-later

import Testing

@testable import GuestHostCore

struct MemoryEntitlementsTests {
    private static let statuses: [EntitlementStatus] = [.notApplicable, .present, .missing, .unknown]

    @Test func theLoadersCodesNameTheStatusesInTheOrderOfTheCHeader() {
        #expect(EntitlementStatus(code: 0) == .notApplicable)
        #expect(EntitlementStatus(code: 1) == .present)
        #expect(EntitlementStatus(code: 2) == .missing)
        #expect(EntitlementStatus(code: 3) == .unknown)
    }

    @Test func aCodeNoVersionKnowsIsUnknownNeverMissing() {
        for code in UInt8(4)...UInt8(255) {
            #expect(EntitlementStatus(code: code) == .unknown)
        }
    }

    @Test func theNamesAreAppleSAndTheSameInEveryLanguage() {
        #expect(MemoryCapability.increasedMemoryLimit.name == "Increased Memory Limit")
        #expect(MemoryCapability.extendedVirtualAddressing.name == "Extended Virtual Addressing")
    }

    @Test func onlyAStatusOfMissingAddsACapabilityToTheMissingSet() {
        for memory in Self.statuses {
            for space in Self.statuses {
                let entitlements = MemoryEntitlements(increasedMemoryLimit: memory, extendedVirtualAddressing: space)
                var expected: [MemoryCapability] = []
                if memory == .missing { expected.append(.increasedMemoryLimit) }
                if space == .missing { expected.append(.extendedVirtualAddressing) }
                #expect(entitlements.missing == expected)
                #expect(entitlements.hasMissing == !expected.isEmpty)
            }
        }
    }

    @Test func nothingToLackHasNothingMissing() {
        #expect(!MemoryEntitlements.notApplicable.hasMissing)
        #expect(MemoryEntitlements.notApplicable.missing.isEmpty)
        #expect(MemoryEntitlements.notApplicable.status(of: .increasedMemoryLimit) == .notApplicable)
        #expect(MemoryEntitlements.notApplicable.status(of: .extendedVirtualAddressing) == .notApplicable)
    }

    @Test func theReportLineNamesEachCapabilityWithItsStatus() {
        #expect(
            MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .present).reportLine
                == "Memory capabilities: Increased Memory Limit missing, Extended Virtual Addressing present")
        #expect(
            MemoryEntitlements(increasedMemoryLimit: .notApplicable, extendedVirtualAddressing: .unknown).reportLine
                == "Memory capabilities: Increased Memory Limit not applicable, Extended Virtual Addressing unknown")
        #expect(
            MemoryEntitlements.notApplicable.reportLine
                == "Memory capabilities: Increased Memory Limit not applicable, "
                + "Extended Virtual Addressing not applicable")
    }
}

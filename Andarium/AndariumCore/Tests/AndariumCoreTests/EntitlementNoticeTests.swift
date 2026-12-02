// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

private final class Anchor {}

/// The card's words in each language, looked up by language so the result does
/// not depend on the machine the tests run on.
private enum Say {
    static let languages = ["en", "ja", "zh-Hans", "zh-Hant"]

    static let resources: URL = Bundle(for: Anchor.self).bundleURL
        .deletingLastPathComponent().appendingPathComponent("AndariumCore_AndariumCore.bundle")

    private static func resource(_ value: String.LocalizationValue, in language: String) -> String {
        String(localized: LocalizedStringResource(
            value, locale: Locale(identifier: language), bundle: .atURL(resources)))
    }

    static func title(_ notice: EntitlementNotice, in language: String) -> String {
        let iml = MemoryCapability.increasedMemoryLimit.name
        let eva = MemoryCapability.extendedVirtualAddressing.name
        return switch notice {
        case .increasedMemoryLimit: resource("Installed without \(iml)", in: language)
        case .extendedVirtualAddressing: resource("Installed without \(eva)", in: language)
        }
    }

    static func text(_ notice: EntitlementNotice, in language: String) -> String {
        switch notice {
        case .increasedMemoryLimit:
            resource(
                "Android gets less memory, and iOS may close Andarium more often. A free Apple Account can keep this capability.",
                in: language)
        case .extendedVirtualAddressing:
            resource(
                "This device has no room for the virtual machine without it. Enabling it needs a paid Apple Developer account.",
                in: language)
        }
    }

    static func label(in language: String) -> String { resource("How to fix", in: language) }
    static func hint(in language: String) -> String { resource("Opens the sideloading notes on GitHub.", in: language) }
}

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

    @Test(arguments: Say.languages)
    func theNamesAreAppleSVerbatimInEveryLanguage(language: String) {
        let iml = MemoryCapability.increasedMemoryLimit.name
        let eva = MemoryCapability.extendedVirtualAddressing.name
        #expect(Say.title(.increasedMemoryLimit, in: language).contains(iml))
        #expect(Say.title(.extendedVirtualAddressing, in: language).contains(eva))
    }

    @Test(arguments: Say.languages)
    func theTextNamesNoFigureOfMemory(language: String) {
        for notice in [EntitlementNotice.increasedMemoryLimit, .extendedVirtualAddressing] {
            let text = Say.text(notice, in: language)
            #expect(!text.contains("GiB") && !text.contains("MiB"), "\(notice) names a size in \(language)")
        }
    }

    @Test func theEnglishWordsAreTheCodesOwn() {
        #expect(Say.title(.increasedMemoryLimit, in: "en") == EntitlementNotice.increasedMemoryLimit.title)
        #expect(Say.title(.extendedVirtualAddressing, in: "en") == EntitlementNotice.extendedVirtualAddressing.title)
        #expect(Say.title(.increasedMemoryLimit, in: "en") == "Installed without Increased Memory Limit")
        #expect(Say.title(.extendedVirtualAddressing, in: "en") == "Installed without Extended Virtual Addressing")
        for notice in [EntitlementNotice.increasedMemoryLimit, .extendedVirtualAddressing] {
            #expect(Say.text(notice, in: "en") == notice.text)
        }
        #expect(
            EntitlementNotice.increasedMemoryLimit.text
                == "Android gets less memory, and iOS may close Andarium more often. A free Apple Account can keep this capability.")
        #expect(
            EntitlementNotice.extendedVirtualAddressing.text
                == "This device has no room for the virtual machine without it. Enabling it needs a paid Apple Developer account.")
        #expect(Say.label(in: "en") == EntitlementNotice.buttonLabel)
        #expect(Say.hint(in: "en") == EntitlementNotice.buttonHint)
    }

    @Test func theWordsSayVirtualMachineNeverGuestOrVM() {
        for notice in [EntitlementNotice.increasedMemoryLimit, .extendedVirtualAddressing] {
            let text = notice.text
            #expect(!text.localizedCaseInsensitiveContains("guest"))
            #expect(!text.contains("VM"))
        }
    }

    @Test(arguments: ["ja", "zh-Hans", "zh-Hant"])
    func everyWordIsTranslated(language: String) {
        for notice in [EntitlementNotice.increasedMemoryLimit, .extendedVirtualAddressing] {
            #expect(Say.title(notice, in: language) != Say.title(notice, in: "en"), "\(notice) title in \(language)")
            #expect(
                Say.text(notice, in: language) != Say.text(notice, in: "en"),
                "\(notice) text in \(language)")
        }
        #expect(Say.label(in: language) != Say.label(in: "en"))
        #expect(Say.hint(in: language) != Say.hint(in: "en"))
    }

    @Test func theButtonOpensTheSideloadingPageOfTheProjectWiki() {
        let project = URL(string: "https://example.com/owner/project")!
        #expect(EntitlementNotice.guideURL(in: project).absoluteString == "https://example.com/owner/project/wiki/Sideloading")
    }

    @Test func aHostStatesWhatItsSigningGave() {
        let missing = MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .present)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000, idiom: .phone, hasHaptics: true, hasCompass: true, hasCamera: true,
            memoryEntitlements: missing)
        #expect(host.memoryEntitlements == missing)
    }
}

struct EntitlementReportTests {
    @Test func theEntryIsOneEnglishLineNamingEachCapabilityWithItsStatus() {
        let missing = MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .present)
        let entry = EntitlementReport.entry(missing)
        #expect(entry.name == "andarium/entitlements.txt")
        #expect(
            String(decoding: entry.data, as: UTF8.self)
                == "Memory capabilities: Increased Memory Limit missing, Extended Virtual Addressing present\n")
        #expect(String(decoding: EntitlementReport.entry(.notApplicable).data, as: UTF8.self).split(separator: "\n").count == 1)
    }

    @Test func theLineIsTheMailsLine() {
        for state in [EntitlementStatus.notApplicable, .present, .missing, .unknown] {
            let entitlements = MemoryEntitlements(increasedMemoryLimit: state, extendedVirtualAddressing: state)
            #expect(EntitlementReport.text(entitlements) == entitlements.reportLine + "\n")
        }
    }
}

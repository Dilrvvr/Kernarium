// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Testing

@testable import AndariumCore

private final class Anchor {}

/// The card's words in each language, looked up by language so the result does
/// not depend on the machine the tests run on.
private enum Say {
    static let resources: URL = Bundle(for: Anchor.self).bundleURL
        .deletingLastPathComponent().appendingPathComponent("AndariumCore_AndariumCore.bundle")

    private static func resource(_ value: String.LocalizationValue, in language: String) -> String {
        String(
            localized: LocalizedStringResource(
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

    static func refusalText(canLowerMemory: Bool, in language: String) -> String {
        canLowerMemory
            ? resource(
                "The virtual machine couldn’t get \("2.5 GiB") of memory. Close Andarium in the App Switcher, open it again and lower memory with Edit under Virtual machine. Or see How to fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first.",
                in: language)
            : resource(
                "The virtual machine couldn’t get enough memory to start. See How to fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first.",
                in: language)
    }

    static func refusalReason(_ notice: EntitlementNotice, in language: String) -> String {
        let name =
            switch notice {
            case .increasedMemoryLimit: MemoryCapability.increasedMemoryLimit.name
            case .extendedVirtualAddressing: MemoryCapability.extendedVirtualAddressing.name
            }
        return resource("it could not start (installed without \(name))", in: language)
    }

    static func label(in language: String) -> String { resource("How to fix", in: language) }
    static func hint(in language: String) -> String { resource("Opens the sideloading notes on GitHub.", in: language) }
}

struct EntitlementNoticeTests {
    @Test(arguments: ShippedLanguages.all)
    func theNamesAreAppleSVerbatimInEveryLanguage(language: String) {
        let iml = MemoryCapability.increasedMemoryLimit.name
        let eva = MemoryCapability.extendedVirtualAddressing.name
        #expect(Say.title(.increasedMemoryLimit, in: language).contains(iml))
        #expect(Say.title(.extendedVirtualAddressing, in: language).contains(eva))
    }

    @Test(arguments: ShippedLanguages.all)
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
                == "Android gets less memory, and iOS may close Andarium more often. A free Apple Account can keep this capability."
        )
        #expect(
            EntitlementNotice.extendedVirtualAddressing.text
                == "This device has no room for the virtual machine without it. Enabling it needs a paid Apple Developer account."
        )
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

    @Test(arguments: ShippedLanguages.translated)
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
        #expect(
            EntitlementNotice.guideURL(in: project).absoluteString
                == "https://example.com/owner/project/wiki/Sideloading")
    }

    @Test func aHostStatesWhatItsSigningGave() {
        let missing = MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .present)
        let host = HostDevice(
            name: "iPhone", processorCount: 6, memory: MemoryPolicy(maximumsMiB: [4096]),
            freeStorageBytes: 40_000_000_000, idiom: .phone, hasHaptics: true, hasCompass: true, hasCamera: true,
            memoryEntitlements: missing, installation: .standalone)
        #expect(host.memoryEntitlements == missing)
    }
}

/// A start the host refused for memory, on an installation signed without a capability: what the failure
/// screen says is the installation's, and where it says nothing of the sort.
struct RefusedStartNoticeTests {
    private static let statuses: [EntitlementStatus] = [.notApplicable, .present, .missing, .unknown]

    /// The ends a run can have: the loader's refusal of the least size (a process with no room for any
    /// virtual machine: zero MiB, no smaller size), a refusal of a size that a smaller one would start
    /// (the runtime's result, or the loader's refusal of a size above its ceiling), and every end that is
    /// not a memory refusal.
    private static let refusals: [(name: String, end: RunEnd)] = [
        (
            "no room",
            RunEnd(
                result: -1, startFailure: "this device has no room for the virtual machine\u{2019}s memory",
                memoryRefusedMiB: 0)
        ),
        ("refused 2560 MiB", RunEnd(result: -101, memoryRefusedMiB: 2560)),
        (
            "refused 1536 MiB",
            RunEnd(
                result: -1, startFailure: "2 GiB of memory is more than this device can give", memoryRefusedMiB: 1536)
        ),
    ]
    private static let otherEnds: [(name: String, end: RunEnd)] = [
        ("plain failure", RunEnd(result: -2)),
        ("start failure without a size", RunEnd(result: -1, startFailure: "the runtime could not be loaded")),
        ("stopped", RunEnd(result: -5, stoppedByUser: true)),
        ("restart loop", RunEnd(result: 0, restartedInALoop: true)),
        ("power off", RunEnd(result: 0)),
    ]

    /// The decision for every pair of statuses and every end: the card's notice for a refusal, nothing for
    /// any other end.
    @Test func aRefusalForMemoryIsExplainedByTheNoticeHomeShowsAndNoOtherEndIs() {
        for memory in Self.statuses {
            for space in Self.statuses {
                let entitlements = MemoryEntitlements(increasedMemoryLimit: memory, extendedVirtualAddressing: space)
                for (name, end) in Self.refusals {
                    #expect(
                        EntitlementNotice.explaining(end, entitlements: entitlements)
                            == EntitlementNotice.showing(entitlements), "\(name) with \(memory) and \(space)")
                }
                for (name, end) in Self.otherEnds {
                    #expect(
                        EntitlementNotice.explaining(end, entitlements: entitlements) == nil,
                        "\(name) with \(memory) and \(space)")
                }
            }
        }
    }

    /// The device classes the loader tells apart, as it reports them: where each lacks something, the
    /// refusal names it (Increased Memory Limit first, as the card does); a Simulator, a Mac, a device that
    /// has both and one the loader could not judge keep what the screen always said.
    @Test func eachDeviceClassNamesWhatItsInstallationLacks() {
        let classes: [(name: String, entitlements: MemoryEntitlements, notice: EntitlementNotice?)] = [
            // The four reports: a device above 4 GiB with neither capability, so the small address space.
            (
                "above 4 GiB, neither",
                MemoryEntitlements(
                    increasedMemoryLimit: .missing, extendedVirtualAddressing: .missing), .increasedMemoryLimit
            ),
            // A device above 4 GiB that lacks only Increased Memory Limit, its address space still holding a guest.
            (
                "above 4 GiB, no Increased Memory Limit",
                MemoryEntitlements(
                    increasedMemoryLimit: .missing, extendedVirtualAddressing: .notApplicable), .increasedMemoryLimit
            ),
            // A device of 4 GiB or less, which Increased Memory Limit changes nothing for.
            (
                "4 GiB or less, no Extended Virtual Addressing",
                MemoryEntitlements(
                    increasedMemoryLimit: .notApplicable, extendedVirtualAddressing: .missing),
                .extendedVirtualAddressing
            ),
            (
                "above 4 GiB, no Extended Virtual Addressing",
                MemoryEntitlements(
                    increasedMemoryLimit: .present, extendedVirtualAddressing: .missing), .extendedVirtualAddressing
            ),
            (
                "4 GiB or less, address space holds a guest",
                MemoryEntitlements(
                    increasedMemoryLimit: .notApplicable, extendedVirtualAddressing: .notApplicable), nil
            ),
            (
                "both present",
                MemoryEntitlements(
                    increasedMemoryLimit: .present, extendedVirtualAddressing: .present), nil
            ),
            (
                "signing unreadable",
                MemoryEntitlements(
                    increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown), nil
            ),
            ("Simulator or Mac", .notApplicable, nil),
        ]
        for (name, entitlements, notice) in classes {
            for (refusal, end) in Self.refusals {
                #expect(EntitlementNotice.explaining(end, entitlements: entitlements) == notice, "\(name): \(refusal)")
            }
        }
    }

    /// The text points at the button below it by the button's own label, in every language, and blames neither
    /// the device nor a "guest".
    @Test(arguments: ShippedLanguages.all)
    func theTextPointsAtTheButtonAndNeverBlamesTheDevice(language: String) {
        let device = [
            "en": "device", "ja": "デバイス", "zh-Hans": "设备", "zh-Hant": "裝置", "es": "dispositivo", "ar": "جهاز",
        ]
        // Arabic names the virtual machine "الجهاز الافتراضي", which holds the word for a device: the name is not
        // the device.
        let machine = "الجهاز الافتراضي"
        for notice in [EntitlementNotice.increasedMemoryLimit, .extendedVirtualAddressing] {
            for canLower in [false, true] {
                let text = notice.refusalText(refusedMiB: 2560, canLowerMemory: canLower)
                #expect(text == Say.refusalText(canLowerMemory: canLower, in: "en"))
                let said = Say.refusalText(canLowerMemory: canLower, in: language)
                #expect(
                    said.contains(Say.label(in: language)),
                    "\(language) does not name \(Say.label(in: language)): \(said)")
                if let word = device[language] {
                    let rest = said.replacingOccurrences(of: machine, with: "")
                    #expect(!rest.localizedCaseInsensitiveContains(word), "\(said)")
                }
                if language != "en" {
                    #expect(
                        said != Say.refusalText(canLowerMemory: canLower, in: "en"), "\(language) is not translated")
                }
                #expect(!said.localizedCaseInsensitiveContains("guest") && !said.contains("VM"))
                // The refused size is named only where a smaller one is offered.
                #expect(said.contains("2.5 GiB") == canLower, "\(language) \(canLower): \(said)")
            }
        }
    }

    /// Where the text names the button, the label keeps its words on one line when a screen draws it: only the
    /// spaces inside the label change, and a label without a space (Chinese, Japanese) changes nothing.
    @Test(arguments: ShippedLanguages.all)
    func theButtonsNameKeepsItsWordsTogetherInTheTextThatPointsAtIt(language: String) {
        let label = Say.label(in: language)
        for canLower in [false, true] {
            let said = Say.refusalText(canLowerMemory: canLower, in: language)
            let shown = EntitlementNotice.keepingTogether(label: label, in: said)
            // French writes no-break spaces of its own, inside its quotation marks.
            let plain = { (text: String) in text.replacingOccurrences(of: "\u{00A0}", with: " ") }
            #expect(plain(shown) == plain(said), "\(language): more than the label changed")
            #expect(shown.contains(label.replacingOccurrences(of: " ", with: "\u{00A0}")), "\(language): \(shown)")
            #expect((shown == said) == !label.contains(" "), "\(language)")
        }
        // The loader's own text and the report are never given a label to keep.
        #expect(EntitlementNotice.keepingTogether(label: "How to fix", in: "no label here") == "no label here")
    }

    /// The size is named only where a smaller one is offered, as before; the other text names none.
    @Test func theSizeIsNamedOnlyWhereASmallerOneIsOffered() {
        let notice = EntitlementNotice.increasedMemoryLimit
        #expect(notice.refusalText(refusedMiB: 2560, canLowerMemory: true).contains("2.5 GiB"))
        #expect(
            notice.refusalText(refusedMiB: 2560, canLowerMemory: true).contains(
                "lower memory with Edit under Virtual machine"))
        let none = notice.refusalText(refusedMiB: 0, canLowerMemory: false)
        #expect(!none.contains("GiB") && !none.contains("MiB") && !none.contains("lower"))
        #expect(
            none
                == "The virtual machine couldn’t get enough memory to start. See How to fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first."
        )
    }

    /// The failure screen's report says which capability the copy lacks where it is the cause, in Apple's
    /// English name in every language, and says what it always said where nothing is missing.
    @Test(arguments: ShippedLanguages.all)
    func theReportNamesTheCapabilityInPlaceOfTheLoadersReason(language: String) {
        let system = SystemInfo(
            version: "17", release: "20261201-los24-r33", kernel: "Linux 6.18.60", architecture: "arm64, 4 KiB pages",
            appVersion: "1.2 (19)")
        let guest = Guest(cores: 6, memoryMiB: 0, capacityGiB: 8)
        let noRoom = Self.refusals[0].end
        for (notice, name) in [
            (EntitlementNotice.increasedMemoryLimit, "Increased Memory Limit"),
            (.extendedVirtualAddressing, "Extended Virtual Addressing"),
        ] {
            let entitlements =
                switch notice {
                case .increasedMemoryLimit:
                    MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .missing)
                case .extendedVirtualAddressing:
                    MemoryEntitlements(increasedMemoryLimit: .present, extendedVirtualAddressing: .missing)
                }
            let report = noRoom.report(
                appVersion: "1.2 (19)", system: system, guest: guest, uptimeSeconds: nil, entitlements: entitlements)
            let lines = report.split(separator: "\n").map(String.init)
            #expect(lines.count == 3)
            #expect(lines[1] == "Linux 6.18.60 \u{00B7} 6 vCPUs", "\(lines[1])")
            #expect(lines[2] == "Virtual machine ended: \(notice.refusalReason)", "\(lines[2])")
            #expect(lines[2].contains(name))
            #expect(!report.contains("no room"))
            #expect(Say.refusalReason(notice, in: language).contains(name))
            if language != "en" {
                #expect(Say.refusalReason(notice, in: language) != Say.refusalReason(notice, in: "en"), "\(language)")
            }
            if language == "en" { #expect(Say.refusalReason(notice, in: "en") == notice.refusalReason) }
        }
        // Nothing missing: the loader's own reason, as before, with no size on the line above.
        for entitlements in [
            MemoryEntitlements.notApplicable,
            MemoryEntitlements(increasedMemoryLimit: .unknown, extendedVirtualAddressing: .unknown),
        ] {
            #expect(
                noRoom.report(
                    appVersion: "1.2 (19)", system: system, guest: guest, uptimeSeconds: nil, entitlements: entitlements
                )
                .hasSuffix(
                    "Virtual machine ended: it could not start (this device has no room for the virtual machine\u{2019}s memory)"
                ))
        }
        // The default is today's report.
        #expect(
            noRoom.report(appVersion: "1.2 (19)", system: system, guest: guest, uptimeSeconds: nil)
                == noRoom.report(
                    appVersion: "1.2 (19)", system: system, guest: guest, uptimeSeconds: nil,
                    entitlements: .notApplicable))
    }

    /// An end that is not a memory refusal reports as before, whatever the installation lacks.
    @Test func anotherEndReportsAsBeforeWhateverTheInstallationLacks() {
        let system = SystemInfo(
            version: "17", release: "20261201-los24-r33", kernel: "Linux 6.18.60", architecture: "arm64, 4 KiB pages",
            appVersion: "1.2 (19)")
        let guest = Guest(cores: 6, memoryMiB: 2560, capacityGiB: 8)
        let both = MemoryEntitlements(increasedMemoryLimit: .missing, extendedVirtualAddressing: .missing)
        for (_, end) in Self.otherEnds {
            #expect(
                end.report(appVersion: "1.2 (19)", system: system, guest: guest, uptimeSeconds: 120, entitlements: both)
                    == end.report(appVersion: "1.2 (19)", system: system, guest: guest, uptimeSeconds: 120))
        }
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
        #expect(
            String(decoding: EntitlementReport.entry(.notApplicable).data, as: UTF8.self).split(separator: "\n").count
                == 1)
    }

    @Test func theLineIsTheMailsLine() {
        for state in [EntitlementStatus.notApplicable, .present, .missing, .unknown] {
            let entitlements = MemoryEntitlements(increasedMemoryLimit: state, extendedVirtualAddressing: state)
            #expect(EntitlementReport.text(entitlements) == entitlements.reportLine + "\n")
        }
    }
}

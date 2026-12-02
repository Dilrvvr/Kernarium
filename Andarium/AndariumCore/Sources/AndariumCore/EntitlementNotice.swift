// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// What Home and Welcome say when this installation of Andarium was signed
/// without a capability its memory needs (`MemoryEntitlements`): which one is
/// missing, what it costs, and where the way to a signature that has it is
/// written. Start stays possible, so the card is only a notice and has no way
/// to put it away. The capability names are Apple's, inserted as constants and
/// never translated.
///
/// Increased Memory Limit also gives the process the large address space on a
/// device where it takes effect, so its card is the one shown whenever it is
/// missing, whatever Extended Virtual Addressing says. Extended Virtual
/// Addressing is optional: its card is shown only where the address space
/// holds no virtual machine at all.
public enum EntitlementNotice: Equatable, Sendable {
    case increasedMemoryLimit
    case extendedVirtualAddressing

    /// The notice for what is missing, or none: unknown, not applicable and
    /// present add nothing, so an installation that cannot be judged, the
    /// Simulator and a Mac show nothing.
    public static func showing(_ entitlements: MemoryEntitlements) -> EntitlementNotice? {
        if entitlements.missing.contains(.increasedMemoryLimit) { return .increasedMemoryLimit }
        if entitlements.missing.contains(.extendedVirtualAddressing) { return .extendedVirtualAddressing }
        return nil
    }

    /// The page of the project's wiki about sideloading, which the button
    /// opens, below the project's own address.
    public static let guidePage = "wiki/Sideloading"

    public static func guideURL(in project: URL) -> URL { project.appending(path: guidePage) }

    public static var buttonLabel: String { String(localized: "How to fix", bundle: .module) }
    public static var buttonHint: String { String(localized: "Opens the sideloading notes on GitHub.", bundle: .module) }

    public var title: String {
        switch self {
        case .increasedMemoryLimit:
            String(localized: "Installed without \(MemoryCapability.increasedMemoryLimit.name)", bundle: .module)
        case .extendedVirtualAddressing:
            String(localized: "Installed without \(MemoryCapability.extendedVirtualAddressing.name)", bundle: .module)
        }
    }

    /// The effect and the way out. No figure of memory: the System sheet shows
    /// the range this installation offers.
    public var text: String {
        switch self {
        case .increasedMemoryLimit:
            String(
                localized:
                    "Android gets less memory, and iOS may close Andarium more often. A free Apple Account can keep this capability.",
                bundle: .module)
        case .extendedVirtualAddressing:
            String(
                localized:
                    "This device has no room for the virtual machine without it. Enabling it needs a paid Apple Developer account.",
                bundle: .module)
        }
    }
}

/// The bug report's one line about what this installation was signed with:
/// each capability and its status, in English whatever the interface language.
/// The same words end the feedback mail's information block.
public enum EntitlementReport {
    /// The entry's name in the report's archive.
    public static let name = "andarium/entitlements.txt"

    public static func entry(_ entitlements: MemoryEntitlements) -> BugReportArchive.Entry {
        .init(name: name, data: Data(text(entitlements).utf8))
    }

    public static func text(_ entitlements: MemoryEntitlements) -> String {
        entitlements.reportLine + "\n"
    }
}

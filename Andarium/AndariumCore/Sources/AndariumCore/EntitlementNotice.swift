// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import GuestHostCore

public typealias EntitlementNotice = GuestHostCore.EntitlementNotice

extension EntitlementNotice {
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

extension EntitlementNotice {
    /// The notice that explains a start the host refused for memory: the same
    /// one Home shows, so the failure screen and the card name the same
    /// capability. None where the start was not refused for memory, or where
    /// nothing is missing or the installation cannot be judged: the screen then
    /// says what it always said.
    public static func explaining(_ end: RunEnd, entitlements: MemoryEntitlements) -> EntitlementNotice? {
        guard end.memoryRefusedMiB != nil else { return nil }
        return showing(entitlements)
    }

    /// What the failure screen says under the title (`title`), which names the
    /// capability: it says what was refused, points at the button ("How to fix",
    /// `buttonLabel`) to install Andarium again with the capability, and, where
    /// a smaller size is offered (`canLowerMemory`), names lowering the memory
    /// from `refusedMiB` as the other way to a start.
    public func refusalText(refusedMiB: Int, canLowerMemory: Bool) -> String {
        canLowerMemory
            ? String(
                localized:
                    "The virtual machine couldn’t get \(Formats.size(mib: refusedMiB)) of memory. See How to fix to install Andarium again with this capability. Or close Andarium in the App Switcher, reopen it and lower memory with Edit under Virtual machine.",
                bundle: .module)
            : String(
                localized:
                    "The virtual machine couldn’t get enough memory to start. See How to fix to install Andarium again with this capability.",
                bundle: .module)
    }

    /// The clause of the failure screen's report where this installation is
    /// the cause, after "Virtual machine ended:": the capability, in Apple's
    /// English name.
    public var refusalReason: String {
        String(localized: "it could not start (installed without \(capability.name))", bundle: .module)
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

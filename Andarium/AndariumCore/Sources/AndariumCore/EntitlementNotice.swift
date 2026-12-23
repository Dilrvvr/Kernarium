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

    /// The effect and the way out as `installation` can take it: in another
    /// application the capability is that application's, and an installation
    /// from AltStore PAL is one AltStore PAL updates.
    public func text(installation: Installation) -> String {
        switch installation {
        case .standalone: text
        case .hosted:
            switch self {
            case .increasedMemoryLimit:
                String(
                    localized:
                        "The app running Andarium lacks this capability, so Android gets less memory. Install Andarium on its own, or sign the host app with it.",
                    bundle: .module)
            case .extendedVirtualAddressing:
                String(
                    localized:
                        "The app running Andarium lacks this capability, leaving no room for the virtual machine. Install Andarium on its own, or sign the host app with it.",
                    bundle: .module)
            }
        case .altStorePAL:
            String(
                localized:
                    "Android may get less memory or fail to start. Update Andarium in AltStore PAL.",
                bundle: .module)
        }
    }

    /// Whether the notes on sideloading, which "How to fix" opens, say
    /// anything for `installation`.
    public static func offersHowToFix(installation: Installation) -> Bool { installation != .altStorePAL }

    /// The effect and the way out of an installation of its own. No figure of
    /// memory: the System sheet shows the range this installation offers.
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
    /// capability: it says what was refused, names, where a smaller size is
    /// offered (`canLowerMemory`), lowering the memory from `refusedMiB`, and
    /// points at the button ("How to fix", `buttonLabel`) to install Andarium
    /// again with the capability. Where that means installing this application
    /// again, it warns that deleting it first erases the virtual machine.
    public func refusalText(refusedMiB: Int, canLowerMemory: Bool, installation: Installation = .standalone) -> String {
        switch installation {
        case .standalone:
            if canLowerMemory {
                String(
                    localized:
                        "The virtual machine couldn’t get \(Formats.size(mib: refusedMiB)) of memory. Close Andarium in the App Switcher, open it again and lower memory with Edit under Virtual machine. Or see How to fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first.",
                    bundle: .module)
            } else {
                String(
                    localized:
                        "The virtual machine couldn’t get enough memory to start. See How to fix to install Andarium again with its memory capability. Your virtual machine is erased if you delete Andarium first.",
                    bundle: .module)
            }
        case .hosted:
            if canLowerMemory {
                String(
                    localized:
                        "The virtual machine couldn’t get \(Formats.size(mib: refusedMiB)) of memory inside this host app. See How to fix, or reopen the app and lower memory with Edit under Virtual machine.",
                    bundle: .module)
            } else {
                String(
                    localized:
                        "The app running Andarium lacks this capability, so the virtual machine couldn’t start. See How to fix to install Andarium on its own or sign the host app with it.",
                    bundle: .module)
            }
        case .altStorePAL:
            String(
                localized:
                    "The virtual machine couldn’t get enough memory to start. Update Andarium in AltStore PAL, or install it again. Your virtual machine is erased if you delete Andarium first.",
                bundle: .module)
        }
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

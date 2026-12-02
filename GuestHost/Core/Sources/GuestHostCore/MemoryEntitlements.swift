// SPDX-License-Identifier: GPL-2.0-or-later

/// What the system's measurements and the application's signature say of one
/// capability that a virtual machine's memory needs. The loader decides it once
/// at launch (`kernarium_runtime_loader_memory_entitlements`,
/// `os_process_entitlements.hpp`): `missing` only where the rules there say so,
/// `unknown` wherever the readings leave doubt.
public enum EntitlementStatus: Equatable, Sendable {
    /// Not an iOS application on a device (the Simulator, a Mac, an iPad app on
    /// a Mac), or a capability that changes nothing here: Increased Memory
    /// Limit on a device of 4 GiB or less, Extended Virtual Addressing where
    /// the limited address space still holds a virtual machine.
    case notApplicable
    case present
    case missing
    case unknown

    /// The status the loader's C answer names (0 through 3). A code this
    /// version does not know is `unknown`: it never reads as `missing`.
    public init(code: UInt8) {
        self =
            switch code {
            case 0: .notApplicable
            case 1: .present
            case 2: .missing
            default: .unknown
            }
    }

    /// The word the reports use for it.
    public var reportWord: String {
        switch self {
        case .notApplicable: "not applicable"
        case .present: "present"
        case .missing: "missing"
        case .unknown: "unknown"
        }
    }
}

/// A capability of the application's signing that its memory depends on.
public enum MemoryCapability: CaseIterable, Equatable, Sendable {
    /// The system's higher memory limit for the application, which also gives
    /// it the larger address space on a device where it takes effect.
    case increasedMemoryLimit
    /// The larger address space a virtual machine's memory is mapped in:
    /// optional, as the smaller one holds a virtual machine of its own.
    case extendedVirtualAddressing

    /// Apple's name for it. It is the same words in every language, never
    /// localized: people match it in their signing tool, in the developer
    /// portal and in Xcode, which show it in English.
    public var name: String {
        switch self {
        case .increasedMemoryLimit: "Increased Memory Limit"
        case .extendedVirtualAddressing: "Extended Virtual Addressing"
        }
    }
}

/// Whether this installation of the application was signed with the two
/// capabilities, as the loader reads them once at launch.
public struct MemoryEntitlements: Equatable, Sendable {
    public var increasedMemoryLimit: EntitlementStatus
    public var extendedVirtualAddressing: EntitlementStatus

    public init(increasedMemoryLimit: EntitlementStatus, extendedVirtualAddressing: EntitlementStatus) {
        self.increasedMemoryLimit = increasedMemoryLimit
        self.extendedVirtualAddressing = extendedVirtualAddressing
    }

    /// Nothing to lack: the Simulator, a Mac, an iPad app on a Mac.
    public static let notApplicable = MemoryEntitlements(
        increasedMemoryLimit: .notApplicable, extendedVirtualAddressing: .notApplicable)

    public func status(of capability: MemoryCapability) -> EntitlementStatus {
        switch capability {
        case .increasedMemoryLimit: increasedMemoryLimit
        case .extendedVirtualAddressing: extendedVirtualAddressing
        }
    }

    /// The capabilities reported missing, in the order of `MemoryCapability`.
    /// Unknown and not applicable add nothing.
    public var missing: [MemoryCapability] {
        MemoryCapability.allCases.filter { status(of: $0) == .missing }
    }

    public var hasMissing: Bool { !missing.isEmpty }

    /// The one English line of the feedback mail's information, the bug report
    /// and the session record: each capability with its status.
    public var reportLine: String {
        "Memory capabilities: "
            + MemoryCapability.allCases.map { "\($0.name) \(status(of: $0).reportWord)" }
            .joined(separator: ", ")
    }
}

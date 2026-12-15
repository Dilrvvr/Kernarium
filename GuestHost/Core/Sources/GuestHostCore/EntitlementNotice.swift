// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The missing signing capability to show to the user. Increased Memory
/// Limit takes priority because it also brings the larger address space
/// where it takes effect.
public enum EntitlementNotice: Equatable, Sendable {
    case increasedMemoryLimit
    case extendedVirtualAddressing

    public var capability: MemoryCapability {
        switch self {
        case .increasedMemoryLimit: .increasedMemoryLimit
        case .extendedVirtualAddressing: .extendedVirtualAddressing
        }
    }

    /// The notice for what is missing, or none: unknown, not applicable and
    /// present add nothing, so an installation that cannot be judged, the
    /// Simulator and a Mac show nothing.
    public static func showing(_ entitlements: MemoryEntitlements) -> EntitlementNotice? {
        if entitlements.missing.contains(.increasedMemoryLimit) { return .increasedMemoryLimit }
        if entitlements.missing.contains(.extendedVirtualAddressing) { return .extendedVirtualAddressing }
        return nil
    }

    /// The text with the button's label (`buttonLabel`, or the label of another
    /// language) kept on one line: the spaces inside the label become no-break
    /// spaces, so "How to fix" never ends a line with "fix" starting the next.
    /// Only a text a screen draws takes it, never a report that is copied. A
    /// label without a space (Chinese, Japanese) is left as it is.
    public static func keepingTogether(label: String, in text: String) -> String {
        guard label.contains(" ") else { return text }
        return text.replacingOccurrences(of: label, with: label.replacingOccurrences(of: " ", with: "\u{00A0}"))
    }
}

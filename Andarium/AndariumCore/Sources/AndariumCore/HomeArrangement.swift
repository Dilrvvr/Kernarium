// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// How Home lays its sections out in the space it has: one column on a narrow
/// space (an iPhone, a narrow window), the sections stacked in a centred
/// column on a tall one, and the controls beside the options on a wide one.
/// The choice is a function of that space alone: whatever is presented over
/// Home, the keyboard included, does not take part in it.
public enum HomeArrangement: Equatable, Sendable {
    case narrow
    case tall
    case wide

    /// The width from which Home uses more than the narrow arrangement.
    public static let wideWidth: CGFloat = 700

    /// The arrangement for the size of the space Home fills.
    public init(size: CGSize) {
        if size.width < Self.wideWidth {
            self = .narrow
        } else if size.width > size.height {
            self = .wide
        } else {
            self = .tall
        }
    }

    /// The number of columns the arrangement draws.
    public var columns: Int { self == .wide ? 2 : 1 }
}

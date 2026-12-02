// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The words of the session notice that Android was not told what the layout
/// needs: the helper in the image gave no answer in time, refused, or failed,
/// or the user check found another user (`EdgesAreaRule.notice`). It shows
/// until it is dismissed, in the boot of Android it belongs to.
///
/// Which of the two shows depends on the option in force: under option 3
/// ("Whole screen") the guest kept to the safe area; under option 2 ("Extend
/// to bottom") it keeps its area, told nothing, and may be partly covered.
public enum EdgesNotice {
    public enum Kind: Equatable, Sendable {
        /// Option 3: Android kept to the safe area.
        case keptToSafeArea
        /// Option 2: the area stands and Android may be partly covered.
        case partlyCovered

        public var title: String {
            switch self {
            case .keptToSafeArea: EdgesNotice.title
            case .partlyCovered: EdgesNotice.partlyCoveredTitle
            }
        }

        public var detail: String {
            switch self {
            case .keptToSafeArea: EdgesNotice.detail
            case .partlyCovered: EdgesNotice.partlyCoveredDetail
            }
        }
    }

    public static let title = String(localized: "Android kept to the safe area", bundle: .module)
    public static let detail = String(
        localized: "It couldn\u{2019}t take the whole screen this time. Restart Android to try again.", bundle: .module)
    public static let partlyCoveredTitle = String(localized: "Android may be partly covered", bundle: .module)
    public static let partlyCoveredDetail = String(
        localized: "Parts may sit under the corners or the bottom bar. Restart Android to try again.",
        bundle: .module)
}

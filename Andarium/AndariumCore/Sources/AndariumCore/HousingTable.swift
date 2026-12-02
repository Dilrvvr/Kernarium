// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Where an iPhone's sensor housing is, by model: the notch or the island,
/// which no public API reports. The table is data, in native pixels so that
/// the display zoom keeps it right (a point is `UIScreen.nativeScale` native
/// pixels). Product code only looks a model up.
///
/// It is generated from the Simulator by a test-side tool, never by product
/// code: the notches from the device types' framebuffer masks (the notch's
/// body, the ears where it meets the top edge left out) and the islands from
/// UIKit's `_exclusionArea` of each model. `HousingTableDriftTests` reads both
/// again and fails on any difference. A phone's glass can differ from the
/// Simulator's model of it, which only a device shows.
public enum Housing: Equatable, Sendable {
    /// A notch, centred on the top edge: its body's width and depth.
    case notch(width: Int, depth: Int)
    /// An island: its left side from the screen's left edge, its top from the
    /// top edge, and its size. Some sit half a native pixel off centre.
    case island(x: Int, y: Int, width: Int, height: Int)
}

public enum HousingTable {
    /// The notch iPhones that run iOS 26 and later, by model identifier:
    /// iPhone 11, 11 Pro, 11 Pro Max, 12 mini, 12, 12 Pro, 12 Pro Max, 13
    /// mini, 13, 13 Pro, 13 Pro Max, 14, 14 Plus, 16e and 17e. The six
    /// families are X (209 by 30 points), XR and 11 (230 by 33), 12 (210 by
    /// 32), 12 mini (226.33 by 34.33), 13 to 17e (162 by 33.67) and 13 mini
    /// (174.33 by 37.33).
    public static let notches: [String: Housing] = [
        "iPhone12,1": .notch(width: 460, depth: 66),
        "iPhone12,3": .notch(width: 627, depth: 90),
        "iPhone12,5": .notch(width: 628, depth: 90),
        "iPhone13,1": .notch(width: 652, depth: 99),
        "iPhone13,2": .notch(width: 630, depth: 96),
        "iPhone13,3": .notch(width: 630, depth: 96),
        "iPhone13,4": .notch(width: 628, depth: 96),
        "iPhone14,4": .notch(width: 502, depth: 108),
        "iPhone14,5": .notch(width: 486, depth: 101),
        "iPhone14,2": .notch(width: 486, depth: 101),
        "iPhone14,3": .notch(width: 484, depth: 101),
        "iPhone14,7": .notch(width: 486, depth: 101),
        "iPhone14,8": .notch(width: 484, depth: 101),
        "iPhone17,5": .notch(width: 486, depth: 101),
        "iPhone18,5": .notch(width: 486, depth: 101),
    ]

    /// The island iPhones: 14 Pro to 18 Pro Max and the Air, by model
    /// identifier.
    public static let islands: [String: Housing] = [
        // 14 Pro, 15, 15 Pro and 16 (393 points wide).
        "iPhone15,2": .island(x: 402, y: 34, width: 375, height: 110),
        "iPhone15,4": .island(x: 402, y: 34, width: 375, height: 110),
        "iPhone16,1": .island(x: 402, y: 34, width: 375, height: 110),
        "iPhone17,3": .island(x: 402, y: 34, width: 375, height: 110),
        // 14 Pro Max, 15 Plus, 15 Pro Max and 16 Plus (430).
        "iPhone15,3": .island(x: 457, y: 34, width: 376, height: 110),
        "iPhone15,5": .island(x: 457, y: 34, width: 376, height: 110),
        "iPhone16,2": .island(x: 457, y: 34, width: 376, height: 110),
        "iPhone17,4": .island(x: 457, y: 34, width: 376, height: 110),
        // 16 Pro, 17 and 17 Pro (402), a sixth of a point left of centre.
        "iPhone17,1": .island(x: 415, y: 42, width: 375, height: 110),
        "iPhone18,3": .island(x: 415, y: 42, width: 375, height: 110),
        "iPhone18,1": .island(x: 415, y: 42, width: 375, height: 110),
        // 16 Pro Max and 17 Pro Max (440).
        "iPhone17,2": .island(x: 472, y: 42, width: 376, height: 110),
        "iPhone18,2": .island(x: 472, y: 42, width: 376, height: 110),
        // 18 Pro (402) and 18 Pro Max (440, two model identifiers), centred and
        // narrower.
        "iPhone19,2": .island(x: 461, y: 42, width: 284, height: 110),
        "iPhone19,3": .island(x: 518, y: 42, width: 284, height: 110),
        "iPhone19,7": .island(x: 518, y: 42, width: 284, height: 110),
        // The Air (420).
        "iPhone18,4": .island(x: 442, y: 60, width: 376, height: 110),
    ]

    /// The housing of `model`, an identifier such as "iPhone18,1"; nil for a
    /// model the table does not hold, which is every model without a
    /// housing and any phone newer than the table.
    public static func housing(forModel model: String) -> Housing? {
        notches[model] ?? islands[model]
    }

    /// The key the table is read with: the Simulator's model where there is
    /// one (`SIMULATOR_MODEL_IDENTIFIER`), else `uname`'s machine, which is
    /// public POSIX. An iPad app on a Mac reports the Mac's machine, which is
    /// in no table.
    public static func model(environment: [String: String] = ProcessInfo.processInfo.environment) -> String {
        if let model = environment["SIMULATOR_MODEL_IDENTIFIER"], !model.isEmpty { return model }
        var info = utsname()
        guard uname(&info) == 0 else { return "" }
        return withUnsafeBytes(of: &info.machine) { String(decoding: $0.prefix { $0 != 0 }, as: UTF8.self) }
    }
}

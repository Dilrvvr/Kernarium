// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

// A folding iPhone's scene has no fold reading until the hinge has reported,
// which comes after the first layout: until then the pose is plain, and a
// start that decides the screen's shape from that reading decides it for a
// display that is not the one it will have (`FoldReportWait`).

/// The iPhone models whose display folds, by model identifier
/// (`HousingTable.model()`). The system offers no way to ask whether a phone
/// has a hinge before the hinge has reported, so the models are listed; a
/// further folding model is one more identifier. Only the iPhone Duo's
/// Simulator identifier is known: the device is taken to report the same one,
/// and a device whose identifier differs is added here.
public enum FoldingModels {
    public static let identifiers: Set<String> = [
        "iPhone19,4",
    ]

    /// Whether `model`, a model identifier or nil where it is unknown, folds.
    public static func folds(model: String?) -> Bool {
        model.map(identifiers.contains) ?? false
    }
}

/// What a start at launch waits for on a folding iPhone before it decides the
/// shape Android is told at boot: the hinge's first report.
public enum FoldReportWait {
    /// How long a start at launch waits for the hinge's first report and the
    /// settled reading that comes with it, in all from the beginning of its
    /// wait, before it starts with the reading it has. The wait for the
    /// scene's first reading is shorter; a wait that has seen a folding phone
    /// without its hinge keeps this bound to its end.
    public static let bound = Duration.milliseconds(1500)

    /// Whether `reading` is of a phone whose model folds and whose hinge has
    /// not reported: the reading's pose is plain only for want of the hinge.
    /// Nothing else waits: an iPhone that does not fold, an iPad and a Mac
    /// never report a hinge, and a folding model's reading with one is made.
    public static func awaitsHinge(_ reading: ScreenReading?) -> Bool {
        guard let reading, reading.device == .phone, reading.fold == nil else { return false }
        return FoldingModels.folds(model: reading.model)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_JIT

import AndariumCore
import SwiftUI
import UIKit

// What the running guest shows of its engine: a small "JIT" tag before the
// CPU sparkline in Settings' Stats rows, and a small bolt in the CPU title's
// row of the statistics capsule and of the cover strip. Both read
// `AppModel.runOnJit`, the engine this run's start decided, which the model
// keeps once per start; nil draws nothing and speaks nothing, as on a build
// or a host with no JIT. The words are in the `JIT` table, with the other
// JIT texts.

/// The words and the colour of the state.
enum JitRunMark {
    /// The colour of "JIT on", as Home's JIT status has it.
    static let onColor = Color.green

    static let spokenOn = String(
        localized: "JIT on", table: "JIT",
        comment: "VoiceOver, in Settings' CPU row after its title and on the statistics capsule after the CPU figure: this session runs on JIT. JIT is a name and stays as it is.")
    static let spokenOff = String(
        localized: "JIT off", table: "JIT",
        comment: "VoiceOver, in Settings' CPU row after its title and on the statistics capsule after the CPU figure: this session runs without JIT. JIT is a name and stays as it is.")

    /// What VoiceOver says of the state. Settings says it between the CPU
    /// row's title and its figure; the capsule and the cover strip say it
    /// after the CPU figure (`Readout.spoken(memoryMiB:recovery:jit:)`).
    static func spoken(_ jit: Bool) -> String { jit ? spokenOn : spokenOff }
}

/// The capsule's and the cover strip's mark, after the CPU title: Home's bolt,
/// green on the JIT and grey and slashed without it. It takes its width in the
/// title's row and no height of its own, so that the title's row is as tall
/// as it is without it and the figures under every title keep their line. The
/// state is spoken with the figures, so the mark is hidden from VoiceOver.
struct JitBolt: View {
    let jit: Bool

    var body: some View {
        Image(systemName: jit ? "bolt.fill" : "bolt.slash.fill")
            .font(.system(size: 10, weight: .semibold))
            .foregroundStyle(jit ? AnyShapeStyle(JitRunMark.onColor) : AnyShapeStyle(.secondary))
            .frame(height: 0)
            .accessibilityHidden(true)
    }
}

/// Settings' tag, before the CPU sparkline: "JIT" on green on the JIT, and
/// grey and struck through without it. It says its state in words to
/// VoiceOver, since colour and a strike are not words. It is Caption 2, which
/// is 11 pt at the default size, and its padding grows with the text, so the
/// tag follows the text size as the row's title and figure do. The padding is
/// scaled as a factor of 1: a metric of 1.5 pt is rounded to 1.67 pt, which
/// would make the tag at the default size taller than it was drawn.
struct JitTag: View {
    let jit: Bool
    @ScaledMetric(relativeTo: .caption2) private var scale = 1.0

    var body: some View {
        word
            .padding(.horizontal, 5 * scale)
            .padding(.vertical, 1.5 * scale)
            .background {
                Capsule().fill(jit ? AnyShapeStyle(JitRunMark.onColor.gradient) : AnyShapeStyle(Color.secondary.opacity(0.18)))
            }
            .fixedSize()
            .accessibilityLabel(JitRunMark.spoken(jit))
    }

    /// The grey word is drawn in the secondary label's colour at full strength
    /// and faded as one picture, so that the strike, drawn over the letters,
    /// does not darken them where it crosses: a translucent colour drawn twice
    /// over the same pixels is darker there.
    @ViewBuilder private var word: some View {
        let text = Text(verbatim: "JIT").font(.system(.caption2, design: .rounded, weight: .bold))
        if jit {
            text.foregroundStyle(Color.white)
        } else {
            text.strikethrough()
                .foregroundStyle(Color(uiColor: UIColor.secondaryLabel.withAlphaComponent(1)))
                .compositingGroup()
                .opacity(0.6)
        }
    }
}

#endif

// SPDX-License-Identifier: GPL-2.0-or-later

#if !NO_BACKGROUND_MODES

import AndariumCore
import SwiftUI

/// The row of "When you leave": Home's Background section and the session's
/// Settings draw this same view, with the same words and the same choice
/// (`AppModel.setBackgroundMode`, one stored value), so the two always agree.
/// Home pads it in a card; a list row has its own insets.

/// "When you leave": a menu of the choices that work on this system
/// (`BackgroundModeOffer`), with the choice in force as the line under the
/// title.
struct BackgroundModeRow: View {
    @Environment(AppModel.self) private var model
    let inForce: BackgroundMode
    /// Home's rows carry their own padding; a row of a list does not.
    var padded = true
    var identifier = "home-background-menu"

    var body: some View {
        Menu {
            ForEach(model.backgroundOffer.modes, id: \.self) { mode in
                Toggle(isOn: Binding(
                    get: { inForce == mode },
                    set: { if $0 { model.setBackgroundMode(mode) } })
                ) {
                    Text(BackgroundWords.title(mode))
                    Text(BackgroundWords.subtitle(mode))
                }
            }
        } label: {
            // The choice in force is the line under the title, not a value at
            // the trailing edge: a name as long as "Keep media playing" does
            // not fit beside the title on an iPhone, and translations are
            // longer.
            HStack(spacing: 12) {
                IconTile(symbol: "moon.fill")
                VStack(alignment: .leading, spacing: 1) {
                    Text(BackgroundWords.rowTitle)
                        .foregroundStyle(.primary)
                    Text(BackgroundWords.title(inForce))
                        .font(.footnote)
                        .foregroundStyle(Color.accentColor)
                }
                .fixedSize(horizontal: false, vertical: true)
                Spacer(minLength: 8)
                Image(systemName: "chevron.up.chevron.down")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(.secondary)
            }
            .padding(.horizontal, padded ? 16 : 0)
            .padding(.vertical, padded ? 6 : 2)
            .frame(minHeight: padded ? 54 : nil)
            .contentShape(.rect)
        }
        .tint(Color.primary)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(Text(BackgroundWords.rowTitle))
        .accessibilityValue(Text(BackgroundWords.title(inForce)))
        .accessibilityIdentifier(identifier)
    }
}

#endif

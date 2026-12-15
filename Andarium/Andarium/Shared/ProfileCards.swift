// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// What is said beneath the section of Home that holds the Profiles row, which
/// itself says when the list cannot be read.
struct ProfileNotes: View {
    let switcher: VirtualMachineSwitcher

    var body: some View {
        VStack(alignment: .leading, spacing: 4) {
            if switcher.isReadable, switcher.isChangePending {
                SectionNote(VirtualMachineWords.reopen(to: switcher.nextName).keepingTogether)
            }
            SectionNote(ProfileWords.eachHasItsOwn)
        }
    }
}

/// What Home says after an icon of another profile's app was opened: which
/// profile has it, with the way to choose that one. It is kept in memory, so a
/// new launch has none.
struct ProfileIconCard: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if let switcher = model.machines, let elsewhere = switcher.elsewhere {
            // Once that profile is the one chosen there is nothing left to
            // tap: the card says where the app is, that its profile is chosen
            // and to reopen; the note under the Profiles row says to reopen
            // too (`ProfileNotes`).
            let chosen = switcher.chosenID == elsewhere.id
            NoticeCard(
                symbol: "square.stack.3d.up.fill", color: .accentColor,
                title: ProfileWords.isElsewhere(app: elsewhere.app, profile: elsewhere.profile),
                text: chosen ? ProfileWords.alreadyChosen : ProfileWords.chooseThenReopen(elsewhere.profile),
                action: chosen ? nil : NoticeAction(
                    label: ProfileWords.choose(elsewhere.profile), identifier: "profile-icon-choose",
                    perform: {
                        switcher.choose(elsewhere.id)
                        withAnimation { switcher.elsewhere = nil }
                    }),
                onClose: { withAnimation { switcher.elsewhere = nil } })
        }
    }
}

/// The way to the profiles on the first-launch screen, where there is no
/// virtual machine yet and so no Profiles row: the name of the one in use in a
/// capsule that opens the Profiles sheet, and where it stands beneath.
struct ProfileLaunchCapsule: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        if let switcher = model.machines {
            VStack(spacing: 6) {
                Button {
                    model.sheet = .profiles
                } label: {
                    capsule(switcher.inUseName)
                }
                .buttonStyle(.plain)
                .disabled(model.busy != nil)
                .accessibilityLabel(switcher.spoken)
                .accessibilityHint(ProfileWords.manage)
                // Voice Control matches the name drawn, and the action.
                .accessibilityInputLabels([switcher.inUseName, String(localized: "Choose profile")])
                .accessibilityIdentifier("welcome-profile")
                Text(Self.footnote(switcher).keepingTogether)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .multilineTextAlignment(.center)
                    .fixedSize(horizontal: false, vertical: true)
                    // The capsule says it, except that the list cannot be read.
                    .accessibilityHidden(switcher.isReadable)
            }
            .onAppear { switcher.refresh() }
        }
    }

    /// "In use", with the choice for the next start when it is another.
    static func footnote(_ switcher: VirtualMachineSwitcher) -> String {
        guard switcher.isReadable else { return VirtualMachineWords.unreadable }
        guard switcher.isChangePending else { return VirtualMachineWords.inUse }
        return ProfileWords.joined(VirtualMachineWords.inUse, VirtualMachineWords.nextStart(switcher.nextName))
    }

    private func capsule(_ name: String) -> some View {
        HStack(spacing: 8) {
            Image(systemName: "square.stack.3d.up.fill")
                .font(.subheadline.weight(.semibold))
                .foregroundStyle(Color.accentColor)
            Text(name)
                .font(.body.weight(.medium))
                .foregroundStyle(Color.primary)
                .lineLimit(2)
                .multilineTextAlignment(.center)
            Image(systemName: "chevron.up.chevron.down")
                .font(.footnote.weight(.semibold))
                .foregroundStyle(.secondary)
        }
        .padding(.horizontal, 18)
        .padding(.vertical, 10)
        .frame(minHeight: 44)
        .glassEffect(.regular.interactive(), in: .rect(cornerRadius: 22, style: .continuous))
        .contentShape(.rect)
    }
}

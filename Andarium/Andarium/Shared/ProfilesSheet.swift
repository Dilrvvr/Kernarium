// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// Every profile as a small tree, the one in use first: its root is the
/// profile as it is now, and its snapshots hang below it, newest first. A
/// snapshot's page and the page about space are pushed on every size. The
/// sheet opens only from Home, which exists only while the guest is stopped.
struct ProfilesSheet: View {
    @Environment(AppModel.self) private var model
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        if let switcher = model.machines {
            sheet(switcher)
        }
    }

    private func sheet(_ switcher: VirtualMachineSwitcher) -> some View {
        @Bindable var store = model.snapshots
        return NavigationStack(path: $store.route) {
            ScrollViewReader { proxy in
                List {
                    if !switcher.isReadable {
                        Section {
                            Text(VirtualMachineWords.unreadable).foregroundStyle(.secondary)
                        }
                    }
                    ForEach(model.profiles.trees) { tree in
                        ProfileTreeSection(tree: tree)
                    }
                    if let deleting = switcher.deleting {
                        Section {
                            ProfileDeletingRow(name: deleting.name)
                        }
                    }
                    Section {
                    } footer: {
                        VStack(alignment: .leading, spacing: 4) {
                            if switcher.isReadable, switcher.isChangePending {
                                Text(VirtualMachineWords.reopen(to: switcher.nextName).keepingTogether)
                            }
                            Text(ProfileWords.eachHasItsOwn)
                        }
                    }
                }
                .listSectionSpacing(14)
                // The profile just made is brought into view.
                .onChange(of: switcher.lastMade) { _, made in
                    if let made { withAnimation { proxy.scrollTo(ProfileKey(id: made), anchor: .center) } }
                }
            }
            .navigationTitle(ProfileWords.title)
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .topBarLeading) {
                    Button("New profile", systemImage: "plus") { switcher.beginCreate() }
                        .disabled(!switcher.isReadable || switcher.isDeleting)
                        .accessibilityInputLabels([String(localized: "New profile"), String(localized: "New")])
                        .accessibilityIdentifier("profiles-new")
                }
                ToolbarItem(placement: .topBarLeading) {
                    if store.isWorking {
                        ProgressView().accessibilityLabel("Working")
                    }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                        .accessibilityIdentifier("profiles-done")
                }
            }
            .navigationDestination(for: SnapshotPage.self) { page in
                switch page {
                case .snapshot(let id): SnapshotDetail(id: id, pushed: true).id(id)
                case .space: SnapshotSpacePage(pushed: true)
                }
            }
        }
        .modifier(SnapshotPrompts())
        .modifier(OtherSnapshotPrompts())
        .modifier(VirtualMachineAlerts(inSheet: true))
        .presentationSizing(.form)
        .task {
            await store.reload()
            store.raiseTakeIfAsked()
        }
        // Read again when the list of profiles changes.
        .task(id: switcher.machines) { await model.profiles.load() }
        // The sheet opens at its folded list again next time.
        .onDisappear {
            Task { await store.flushName() }
            store.route = []
            store.problem = nil
            store.takeWhenReady = false
            model.profiles.closed()
            // A question started while a restore ran goes with the sheet that
            // the finished restore closes; where an alert closed it instead,
            // Home's copy asks it after the alert (`VirtualMachineAlerts`).
            if !model.refusesSheets { switcher.endQuestions() }
        }
    }
}

/// One profile: the root, its snapshots, "Show all" where the tree is folded,
/// and what its footer says.
struct ProfileTreeSection: View {
    @Environment(AppModel.self) private var model
    let tree: ProfileTree

    var body: some View {
        let all = tree.snapshots ?? []
        let count = ProfileTree.shown(
            of: all.count, inUse: tree.isInUse, unfolded: model.profiles.unfolded.contains(tree.id))
        let shown = Array(all.prefix(count))
        let folded = count < all.count
        Section {
            root(hasChildren: tree.isInUse || !shown.isEmpty)
            if tree.isInUse {
                ProfileTakeRow(last: shown.isEmpty)
            }
            ForEach(shown) { item in
                snapshot(item, last: !folded && item.id == shown.last?.id)
            }
            if folded {
                showAll(all.count)
            }
        } footer: {
            if tree.isInUse {
                Button(SnapshotWords.spaceLink) { model.snapshots.route.append(.space) }
                    .font(.footnote)
                    .accessibilityIdentifier("profiles-space")
            } else if tree.snapshots?.isEmpty == false {
                Text(ProfileWords.otherSnapshots(of: tree.name))
            }
        }
    }

    /// A button that opens the root's dialog where the dialog offers something;
    /// otherwise plain words: the profile in use carries its reason as their
    /// hint, the one chosen has its own line (`ProfileTree.reason`).
    private func root(hasChildren: Bool) -> some View {
        let total = model.snapshots.total
        let line = tree.line(total: total)
        let spoken = tree.spoken(total: total)
        let offered = model.profiles.actions(for: tree)
        let words = VStack(alignment: .leading, spacing: 1) {
            Text(tree.name)
                .font(.headline)
                .lineLimit(2)
                .truncationMode(.middle)
            // Keeps its height while the snapshots are read.
            Text(line.isEmpty ? "\u{00A0}" : line)
                .font(.footnote)
                .foregroundStyle(tree.standing == .chosen ? Color.accentColor : Color.secondary)
                .fixedSize(horizontal: false, vertical: true)
            // Why no action deletes it, and what comes first. The row's label
            // reads it, so the hint does not (`ProfileTree.spoken`).
            if let reason = tree.reason {
                Text(reason)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            }
        }
        return Group {
            if offered.offersAnything {
                Button {
                    model.profiles.actions = tree.id
                } label: {
                    HStack(spacing: 8) {
                        words
                        Spacer(minLength: 8)
                        Image(systemName: "ellipsis")
                            .font(.body.weight(.semibold))
                            .foregroundStyle(Color.accentColor)
                            .frame(width: 30, height: 30)
                            .glassEffect(.regular.interactive(), in: .circle)
                    }
                    .contentShape(.rect)
                }
                .buttonStyle(.plain)
                .modifier(ProfileActionsDialog(tree: tree))
            } else {
                HStack(spacing: 8) {
                    words
                    Spacer(minLength: 8)
                }
                .accessibilityElement(children: .ignore)
                .accessibilityHint(offered.message ?? "")
            }
        }
        .treeRow(.root(inUse: tree.isInUse, hasChildren: hasChildren), leading: 30)
        .accessibilityLabel(spoken)
        .accessibilityInputLabels([tree.name, spoken])
        .accessibilityAddTraits(.isHeader)
        .accessibilityIdentifier("profiles-root")
        .id(tree.id)
    }

    @ViewBuilder
    private func snapshot(_ item: SnapshotSummary, last: Bool) -> some View {
        let store = model.snapshots
        if tree.isInUse {
            let fresh = store.fresh == item.id
            Button {
                store.route.append(.snapshot(item.id))
            } label: {
                SnapshotRow(item: item, frees: store.frees(item))
                    .contentShape(.rect)
            }
            .buttonStyle(.plain)
            .modifier(SnapshotRowActions(item: item))
            .treeRow(.child(fresh ? .fresh : .snapshot, last: last), leading: 34, highlighted: fresh)
            .animation(.default, value: store.fresh)
            .accessibilityIdentifier("profiles-snapshot")
        } else {
            let picked = OtherSnapshot(profile: tree.id, profileName: tree.name, item: item)
            // Its delete is under way: the row waits and offers nothing.
            let leaving = model.profiles.deletingSnapshot == picked
            Button {
                model.profiles.picked = picked
            } label: {
                SnapshotRow(item: item, frees: nil, showsSize: false)
                    .opacity(0.75)
                    .contentShape(.rect)
            }
            .buttonStyle(.plain)
            .disabled(leaving)
            // Outside the disabled button, which would fade it with the row.
            .overlay(alignment: .trailing) {
                if leaving { ProgressView().accessibilityHidden(true) }
            }
            .accessibilityValue(leaving ? ProfileWords.deleting : "")
            .modifier(OtherSnapshotDialog(snapshot: picked))
            .treeRow(.child(.snapshot, last: last), leading: 34)
            .accessibilityIdentifier("profiles-other-snapshot")
        }
    }

    private func showAll(_ count: Int) -> some View {
        Button {
            model.profiles.unfold(tree.id)
        } label: {
            Text(ProfileWords.showAll(count))
                .font(.subheadline)
                .foregroundStyle(Color.accentColor)
                .frame(maxWidth: .infinity, alignment: .leading)
                .contentShape(.rect)
        }
        .buttonStyle(.plain)
        .treeRow(.child(.none, last: true), leading: 34)
        .accessibilityIdentifier("profiles-show-all")
    }
}

/// Take snapshot, the first child of the tree in use, where the snapshot will
/// hang; drawn off with its reason where one cannot be taken.
struct ProfileTakeRow: View {
    @Environment(AppModel.self) private var model
    let last: Bool
    /// What the row holds under its title: the reason and the space before it.
    /// The dot sits on the title's line, not in the middle of both.
    @State private var beneath: CGFloat = 0

    var body: some View {
        let store = model.snapshots
        let refused = store.takeRefusal != nil
        let reason = store.takeReason
        VStack(alignment: .leading, spacing: 2) {
            Button {
                store.requestTake()
            } label: {
                // The button dims it where it is off.
                Text(SnapshotWords.take)
                    .font(.body.weight(.semibold))
                    .foregroundStyle(Color.accentColor)
                    .frame(maxWidth: .infinity, minHeight: reason == nil ? 34 : nil, alignment: .leading)
                    .contentShape(.rect)
            }
            .buttonStyle(.plain)
            .disabled(refused)
            .accessibilityLabel(SnapshotWords.take)
            // VoiceOver says the reason as the value, which a person who turned
            // hints off hears too; the words below are not read twice.
            .accessibilityValue(reason ?? "")
            .accessibilityIdentifier("profiles-take")
            // Outside the button, which would fade it with the title.
            if let reason {
                Text(reason)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                    .onGeometryChange(for: CGFloat.self, of: { $0.size.height }, action: { beneath = $0 + 2 })
                    .accessibilityHidden(true)
            }
        }
        .treeRow(.child(.next, last: last, beneath: reason == nil ? 0 : beneath), leading: 34)
    }
}

/// A profile whose delete is under way: its name, and that it is going.
struct ProfileDeletingRow: View {
    let name: String

    var body: some View {
        HStack {
            Text(name).foregroundStyle(.secondary)
            Spacer(minLength: 8)
            ProgressView().controlSize(.small)
        }
        .treeRow(RailSpec(dot: .leaving), leading: 30)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel([name, ProfileWords.deleting].joined(separator: VirtualMachineWords.joint()))
        .accessibilityIdentifier("profiles-deleting")
    }
}

/// A root's actions, at the row they belong to. A delete that is not offered
/// says why in the message: the system leaves a disabled button out.
struct ProfileActionsDialog: ViewModifier {
    @Environment(AppModel.self) private var model
    let tree: ProfileTree

    func body(content: Content) -> some View {
        let offered = model.profiles.actions(for: tree)
        // The dialog's own view carries the tint, so the row's stay the app's.
        content.background {
            Color.clear
                .accessibilityHidden(true)
                .confirmationDialog(
                    tree.name,
                    isPresented: Binding(
                        get: { model.profiles.actions == tree.id },
                        set: { if !$0, model.profiles.actions == tree.id { model.profiles.actions = nil } }),
                    titleVisibility: .visible
                ) {
                    if offered.use {
                        Button(ProfileWords.chooseForNextStart) { model.machines?.choose(tree.id.id) }
                    }
                    if let machine = offered.delete {
                        Button(ProfileWords.deleteProfile, role: .destructive) {
                            model.machines?.requestDelete(machine)
                        }
                    }
                    Button("Cancel", role: .cancel) {}
                } message: {
                    if let message = offered.message { Text(message) }
                }
                .modifier(ProfileDialogTint())
        }
    }
}

/// The tint of the sheet's dialogs: the app's teal, lightened in the dark,
/// where the app's own is 2.1:1 to 2.3:1 on the dialog's glass and this one
/// 4.1:1 to 4.7:1. The boot screen's alerts have the same teal.
struct ProfileDialogTint: ViewModifier {
    @Environment(\.colorScheme) private var colorScheme

    static let dark = Color(red: 0.36, green: 0.82, blue: 0.78)

    func body(content: Content) -> some View {
        content.tint(colorScheme == .dark ? Self.dark : Color.accentColor)
    }
}

/// What a snapshot of another profile offers: Delete where its folder allows
/// it. It can be taken and restored only while its profile is in use.
struct OtherSnapshotDialog: ViewModifier {
    @Environment(AppModel.self) private var model
    let snapshot: OtherSnapshot

    func body(content: Content) -> some View {
        content.background {
            Color.clear
                .accessibilityHidden(true)
                .confirmationDialog(
                    SnapshotWords.title(of: snapshot.item),
                    isPresented: Binding(
                        get: { model.profiles.picked == snapshot },
                        set: { if !$0, model.profiles.picked == snapshot { model.profiles.picked = nil } }),
                    titleVisibility: .visible
                ) {
                    if model.profiles.canDeleteSnapshot(of: snapshot.profile) {
                        Button("Delete\u{2026}", role: .destructive) { model.profiles.deleteTarget = snapshot }
                    }
                    Button("Cancel", role: .cancel) {}
                } message: {
                    Text(ProfileWords.otherSnapshots(of: snapshot.profileName))
                }
                .modifier(ProfileDialogTint())
        }
    }
}

/// The confirmation of deleting a snapshot of another profile. Nothing of it is
/// measured, so no size is named.
struct OtherSnapshotPrompts: ViewModifier {
    @Environment(AppModel.self) private var model

    func body(content: Content) -> some View {
        let target = model.profiles.deleteTarget
        content.alert(
            target.map { ProfileWords.deleteSnapshot($0.item, from: $0.profileName) } ?? "",
            isPresented: Binding(
                get: { model.profiles.deleteTarget != nil },
                set: { if !$0 { model.profiles.deleteTarget = nil } }),
            presenting: target
        ) { target in
            Button("Delete", role: .destructive) { Task { await model.profiles.delete(target) } }
            Button("Cancel", role: .cancel) {}
        } message: { _ in
            Text(SnapshotWords.deleteMessage(frees: nil))
        }
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The dialogs of choosing, making and deleting. They are attached at the root
/// of Home, above the choice of layout: Home lays itself out again while the
/// keyboard is up, which recreates the row and would take a dialog of its own
/// away. The Profiles sheet has its own, which presents them while it is up.
struct VirtualMachineAlerts: ViewModifier {
    @Environment(AppModel.self) private var model
    var inSheet = false
    /// The name sheet is up or on its way out. An alert asked for while it
    /// closes would be dropped, so the alerts wait until it is gone.
    @State private var nameSheetUp = false

    /// Only one of the two presents at a time. The sheet closes in the turn an
    /// alert or a question comes, and what Home's copy asked for then would be
    /// refused with the flag left set: it waits for the answer, and asks then.
    private var presents: Bool {
        inSheet ? model.sheet == .profiles : model.sheet != .profiles && !model.refusesSheets
    }

    /// The name sheet. Swiped away, it keeps what was typed for the next time.
    private var naming: Binding<Bool> {
        Binding(
            get: { presents && model.machines?.creating == true },
            set: { if !$0 && presents { model.machines?.creating = false } })
    }

    /// A dialog that is up while `value` is set, and clears it when it goes.
    private func present<Value>(_ keyPath: ReferenceWritableKeyPath<VirtualMachineSwitcher, Value?>) -> Binding<Bool> {
        let waits = nameSheetUp
        return Binding(
            get: { presents && !waits && model.machines?[keyPath: keyPath] != nil },
            set: { if !$0 && presents { model.machines?[keyPath: keyPath] = nil } })
    }

    func body(content: Content) -> some View {
        let switcher = model.machines
        content
            .sheet(isPresented: naming, onDismiss: { nameSheetUp = false }) {
                ProfileNameSheet().onAppear { nameSheetUp = true }
            }
            .alert(
                String(localized: "Close and reopen Andarium"),
                isPresented: present(\.choiceAlert),
                presenting: switcher?.choiceAlert
            ) { _ in
                Button("OK", role: .cancel) {}
            } message: { choice in
                Text(VirtualMachineWords.alertMessage(next: choice.next, inUse: choice.inUse).keepingTogether)
            }
            .alert(
                switcher?.pendingDelete.map { String(localized: "Delete “\($0.name)”?") } ?? "",
                isPresented: present(\.pendingDelete)
            ) {
                Button("Delete", role: .destructive) { switcher?.confirmDelete() }
                Button("Cancel", role: .cancel) {}
            } message: {
                Text(String(localized: "All its data and its snapshots are deleted. This can’t be undone.").keepingTogether)
            }
            .alert(
                switcher?.failure?.title ?? "",
                isPresented: present(\.failure)
            ) {
                Button("OK", role: .cancel) {}
            } message: {
                if let message = switcher?.failure?.message, !message.isEmpty { Text(message) }
            }
    }
}

extension View {
    /// The dialogs of Home's virtual machine row.
    func virtualMachineAlerts() -> some View { modifier(VirtualMachineAlerts()) }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The sheet that names a new profile, over whichever screen asked for one:
/// Create is off while the name cannot be used, and why shows as it is typed.
struct ProfileNameSheet: View {
    @Environment(AppModel.self) private var model
    @FocusState private var focused: Bool

    var body: some View {
        if let switcher = model.machines {
            sheet(switcher)
        }
    }

    private func sheet(_ switcher: VirtualMachineSwitcher) -> some View {
        @Bindable var switcher = switcher
        let count = VirtualMachineName.trimmed(switcher.draft).count
        let refusal = switcher.draftRefusal
        let tooLong = switcher.isDraftTooLong
        return NavigationStack {
            Form {
                Section {
                    HStack {
                        TextField("Name", text: $switcher.draft)
                            .focused($focused)
                            .autocorrectionDisabled()
                            .submitLabel(.done)
                            // Return creates, or keeps the field where it cannot.
                            .onSubmit { if switcher.canCreate { switcher.create() } else { focused = true } }
                            .accessibilityIdentifier("profile-name")
                        Text(verbatim: "\(count)/\(VirtualMachineName.maximumLength)")
                            .font(.footnote)
                            .monospacedDigit()
                            // Red where the refusal says so: a name can be too long in
                            // bytes with fewer characters than the limit.
                            .foregroundStyle(tooLong ? Color.red : Color.secondary)
                            .accessibilityHidden(true)
                    }
                } footer: {
                    VStack(alignment: .leading, spacing: 6) {
                        if let refusal {
                            Label(refusal, systemImage: "exclamationmark.circle.fill")
                                .foregroundStyle(.red)
                        } else {
                            Text(VirtualMachineWords.tooLong)
                        }
                        Text(ProfileWords.eachHasItsOwn)
                    }
                }
            }
            .navigationTitle("New profile")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { switcher.cancelCreate() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Create") { switcher.create() }
                        .disabled(!switcher.canCreate)
                        .accessibilityIdentifier("profile-create")
                }
            }
        }
        .presentationDetents([.medium, .large])
        .onAppear { focused = true }
        .onChange(of: refusal) { _, said in
            if let said { AccessibilityNotification.Announcement(said).post() }
        }
    }
}

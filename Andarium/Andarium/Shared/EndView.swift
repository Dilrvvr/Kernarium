// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI
import UIKit

/// An unclean end requires a fresh process before the guest can start again.
/// One the person chose, with Stop on the boot screen's notice, says so and
/// is not drawn as a fault.
struct EndView: View {
    @Environment(AppModel.self) private var model
    @State private var copied = false

    var body: some View {
        let stopped = model.runEnd.stoppedByUser
        VStack(spacing: 0) {
            Spacer(minLength: 24)
            StackMark(lit: false, width: 140, fault: !stopped)
                .padding(.bottom, 36)
            // A figure never splits from its unit across two lines, as on the Home card.
            Text(headline.keepingTogether)
                .font(.title2.weight(.bold))
                .multilineTextAlignment(.center)
                .accessibilityAddTraits(.isHeader)
            Text(shownAdvice)
                .font(.body)
                .foregroundStyle(.secondary)
                .multilineTextAlignment(.center)
                .frame(maxWidth: 340)
                .padding(.top, 8)
            if words.fix != nil {
                // The Home card's action, to the same notes on sideloading. Here it is the screen's primary
                // control, the way to the fix: the application's primary style and, as Copy report, the
                // ordinary size (44 points at the least).
                Button {
                    model.openSideloadingGuide()
                } label: {
                    Text(EntitlementNotice.buttonLabel)
                        .font(.body.weight(.semibold))
                        .frame(minHeight: 44)
                        .padding(.horizontal, 10)
                }
                .buttonStyle(.glassProminent)
                .padding(.top, 14)
                .accessibilityHint(EntitlementNotice.buttonHint)
                .accessibilityIdentifier("end-entitlement-fix")
            }

            VStack(alignment: .leading, spacing: 6) {
                Text(report)
                    .font(.system(size: 12, design: .monospaced))
                    .foregroundStyle(.secondary)
                    // Every line whole: a longer language's last line wraps.
                    .fixedSize(horizontal: false, vertical: true)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }
            .padding(14)
            .background(Color(.secondarySystemGroupedBackground), in: .rect(cornerRadius: 16))
            .frame(maxWidth: 380)
            .padding(.top, 24)
            Button {
                UIPasteboard.general.string = report
                withAnimation { copied = true }
            } label: {
                Label(copied ? "Copied" : "Copy report", systemImage: copied ? "checkmark" : "doc.on.doc")
                    .font(.body.weight(.semibold))
                    .frame(height: 44)
                    .padding(.horizontal, 10)
            }
            .buttonStyle(.glass)
            .padding(.top, 14)
            .onChange(of: copied) { _, now in
                if now { VoiceOver.announce(String(localized: "Report copied")) }
            }

            Spacer(minLength: 24)
        }
        .padding(.horizontal, 24)
        // The words grow with the text size: taller than the screen, the column scrolls instead of cutting them.
        .scrollsWhenTall(always: true)
        .frame(maxWidth: .infinity, maxHeight: .infinity)
        .onCardHalf()
        .background(Color(.systemGroupedBackground))
    }

    private var report: String { model.runReport }

    private var words: EndWords {
        EndWords(
            model.runEnd, leastOfferedMiB: model.host.memory.minimumMiB(vCPUs: model.guest?.cores ?? 1),
            entitlements: model.host.memoryEntitlements)
    }

    private var headline: String { words.headline }

    private var advice: String { words.advice }

    /// The advice as drawn: a figure keeps its unit, and where it names the button ("See How to fix") the
    /// button's label keeps its words. Only what is drawn: the report the person copies is never changed.
    private var shownAdvice: String {
        let named = words.fix == nil
            ? advice : EntitlementNotice.keepingTogether(label: EntitlementNotice.buttonLabel, in: advice)
        return named.keepingTogether
    }
}

/// What the failure screen says of an end, in the person's language. A start
/// that ended before the runtime ran the guest (`RunEnd.startFailure`) says it
/// could not start, whatever the cause: it was no guest that stopped. A memory
/// the device would not give is named as the cause: nothing ran, and a smaller
/// size starts. Where no smaller size is offered (`leastOfferedMiB`, the
/// bottom of the memory ruler) the advice is the plain one, for lowering the
/// memory cannot be done. Where this installation was signed without a
/// capability its memory needs (`entitlements`), the refusal is the
/// installation's: the title is the Home card's, the text says to install
/// again, and `fix` is the card's notice, whose button the screen offers.
struct EndWords: Equatable {
    let headline: String
    let advice: String
    let fix: EntitlementNotice?

    init(_ end: RunEnd, leastOfferedMiB: Int, entitlements: MemoryEntitlements = .notApplicable) {
        let again = String(localized: "To start it again, close Andarium in the App Switcher and open it again.")
        if let memoryRefusedMiB = end.memoryRefusedMiB {
            let canLower = end.canLowerMemory(leastOfferedMiB: leastOfferedMiB)
            if let notice = EntitlementNotice.explaining(end, entitlements: entitlements) {
                headline = notice.title
                advice = notice.refusalText(refusedMiB: memoryRefusedMiB, canLowerMemory: canLower)
                fix = notice
                return
            }
            headline = String(localized: "The virtual machine could not start")
            advice = canLower
                ? String(
                    localized: "This device couldn’t give it \(Formats.size(mib: memoryRefusedMiB)) of memory. Close Andarium in the App Switcher and reopen it, then lower the memory with Edit under Virtual machine."
                )
                : again
        } else if end.startFailure != nil {
            // The cause is in the report below; the way out is the screen's own.
            headline = String(localized: "The virtual machine could not start")
            advice = again
        } else {
            headline = end.stoppedByUser
                ? String(localized: "You stopped the virtual machine")
                : String(localized: "The virtual machine stopped unexpectedly")
            advice = again
        }
        fix = nil
    }
}

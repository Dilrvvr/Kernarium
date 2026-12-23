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
            if words.howToFix {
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
            entitlements: model.host.memoryEntitlements, installation: model.host.installation,
            deviceName: model.host.name)
    }

    private var headline: String { words.headline }

    private var advice: String { words.advice }

    /// The advice as drawn: a figure keeps its unit, and where it names the button ("See How to fix") the
    /// button's label keeps its words. Only what is drawn: the report the person copies is never changed.
    private var shownAdvice: String {
        let named =
            words.howToFix
            ? EntitlementNotice.keepingTogether(label: EntitlementNotice.buttonLabel, in: advice) : advice
        return named.keepingTogether
    }
}

/// What the failure screen says of an end, in the person's language: the words
/// of its card (`EndCard`), and whether it offers the notes on sideloading
/// ("How to fix"). The report under them names the cause in its own words.
struct EndWords: Equatable {
    let headline: String
    let advice: String
    /// The screen offers "How to fix".
    let howToFix: Bool

    init(
        _ end: RunEnd, leastOfferedMiB: Int, entitlements: MemoryEntitlements = .notApplicable,
        installation: Installation = .standalone, deviceName: String = "iPhone"
    ) {
        let card = EndCard(
            end, leastOfferedMiB: leastOfferedMiB, entitlements: entitlements, installation: installation)
        howToFix = card.offersHowToFix(installation: installation)
        let again = String(localized: "To start it again, close Andarium in the App Switcher and open it again.")
        let couldNotStart = String(localized: "The virtual machine could not start")
        switch card {
        case .missingCapability(let notice, let refusedMiB, let canLower):
            headline = notice.title
            advice = notice.refusalText(
                refusedMiB: refusedMiB, canLowerMemory: canLower, installation: installation)
        case .noMemoryRoom:
            headline = couldNotStart
            advice = String(
                localized:
                    "This device couldn’t make enough memory room for the virtual machine. Closing other apps or installing Andarium again with its memory capabilities may help. Your virtual machine is erased if you delete Andarium first."
            )
        case .memoryRefused(let refusedMiB):
            headline = couldNotStart
            advice = String(
                localized:
                    "This device couldn’t give it \(Formats.size(mib: refusedMiB)) of memory. Close Andarium in the App Switcher and reopen it, then lower the memory with Edit under Virtual machine."
            )
        case .memoryRefusedAtMinimum:
            headline = couldNotStart
            advice = String(
                localized:
                    "This device couldn’t give it enough memory. Closing other apps, or reopening Andarium and choosing fewer processors or turning off Camera, may help."
            )
        case .damagedApp:
            headline = couldNotStart
            advice = String(
                localized:
                    "This copy of Andarium couldn’t load what it needs. Installing Andarium again may help. Your virtual machine is erased if you delete Andarium first."
            )
        case .unpreparedFiles:
            headline = couldNotStart
            advice = String(
                localized:
                    "Its files couldn’t be prepared. Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
            )
        case .noSpace:
            headline = String(localized: "Not enough free space")
            advice = String(
                localized:
                    "Free up space in Settings \u{203A} General \u{203A} \(deviceName) Storage, then close Andarium in the App Switcher and open it again."
            )
        case .cameraMemory:
            headline = couldNotStart
            advice = String(
                localized:
                    "Camera and the virtual machine need more graphics memory than this device allows. Close Andarium in the App Switcher, reopen it and turn off Camera in Capabilities or lower memory with Edit under Virtual machine."
            )
        case .outOfMemory:
            headline = couldNotStart
            advice = String(
                localized:
                    "This device ran out of memory while starting. Close other apps, then close Andarium in the App Switcher and open it again."
            )
        case .setupFailed:
            headline = couldNotStart
            advice = String(
                localized:
                    "Android couldn’t get ready to start. Close Andarium in the App Switcher and open it again.")
        case .unsupportedSetup:
            headline = couldNotStart
            advice = String(
                localized:
                    "This version of Andarium can’t run the virtual machine with its current setup. Update Andarium, or install it again. Your virtual machine is erased if you delete Andarium first."
            )
        case .screenNotReady:
            headline = couldNotStart
            advice = String(
                localized: "The screen wasn’t ready in time. Close Andarium in the App Switcher and open it again.")
        case .rootPaused:
            headline = couldNotStart
            advice = String(
                localized:
                    "Root has been paused for the next start. Close Andarium in the App Switcher and open it again to choose how to start."
            )
        case .restartLoop:
            headline = String(localized: "The virtual machine kept restarting")
            advice = String(
                localized:
                    "Close Andarium in the App Switcher and open it again. If it happens again, restore a snapshot or erase the virtual machine."
            )
        case .couldNotStart:
            headline = couldNotStart
            advice = again
        case .stoppedByUser:
            headline = String(localized: "You stopped the virtual machine")
            advice = again
        case .stoppedUnexpectedly:
            headline = String(localized: "The virtual machine stopped unexpectedly")
            advice = again
        }
    }
}

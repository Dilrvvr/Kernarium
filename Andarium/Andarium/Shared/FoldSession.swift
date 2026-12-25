// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// Andarium's own pieces over a session on a folding display: the side keys
/// and the statistics and notices, each where `SessionPlan` puts them. The
/// guest's display is the screen's layer under this (`GuestLayer`, or the
/// preview's mock guest), placed by the same plan.
///
/// A touch beside the pieces reaches the guest as it does on a phone: every
/// frame here is only a place, and only the pieces themselves take touches.
struct FoldSessionOverlay: View {
    /// VoiceOver's order, as on a phone: Android's screen (the guest's display, which has no rank and so reads at
    /// zero), then the keys, then the statistics and the cards.
    private enum Reading {
        static let keys = -0.5
        static let statistics = -0.75
        static let pieces = -1.0
    }

    @Environment(AppModel.self) private var model
    /// The direction text reads in. The pieces are placed by the plan's
    /// frames, which are the screen's own (`physicalSides()`); the text in
    /// them keeps this.
    @Environment(\.layoutDirection) private var readingDirection
    let plan: SessionPlan
    let mode: StartMode
    /// Whether the guest's screen is on, for Power's light.
    let lit: Bool
    let actions: SideKeyActions
    /// The side keys start on the left edge (the preview's preset).
    var keysLeading = false

    private var memoryMiB: Int { model.guest?.memoryMiB ?? Limits.defaultMemoryRangeMiB.lowerBound }

    var body: some View {
        @Bindable var model = model
        GeometryReader { geo in
            let origin = geo.frame(in: .global).origin
            ZStack(alignment: .topLeading) {
                switch plan.keys {
                case .edge:
                    SideKeysOverlay(
                        mode: mode, lit: lit, open: $model.session.sideKeysOpen, leading: keysLeading,
                        clearance: plan.keysClearance,
                        // The screen's top and bottom, in the keys' frame.
                        column: (origin.y - plan.keysFrame.minY)...(origin.y + geo.size.height - plan.keysFrame.minY),
                        priority: Reading.keys,
                        tip: SideKeysTip(offersInstall: model.capabilities.offersApkInstall(in: mode)), actions: actions
                    )
                    .readingDirection(readingDirection)
                    // The keys keep to the plan's frame for them: the session's
                    // safe area, whatever the guest takes, but on the cover
                    // under Whole screen, from the start of a run, the display's
                    // own edge (`SessionPlan.keysFrame`).
                    .frame(width: plan.keysFrame.width, height: plan.keysFrame.height)
                    .offset(x: plan.keysFrame.minX - origin.x, y: plan.keysFrame.minY - origin.y)
                    .transition(.opacity)
                    hud
                        .readingDirection(readingDirection)
                        .frame(width: plan.hud.width, height: plan.hud.height, alignment: .top)
                        .offset(x: plan.hud.minX - origin.x, y: plan.hud.minY - origin.y)
                case .rail(let rail):
                    // The statistics are in the strip; the notices hang from
                    // the guest's top.
                    SessionNoticesOverlay()
                        // A container, so that the cards' reading ranks order them among themselves and not against
                        // the strip and the keys (`TurnedSlot`).
                        .accessibilityElement(children: .contain)
                        .accessibilitySortPriority(Reading.pieces)
                        .readingDirection(readingDirection)
                        .frame(width: plan.hud.width, height: plan.hud.height, alignment: .top)
                        .offset(x: plan.hud.minX - origin.x, y: plan.hud.minY - origin.y)
                    VStack(spacing: 0) {
                        if model.session.showStats {
                            RailStats(memoryMiB: memoryMiB, recovery: mode == .recovery)
                                .readingDirection(readingDirection)
                                .transition(.opacity)
                                .accessibilitySortPriority(Reading.statistics)
                        }
                        Spacer(minLength: 8)
                        KeyRail(mode: mode, lit: lit, actions: actions)
                            .accessibilitySortPriority(Reading.keys)
                    }
                    .padding(.bottom, 10)
                    .frame(width: rail.width, height: rail.height)
                    .offset(x: rail.minX - origin.x, y: rail.minY - origin.y)
                    .transition(.opacity)
                case .deck(let deck):
                    VStack(spacing: 0) {
                        hud
                            .readingDirection(readingDirection)
                        Spacer(minLength: 12)
                        KeyDeck(mode: mode, lit: lit, actions: actions)
                            .accessibilitySortPriority(Reading.keys)
                            .padding(.horizontal, 28)
                            .padding(.bottom, 22)
                    }
                    .frame(width: deck.width, height: deck.height)
                    .offset(x: deck.minX - origin.x, y: deck.minY - origin.y)
                    .transition(.opacity)
                }
            }
            .frame(width: geo.size.width, height: geo.size.height, alignment: .topLeading)
            // The plan's frames are the screen's own, so the pieces are placed
            // from its left; each piece above sets its text's direction again.
            .physicalSides()
        }
        .ignoresSafeArea()
        .animation(.snappy, value: plan)
        // Only keys on an edge name one to the way back to VoiceOver
        // (`ScreenReaderWords.wayBack`); the column and the deck, which take
        // their place, name none. The form is the plan's, whether or not the
        // keys' own view came and went with it: the side they chose is theirs
        // (`SessionState.keysSide`) and stays through a change that returns.
        .onChange(of: plan.keys, initial: true) { _, keys in
            model.session.keysOnAnEdge = keys == .edge
        }
    }

    /// The statistics capsule and the notices below it, from the top of
    /// `plan.hud`.
    private var hud: some View {
        ZStack(alignment: .top) {
            if model.session.showStats {
                StatsOverlay(memoryMiB: memoryMiB, recovery: mode == .recovery)
                    .transition(.move(edge: .top).combined(with: .opacity))
                    .padding(.top, StatsPlacement.top)
                    .allowsHitTesting(false)
                    .turnedSlot(.capsule)
            }
            SessionNoticesOverlay()
        }
        // A container: the capsule's and the cards' reading ranks order them among themselves, the statistics first,
        // and the container takes its own place after the keys.
        .accessibilityElement(children: .contain)
        .accessibilitySortPriority(Reading.pieces)
    }
}

/// The statistics in the cover's strip: the capsule's figures stacked in a
/// narrow column, under the camera and above the keys.
struct RailStats: View {
    @Environment(AppModel.self) private var model
    let memoryMiB: Int
    var recovery = false

    var body: some View {
        let readout = model.session.readout
        VStack(alignment: .leading, spacing: 7) {
            VStack(alignment: .leading, spacing: 2) {
                metric("CPU", readout.cpuText, jit: model.runOnJit)
                Sparkline(values: readout.history)
                    .frame(width: 52, height: 12)
            }
            meter("RAM", readout.memoryUsedText, share: readout.memoryFraction(of: memoryMiB))
            meter("VRAM", readout.vramUsedText, share: readout.vramFraction)
            if !recovery {
                metric("FPS", readout.fpsNumber)
            }
        }
        .padding(.vertical, 10)
        .frame(width: 70)
        .glassEffect(.regular, in: .rect(cornerRadius: 18))
        .environment(\.colorScheme, .dark)
        .allowsHitTesting(false)
        .accessibilityElement(children: .ignore)
        .accessibilityLabel(readout.spoken(memoryMiB: memoryMiB, recovery: recovery, jit: model.runOnJit))
        .onAppear { model.statistics(.pill, visible: true) }
        .onDisappear { model.statistics(.pill, visible: false) }
    }

    /// The titles are plain strings: the capsule says CPU, RAM, VRAM and FPS
    /// in every language. `jit` puts the engine's bolt after the title, in the
    /// title's own row, which the strip's column has room for.
    private func metric(_ title: String, _ value: String, jit: Bool? = nil) -> some View {
        VStack(alignment: .leading, spacing: 0) {
            HStack(spacing: 3) {
                Text(title)
                    .font(.system(size: 9, weight: .semibold))
                    .foregroundStyle(.secondary)
                    .textCase(.uppercase)
                #if !NO_JIT
                if let jit { JitBolt(jit: jit) }
                #endif
            }
            Text(value)
                .font(.system(size: 13, weight: .semibold, design: .rounded))
                .monospacedDigit()
                .lineLimit(1)
                .minimumScaleFactor(0.8)
        }
        .frame(width: 52, alignment: .leading)
    }

    private func meter(_ title: String, _ value: String, share: Double?) -> some View {
        VStack(alignment: .leading, spacing: 3) {
            metric(title, value)
            ShareBar(share: share)
                .frame(width: 52, height: 3)
        }
    }
}

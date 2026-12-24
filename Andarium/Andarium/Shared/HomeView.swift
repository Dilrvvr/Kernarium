// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The only screen before a run: the guest's storage, processors and memory,
/// its options and Start. Without a guest it offers to set one up.
struct HomeView: View {
    @Environment(AppModel.self) private var model
    @Environment(\.accessibilityReduceMotion) private var reduceMotion
    @Environment(\.layoutDirection) private var layoutDirection
    /// The notes zoom out of the ribbon and back into it.
    @Namespace private var whatsNewZoom
    let hints: ScreenHints

    var body: some View {
        @Bindable var model = model
        NavigationStack {
            GeometryReader { geo in
                let arrangement = HomeArrangement(size: geo.size)
                let wide = arrangement != .narrow
                Group {
                    if model.guest != nil, let fold = model.fold,
                        let pages = HomePages(fold, frame: geo.frame(in: .global))
                    {
                        pagesLayout(pages)
                    } else if model.guest != nil {
                        ScrollViewReader { proxy in
                            ScrollView {
                                switch arrangement {
                                case .wide: wideLayout
                                case .tall: tallLayout
                                case .narrow: narrowLayout
                                }
                            }
                            .onAppear {
                                scrollOnAppear(proxy)
                            }
                        }
                        .readAfterStart()
                        .safeAreaBar(edge: .bottom) { startBar(wide: wide) }
                    } else {
                        WelcomeView()
                    }
                }
            }
            // Home has no field of its own, so a keyboard that a sheet or an
            // alert brings up (docked or floating) neither shortens the space
            // the arrangement is chosen from nor lifts Start.
            .ignoresSafeArea(.keyboard)
            .background(Color(.systemGroupedBackground))
            // The control under the JIT status comes and goes with the wait:
            // the rows below it slide instead of jumping.
            .animation(reduceMotion ? nil : .default, value: model.jitTurnOnOffered)
            .navigationTitle("Andarium")
            .toolbar {
                ToolbarItem(placement: .topBarTrailing) {
                    #if FEEDBACK_MAIL
                    HomeToolbarMenu()
                    #else
                    HomeInfoButton()
                    #endif
                }
            }
            // Looks for a newer version of Andarium a few seconds after Home
            // shows; a start cancels it, and it never stands before Start.
            .task { await model.readAppUpdateWhenHomeShows() }
        }
        .sheet(item: $model.sheet) { kind in
            // On a Mac, SwiftUI reads a sheet's presentation preferences
            // before the sheet inherits this view's environment, so every
            // sheet is handed the model it reads.
            Group {
                switch kind {
                case .create: NewGuestSheet()
                case .resize: ResizeSheet()
                case .system: SystemSheet()
                case .display: PresentedDisplaySheet(model: model)
                case .info: InfoSheet(page: hints.infoPage)
                case .snapshots: SnapshotsSheet()
                case .profiles: ProfilesSheet()
                case .whatsNew:
                    WhatsNewSheet(opening: model.whatsNew)
                        .modifier(ZoomFrom(id: Self.ribbonID, namespace: whatsNewZoom, enabled: !reduceMotion))
                case .appUpdate:
                    if let notice = model.appUpdate {
                        UpdateDetailSheet(notice: notice) { StackMark(lit: true, width: 62) }
                    }
                }
            }
            .environment(model)
            .homeSheetPlacement(kind, model)
        }
        #if FEEDBACK_MAIL
        .sendFeedbackSheet(model)
        #endif
        .microphoneAccessAlert()
        .locationAccessAlert()
        .cameraAccessAlert()
        .localNetworkAccessAlert()
        .rootWarningAlert()
        .rootSafeStartAlert()
        .faceIDQuestions()
        .clipboardSetupSheet()
        .virtualMachineAlerts()
        .alert("Erase virtual machine?", isPresented: $model.confirmingErase) {
            Button("Erase virtual machine", role: .destructive) { model.erase() }
            Button("Cancel", role: .cancel) {}
        } message: {
            Text(SnapshotWords.eraseMessage(snapshots: model.snapshots.count).keepingTogether)
        }
        .alert(
            incompleteStorageWords?.title ?? "",
            isPresented: Binding(get: { model.incompleteStorage != nil }, set: { if !$0 { model.incompleteStorage = nil } }),
            presenting: model.incompleteStorage
        ) { pending in
            // UI owed: a plain alert with the draft words (KeyStoreWords) until
            // the key store's own screens exist.
            ForEach(pending.refusal.actions, id: \.self) { action in
                switch action {
                case .repair: Button(KeyStoreWords.repairButton) { model.repairIncompleteStorage(pending) }
                case .erase: Button(KeyStoreWords.eraseButton, role: .destructive) { model.eraseIncompleteStorage() }
                case .tryAgain: Button(KeyStoreWords.tryAgainButton) { model.retrySetUp(pending) }
                case .notNow: Button(KeyStoreWords.notNowButton, role: .cancel) {}
                }
            }
        } message: { pending in
            Text(KeyStoreWords.words(for: pending.refusal).body)
        }
        .alert(StartSpaceWords.title, isPresented: $model.startBlocked) {
            // Snapshots hold space: where there are some, managing them is the way to more.
            if !model.snapshots.isEmpty {
                Button(SnapshotWords.manageAccessibility) {
                    model.sheet = model.machines == nil ? .snapshots : .profiles
                }
            }
            Button("OK", role: .cancel) {}
        } message: {
            Text(
                SnapshotWords.lowSpaceText(
                    hasSnapshots: !model.snapshots.isEmpty,
                    startReserve: Formats.size(bytes: model.startBlockedNeededBytes), device: model.host.name
                ).keepingTogether)
        }
        .alert(StorageSizeWords.largest(gib: model.largestStorageGiB), isPresented: $model.largestStorageSizeShowing) {
            Button("OK", role: .cancel) {}
        }
    }

    /// The words of the alert that follows a refused Set Up (draft).
    private var incompleteStorageWords: (title: String, body: String)? {
        model.incompleteStorage.map { KeyStoreWords.words(for: $0.refusal) }
    }

    // MARK: Layouts

    /// The inner display of a folding iPhone while it is bent at the fold: one
    /// page of Home on each side of it, each scrolling on its own, and Start at
    /// the foot of the first. Upright, the virtual machine and Start on the
    /// leading page and what it may use on the trailing one; turned, the
    /// virtual machine and Start above the fold and the rest below it. Flat,
    /// Home is laid out as on an iPad: `HomePages` is nil.
    @ViewBuilder
    private func pagesLayout(_ pages: HomePages) -> some View {
        let first = ScrollView {
            VStack(spacing: 22) {
                notices
                SystemSection()
                if pages.upright { developmentSections }
            }
            .padding(.horizontal, pages.upright ? 20 : 28)
            .padding(.top, 8)
            .padding(.bottom, 20)
        }
        .readAfterStart()
        .safeAreaBar(edge: .bottom) { startBar(wide: false) }
        let second = ScrollViewReader { proxy in
            ScrollView {
                VStack(spacing: 22) {
                    if pages.upright {
                        guestSections
                    } else {
                        developmentSections
                        guestSections
                    }
                    EraseCard()
                        .id("erase")
                }
                .padding(.horizontal, pages.upright ? 20 : 28)
                .padding(.top, pages.upright ? 8 : 20)
                .padding(.bottom, 20)
            }
            .onAppear {
                scrollOnAppear(proxy)
            }
        }
        .readAfterStart()
        if pages.upright {
            // The fold is the display's own: the left page is `pages.first` wide in every language. A language
            // that reads right to left puts the page read first on the right, so the pages swap places.
            let reversed = layoutDirection == .rightToLeft
            HStack(spacing: 0) {
                if reversed {
                    second.readingDirection(layoutDirection).frame(width: pages.first)
                } else {
                    first.frame(width: pages.first)
                }
                Color.clear.frame(width: pages.gap)
                if reversed {
                    first.readingDirection(layoutDirection).frame(width: pages.second)
                } else {
                    second.frame(width: pages.second)
                }
            }
            .physicalSides()
        } else {
            VStack(spacing: 0) {
                first.frame(height: pages.first)
                Color.clear.frame(height: pages.gap)
                second.frame(height: pages.second)
            }
        }
    }

    /// What Home scrolls to as it shows: the JIT row after a Stop at the boot
    /// screen's question, else the screen's own hint (a preview's).
    private func scrollOnAppear(_ proxy: ScrollViewProxy) {
        if model.jitRowFocusPending {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
                proxy.scrollTo("performance", anchor: .center)
            }
        } else if let target = hints.scrollTarget {
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.3) {
                proxy.scrollTo(target, anchor: .bottom)
            }
        }
    }

    private var narrowLayout: some View {
        VStack(spacing: 22) {
            notices
            SystemSection()
            developmentSections
            guestSections
            EraseCard()
                .id("erase")
        }
        .padding(.horizontal, 16)
        .padding(.top, 4)
        .padding(.bottom, 20)
    }

    /// iPad in portrait or a tall window: the controls across the top, the
    /// options and the Erase card beneath.
    private var tallLayout: some View {
        VStack(spacing: 28) {
            notices
            SystemSection()
            developmentSections
            guestSections
            EraseCard()
                .id("erase")
        }
        .frame(maxWidth: 680)
        .padding(.horizontal, 28)
        .padding(.top, 12)
        .padding(.bottom, 20)
        .frame(maxWidth: .infinity)
    }

    private var wideLayout: some View {
        HStack(alignment: .top, spacing: 24) {
            VStack(spacing: 22) {
                notices
                SystemSection()
                developmentSections
            }
            .frame(maxWidth: 520)
            VStack(spacing: 22) {
                guestSections
                EraseCard()
                    .id("erase")
            }
            .frame(maxWidth: 400)
        }
        .padding(.horizontal, 28)
        .padding(.top, 8)
        .padding(.bottom, 20)
        .frame(maxWidth: .infinity)
    }

    /// Performance (JIT), right below Virtual machine, and Background
    /// (what Android does when Andarium is left) below it.
    @ViewBuilder
    private var developmentSections: some View {
        HomePerformanceSection()
        #if !NO_BACKGROUND_MODES
        BackgroundSection()
        #endif
    }

    /// Capabilities, Root and Backup: what the guest may use.
    @ViewBuilder
    private var guestSections: some View {
        CapabilitiesSection()
        SecuritySection()
        BackupSection()
    }

    @ViewBuilder
    private var notices: some View {
        @Bindable var model = model
        // The answer to the icon the person just opened comes first.
        ProfileIconCard()
        // A newer version of Andarium comes before the other notices.
        AppUpdateCard()
        // An app an icon, Shortcuts, Search or Siri asked to open waits for the
        // answer the notices below ask: the card says which, above them.
        if let pending = model.androidApps.open.pending, case let .waiting(hold, _) = pending.stage, hold != .snapshot {
            AppOpenWaitingCard(request: pending.request, hold: hold)
        }
        if !model.host.runsGuestGraphics {
            NoticeCard(
                symbol: "cpu", color: .orange,
                title: DeviceRequirement.title,
                text: DeviceRequirement.explanation(deviceName: model.host.name)
            )
        }
        // It explains the memory row of Virtual machine just below, so it
        // comes right after the chip card.
        EntitlementNoticeCard()
        if let restored = model.restoredSnapshot {
            NoticeCard(
                symbol: "clock.arrow.circlepath", color: .accentColor,
                title: SnapshotWords.restoredTitle, text: SnapshotWords.restoredText(restored),
                onClose: { withAnimation { model.restoredSnapshot = nil } }
            )
        }
        if let text = model.snapshots.unfinishedRestoreText {
            NoticeCard(
                symbol: "exclamationmark.arrow.triangle.2.circlepath", color: .orange,
                title: SnapshotWords.unfinishedTitle, text: text
            )
        }
        if model.lowSpace {
            NoticeCard(
                symbol: "externaldrive.badge.exclamationmark", color: .orange,
                title: String(localized: "\(Formats.size(bytes: model.host.freeStorageBytes)) free on this \(model.host.name)"),
                text: SnapshotWords.lowSpaceText(
                    hasSnapshots: !model.snapshots.isEmpty, startReserve: Formats.size(bytes: model.nextStartReserveBytes),
                    device: model.host.name)
            )
        }
        if let guest = model.guest, model.host.memory.isAboveSafe(guest.memoryMiB, vCPUs: guest.cores) {
            NoticeCard(
                symbol: "exclamationmark.triangle.fill", color: .orange,
                title: MemoryWarning.title,
                text: MemoryWarning.explanation(safeMiB: model.host.memory.safeMemoryMiB(vCPUs: guest.cores))
            )
        }
        if let denial = model.networkDenialShowing {
            NoticeCard(
                symbol: NetworkWords.symbol(for: denial), color: .orange,
                title: NetworkWords.title(for: denial), text: NetworkWords.text(for: denial),
                action: NoticeAction(
                    label: NetworkWords.settingsLabel, hint: NetworkWords.settingsHint,
                    identifier: "network-notice-settings", perform: { model.openSettings() }),
                closeLabel: NetworkWords.dismissLabel,
                onClose: { withAnimation { model.dismissNetworkNotice() } }
            )
            .accessibilityElement(children: .contain)
            .accessibilityIdentifier("home-network-notice")
        }
        switch model.plan {
        case .update(_, let release) where model.updateNoticeIsShown:
            // A restored older snapshot says itself that the next start updates it.
            NoticeCard(
                symbol: "arrow.down.circle.fill", color: .accentColor,
                title: String(localized: "System image updated"),
                text: String(localized: "Updated to \(ReleaseLabel.revision(of: release)). The next start takes a little longer to finish it.")
            )
            // A guest that boots Magisk is told once to take a snapshot first.
            if model.rootUpdateNoticeIsShown(to: release) {
                NoticeCard(
                    symbol: RootRow.symbol, color: .orange,
                    title: RootWords.updateTitle, text: RootWords.updateText,
                    action: NoticeAction(
                        label: RootWords.takeSnapshot, identifier: "root-update-take-snapshot",
                        perform: { model.takeSnapshotBeforeRootedUpdate() }),
                    onClose: { withAnimation { model.closeRootUpdateNotice(for: release) } }
                )
                .accessibilityIdentifier("home-root-update-notice")
            }
        case .unfinishedUpdate(_, let canRetry, let canRestore):
            UnfinishedUpdateCard(canRetry: canRetry, canRestore: canRestore)
        case .blocked(let reason):
            NoticeCard(
                symbol: "exclamationmark.triangle.fill", color: .orange,
                title: reason.title,
                text: model.snapshots.blockedText(reason)
            )
        case .firstStart, .normal, .update:
            EmptyView()
        }
        if let notice = model.notice {
            switch notice {
            case .closedInBackground:
                NoticeCard(
                    symbol: "moon.zzz.fill", color: .secondary,
                    title: String(localized: "iOS closed Andarium"),
                    text: String(localized: "The virtual machine was shut down in the background."),
                    onClose: { withAnimation { model.notice = nil } }
                )
            case .sessionEnded(let ended):
                let asking = model.offersSendFeedback ? ended.textAskingForFeedback : nil
                NoticeCard(
                    symbol: "exclamationmark.triangle.fill", color: .orange,
                    title: ended.title, text: asking ?? ended.text,
                    action: asking.map { _ in
                        NoticeAction(
                            label: String(localized: "Send feedback", table: "Feedback"),
                            identifier: "home-crash-send-feedback",
                            perform: { model.openSendFeedback() })
                    },
                    onClose: { withAnimation { model.notice = nil } }
                )
            }
        }
        RootNoticeCard()
    }

    // MARK: Start

    private static let ribbonID = "whats-new-ribbon"

    /// The main action always starts Android normally. After an update with
    /// notes, the ribbon rides above it: Start keeps its place at the foot of
    /// the screen, and the bar grows upwards.
    private func startBar(wide: Bool) -> some View {
        VStack(spacing: 10) {
            if model.whatsNew.showsRibbon {
                WhatsNewRibbon(
                    entries: model.whatsNew.pendingEntries,
                    open: { model.sheet = .whatsNew },
                    close: { withAnimation(.snappy) { model.whatsNew.putAway() } }
                )
                .matchedTransitionSource(id: Self.ribbonID, in: whatsNewZoom)
                .transition(
                    reduceMotion ? .opacity : .move(edge: .bottom).combined(with: .opacity)
                )
                // VoiceOver reads it after the content, as it did before Start came first.
                .accessibilityElement(children: .contain)
                .accessibilitySortPriority(-2)
            }
            StartButton()
            if model.carriesNoSystem {
                NoSystemNote()
                    .accessibilityIdentifier("home-start-blocked")
            }
        }
        .frame(maxWidth: wide ? 520 : .infinity)
        .padding(.horizontal, 16)
        .padding(.top, 14)
        .padding(.bottom, 6)
        .frame(maxWidth: .infinity)
        .background {
            // Content fades out under the button instead of showing through,
            // and is gone by the ribbon's top, whose words read on glass.
            let ribbon = model.whatsNew.showsRibbon
            LinearGradient(
                stops: [
                    .init(color: Color(.systemGroupedBackground).opacity(0), location: 0),
                    .init(color: Color(.systemGroupedBackground).opacity(0.92), location: ribbon ? 0.12 : 0.45),
                    .init(color: Color(.systemGroupedBackground), location: ribbon ? 0.22 : 1),
                    .init(color: Color(.systemGroupedBackground), location: 1),
                ],
                startPoint: .top, endPoint: .bottom
            )
            .ignoresSafeArea(edges: .bottom)
            .allowsHitTesting(false)
        }
    }
}

private extension View {
    /// VoiceOver reads this part of Home after Start, which follows the title in its order: the
    /// button stays at the foot of the screen, and a person who opens Home reaches it first.
    func readAfterStart() -> some View {
        accessibilityElement(children: .contain).accessibilitySortPriority(-1)
    }
}

/// The main action starts Android normally.
struct StartButton: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Button {
            model.start(.normal)
        } label: {
            Label(title, systemImage: "play.fill")
                .frame(maxWidth: .infinity)
                .frame(height: 52)
                .contentShape(Capsule())
        }
        .buttonStyle(.plain)
        .font(.body.weight(.semibold))
        .foregroundStyle(.white)
        .background(Capsule().fill(Color.accentColor))
        .glassEffect(.regular.tint(Color.accentColor).interactive(), in: .capsule)
        .opacity(blocked ? 0.4 : 1)
        .disabled(blocked)
        .accessibilityIdentifier("home-start")
        #if !NO_JIT
        // Home's call to StikDebug is waiting for a debugger: Start comes back
        // when it ends, and the JIT row says where the wait stands.
        .accessibilityHint(model.jitCoordinator.startWaitsForStikDebug ? JitStatusLook.waitingHint : "")
        #endif
    }

    private var blocked: Bool {
        !model.plan.allowsStart || !model.host.runsGuestGraphics || model.carriesNoSystem
            || model.jitCoordinator.startWaitsForStikDebug
    }

    private var title: String {
        guard model.guest != nil, model.plan.allowsStart else { return String(localized: "Start") }
        switch model.bootKind(.normal) {
        case .firstStart: return String(localized: "Start and set up")
        case .upgrade: return String(localized: "Update and start")
        default: return String(localized: "Start")
        }
    }
}

/// Home's Info button, the toolbar's trailing item.
struct HomeInfoButton: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Button {
            model.sheet = .info
        } label: {
            Label("Info", systemImage: "info")
        }
    }
}

/// The rounded square that marks every row: a white glyph on the accent. The
/// glyph is an SF Symbol, or an image of the asset catalog that is already
/// white (it is shown as it is) or a template image (drawn white).
struct IconTile: View {
    private enum Glyph {
        case symbol(String)
        case asset(String)
    }

    private let glyph: Glyph
    private let glyphSize: CGFloat
    let color: Color

    init(symbol: String, color: Color = .accentColor) {
        glyph = .symbol(symbol)
        glyphSize = 16
        self.color = color
    }

    /// `glyphSize` is the side of the square the image is fitted in.
    init(asset: String, glyphSize: CGFloat = 16, color: Color = .accentColor) {
        glyph = .asset(asset)
        self.glyphSize = glyphSize
        self.color = color
    }

    var body: some View {
        glyphView
            .frame(width: 30, height: 30)
            .background(color.gradient, in: .rect(cornerRadius: 8, style: .continuous))
            // It marks a row whose words say it all.
            .accessibilityHidden(true)
    }

    @ViewBuilder private var glyphView: some View {
        switch glyph {
        case .symbol(let name):
            Image(systemName: name)
                .font(.system(size: 14, weight: .semibold))
                .foregroundStyle(.white)
        case .asset(let name):
            Image(name)
                .resizable()
                .scaledToFit()
                .frame(width: glyphSize, height: glyphSize)
                .foregroundStyle(.white)
        }
    }
}

/// Why Start and Set up virtual machine are off in a copy that carries no system: the alert at launch says it once,
/// this stays.
private struct NoSystemNote: View {
    var body: some View {
        Text(
            "Install Andarium again to set up a virtual machine. Any existing virtual machine is erased if you delete Andarium first."
        )
        .font(.footnote)
        .foregroundStyle(.secondary)
        .multilineTextAlignment(.center)
        .fixedSize(horizontal: false, vertical: true)
    }
}

/// First launch: there is no guest yet.
struct WelcomeView: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        // While the device is bent a half can be shorter than the column: it
        // scrolls only then, unless there are profiles or a notice card. With
        // those the column can be taller than the smallest iPhone, more so in
        // a language with longer words, so it scrolls there too, and keeps its
        // place while it fits.
        column
            .scrollsWhenTall(
                always: model.machines != nil || model.entitlementNoticeShowing != nil || !model.host.runsGuestGraphics
                    || model.carriesNoSystem
            )
            .frame(maxWidth: .infinity, maxHeight: .infinity)
            .onCardHalf(.welcome)
    }

    private var column: some View {
        VStack(spacing: 0) {
            Spacer(minLength: 20)
            StackMark(lit: false, width: 150)
                .padding(.bottom, 34)
            Text("No virtual machine yet")
                .font(.title2.weight(.bold))
                .accessibilityAddTraits(.isHeader)
            if !model.host.runsGuestGraphics {
                NoticeCard(
                    symbol: "cpu", color: .orange,
                    title: DeviceRequirement.title,
                    text: DeviceRequirement.explanation(deviceName: model.host.name)
                )
                .frame(maxWidth: 400)
                .padding(.top, 20)
            }
            if model.entitlementNoticeShowing != nil {
                EntitlementNoticeCard()
                    .frame(maxWidth: 400)
                    .padding(.top, 20)
            }
            // A profile with no virtual machine yet can be asked for another's app.
            if model.machines?.elsewhere != nil {
                ProfileIconCard()
                    .frame(maxWidth: 400)
                    .padding(.top, 20)
            }
            Button {
                model.sheet = .create
            } label: {
                Text("Set up virtual machine")
                    .font(.body.weight(.semibold))
                    .frame(width: 220, height: 50)
            }
            .buttonStyle(.glassProminent)
            .disabled(!model.host.runsGuestGraphics || model.carriesNoSystem)
            .padding(.top, 28)
            if model.carriesNoSystem {
                NoSystemNote()
                    .frame(maxWidth: 400)
                    .padding(.top, 12)
                    .accessibilityIdentifier("welcome-setup-blocked")
            }
            // A first start can be of another profile: the way to the others.
            ProfileLaunchCapsule()
                .frame(maxWidth: 400)
                .padding(.top, 28)
            Spacer(minLength: 20)
            Label("\(Formats.size(bytes: model.host.freeStorageBytes)) free on this \(model.host.name)", systemImage: "internaldrive")
                .font(.footnote)
                .foregroundStyle(model.canCreate ? Color.secondary : Color.orange)
                .padding(.bottom, 12)
        }
        .padding(.horizontal, 24)
    }
}

/// A button under a card's message: the way to what the message asks.
struct NoticeAction {
    let label: String
    var hint: String?
    var identifier: String?
    /// The button does nothing now, and says so as Start does.
    var disabled = false
    let perform: () -> Void
}

/// A dismissible message above the controls.
struct NoticeCard: View {
    private func actionButton(_ action: NoticeAction) -> some View {
        Button(action.label, action: action.perform)
            .buttonStyle(.glass)
            .controlSize(.small)
            .accessibilityHint(action.hint ?? "")
            .accessibilityIdentifier(action.identifier ?? "")
            .opacity(action.disabled ? 0.4 : 1)
            .disabled(action.disabled)
    }

    let symbol: String
    let color: Color
    let title: String
    let text: String
    var action: NoticeAction?
    /// A second button beside the first (`RootNoticeCard`).
    var secondAction: NoticeAction?
    /// A third one, for the paused card that offers a safe start.
    var thirdAction: NoticeAction?
    /// What VoiceOver says for the close button.
    var closeLabel = String(localized: "Dismiss")
    var onClose: (() -> Void)?

    var body: some View {
        HStack(alignment: .top, spacing: 12) {
            Image(systemName: symbol)
                .font(.title3)
                .foregroundStyle(color)
                .frame(width: 28)
                .accessibilityHidden(true)
            VStack(alignment: .leading, spacing: 2) {
                // A short place (the cover of a folding phone) never cuts the title short.
                Text(title.keepingTogether).font(.subheadline.weight(.semibold))
                    .fixedSize(horizontal: false, vertical: true)
                Text(text.keepingTogether)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                if let action, let secondAction, let thirdAction {
                    // Three buttons share a line while all fit, and stack otherwise.
                    ViewThatFits(in: .horizontal) {
                        HStack(spacing: 8) {
                            actionButton(action); actionButton(secondAction); actionButton(thirdAction)
                        }
                        VStack(alignment: .leading, spacing: 8) {
                            actionButton(action); actionButton(secondAction); actionButton(thirdAction)
                        }
                    }
                    .padding(.top, 8)
                } else if let action, let secondAction {
                    // Two buttons share a line while both fit, and stack otherwise.
                    ViewThatFits(in: .horizontal) {
                        HStack(spacing: 8) { actionButton(action); actionButton(secondAction) }
                        VStack(alignment: .leading, spacing: 8) { actionButton(action); actionButton(secondAction) }
                    }
                    .padding(.top, 8)
                } else if let action {
                    actionButton(action)
                        .padding(.top, 8)
                }
            }
            // The title and its words are read as one.
            .accessibilityElement(children: .combine)
            Spacer(minLength: 0)
            if let onClose {
                Button(action: onClose) {
                    Image(systemName: "xmark")
                        .font(.footnote.weight(.semibold))
                        .foregroundStyle(.secondary)
                        // A 44-point target, drawn as the 28-point mark.
                        .frame(width: 44, height: 44)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.plain)
                .padding(-8)
                .accessibilityLabel(closeLabel)
            }
        }
        .padding(14)
        .glassEffect(.regular, in: .rect(cornerRadius: 22))
        .accessibilityElement(children: .contain)
    }
}

/// An update that did not reach its end. Start tries it again; the one
/// button, Restore, puts the data back to what the update started from.
struct UnfinishedUpdateCard: View {
    @Environment(AppModel.self) private var model
    let canRetry: Bool
    let canRestore: Bool

    var body: some View {
        VStack(alignment: .leading, spacing: 12) {
            HStack(alignment: .top, spacing: 12) {
                Image(systemName: "exclamationmark.arrow.triangle.2.circlepath")
                    .font(.title3)
                    .foregroundStyle(Color.orange)
                    .frame(width: 28)
                    .accessibilityHidden(true)
                VStack(alignment: .leading, spacing: 2) {
                    Text("System image update didn’t finish").font(.subheadline.weight(.semibold))
                    Text(text)
                        .font(.footnote)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                    if safeStartOffered {
                        Text(RootWords.unfinishedSafe)
                            .font(.footnote)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                    }
                }
                .accessibilityElement(children: .combine)
            }
            if safeStartOffered || canRestore {
                // Two buttons share a line while both fit, and stack otherwise.
                ViewThatFits(in: .horizontal) {
                    HStack(spacing: 8) { safeStartButton; restoreButton }
                    VStack(alignment: .leading, spacing: 8) { safeStartButton; restoreButton }
                }
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(14)
        .glassEffect(.regular, in: .rect(cornerRadius: 22))
    }

    /// "Start in safe mode" rides on this card only when no Root card is up
    /// (which carries it) and the update can be tried again.
    private var safeStartOffered: Bool {
        canRetry && model.rootSafeStartOffered && model.rootAttention == nil
    }

    @ViewBuilder private var safeStartButton: some View {
        if safeStartOffered {
            Button(RootWords.safeStart) { model.askSafeStart() }
                .buttonStyle(.glass)
                .controlSize(.regular)
                .accessibilityIdentifier("home-update-safe-start")
        }
    }

    @ViewBuilder private var restoreButton: some View {
        if canRestore {
            Button("Restore") { Task { await model.restoreUpdate() } }
                .buttonStyle(.glass)
                .controlSize(.regular)
                .accessibilityIdentifier("home-update-restore")
        }
    }

    private var text: String {
        switch (canRetry, canRestore) {
        case (true, true):
            String(localized: "Restore puts back your data from before the update.")
        case (true, false):
            String(localized: "Update and start tries again, or erase the virtual machine to start over.")
        case (false, true):
            String(localized: "This app version can’t finish it. Restore puts back your data from before the update, or erase the virtual machine to start over.")
        case (false, false):
            String(localized: "No data from before the update is left to restore. Erase the virtual machine to start over.")
        }
    }
}

/// Erasing the guest: the one row, in a card of its own after the sections,
/// with no heading and the spacing the other cards have.
struct EraseCard: View {
    @Environment(AppModel.self) private var model

    var body: some View {
        Button {
            model.confirmingErase = true
        } label: {
            HStack(spacing: 12) {
                IconTile(symbol: "trash.fill", color: .red)
                Text("Erase virtual machine…")
                    .foregroundStyle(.red)
                Spacer()
                if let guest = model.guest {
                    Text(Formats.size(bytes: guest.usedBytes))
                        .foregroundStyle(.secondary)
                }
            }
            .padding(.horizontal, 16)
            .frame(minHeight: 54)
            .contentShape(Rectangle())
        }
        .buttonStyle(.plain)
        // A copy with no usable system cannot delete the guest's files (`AppModel.erase`).
        .disabled(model.carriesNoSystem)
        .glassEffect(.regular.interactive(), in: .rect(cornerRadius: 26))
    }
}

/// A zoom from the view marked with `id`, or the system's own presentation
/// where Reduce Motion is on.
struct ZoomFrom: ViewModifier {
    let id: String
    let namespace: Namespace.ID
    let enabled: Bool

    func body(content: Content) -> some View {
        if enabled {
            content.navigationTransition(.zoom(sourceID: id, in: namespace))
        } else {
            content
        }
    }
}

private extension View {
    /// Where a sheet of Home's stands on the folding phone. Display gives
    /// itself the whole height while VoiceOver runs, so it places itself
    /// (`PresentedDisplaySheet`): a placement out here would override that one.
    @ViewBuilder
    func homeSheetPlacement(_ kind: SheetKind, _ model: AppModel) -> some View {
        if kind == .display {
            self
        } else {
            foldSheet(model)
        }
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import SwiftUI

/// The key bar's place in the model: while VoiceOver runs, the bar replaces the side keys,
/// and Android's screen gives way to it (`KeyBar`, `KeyBarRun`).
extension AppModel {
    /// VoiceOver's state is read at a root that sees it change (`RootView`); the bar
    /// follows it. A stop is seen as well as a start, so that a run VoiceOver ran in
    /// keeps the bar's space even if VoiceOver ends before the root looks at the phase.
    func followVoiceOver() {
        let now = voiceOverRunning()
        let was = voiceOverIsOn
        let wasShown = keyBarShown
        if now != was { voiceOverIsOn = now }
        session.keyBarRun.note(phase: phase, voiceOver: was || now)
        syncKeyBarShowing()
        settleKeyBarNavigation()
        if was, !now {
            endRunSentenceHold()
            displayCovered()
        }
        // The bar appears in a run that is under way: Android shrinks and the side keys go, so
        // the person is told once what the run's keys are now, as a run's own start sentence is told:
        // at high priority, so that VoiceOver's speech of the element its focus lands on as the screen
        // changes does not cut it off, and with the same hold on what would cut it itself. An alert
        // that is up has VoiceOver's focus and is being read, so the sentence follows its answer.
        if keyBarShown, !wasShown, let words = RootView.spoken(phase, keyBar: true) {
            if alert != nil {
                session.keyBarSentenceWaiting = words
            } else {
                holdForRunSentence(words)
            }
        }
    }

    /// The alerts are answered: the sentence that waited for them is told, if the bar is still up.
    func alertsAnswered() {
        guard let words = session.keyBarSentenceWaiting else { return }
        session.keyBarSentenceWaiting = nil
        guard keyBarShown, voiceOverRunning() else { return }
        holdForRunSentence(words)
    }

    /// The way back's words follow the bar (`SessionState.keyBarShowing`).
    func syncKeyBarShowing() {
        if session.keyBarShowing != keyBarShown { session.keyBarShowing = keyBarShown }
    }

    /// The run's phase changed: the bar's space is kept from the run's start on, and
    /// let go as the run ends.
    func followRunForKeyBar() {
        session.keyBarRun.note(phase: phase, voiceOver: voiceOverIsOn)
        syncKeyBarShowing()
        settleKeyBarNavigation()
        if case .running = phase { return }
        keyBarRunEnded()
    }

    /// What the run holds for the bar goes with the run: the Volume channel's queue, and the
    /// navigation exchange under way. The session record that holds them is made anew at the
    /// next run, so this is where they are ended.
    func keyBarRunEnded() {
        displayCovered()
        session.keyBarVolume?.end()
        session.keyBarVolume = nil
        session.keyBarNavigationTask?.cancel()
        session.keyBarNavigationTask = nil
    }

    /// Nothing else has VoiceOver's focus to give as Settings goes: the bar is there and VoiceOver runs, and no
    /// card, alert, sheet, busy screen, pause for space or sentence of the run is on or being spoken.
    private var settingsKeyMayTakeFocus: Bool {
        let reader = session.reader
        return keyBarShown && voiceOverRunning() && reader.card == nil && !reader.runStartAnnouncing && busy == nil
            && sheet == nil && spacePause == nil && alert == nil && !sessionSettingsOpen
    }

    /// Settings, which the bar's Settings key opened, starts to go, however it closes. Left alone VoiceOver's
    /// focus goes to Android's screen, the first element, and with Android's screen reader on that is the
    /// direct-touch element, so the person lands in Android's touch area. From here the display does not take
    /// the focus, and the bar asks for it once the sheet is gone (`KeyBarFocusReturn`).
    func settingsClosing() {
        session.reader.focusReturn.closing(canAsk: settingsKeyMayTakeFocus)
        endKeyBarAskTimerIfOver()
    }

    /// Settings' sheet is gone: the bar is asked to take VoiceOver's focus to its Settings key, through its
    /// focus state (`SideKeysBar` follows `KeyBarFocusReturn.asking`), and the request is given its time.
    func settingsDismissed() {
        guard session.reader.focusReturn.closed(canAsk: settingsKeyMayTakeFocus) == .ask else { return }
        startKeyBarAskTimer()
    }

    /// Settings' row opens a page on Android's screen and the sheet goes with it, in either order: VoiceOver's
    /// focus is for the page, which the display takes as it does where Settings had not closed, and the bar
    /// does not ask for the Settings key (`KeyBarFocusReturn.openingOnDisplay`).
    func settingsOpensPageOnDisplay() {
        session.reader.focusReturn.openingOnDisplay()
        endKeyBarAskTimerIfOver()
    }

    /// Something covers Android's screen, VoiceOver went off, or the run ended: nothing takes VoiceOver's
    /// focus to the Settings key, and the display takes it as it does where Settings had not closed.
    func displayCovered() {
        session.reader.focusReturn.ended()
        endKeyBarAskTimerIfOver()
    }

    /// VoiceOver's own notice of where its focus landed (`UIAccessibility.elementFocusedNotification`, from
    /// the bar): the display is where the system's focus goes as the sheet goes, and any other landing is
    /// the person's, the Settings key's included. The system also posts the notice with no element, as VoiceOver
    /// lets go of the one it had and a few milliseconds before the notice of the next landing; that is no
    /// landing and ends no request.
    func voiceOverLanded(on element: Any?) {
        let current = session
        current.keyBarFocusOnVolume = KeyBarFocus.isVolumeKey(element)
        guard element != nil else { return }
        current.reader.focusReturn.landed(KeyBarFocus.isDisplay(element) ? .display : .elsewhere)
        endKeyBarAskTimerIfOver()
    }

    /// The request is given `keyBarAskLimit` from its ask, however VoiceOver answers: it then ends as a landing
    /// would end it, and the bar's focus state no longer names the key.
    private func startKeyBarAskTimer() {
        let current = session
        current.keyBarAskTimer?.cancel()
        let limit = keyBarAskLimit
        let sleep = keyBarAskSleep
        current.keyBarAskTimer = Task { @MainActor [weak current] in
            do { try await sleep(limit) } catch { return }
            guard !Task.isCancelled, let current else { return }
            current.keyBarAskTimer = nil
            current.reader.focusReturn.expired()
        }
    }

    /// A request that is over, by a landing, a cover or another close, has no time left to run.
    private func endKeyBarAskTimerIfOver() {
        let current = session
        guard !current.reader.focusReturn.asking else { return }
        current.keyBarAskTimer?.cancel()
        current.keyBarAskTimer = nil
    }

    /// The guest's shell, as the key bar's keys use it.
    var keyBarShell: (any GuestShell)? { driver?.guestShell ?? guestShellStandIn }

    /// The run's Volume channel, made as the bar first needs it. Its words are spoken by
    /// VoiceOver itself as the key's value changes; what it adds is said here.
    func keyBarVolumeChannel() -> KeyBarVolume? {
        if let channel = session.keyBarVolume { return channel }
        guard let shell = keyBarShell else { return nil }
        let channel = KeyBarVolume { command, limit in try await shell.run(command, limit: limit).text }
        channel.report = { [weak self] event in
            guard let self else { return }
            switch event {
            case .changed(let level):
                // Queued: it follows what VoiceOver says of the key it landed on, which it would cut off.
                // A level read as VoiceOver landed on Volume is said only while the focus is still there:
                // on another key it would be said of that key.
                if session.keyBarFocusOnVolume, let fraction = level.fraction {
                    announcer(KeyBarWords.volumeValue(fraction), true, false)
                }
            case .unanswered:
                announcer(KeyBarWords.volumeUnanswered, false, true)
            }
        }
        session.keyBarVolume = channel
        return channel
    }

    // MARK: Android's navigation

    /// How many times the exchange that Android did not answer is tried.
    static let keyBarNavigationAttempts = 4

    /// Gesture navigation for the bar, once for each virtual machine (`KeyBarNavigation`): one
    /// exchange that Android decides from its own settings, so that a reply that is lost, or a
    /// guest that is a moment from taking commands, is met by asking again (a few tries now,
    /// and again at the next turn of VoiceOver or of the phase if they fail). Nothing is
    /// stored here and nothing is ever taken back.
    func settleKeyBarNavigation() {
        guard keyBarApplies,
            session.keyBarRun.needsNavigation(phase: phase, voiceOver: voiceOverIsOn)
        else { return }
        session.keyBarNavigationTask = Task { [weak self] in
            for attempt in 0..<Self.keyBarNavigationAttempts {
                guard !Task.isCancelled, let self, case .running = self.phase else { return }
                let shell = self.keyBarShell
                let answer = try? await shell?.run(KeyBarNavigation.command, limit: .seconds(5)).text
                if let answer, KeyBarNavigation.isSettled(answer) { return }
                if attempt + 1 < Self.keyBarNavigationAttempts {
                    try? await Task.sleep(for: self.keyBarNavigationRetry)
                }
            }
            // No answer after the tries: the next turn of VoiceOver or of the phase asks again.
            if !Task.isCancelled { self?.session.keyBarRun.navigationNotSettled() }
        }
    }

    /// The bar is in this scene's layout: on every display but one that folds, whose plan
    /// places Andarium's own pieces (`SessionPlan`).
    var keyBarApplies: Bool { fold == nil }

    /// Android gives up the bar's room: while VoiceOver runs, in the run it has run in,
    /// and on Home while it runs there, so that Home states the size the run will have.
    var keyBarGivesRoom: Bool {
        keyBarApplies && session.keyBarRun.givesRoom(phase: phase, voiceOver: voiceOverIsOn)
    }

    /// The bar replaces the side keys on the session's screen.
    var keyBarShown: Bool {
        guard case .running = phase else { return false }
        return keyBarGivesRoom
    }

    /// The display is an iPad's, whose keys are taller.
    var keyBarPad: Bool {
        screen.map { $0.device == .pad } ?? (UIDevice.current.userInterfaceIdiom == .pad)
    }

    /// `size`, a display's safe area, less what the bar takes of its height.
    func sizeLessKeyBar(_ size: CGSize) -> CGSize {
        guard keyBarGivesRoom else { return size }
        return CGSize(width: size.width, height: max(0, size.height - KeyBar.room(pad: keyBarPad)))
    }

    /// Android's Overview. Android takes Meta+Tab only from an alphabetic keyboard,
    /// which the key device is not, so the app-switch key goes through the guest's shell.
    func pressOverview() {
        guard let shell = keyBarShell else { return }
        Task { _ = try? await shell.run("input keyevent KEYCODE_APP_SWITCH", limit: .seconds(3)) }
    }
}

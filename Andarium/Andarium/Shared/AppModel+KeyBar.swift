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
        if was, !now { endRunSentenceHold() }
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
        session.keyBarVolume?.end()
        session.keyBarVolume = nil
        session.keyBarNavigationTask?.cancel()
        session.keyBarNavigationTask = nil
    }

    /// Settings, which the bar's Settings key opened, is gone, however it closed: VoiceOver's focus goes
    /// back to that key. Left alone it goes to Android's screen, the first element, and with Android's
    /// screen reader on that is the direct-touch element, so the person lands in Android's touch area;
    /// so the display does not take the focus either (`displayMayTakeFocus`). Nothing is asked where
    /// something else covers Android's screen and has the focus to give.
    func returnFocusToSettingsKey() {
        let reader = session.reader
        reader.focusKeptOnKeyBar = false
        guard keyBarShown, voiceOverRunning(), reader.card == nil, !reader.runStartAnnouncing, busy == nil,
            sheet == nil, spacePause == nil, alert == nil
        else { return }
        reader.focusKeptOnKeyBar = true
        askForSettingsKeyFocus(retry: true)
    }

    /// Something covers Android's screen: the display takes VoiceOver's focus as that is gone, as it does
    /// where Settings had not closed over the key bar.
    func displayCovered() {
        session.reader.focusKeptOnKeyBar = false
    }

    /// Asks the bar for VoiceOver's focus on its Settings key, and, once, asks again if the system has put
    /// it on another element meanwhile (it hands a sheet's presenter its own focus as the sheet goes).
    private func askForSettingsKeyFocus(retry: Bool) {
        let current = session
        current.keyBarSettingsFocusRequests += 1
        guard retry else { return }
        Task { @MainActor [weak self, weak current] in
            try? await Task.sleep(for: self?.settingsFocusCheck ?? .zero)
            guard let self, let current, current === session, current.reader.focusKeptOnKeyBar, keyBarShown,
                voiceOverRunning(), let focused = voiceOverFocusedElement(), !KeyBarFocus.isSettingsKey(focused)
            else { return }
            askForSettingsKeyFocus(retry: false)
        }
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
                if let fraction = level.fraction {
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

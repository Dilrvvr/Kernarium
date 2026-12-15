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
        if now != was { voiceOverIsOn = now }
        session.keyBarRun.note(phase: phase, voiceOver: was || now)
        syncKeyBarShowing()
        settleKeyBarNavigation()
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
    /// navigation step under way. The session record that holds them is made anew at the next
    /// run, so this is where they are ended.
    func keyBarRunEnded() {
        session.keyBarVolume?.end()
        session.keyBarVolume = nil
        session.keyBarNavigationTask?.cancel()
        session.keyBarNavigationTask = nil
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
                if let fraction = level.fraction {
                    announcer(KeyBarWords.volumeValue(fraction), false, false)
                }
            case .unanswered:
                announcer(KeyBarWords.volumeUnanswered, false, true)
            }
        }
        session.keyBarVolume = channel
        return channel
    }

    // MARK: Android's navigation

    /// How many times a step that Android did not answer is tried.
    static let keyBarNavigationAttempts = 4

    /// Gesture navigation for the bar, and the person's choice back (`KeyBarNavigation`). What
    /// Android had is stored on the guest before anything changes there. The steps of one run go
    /// one after the other; a step that Android did not answer is tried again a few times, as
    /// the guest may be a moment from taking commands, and changes nothing until it succeeds.
    func settleKeyBarNavigation() {
        guard keyBarApplies else { return }
        let step = session.keyBarRun.navigationStep(phase: phase, voiceOver: voiceOverIsOn)
        guard step != .none else { return }
        let earlier = session.keyBarNavigationTask
        session.keyBarNavigationTask = Task { [weak self] in
            await earlier?.value
            for attempt in 0..<Self.keyBarNavigationAttempts {
                guard !Task.isCancelled, let self, case .running = self.phase,
                    let control = self.keyBarNavigationControl
                else { return }
                let outcome = step == .choose ? await control.enter() : await control.restore()
                if outcome != .failed { return }
                if attempt + 1 < Self.keyBarNavigationAttempts { try? await Task.sleep(for: keyBarNavigationRetry) }
            }
        }
    }

    /// The navigation control over the guest's shell and the guest's record.
    private var keyBarNavigationControl: KeyBarNavigationControl? {
        guard let shell = keyBarShell else { return nil }
        return KeyBarNavigationControl(
            shell: { command, limit in try await shell.run(command, limit: limit).text },
            load: { [weak self] in self?.guest?.keyBarNavigation },
            store: { [weak self] record in
                guard let self, self.guest != nil else { return false }
                self.guest?.keyBarNavigation = record
                // Android changes only once the record is on disk. A preview has no disk.
                return self.driver == nil || self.persistNow()
            })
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

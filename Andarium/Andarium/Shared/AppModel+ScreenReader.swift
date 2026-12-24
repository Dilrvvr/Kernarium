// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation
import UIKit

/// A mock guest's screen reader, for the preview, which has no runtime behind
/// its screens. The application has none.
@MainActor
protocol ScreenReaderStandIn: AnyObject {
    /// The mock holds the adb channel, as a file transfer does.
    var holdsChannel: Bool { get }
    func read() async -> ScreenReaderState?
    func change(_ on: Bool, services: [String], from state: ScreenReaderState) async throws -> ScreenReaderState
}

/// Android's screen reader in the session (`ScreenReaderSession`): TalkBack, or
/// another one the person turned on in Android, which Android reports
/// (`ScreenReaderState.isOn`). Every read and change binds to the session it
/// began in and does nothing to a later one; a read that a change overtook is
/// dropped; and nothing turns the screen reader on but the person's own
/// action: the switch in Settings or Turn On on the card.
extension AppModel {
    /// Whether the session offers the screen reader: a normal run, whose
    /// Android the runtime's adb channel reaches. Recovery runs no Android.
    var offersScreenReader: Bool {
        guard capabilities.screenReader, case .running(.normal) = phase else { return false }
        return true
    }

    /// A file transfer or another task holds the adb channel: a read or a
    /// change would only wait for it.
    var screenReaderChannelBusy: Bool {
        busy != nil || fileBrowser?.running == true || screenReaderStandIn?.holdsChannel == true
    }

    /// What the guest remembers of its screen reader.
    var screenReaderChoices: ScreenReaderChoices { guest?.screenReader ?? ScreenReaderChoices() }

    /// The reader a turn-on starts: the one the guest has on record, unless it
    /// did not bind when it was last turned on in this session; then TalkBack,
    /// where the system has it, and the record stays.
    private var screenReaderToTurnOn: [String] {
        session.reader.recordedMissed ? [] : screenReaderChoices.lastReaders
    }

    /// The question the card asks: about what Turn On will start, the reader
    /// the guest last used where it has one, else TalkBack.
    var screenReaderCardTitle: String {
        ScreenReaderWords.askTitle(offeringOwnReader: !screenReaderToTurnOn.isEmpty)
    }

    /// What Settings shows under the switch.
    var screenReaderRow: ScreenReaderRow {
        session.reader.row(channelBusy: screenReaderChannelBusy, choices: screenReaderChoices)
    }

    var screenReaderCanChange: Bool {
        offersScreenReader && spacePause == nil
            && session.reader.canChange(channelBusy: screenReaderChannelBusy, choices: screenReaderChoices)
    }

    /// VoiceOver's action that switches Android's screen reader, on Android's
    /// screen and on the Settings key: which way, and its name; nil where the
    /// switch would not take, and without VoiceOver, so that Switch Control
    /// lists none.
    var screenReaderAction: (turningOn: Bool, name: String)? {
        guard voiceOverIsOn, screenReaderCanChange else { return nil }
        let on = !session.reader.isOn
        return (on, ScreenReaderWords.actionName(turningOn: on))
    }

    /// That action: the switch in Settings, pressed from where the person is,
    /// which says that the change is under way as the line under the switch
    /// shows it.
    func switchScreenReaderFromAction(_ on: Bool) {
        let words = on ? ScreenReaderWords.turningOn : ScreenReaderWords.turningOff
        guard session.reader.changing == nil else {
            if session.reader.changing == on { announce(words) }
            return
        }
        setScreenReader(on, saying: words)
    }

    // MARK: Reading

    /// Reads Android's state, so the switch and the display show what Android's
    /// own settings last did. Settings asks while it is open and a loop asks
    /// while VoiceOver runs.
    func refreshScreenReader() async {
        // A guest paused for space is not asked: a connection waits for it.
        guard offersScreenReader, spacePause == nil, !screenReaderChannelBusy else { return }
        let current = session
        let reader = current.reader
        guard reader.changing == nil else { return }
        let ticket = reader.beginRead()
        let previous = reader.state
        let answer: ScreenReaderState?
        if let driver {
            answer = await driver.readScreenReader()
        } else {
            answer = await screenReaderStandIn?.read()
        }
        guard session === current, offersScreenReader else { return }
        if reader.apply(read: answer, ticket) {
            updateOutputMix()
            if let answer { rememberScreenReader(answer, previous: previous) }
            evaluateScreenReaderCard()
        }
    }

    /// What the guest learns of its screen reader from what Android says: the
    /// reader in use, to turn on again, TalkBack in use alone as the end of
    /// that, and the services that are no reader
    /// (`ScreenReaderChoices.noticing`). `previous` is the reading before this
    /// one, where there was one.
    private func rememberScreenReader(_ state: ScreenReaderState, previous: ScreenReaderState? = nil) {
        guard let choices = guest?.screenReader else { return }
        let reader = session.reader
        var noticed = choices.noticing(state, previous: previous)
        if reader.recordedMissed {
            // The reader that did not bind is not forgotten for the TalkBack
            // that was turned on in its place; it is told again once it runs by
            // itself.
            if noticed.lastReaders.isEmpty { noticed.lastReaders = choices.lastReaders }
            if state.otherReaderIsOn, !state.talkBackIsOn,
                choices.lastReaders.contains(where: state.enabledServices.contains)
            {
                reader.recordedMissed = false
            }
        }
        if noticed != choices { guest?.screenReader = noticed }
    }

    /// A read for `current`, begun as the session's own operation: it does not
    /// reach a session that came after.
    private func refreshScreenReaderSoon(in current: SessionState) {
        current.reader.run { [weak self] in
            guard let self, session === current, !Task.isCancelled else { return }
            await refreshScreenReader()
        }
    }

    /// Reads again while VoiceOver runs, so the display follows a change made
    /// in Android within a few seconds. One loop per session; it ends with
    /// VoiceOver, with the session or with the run.
    func startScreenReaderWatch() {
        let current = session
        let reader = current.reader
        reader.stop()
        guard voiceOverRunning(), offersScreenReader else { return }
        reader.watcher = Task { [weak self] in
            while !Task.isCancelled {
                guard let self, session === current, voiceOverRunning(), offersScreenReader else { return }
                await refreshScreenReader()
                try? await Task.sleep(for: screenReaderWatchInterval)
            }
        }
    }

    /// VoiceOver turned on or off.
    func voiceOverStatusChanged() {
        if voiceOverRunning() {
            startScreenReaderWatch()
        } else {
            session.reader.stop()
            session.reader.dropCard()
            // Nothing is being spoken: a change that waits, for its words or
            // out the hand-over, goes on.
            session.reader.endWait?()
        }
        updateOutputMix()
    }

    /// Whether the guest's playback is to mix with other audio has been
    /// decided again (`AudioOutputMix`); the runtime is told when it changed.
    /// Every change of its inputs calls this, the hand-over's before
    /// Android's reader is turned on.
    func updateOutputMix() {
        guard let driver else { return }
        let reader = session.reader
        let mix = AudioOutputMix(
            voiceOver: voiceOverRunning(), reader: reader.isOn, handingOver: reader.handingOver,
            mediaPlays: driver.androidMediaPlays)
        guard mix != toldOutputMix, toldOutputMix != nil || mix == .on else { return }
        toldOutputMix = mix
        driver.setAudioOutputMix(mix)
    }

    /// The first thing a run does about the screen reader: nothing without
    /// VoiceOver (Settings reads it when it opens), a loop of reads with it.
    func screenReaderBootFinished() {
        if voiceOverObserver == nil {
            voiceOverObserver = NotificationCenter.default.addObserver(
                forName: UIAccessibility.voiceOverStatusDidChangeNotification, object: nil, queue: .main
            ) { [weak self] _ in
                MainActor.assumeIsolated { self?.voiceOverStatusChanged() }
            }
        }
        startScreenReaderWatch()
    }

    // MARK: Changing

    /// Turns the screen reader on or off, and VoiceOver says how it ended. On
    /// turns on the other screen reader the guest last used, or TalkBack where
    /// it had none or where that reader did not bind in this session (the
    /// record stays); off turns off the one in use, and a second one that was
    /// on beside it (TalkBack and another reader, say), one change after the
    /// other. The list the services join or leave is read in the same command
    /// that writes it. A reader whose package is gone is forgotten: from the
    /// switch TalkBack is turned on instead; from the card (`fromCard`),
    /// which offered that reader, nothing is, and the card asks about TalkBack.
    ///
    /// VoiceOver and Android's reader do not speak at once: what VoiceOver has
    /// to say, `words` and the news that the reader is on, comes before the
    /// change (`speakBeforeChange`), and that it is off after the reader's own
    /// last words. A turn-on that VoiceOver was told of makes the display the
    /// touch area (`ScreenReaderSession.handingOver`) and waits `handOverWait`
    /// more; VoiceOver turned off ends that wait, and the display takes
    /// touches again at once.
    func setScreenReader(_ on: Bool, fromCard: Bool = false, saying words: String? = nil) {
        guard offersScreenReader, spacePause == nil, !screenReaderChannelBusy else { return }
        let current = session
        let reader = current.reader
        // Turning off needs a reader on, turning on TalkBack in the image.
        guard let state = reader.state, state.isInstalled || (!on && state.isOn) else {
            refreshScreenReaderSoon(in: current)
            return
        }
        let choices = screenReaderChoices
        // A screen reader that is on and cannot be told from the other
        // services is turned off in Android's own page.
        guard state.isOn != on,
            !(state.isOn && state.readerIsUnknown(recorded: choices.lastReaders, notReaders: choices.notReaders))
        else { return }
        let talkBack = [state.installedService ?? ScreenReader.services[0]]
        // The services the change is about: the ones to turn on, or the other
        // screen reader to turn off beside TalkBack.
        var services = talkBack
        // The reader this turn-on starts: the recorded one, or TalkBack where
        // it missed (`screenReaderToTurnOn`).
        let record = screenReaderToTurnOn
        if on {
            if !record.isEmpty { services = record }
        } else {
            let inUse = state.readerInUse(recorded: choices.lastReaders, notReaders: choices.notReaders)
            if !inUse.isEmpty { services = inUse }
        }
        guard reader.beginChange(turningOn: on) else { return }
        let driver = driver
        let standIn = screenReaderStandIn
        // The operation belongs to this session: it asks nothing of Android
        // once the session ended, and the session's end cancels it where it
        // waits for Android.
        reader.run { [weak self] in
            guard let self, session === current, !Task.isCancelled else { return }
            let told = await speakBeforeChange(turningOn: on, words, in: reader)
            guard session === current, !Task.isCancelled else { return }
            // VoiceOver lands on the direct-touch area and iOS says how to use
            // it, and reports no end of that: the display is the area first,
            // so that Android's reader does not speak over it.
            if on, told != .nothing, voiceOverRunning() {
                reader.beginHandOver()
                updateOutputMix()
                await waitOutHandOver(in: reader)
                guard session === current, !Task.isCancelled else { return }
                // VoiceOver was turned off: the person was told that Android's
                // reader is on, so it is turned on, with no card left.
                if !voiceOverRunning() {
                    reader.dropCard()
                    reader.endHandOver()
                    updateOutputMix()
                }
            }
            // What the press was checked for may have changed while VoiceOver spoke.
            if let reason = reasonNotToChangeScreenReader {
                failScreenReader(reader, turningOn: on, reason: reason)
                return
            }
            do {
                var removed = services
                var after: ScreenReaderState
                do {
                    after = try await writeScreenReader(on, services, from: state, driver: driver, standIn: standIn)
                } catch ScreenReaderRefusal.notInstalled {
                    guard session === current, !Task.isCancelled else { return }
                    guest?.screenReader.lastReaders = []
                    if fromCard {
                        // Nothing was turned on: the card goes on, asking about
                        // TalkBack now.
                        reader.finishChange(state)
                        reader.restoreHandOverCard()
                        updateOutputMix()
                        announce(screenReaderCardTitle)
                        return
                    }
                    removed = talkBack
                    after = try await writeScreenReader(on, talkBack, from: state, driver: driver, standIn: standIn)
                }
                // Another reader that was on beside the one taken out is
                // taken out too, so that the switch ends off. One that is not
                // on record is told from one reading, which a service that has
                // just lost TalkBack's company may still show exploring by
                // touch: it is read again first, and nothing is recorded of a
                // guess.
                var steps = 1
                while !on, steps < 3, after.isOn, after.isConsistent {
                    guard session === current, !Task.isCancelled else { return }
                    let known = screenReaderChoices
                    var next = after.readerInUse(recorded: known.lastReaders, notReaders: known.notReaders)
                    if !next.isEmpty, !next.allSatisfy(known.lastReaders.contains) {
                        guard let fresh = await readScreenReader(driver: driver, standIn: standIn) else { break }
                        guard session === current, !Task.isCancelled else { return }
                        after = fresh
                        next = fresh.readerInUse(recorded: known.lastReaders, notReaders: known.notReaders)
                    }
                    guard !next.isEmpty, next.allSatisfy({ !removed.contains($0) }) else { break }
                    after = try await writeScreenReader(on, next, from: after, driver: driver, standIn: standIn)
                    removed += next
                    steps += 1
                }
                guard session === current, !Task.isCancelled else { return }
                // A reader that is on and cannot be told from the other
                // services is left to Android's own page; what this change
                // took out is gone.
                let leftOn =
                    !on && after.isOn && !after.talkBackIsOn
                    && removed.allSatisfy { !after.enabledServices.contains($0) }
                // Android shows what was asked, its list and its switch in
                // agreement; the command ended well otherwise too, and a
                // half-made change is not one.
                guard (after.isOn == on || leftOn), after.isConsistent else {
                    reader.finishChange(after)
                    updateOutputMix()
                    // The reader on record did not bind: the next turn-on is
                    // TalkBack's, so that a person who cannot see is not left
                    // asking for it.
                    let missed = on && !record.isEmpty && removed == record && !after.isOn
                    if missed { reader.recordedMissed = true }
                    // The failure says the reader did not start, and that Try
                    // Again turns on TalkBack, where Android has booted (before
                    // that it is the virtual machine that is not ready) and
                    // still has TalkBack.
                    let didntStart = missed && after.bootCompleted && after.isInstalled
                    failScreenReader(
                        reader, turningOn: on,
                        reason: didntStart ? ScreenReaderWords.didntStart : ScreenReaderWords.notReady)
                    return
                }
                // Before the display becomes a direct-touch element, where VoiceOver lands.
                if on, told == .heard { reader.keepDisplayQuiet(for: handOverQuiet) }
                reader.finishChange(after)
                updateOutputMix()
                // What a turn-on made is the reader in use, or TalkBack; a turn-off
                // leaves nothing to learn that a later reading would not.
                if on { rememberScreenReader(after) }
                if on {
                    // The way back is said with the news, once: before the change,
                    // or, where VoiceOver was off then, now. While the run's start
                    // sentence is spoken it is not said over it: the sentence's
                    // end reads again, and says it as at a start.
                    if told != .nothing {
                        reader.toldOn = true
                    } else if !reader.runStartAnnouncing {
                        reader.toldOn = true
                        announce(ScreenReaderWords.announcement(on: true, edge: session.keysEdge), highPriority: true)
                    }
                }
                evaluateScreenReaderCard()
                guard !on else { return }
                if voiceOverRunning() {
                    try? await Task.sleep(for: handBackPause)
                    // Another change, or Android, has made it untrue meanwhile.
                    guard session === current, !Task.isCancelled, reader.changing == nil, reader.isOn == after.isOn
                    else { return }
                }
                announce(
                    leftOn
                        ? ScreenReaderWords.turnOffInAndroid
                        : ScreenReaderWords.announcement(on: false, edge: session.keysEdge))
            } catch {
                guard session === current, !Task.isCancelled, !(error is CancellationError) else { return }
                failScreenReader(reader, turningOn: on, reason: error.localizedDescription)
                await refreshScreenReader()
            }
        }
    }

    /// Why a change that waited for VoiceOver cannot be made any more, in Settings' words; nil where it can.
    private var reasonNotToChangeScreenReader: String? {
        if screenReaderChannelBusy { return ScreenReaderWords.waitsForTransfer }
        return offersScreenReader && spacePause == nil ? nil : ScreenReaderWords.notReady
    }

    /// What VoiceOver was told before a change.
    private enum ToldBeforeChange {
        /// Nothing: VoiceOver is off, or the change has no words to go before it.
        case nothing
        /// The words were given to VoiceOver, which did not say that it spoke them to their end.
        case said
        /// The words were spoken to their end.
        case heard
    }

    /// Says what comes before a change, each to its end: `words`, then, before a turn-on, that Android's reader is on
    /// and how to come back. The reader speaks its first words a few seconds after the change, and its last ones as it
    /// goes, so VoiceOver has finished by then. The run's start sentence is not cut off: it is waited for first.
    private func speakBeforeChange(
        turningOn on: Bool, _ words: String?, in reader: ScreenReaderSession
    ) async -> ToldBeforeChange {
        guard voiceOverRunning(), on || words != nil else { return .nothing }
        if reader.runStartAnnouncing {
            for await announcing in Observations({ reader.runStartAnnouncing }) where !announcing { break }
        }
        let news = on ? ScreenReaderWords.announcement(on: true, edge: session.keysEdge) : nil
        let deadline = ContinuousClock.now + handOverBound
        var told = ToldBeforeChange.nothing
        for text in [words, news].compactMap(\.self) {
            // Turned off meanwhile, VoiceOver has not been told the rest.
            guard voiceOverRunning(), !Task.isCancelled else { return .nothing }
            told = await speakToEnd(text, by: deadline, in: reader) ? .heard : .said
        }
        return told
    }

    /// Says `text` at high priority and waits until VoiceOver reports its end, until `deadline` at most; it does not
    /// wait on once VoiceOver is turned off or the session ends. Returns whether it was spoken to its end.
    private func speakToEnd(
        _ text: String, by deadline: ContinuousClock.Instant, in reader: ScreenReaderSession
    ) async -> Bool {
        let (ends, end) = AsyncStream<Bool>.makeStream()
        reader.endWait = { end.yield(false) }
        defer { reader.endWait = nil }
        handOverAnnouncer(text) { end.yield($0) }
        let limit = Task {
            try? await Task.sleep(until: deadline, clock: .continuous)
            end.yield(false)
        }
        defer { limit.cancel() }
        for await heard in ends { return heard }
        return false
    }

    /// Waits `handOverWait`, or until VoiceOver is turned off or the session
    /// ends.
    private func waitOutHandOver(in reader: ScreenReaderSession) async {
        let (ends, end) = AsyncStream<Void>.makeStream()
        reader.endWait = { end.yield() }
        defer { reader.endWait = nil }
        let wait = handOverWait
        let limit = Task {
            try? await Task.sleep(for: wait)
            end.yield()
        }
        defer { limit.cancel() }
        for await _ in ends { return }
    }

    /// A fresh read of Android's state, through the runtime or, in the
    /// preview, the mock guest.
    private func readScreenReader(
        driver: (any RuntimeDriver)?, standIn: (any ScreenReaderStandIn)?
    ) async -> ScreenReaderState? {
        if let driver { return await driver.readScreenReader() }
        return await standIn?.read()
    }

    /// One change of the guest's list, through the runtime or, in the
    /// preview, the mock guest.
    private func writeScreenReader(
        _ on: Bool, _ services: [String], from state: ScreenReaderState,
        driver: (any RuntimeDriver)?, standIn: (any ScreenReaderStandIn)?
    ) async throws -> ScreenReaderState {
        if let driver { return try await driver.changeScreenReader(on, services: services) }
        if let standIn { return try await standIn.change(on, services: services, from: state) }
        throw AdbFailure(.io(EIO), activity: .screenReader)
    }

    private func failScreenReader(_ reader: ScreenReaderSession, turningOn on: Bool, reason: String) {
        reader.failChange(turningOn: on, reason: reason)
        updateOutputMix()
        announce(ScreenReaderWords.changeFailure(turningOn: on, reason: reason))
    }

    /// Opens Android's Accessibility page; Settings closes for it. A failure
    /// that arrives after the session ended is not the next session's.
    func openAccessibilitySettings() {
        guard offersScreenReader, spacePause == nil, let driver else { return }
        // The page is where VoiceOver goes next, not the key that opened Settings.
        settingsOpensPageOnDisplay()
        let current = session
        current.reader.run { [weak self] in
            guard let self, session === current, !Task.isCancelled else { return }
            do {
                try await driver.openAccessibilitySettings()
            } catch {
                guard session === current, !Task.isCancelled, !(error is CancellationError) else { return }
                alert = AppAlert(title: ScreenReaderWords.androidSettings, message: error.localizedDescription)
            }
        }
    }

    // MARK: The card

    /// Puts the card over Android's screen, or takes it away, as what Android
    /// last said and the person's earlier answers decide: never while a screen
    /// reader is on, TalkBack or another, nor after Don't Ask Again. Only while
    /// VoiceOver runs, and never over Settings or another card.
    func evaluateScreenReaderCard() {
        let reader = session.reader
        guard offersScreenReader, voiceOverRunning() else {
            reader.card = nil
            return
        }
        // Before Android has booted its settings say nothing of a reader.
        guard let state = reader.state, state.bootCompleted else { return }
        // The card waits for the run's start sentence: its focus would cut it.
        let canShow =
            spacePause == nil && busy == nil && sheet == nil && reader.settingsOpen == 0
            && reader.card == nil && !reader.runStartAnnouncing
        if state.isOn {
            if reader.card == .ask { reader.card = nil }
            // Android's screen reader is on and VoiceOver is not yet told, once
            // (no card; nothing to ask), after the run's start sentence, not
            // over it. Where it was on before the run began and the display is
            // about to take VoiceOver's focus, nothing is said: the display's
            // own words carry the state and the way back. The news stays where
            // something covers the display, and after the person turns the
            // screen reader on, in Settings or in Android.
            if !reader.toldOn, reader.changing == nil, !reader.runStartAnnouncing {
                reader.toldOn = true
                if !(reader.wasOnAtStart && displayMayTakeFocus) {
                    announce(ScreenReaderWords.announcement(on: true, edge: session.keysEdge), highPriority: true)
                }
            }
        } else if !state.isInstalled {
            if reader.card == .ask { reader.card = nil }
            if canShow, !reader.toldMissing { present(.unavailable, in: reader) }
        } else if canShow, !reader.declined, guest?.screenReader.cardDeclined != true, reader.changing == nil {
            present(.ask, in: reader)
        }
    }

    private func present(_ card: ScreenReaderSession.Card, in reader: ScreenReaderSession) {
        displayCovered()
        reader.card = card
        reader.cardFailure = nil
        if card == .unavailable { reader.toldMissing = true }
        // VoiceOver lands on the card's title and reads on from it: the card
        // takes the focus once it is on screen (`ScreenReaderCard`), where a
        // screen change posted now would find the display still first.
    }

    /// VoiceOver's "Power menu" on a Power key while Android's screen reader is off: Android's menu would open with
    /// nothing that reads it, so the card that offers the reader comes instead, whatever was answered to it before,
    /// and the action is used again once the reader is on. Says whether it took the menu's place; in every other case
    /// the menu opens as ever.
    func offerScreenReaderForPowerMenu() -> Bool {
        let reader = session.reader
        guard voiceOverRunning(), offersScreenReader, let state = reader.state, state.bootCompleted,
            state.isInstalled, !state.isOn
        else { return false }
        if reader.changing == true {
            announce(ScreenReaderWords.turningOn)
            return true
        }
        guard spacePause == nil, busy == nil, sheet == nil, reader.settingsOpen == 0 else { return false }
        present(.ask, in: reader)
        return true
    }

    /// Turn On on the card; the card goes when the screen reader is on, and
    /// stays, with the reason, when it did not turn on. When nothing can be
    /// asked of Android just now it says why in Settings' words, and reads
    /// again; while the change runs a press says "Turning on…".
    func turnOnScreenReaderFromCard() {
        let reader = session.reader
        // The button stays enabled while the change runs, and a press says what
        // it shows: the change is under way, and no second one starts.
        if reader.changing != nil {
            announce(ScreenReaderWords.turningOn)
            return
        }
        let reason: String?
        if screenReaderChannelBusy {
            reason = ScreenReaderWords.waitsForTransfer
        } else if reader.state == nil, reader.changing == nil {
            reason = ScreenReaderWords.couldntCheck
        } else {
            reason = nil
        }
        guard let reason else {
            setScreenReader(true, fromCard: true)
            return
        }
        reader.cardFailure = reason
        announce(ScreenReaderWords.changeFailure(turningOn: true, reason: reason))
        if reader.state == nil { refreshScreenReaderSoon(in: session) }
    }

    /// What VoiceOver hears as a run begins, in this order: the sentence that
    /// says what the run is and where the side keys are, announced at high
    /// priority (VoiceOver's own speech of the element its cursor lands on a
    /// moment after the screen change would cut a queued or default
    /// announcement off after a second); then, where Android's screen reader
    /// was off, the card that asks, or, where it was on and something covers
    /// the display, the news that it is on (`evaluateScreenReaderCard`), at
    /// high priority. Both wait for the sentence's end, or for
    /// `runStartBound` where VoiceOver reports none. VoiceOver adds speech of
    /// its own: the element it lands on after the screen change (the display,
    /// with its label alone until Android has been read), held behind the
    /// sentence, and its words again when the display becomes a direct-touch
    /// element, which carry the state and the way back where the screen
    /// reader was on at the start. The screen change's argument is no place
    /// for the sentence: VoiceOver does not speak it.
    func announceRunStart(_ phase: Phase) {
        VoiceOver.screenChanged()
        guard let words = RootView.spoken(phase, keyBar: keyBarApplies), voiceOverRunning() else { return }
        holdForRunSentence(words)
    }

    /// Says one of the run's two sentences (the run's start, and the key bar's coming up in a run under
    /// way) at high priority and holds back what would cut it: the card that asks about Android's screen
    /// reader, the news that it is on, Android's alert, and the display's focus, until the sentence's
    /// end is reported or `runStartBound` passes. Each sentence has its own hold; a later one replaces
    /// an earlier one's.
    func holdForRunSentence(_ words: String) {
        let current = session
        let reader = current.reader
        reader.runStartGeneration += 1
        let generation = reader.runStartGeneration
        reader.runStartAnnouncing = true
        // Weak, so that an announcement whose end never comes (VoiceOver turned
        // off meanwhile) does not keep an ended session alive.
        let release: @MainActor () -> Void = { [weak self, weak current, weak reader] in
            guard let self, let current, let reader, current === self.session, !reader.ended,
                reader.runStartAnnouncing, reader.runStartGeneration == generation
            else { return }
            reader.runStartAnnouncing = false
            evaluateScreenReaderCard()
        }
        runStartAnnouncer(words) { _ in release() }
        let bound = runStartBound
        Task { @MainActor in
            try? await Task.sleep(for: bound)
            release()
        }
    }

    /// The run shows Android's screen with nothing over it (Settings' sheet counts until it starts to go) and
    /// no text message bar is open, and the sentence of the run's start has been spoken: the display's
    /// direct-touch element is where VoiceOver's focus goes as it appears or as the cover goes.
    var displayUncovered: Bool {
        guard case .running = phase else { return false }
        return !session.reader.runStartAnnouncing && !guestPictureUnderModal && !session.textMessage.isOpen
    }

    /// Whether VoiceOver's focus may go to the display's direct-touch element: the display is uncovered
    /// and the focus is not being taken to the bar's Settings key (`KeyBarFocusReturn`).
    var displayMayTakeFocus: Bool { displayUncovered && !session.reader.focusKeptOnKeyBar }

    /// VoiceOver turned off: nothing is being spoken, so nothing waits for it.
    func endRunSentenceHold() {
        let reader = session.reader
        reader.runStartGeneration += 1
        if reader.runStartAnnouncing {
            reader.runStartAnnouncing = false
            evaluateScreenReaderCard()
        }
    }

    /// What VoiceOver is told of its own accord (`announcer` is a test's). At
    /// high priority it is not cut off by VoiceOver's own speech of the element
    /// its cursor lands on.
    func announce(_ text: String, queued: Bool = false, highPriority: Bool = false) {
        announcer(text, queued, highPriority)
    }

    /// Not Now on the card: no card again in this session. Don't Ask Again
    /// (`forGood`): none again in this guest, until its data is erased.
    func declineScreenReaderCard(forGood: Bool = false) {
        session.reader.declined = true
        if forGood { guest?.screenReader.cardDeclined = true }
        session.reader.card = nil
        VoiceOver.screenChanged()
    }

    /// VoiceOver's two-finger scrub on the card answers as the person would by
    /// declining: Not Now on the question, OK on the notice.
    func escapeScreenReaderCard() {
        switch session.reader.card {
        case .ask: declineScreenReaderCard()
        case .unavailable: dismissScreenReaderCard()
        case nil: break
        }
    }

    /// OK on the card that says the image has none.
    func dismissScreenReaderCard() {
        session.reader.card = nil
        VoiceOver.screenChanged()
    }

    /// While Settings is open the card does not rise over it. The reader it
    /// returns is the session's that Settings opened in, which closing gives back.
    func settingsOpened() -> ScreenReaderSession {
        let reader = session.reader
        reader.settingsOpen += 1
        displayCovered()
        return reader
    }

    func settingsClosed(_ reader: ScreenReaderSession) {
        reader.settingsOpen = max(0, reader.settingsOpen - 1)
        if reader === session.reader, reader.settingsOpen == 0 {
            evaluateScreenReaderCard()
            releaseHeldClipboardNotice()
        }
    }
}

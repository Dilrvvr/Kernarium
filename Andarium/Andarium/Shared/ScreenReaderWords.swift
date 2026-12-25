// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The words of Android's screen reader in the session's Settings, on the card
/// that asks about it and on Android's display. The control is titled "Screen
/// reader"; the card offers "TalkBack", which a person looks for by that name,
/// or the reader the guest last used, which it does not name; every
/// explanation says "Android's screen reader", whichever one is on, except the
/// one that says a screen reader did not start and names the TalkBack that Try
/// Again turns on. Each text is the one shown and the one VoiceOver speaks.
nonisolated enum ScreenReaderWords {
    // MARK: Settings

    static var section: String { String(localized: "Accessibility") }
    /// The control's title: whichever screen reader is on, TalkBack or another.
    static var title: String {
        String(localized: "Screen reader", comment: "Title of the switch in Settings that turns on and off the screen reader of the Android system: TalkBack, or another one the person installed. Not VoiceOver.")
    }
    static var androidSettings: String { String(localized: "Android\u{2019}s accessibility settings") }
    /// What the screen reader does to VoiceOver on Android's screen.
    static var footer: String {
        String(localized: "The screen reader replaces VoiceOver on Android\u{2019}s screen.", comment: "Footer under the Screen reader switch in Settings: while the switch is on, the screen reader of the Android system speaks, and VoiceOver does not, on the screen that shows Android.")
    }
    static var footerUnavailable: String { noReader }

    // MARK: The line under the switch

    static var checking: String { String(localized: "Checking\u{2026}") }
    static var couldntCheck: String { String(localized: "Couldn\u{2019}t check") }
    static var notInImage: String { String(localized: "Not in this system image") }
    static var waitsForTransfer: String { String(localized: "Available when the file transfer ends") }
    static var turningOn: String { String(localized: "Turning on\u{2026}") }
    static var turningOff: String { String(localized: "Turning off\u{2026}") }
    static var tryAgain: String { String(localized: "Try Again") }
    static var noReader: String { String(localized: "This system image has no screen reader for Android.") }
    static var notReady: String { String(localized: "The virtual machine isn\u{2019}t ready yet. Try again in a moment.") }
    /// Why a turn-on of the reader on record failed: Android has booted and the
    /// reader did not bind (`ScreenReaderSession.recordedMissed`).
    static var didntStart: String {
        String(localized: "The screen reader didn\u{2019}t start. Try Again turns on TalkBack instead.", comment: "Why Android's screen reader did not turn on, under the Screen reader switch in Settings and on the card that offers it: another screen reader than TalkBack, which the person last used, was turned on and did not start. \"Try Again\" is the button there; pressing it turns on TalkBack, the screen reader that comes with Android.")
    }
    /// Under the switch while a screen reader is on and the switch cannot say
    /// which of several services it is.
    static var turnOffInAndroid: String {
        String(localized: "Turn it off in Android\u{2019}s accessibility settings.", comment: "Line under the Screen reader switch in Settings, which is dimmed because Andarium cannot tell which of several Android services is the screen reader. \"It\" is the screen reader; the settings are Android's own page, opened by the button below.")
    }

    static func didntChange(turningOn on: Bool) -> String {
        on ? String(localized: "Didn\u{2019}t turn on") : String(localized: "Didn\u{2019}t turn off")
    }

    // MARK: VoiceOver's action

    /// The name of the action that switches Android's screen reader.
    static func actionName(turningOn on: Bool) -> String {
        on ? String(localized: "Turn on Android\u{2019}s screen reader", comment: "Name of a VoiceOver custom action, on the screen that shows Android and on the Settings key: it turns on the screen reader of the Android system, TalkBack or another one the person installed.")
            : String(localized: "Turn off Android\u{2019}s screen reader", comment: "Name of a VoiceOver custom action on the Settings key: it turns off the screen reader of the Android system, TalkBack or another one.")
    }

    // MARK: What VoiceOver says of a change

    /// What VoiceOver says when the screen reader is on (or has been found on):
    /// that it is, and how to come back to VoiceOver.
    static func announcement(on: Bool, edge: KeysEdge?) -> String {
        on ? sentences(String(localized: "Android\u{2019}s screen reader is on."), wayBack(edge))
            : String(localized: "Android\u{2019}s screen reader is off.")
    }

    /// The failure as it is said: what did not happen, then why. `bundle` holds
    /// the language's words.
    static func changeFailure(turningOn on: Bool, reason: String, in bundle: Bundle = .main) -> String {
        let title = on ? String(localized: "Android\u{2019}s screen reader didn\u{2019}t turn on.", bundle: bundle)
            : String(localized: "Android\u{2019}s screen reader didn\u{2019}t turn off.", bundle: bundle)
        return sentences(title, reason, in: bundle)
    }

    // MARK: The card

    /// The question the card asks: whether to turn on TalkBack, or the reader
    /// the guest last used, which is not named.
    static func askTitle(offeringOwnReader own: Bool) -> String {
        own ? String(localized: "Turn on your Android screen reader?", comment: "Title of the card that rises over Android's screen while VoiceOver runs and no screen reader of Android is on, when the person has used another screen reader than TalkBack in this guest. Turn On starts that one; it is not named.")
            : String(localized: "Turn on TalkBack?")
    }
    static var cantRead: String { String(localized: "VoiceOver can\u{2019}t read Android\u{2019}s screen.") }
    static var canRead: String {
        String(localized: "An Android screen reader can.", comment: "Second sentence of the card that offers a screen reader of Android, after \"VoiceOver can't read Android's screen.\": it says that a screen reader of the Android system can read it, TalkBack or another one.")
    }
    /// How to come back to VoiceOver: the side keys take VoiceOver's touches, since
    /// the display's direct-touch element leaves them out (`AppModel.touchCovers`).
    /// Where they are on an edge it is named, since a person finds them by
    /// sweeping the border.
    static func wayBack(_ edge: KeysEdge?) -> String {
        switch edge {
        case .right: String(localized: "To come back to VoiceOver, touch the side keys on the right edge.")
        case .left: String(localized: "To come back to VoiceOver, touch the side keys on the left edge.")
        case .bottom: String(localized: "To come back to VoiceOver, touch the keys at the bottom of the screen.")
        case nil: String(localized: "To come back to VoiceOver, touch the side keys.")
        }
    }
    /// Two sentences as one text, joined as the language joins sentences.
    static func sentences(_ first: String, _ second: String, in bundle: Bundle = .main) -> String {
        String(localized: "\(first) \(second)", bundle: bundle)
    }
    static var turnOn: String { String(localized: "Turn On") }
    static var notNow: String { String(localized: "Not Now") }
    static var dontAskAgain: String {
        String(localized: "Don\u{2019}t Ask Again", comment: "Button on the card that offers to turn on a screen reader of Android: the card does not come back in this guest. Beside Not Now, which only skips it for this run.")
    }
    static var ok: String { String(localized: "OK") }

    // MARK: Android's screen under VoiceOver

    static var displayLabel: String { String(localized: "Android screen") }
    static var displayHintDirect: String { String(localized: "Touches go to Android.") }
    /// While no screen reader is on: the display's action turns it on.
    static var displayHintOff: String {
        String(localized: "Use Actions to turn on Android\u{2019}s screen reader.", comment: "Spoken hint of the display that shows Android, while no screen reader of Android is on. \"Use Actions\" names VoiceOver's Actions rotor on this element, whose custom action turns the screen reader on.")
    }
    /// The same while Android's setup wizard runs.
    static var displayHintSetup: String {
        String(localized: "Setup needs the built-in screen reader. Use Actions to turn it on. You can switch to your own later.", comment: "Spoken hint of the display that shows Android, while Android's first-run setup runs and no screen reader of Android is on. The built-in screen reader is TalkBack. \"Use Actions\" names VoiceOver's Actions rotor on this element, whose custom action turns the screen reader on. Your own is another screen reader the person installs in Android.")
    }

    /// What the display says of the screen reader, from the session's state.
    @MainActor static func displayValue(_ reader: ScreenReaderSession) -> String {
        if let on = reader.changing {
            return on ? String(localized: "Turning on Android\u{2019}s screen reader\u{2026}")
                : String(localized: "Turning off Android\u{2019}s screen reader\u{2026}")
        }
        guard let state = reader.state else {
            return reader.readFailed ? String(localized: "Couldn\u{2019}t check Android\u{2019}s screen reader")
                : String(localized: "Checking Android\u{2019}s screen reader\u{2026}")
        }
        // A reader that is on is said before the image is said to have none.
        if state.isOn { return String(localized: "Android\u{2019}s screen reader on") }
        return state.isInstalled ? String(localized: "Android\u{2019}s screen reader off")
            : String(localized: "No screen reader for Android in this system image")
    }

    /// The display's hint: what touching it does now and how to come back to
    /// VoiceOver, or that an action on it turns the screen reader on, and that
    /// Android's own setup needs it. `offersAction` says whether that action
    /// is there (`AppModel.screenReaderAction`); without it there is no hint.
    @MainActor static func displayHint(_ reader: ScreenReaderSession, edge: KeysEdge?, offersAction: Bool) -> String? {
        guard let state = reader.state else { return nil }
        if state.isOn { return sentences(displayHintDirect, wayBack(edge)) }
        guard offersAction else { return nil }
        return state.bootCompleted && !state.setupComplete ? displayHintSetup : displayHintOff
    }
}

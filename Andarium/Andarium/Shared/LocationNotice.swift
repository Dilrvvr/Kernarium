// SPDX-License-Identifier: GPL-2.0-or-later

import AndariumCore
import Foundation

/// The words of the notice that Android asked for the location while the
/// virtual machine's Location is off, and of the short confirmation after Turn
/// On. They are one place so the text can change without touching the logic.
/// None says how the position is found: the notice speaks of Android and the
/// device, and of the Location switch.
enum LocationNoticeWords {
    static let offTitle = String(
        localized: "Location is off",
        comment: "Title of the notice shown over Android when it asks for the location while the Location switch is off.")
    static let offDetail = String(
        localized: "Android asked for this device\u{2019}s location.",
        comment: "Detail of the notice shown when Android asks for the location while Location is off. It has a Turn On button.")
    static let notAllowedTitle = String(
        localized: "Andarium can\u{2019}t use the location",
        comment: "Title of the notice shown when Android asks for the location and iOS does not allow Andarium to use it.")
    static let notAllowedDetail = String(
        localized: "Android asked for it. Allow Location for Andarium in Settings.",
        comment: "Detail of the notice shown when iOS does not allow Andarium the location. Settings is the iOS Settings app; Location is the name of the setting under Andarium there.")
    static let servicesOffDetail = String(
        localized: "Android asked for your location. Turn them on in Settings, under Privacy & Security.",
        comment: "Detail of the notice shown when Android asks for the location and Location Services are off on the device. Settings is the iOS Settings app; Privacy & Security is its page.")
    static let turnOn = String(localized: "Turn On")
    static let turnOnHint = String(
        localized: "Shares this device\u{2019}s location with Android now.",
        comment: "VoiceOver hint of the Turn On button of the Location-is-off notice.")
    static let notNow = String(localized: "Not now")
    static let openSettings = NetworkWords.settingsLabel
    static let openSettingsHint = NetworkWords.settingsHint
    static let onTitle = String(
        localized: "Location is on",
        comment: "Title of the short confirmation shown after the notice turned Location on.")
    static let onDetail = String(
        localized: "If the app is still searching, try again in the app.",
        comment: "Detail of the confirmation shown after Location was turned on from the notice. The app is the one in the virtual machine that asked.")

    static func title(_ cause: LocationNoticeCause) -> String {
        switch cause {
        case .off: offTitle
        case .notAllowed: notAllowedTitle
        case .servicesOff: LocationWords.servicesOff
        }
    }

    static func detail(_ cause: LocationNoticeCause) -> String {
        switch cause {
        case .off: offDetail
        case .notAllowed: notAllowedDetail
        case .servicesOff: servicesOffDetail
        }
    }

    /// What VoiceOver is told when the notice comes.
    static func announcement(_ cause: LocationNoticeCause) -> String {
        "\(title(cause)). \(detail(cause))"
    }

    static var onAnnouncement: String { "\(onTitle). \(onDetail)" }
}

extension AppModel {
    /// Why Android's request for the location would go unanswered now, with
    /// the switch as the screens show it and iOS's access.
    var locationNoticeCause: LocationNoticeCause? {
        guard guest != nil else { return nil }
        return LocationNoticeCause.standing(switchShownOn: locationShownOn, access: locationAuthorization)
    }

    /// A normal session is in front of the person: the notice cannot be seen
    /// otherwise, and does not count its time then.
    private var locationNoticeOnScreen: Bool {
        guard applicationActive, guest != nil, case .running(.normal) = phase else { return false }
        return true
    }

    /// The notice over the session, if one is up.
    var locationBanner: LocationNoticeCause? { locationNotice.banner }

    /// "Location is on" after Turn On.
    var locationConfirmationShowing: Bool { locationNotice.confirmationShowing }

    /// A run of Android begins, or Android boots again in place: the notice
    /// and its count start afresh.
    func beginLocationRun() {
        locationNoticeWake?.cancel()
        locationNoticeWake = nil
        locationNotice = LocationNoticeState()
    }

    /// The run ended: nothing shows. The count stays until the next run
    /// begins; nothing needs it gone.
    func endLocationRun() {
        locationNoticeWake?.cancel()
        locationNoticeWake = nil
        locationNotice.endRun()
    }

    /// The runtime reports the guest's location receiver powered up or down:
    /// Android, or one of its apps, wants a position, or no longer does. It
    /// is a level and nothing more: the host is not told which app asked, nor
    /// how fine a position it wants.
    func locationReceiverChanged(_ powered: Bool) {
        let before = locationNotice
        var next = before
        let now = locationNoticeClock()
        next.receiver(powered: powered, at: now)
        next.observe(cause: locationNoticeCause, onScreen: locationNoticeOnScreen, at: now)
        commitLocationNotice(from: before, to: next)
    }

    /// Looks at the state again: what the notice depends on changed (the
    /// switch, iOS's access, the phase, the application's activity), or the
    /// moment it waited for came.
    func refreshLocationNotice() {
        let before = locationNotice
        var next = before
        next.observe(cause: locationNoticeCause, onScreen: locationNoticeOnScreen, at: locationNoticeClock())
        commitLocationNotice(from: before, to: next)
    }

    /// iOS answered its question (or the person changed the access in
    /// Settings): a Turn On that waited for it is confirmed now.
    func locationNoticeAccessAnswered(allows: Bool) {
        var next = locationNotice
        next.accessAnswered(allows: allows, at: locationNoticeClock())
        commitLocationNotice(from: locationNotice, to: next)
    }

    /// Turn On: Location goes on as Home's switch turns it on, iOS's question
    /// first where it was never asked, and the run's one notice is done.
    func turnOnLocationFromNotice() {
        var next = locationNotice
        next.turnedOn(accessAllows: locationAuthorization.allowsLocating, at: locationNoticeClock())
        let before = locationNotice
        commitLocationNotice(from: before, to: next)
        setLocation(true)
    }

    /// Open Settings: iOS's Settings, where the way out of a refusal is. The
    /// switch the person tapped on its own turns on when Andarium is active
    /// again with access, as Home's does after its alert.
    func openSettingsFromLocationNotice() {
        var next = locationNotice
        next.openedSettings()
        commitLocationNotice(from: locationNotice, to: next)
        openLocationSettings()
    }

    /// Not now: the run has no further notice.
    func dismissLocationNotice() {
        var next = locationNotice
        next.dismiss()
        commitLocationNotice(from: locationNotice, to: next)
    }

    /// Stores the state, tells VoiceOver once of what came (the notice and
    /// the confirmation each come at most once in a run) and sets the wake
    /// for the moment the state waits for.
    private func commitLocationNotice(from before: LocationNoticeState, to next: LocationNoticeState) {
        if next != before { locationNotice = next }
        if before.raised == nil, let cause = next.raised, next.banner != nil {
            announce(LocationNoticeWords.announcement(cause))
        }
        // The confirmation comes as iOS's question closes, and VoiceOver's own
        // speech of the element it lands on would cut a default announcement
        // off, as it would the run's start sentence (`runStartAnnouncer`).
        if !before.confirmationShowing, next.confirmationShowing {
            announce(LocationNoticeWords.onAnnouncement, highPriority: true)
        }
        locationNoticeWake?.cancel()
        locationNoticeWake = nil
        let now = locationNoticeClock()
        guard let moment = next.nextChange(at: now) else { return }
        let wait = max(Duration.zero, now.duration(to: moment))
        locationNoticeWake = Task { [weak self] in
            await self?.locationNoticeSleep(wait)
            guard !Task.isCancelled else { return }
            self?.locationNoticeWake = nil
            self?.refreshLocationNotice()
        }
    }

    /// The bug report's words about the location: the switch, iOS's access
    /// and how often Android asked in this run. A report is made only in a
    /// running session, so the count is that run's. Nothing here is a
    /// position, an accuracy, a time of a fix or an app.
    func locationReportEntry() -> BugReportArchive.Entry? {
        guard guest != nil else { return nil }
        return LocationReport.entry(
            switchOn: locationShownOn, access: locationAuthorization, requests: locationNotice.requests)
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// Why a request of Android's for the location goes unanswered, as the host
/// sees it: the three the person can do something about from the session.
/// What the host learns is the guest's receiver being powered, a level: not
/// which app asked, nor how precise a position it wants.
public enum LocationNoticeCause: Hashable, Sendable, CaseIterable {
    /// The Location switch is off. Turning it on works, after iOS's question
    /// the first time.
    case off
    /// iOS refuses Andarium the location. The way out is iOS's Settings.
    case notAllowed
    /// Location Services are off for the whole device. The way out is iOS's
    /// Settings.
    case servicesOff

    /// The cause that stands with the switch as the screens show it
    /// (`AppModel.locationShownOn`) and iOS's access, or nil where there is
    /// none to name: the location is answered, a restriction of the device
    /// leaves the person nothing to do here, and a position that is only
    /// approximate is no notice.
    public static func standing(switchShownOn: Bool, access: LocationAuthorization) -> LocationNoticeCause? {
        switch access {
        case .denied: .notAllowed
        case .servicesOff: .servicesOff
        case .restricted: nil
        case .precise, .approximate, .notDetermined: switchShownOn ? nil : .off
        }
    }
}

/// The notice over the session when Android powers the location receiver and
/// the host will not answer it, and the count of how often it did so in the
/// run.
///
/// One notice comes in a run of Android, with the first request that goes
/// unanswered, and it never comes back in that run: Android's apps may ask
/// again and again, and the person has been told. It stays while the receiver
/// is powered, and after the receiver powers down for `lingerFor`, but at
/// least `shownAtLeast` from when it came, so a request that was made once
/// and given up is still seen. Time the notice is not on the screen
/// (Andarium away, or no normal session) does not count. It goes at once when
/// its cause ends, and when the person answers it. Turning Location on from it
/// is followed by a short confirmation, which waits for iOS's answer where
/// iOS has to ask first.
///
/// The count is the number of times the receiver powered up in the run: the
/// bug report (made only in a running session) says it. The run's end leaves
/// it until the next run begins a new state. The state holds no position, no
/// accuracy, no time of a fix and no app.
///
/// The moments come from the caller, so a test sets its own.
public struct LocationNoticeState: Equatable, Sendable {
    /// How long the notice stays after the receiver powered down.
    public static let lingerFor = Duration.seconds(2)
    /// The least the notice stays on the screen.
    public static let shownAtLeast = Duration.seconds(8)
    /// How long "Location is on" stays.
    public static let confirmationFor = Duration.seconds(4)

    /// How many times the receiver powered up in the run.
    public private(set) var requests = 0
    /// The guest's receiver is powered now.
    public private(set) var receiverPowered = false
    /// The cause of the run's one notice, once it came, whether or not it
    /// has gone.
    public private(set) var raised: LocationNoticeCause?

    private var ended = false
    private var spent = false
    private var raisedAt: ContinuousClock.Instant?
    private var poweredDownAt: ContinuousClock.Instant?
    /// The receiver powered down while the notice could not be seen.
    private var poweredDownAway = false
    /// Since when the notice has not been on the screen.
    private var awaySince: ContinuousClock.Instant?
    private var confirmPending = false
    private var confirmUntil: ContinuousClock.Instant?

    public init() {}

    /// The cause of the notice that is up, or nil.
    public var banner: LocationNoticeCause? { ended || spent ? nil : raised }

    /// "Location is on" is up.
    public var confirmationShowing: Bool { !ended && confirmUntil != nil }

    /// The runtime reports the guest's receiver powered up or down.
    public mutating func receiver(powered: Bool, at now: ContinuousClock.Instant) {
        guard !ended, powered != receiverPowered else { return }
        receiverPowered = powered
        if powered {
            requests += 1
            poweredDownAt = nil
            poweredDownAway = false
        } else {
            poweredDownAway = awaySince != nil
            poweredDownAt = poweredDownAway ? nil : now
        }
    }

    /// Takes in what the host knows now: `cause` is the standing cause
    /// (`LocationNoticeCause.standing`) and `onScreen` whether a normal
    /// session is in front of the person. Called whenever either changes and
    /// when `nextChange(at:)` comes.
    public mutating func observe(cause: LocationNoticeCause?, onScreen: Bool, at now: ContinuousClock.Instant) {
        guard !ended else { return }
        if onScreen {
            if let since = awaySince {
                // The time away is not time shown.
                let away = since.duration(to: now)
                raisedAt = raisedAt.map { $0.advanced(by: away) }
                poweredDownAt = poweredDownAway ? now : poweredDownAt.map { $0.advanced(by: away) }
                poweredDownAway = false
                awaySince = nil
            }
        } else if awaySince == nil {
            awaySince = now
        }
        // A cause that has gone ends the notice at once, seen or not.
        if let raised, !spent, cause != raised { spent = true }
        if raised == nil, onScreen, receiverPowered, let cause {
            raised = cause
            raisedAt = now
        }
        if !spent, raised != nil, onScreen, !receiverPowered, let down = poweredDownAt, let came = raisedAt,
            down.duration(to: now) >= Self.lingerFor, came.duration(to: now) >= Self.shownAtLeast
        {
            spent = true
        }
        // The confirmation is for a Location that is on and answered.
        if cause != nil {
            confirmPending = false
            confirmUntil = nil
        } else if let until = confirmUntil, now >= until {
            confirmUntil = nil
        }
    }

    /// The person puts the notice away (Not now).
    public mutating func dismiss() {
        spent = true
    }

    /// The person took the notice's own way out: Open Settings.
    public mutating func openedSettings() {
        spent = true
    }

    /// The person chose Turn On. `accessAllows` is whether iOS lets Andarium
    /// read the location already; when it does not, iOS is about to ask and
    /// the confirmation waits for its answer.
    public mutating func turnedOn(accessAllows: Bool, at now: ContinuousClock.Instant) {
        spent = true
        if accessAllows {
            confirmUntil = now.advanced(by: Self.confirmationFor)
        } else {
            confirmPending = true
        }
    }

    /// iOS answered its question. A Turn On that waited for it is confirmed
    /// when the answer lets Andarium read the location, and never after a
    /// refusal.
    public mutating func accessAnswered(allows: Bool, at now: ContinuousClock.Instant) {
        guard confirmPending else { return }
        confirmPending = false
        if allows { confirmUntil = now.advanced(by: Self.confirmationFor) }
    }

    /// The run is over: nothing shows, the receiver is no longer powered. The
    /// count stays.
    public mutating func endRun() {
        ended = true
        receiverPowered = false
        poweredDownAt = nil
        awaySince = nil
        confirmPending = false
        confirmUntil = nil
    }

    /// When the notice or the confirmation next changes by time alone, so
    /// the caller can wake and `observe` again; nil when nothing waits.
    public func nextChange(at now: ContinuousClock.Instant) -> ContinuousClock.Instant? {
        guard !ended else { return nil }
        var moments: [ContinuousClock.Instant] = []
        if let confirmUntil { moments.append(confirmUntil) }
        if banner != nil, awaySince == nil, !receiverPowered, let down = poweredDownAt, let came = raisedAt {
            moments.append(max(down.advanced(by: Self.lingerFor), came.advanced(by: Self.shownAtLeast)))
        }
        return moments.min()
    }
}

/// What a bug report says of the location: the Location switch as the screens
/// show it, iOS's access, and how many times Android's receiver powered up in
/// the run (each is one request of an app, or of Android, for a position). One
/// small text file inside Android's report. It holds no position, no
/// accuracy, no time of a fix and no app.
public enum LocationReport {
    /// The entry's name in the report's archive.
    public static let name = "andarium/location.txt"

    public static func entry(switchOn: Bool, access: LocationAuthorization, requests: Int) -> BugReportArchive.Entry {
        .init(name: name, data: Data(text(switchOn: switchOn, access: access, requests: requests).utf8))
    }

    public static func text(switchOn: Bool, access: LocationAuthorization, requests: Int) -> String {
        [
            "location switch: \(switchOn ? "on" : "off")",
            "iOS location access: \(words(for: access))",
            "times Android turned its location receiver on in the run: \(requests)",
        ].joined(separator: "\n") + "\n"
    }

    private static func words(for access: LocationAuthorization) -> String {
        switch access {
        case .notDetermined: "not asked"
        case .servicesOff: "Location Services off"
        case .restricted: "restricted"
        case .denied: "denied"
        case .precise: "allowed, precise"
        case .approximate: "allowed, approximate"
        }
    }
}

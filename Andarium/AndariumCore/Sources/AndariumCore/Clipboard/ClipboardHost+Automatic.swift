// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The rows A0 to A5 of the copies that go to Android by themselves, in a run that started with the switch on. The
/// application looks at the pasteboard while in front and says what it found (A0); a new copy with text is read once
/// (A1); what iOS answers says whether it lets the reads through (A2); the text is sent as a SET (A3); a refusal of
/// iOS's question, or a setting that denies, ends the run's reads (A4), until the person comes back from Settings
/// (A5). A question that is answered with yes ends nothing. Android's copies arrive as ever.
extension ClipboardHost {
    /// Why this run's reads ended.
    public enum ReadStop: Equatable, Sendable {
        /// iOS asked, and the person refused.
        case refused
        /// iOS gave no text without asking, twice, having asked before on this device: the setting is Deny.
        case denied
    }

    /// The times that tell iOS's answers apart, in milliseconds.
    enum AutomaticLimits {
        /// iOS answers a read it lets through, or refuses without a question, within this; a longer one is taken for
        /// one it asked the person about. The question does not take the front everywhere, so only the time tells. A
        /// slow silent read (Universal Clipboard, a long text) is taken for a question too.
        static let longestSilentRead: Int64 = 500
        /// The second look at a copy that read nothing.
        static let secondLook: Int64 = 2_000
        /// The second look where a slow read gave nothing with the application in front all along. iOS may ask about
        /// a refused copy again when it is read later, so this one comes soon.
        static let secondLookAfterSlow: Int64 = 700
        /// iOS stops giving out a copy between 10 and 20 minutes after it was made.
        static let readableAge: Int64 = 600_000
    }

    /// A read in flight.
    struct AutomaticRead: Equatable {
        var number: Int
        var count: Int
        /// `androidSeq` and the session when the read began: the SET is based on what Android had then.
        var base: UInt64
        var session: UInt64?
        /// The copy is younger than this.
        var age: Int64
        var second: Bool
        /// The second look at a copy that a slow read gave nothing of.
        var afterSlow: Bool
        /// The application lost the front during the read.
        var resigned = false
        var background = false
    }

    /// Text read and not yet sent.
    struct AutomaticText: Equatable {
        var body: ClipboardFrame.Body
        var count: Int
        var base: UInt64
        var session: UInt64?
    }

    /// What the application's last look found, since it last came to the front.
    struct Look: Equatable {
        var count: Int
        var hasStrings: Bool
    }

    /// Whether iOS asked the person about a read, by how long it took. One that ran into the background says
    /// nothing.
    public nonisolated static func iOSAsked(took: Int64, background: Bool) -> Bool {
        !background && took > AutomaticLimits.longestSilentRead
    }

    var automaticBusy: Bool { automaticRead != nil || automaticText != nil }

    /// The count was seen. The time the last one was seen bounds the new copy's age, and a change that is first seen
    /// after the application came back to the front was made elsewhere.
    func note(_ count: Int) {
        if count != seenCount {
            changedAfter = seenTime
            seenCount = count
            if cameBack { madeElsewhere = count }
        }
        cameBack = false
        seenTime = env.continuousNow
    }

    /// A0: the application looked at the pasteboard while in front: the change count and whether it holds text.
    public func pasteboardLooked(count: Int, hasStrings: Bool) {
        turn {
            guard automatic else { return }
            note(count)
            latestLook = Look(count: count, hasStrings: hasStrings)
        }
    }

    /// A3, then A1. Returns whether it did anything.
    func automaticTick() -> Bool {
        guard automatic else { return false }
        if let text = automaticText, let look = latestLook, phase == .live, link == .open, guestElig == .eligible,
            set == nil, operation == nil, let current = count()
        {
            // A3: the text goes only while the copy it was read from is still there, in the session it was read in.
            // iOS stops giving a copy out after a while, and then a look says that there is no text.
            automaticText = nil
            if text.session == session, current == text.count, look.hasStrings {
                trace("A3", Int64(text.count))
                sendSet(text.body, readCount: text.count, gesture: nil, origin: .automatic(base: text.base))
            } else {
                trace("A3 dropped", Int64(text.count))
                undelivered(text.count)
            }
            return true
        }
        guard let look = latestLook, readStop == nil, !readerBusy, link == .open, guestElig == .eligible,
            phase == .live,
            !guestPaused, !automaticBusy, set == nil, pendingWrite == nil, operation == nil, waitingTap == nil,
            loading == nil, !queueActive
        else { return false }
        // The copy from before the run, the one read already and the one the host wrote are not read.
        let count = look.count
        guard look.hasStrings, count != offerBaseline, count != lastRead, count != ownWriteCount else { return false }
        var second = false
        var afterSlow = false
        if let again = secondLook, again.count == count {
            guard env.now >= again.due else { return false }
            second = true
            afterSlow = again.afterSlow
        }
        // A1.
        secondLook = nil
        lastRead = count
        readNumber += 1
        automaticRead = AutomaticRead(
            number: readNumber, count: count, base: androidSeq, session: session,
            age: env.continuousNow - changedAfter, second: second, afterSlow: afterSlow)
        trace("A1", Int64(count))
        readerBusy = true
        env.startAutomaticRead(readNumber, count: count)
        return true
    }

    /// A2: the read of `number` is over, with what it found.
    public func automaticReadFinished(number: Int, read found: ClipboardRead) {
        turn {
            guard automatic else { return }
            readerBusy = false
            guard let read = automaticRead, read.number == number else { return }
            automaticRead = nil
            trace("A2", Int64(read.count))
            // While away the application looks no more, and its first look on return finds what was copied meanwhile.
            if phase != .away {
                note(found.count)
                latestLook = Look(count: found.count, hasStrings: found.hasStrings)
            }
            // Timed where the read was made: a busy main thread says nothing of iOS.
            let asked = Self.iOSAsked(took: found.took, background: read.background)
            // A slow read that gave nothing tells nothing yet, so only one that gave text is reported.
            if asked, found.body != nil { env.automaticReadAsked(refused: false) }
            // A newer copy is A1's to read.
            guard found.count == read.count else { return }
            if let body = found.body {
                guard !body.plain.isEmpty else { return }
                guard body.withinCap else {
                    failed()
                    return
                }
                automaticText = AutomaticText(body: body, count: read.count, base: read.base, session: read.session)
                if !asked, !read.background, read.count == madeElsewhere { env.automaticReadAllowed() }
            } else if asked {
                // iOS asked and was refused, or a slow read found nothing, as that of a copy that does not come from
                // another device does. Where the front was lost, that was the question. Elsewhere a second look tells
                // them apart, and a second slow one leaves it to the card.
                if read.resigned {
                    refuseOnReturn(read.count)
                } else if read.second {
                    cardFor = read.count
                } else {
                    lookAgain(at: read.count, afterSlow: true)
                }
            } else if read.resigned || read.background {
                lastRead = nil
            } else if read.afterSlow, found.hasStrings, read.age < AutomaticLimits.readableAge {
                // iOS answers at once now: the question was refused.
                refuse(read.count)
            } else if env.iOSHasAsked, found.hasStrings, read.age < AutomaticLimits.readableAge {
                if read.second {
                    cardFor = read.count
                    stopReads(.denied)
                } else {
                    lookAgain(at: read.count, afterSlow: false)
                }
            } else {
                cardFor = read.count
            }
        }
    }

    private func lookAgain(at count: Int, afterSlow: Bool) {
        lastRead = nil
        let wait = afterSlow ? AutomaticLimits.secondLookAfterSlow : AutomaticLimits.secondLook
        secondLook = SecondLook(count: count, due: env.now + wait, afterSlow: afterSlow)
    }

    /// iOS's question took the front: the copy is refused once the application is back, unless it goes into the
    /// background instead, as it does where the person leaves while the question is up.
    private func refuseOnReturn(_ count: Int) {
        guard phase == .away else { return refuse(count) }
        lastRead = nil
        heldRefusal = count
    }

    /// iOS asked about the copy of `count` and the person refused: the card does not offer it either, and the run
    /// reads no more.
    func refuse(_ count: Int) {
        lastOffered = count
        env.automaticReadAsked(refused: true)
        stopReads(.refused)
    }

    /// A4: this run reads no more copies by itself.
    func stopReads(_ why: ReadStop) {
        guard readStop == nil else { return }
        trace("A4")
        readStop = why
        secondLook = nil
        env.automaticReadsStopped(why)
    }

    /// A copy whose text did not reach Android counts as unread: A1 reads it again, or the card offers it.
    func undelivered(_ count: Int) {
        if lastRead == count { lastRead = nil }
        if readStop != nil { cardFor = count }
    }

    /// What a connection that is gone leaves of an automatic send: a read and its text go on, as their base decides
    /// the order in the same session; a SET with no answer counts as not delivered until the guest says otherwise.
    func dropAutomatic() {
        if let set, set.origin.isAutomatic, let count = set.readCount {
            undelivered(count)
            unanswered = (count, session)
        }
    }

    /// A5: the person comes back from Settings, where the notice sent them.
    public func resumeAutomaticReads() {
        turn {
            guard readStop != nil else { return }
            trace("A5")
            readStop = nil
            cardFor = nil
            lastRead = nil
        }
    }

    /// The application is in the background: a read that ends there says nothing of the setting, and an empty answer
    /// that came as the application left is no refusal, so the copy is read afresh on return.
    public func didEnterBackground() {
        automaticRead?.background = true
        heldRefusal = nil
    }
}

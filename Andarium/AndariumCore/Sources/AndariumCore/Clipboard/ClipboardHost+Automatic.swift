// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The rows A0 to A5 of the copies that go to Android by themselves, in a run that started with the switch on. The
/// application looks at the pasteboard while in front and says what it found (A0); a new copy with text is read once
/// (A1); what iOS answers says whether it lets the reads through (A2); the text is sent as a SET (A3); an iOS setting
/// that asks or refuses ends the run's reads (A4), until the person comes back from Settings (A5). Android's copies
/// arrive as ever.
extension ClipboardHost {
    /// Why this run's reads ended.
    public enum ReadStop: Equatable, Sendable {
        /// iOS asked the person, who allowed that one copy.
        case asked
        /// iOS asked, and the person refused.
        case refused
        /// iOS gave no text without asking, twice: the setting is Deny.
        case denied
    }

    /// The times that tell iOS's answers apart, in milliseconds.
    enum AutomaticLimits {
        /// A person cannot answer iOS's question faster than this.
        static let shortestAnswer: Int64 = 300
        /// The question takes the front this soon after the read begins.
        static let questionWindow: Int64 = 500
        /// An empty answer within this long is iOS's own, not a fetch that failed.
        static let fastNil: Int64 = 1_000
        /// The second look at a copy that read nothing.
        static let secondLook: Int64 = 2_000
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
        var started: Int64
        /// The copy is younger than this.
        var age: Int64
        var second: Bool
        /// When the application lost the front during the read.
        var resigned: Int64?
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

    /// Whether iOS asked the person about a read: the application lost the front soon after the read began, without
    /// going to the background, and the read took as long as a person takes to answer.
    public nonisolated static func iOSAsked(took: Int64, resignedAfter: Int64?, background: Bool) -> Bool {
        guard let resignedAfter, !background else { return false }
        return resignedAfter <= AutomaticLimits.questionWindow && took >= AutomaticLimits.shortestAnswer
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
        if let text = automaticText, phase == .live, link == .open, guestElig == .eligible, set == nil {
            // A3: the text goes only while the copy it was read from is still there, in the session it was read in.
            automaticText = nil
            if text.session == session, count() == text.count {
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
            !guestPaused, !automaticBusy, set == nil, pendingWrite == nil, waitingTap == nil, loading == nil,
            !queueActive
        else { return false }
        // The copy from before the run, the one read already and the one the host wrote are not read.
        let count = look.count
        guard look.hasStrings, count != offerBaseline, count != lastRead, count != ownWriteCount else { return false }
        var second = false
        if let again = secondLook, again.count == count {
            guard env.now >= again.due else { return false }
            second = true
        }
        // A1.
        secondLook = nil
        lastRead = count
        readNumber += 1
        automaticRead = AutomaticRead(
            number: readNumber, count: count, base: androidSeq, session: session, started: env.now,
            age: env.continuousNow - changedAfter, second: second)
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
            let took = env.now - read.started
            let asked = Self.iOSAsked(
                took: took, resignedAfter: read.resigned.map { $0 - read.started }, background: read.background)
            // A newer copy is A1's to read.
            if found.count == read.count {
                if let body = found.body {
                    if !body.plain.isEmpty {
                        if body.withinCap {
                            automaticText = AutomaticText(
                                body: body, count: read.count, base: read.base, session: read.session)
                            if !asked, !read.background, read.count == madeElsewhere { env.automaticReadAllowed() }
                        } else {
                            failed()
                        }
                    }
                } else if asked {
                    // The person refused this copy: the card does not offer it either.
                    lastOffered = read.count
                } else if read.resigned != nil || read.background {
                    lastRead = nil
                } else if found.hasStrings, took < AutomaticLimits.fastNil, read.age < AutomaticLimits.readableAge {
                    if read.second {
                        cardFor = read.count
                        stopReads(.denied)
                    } else {
                        lastRead = nil
                        secondLook = (read.count, env.now + AutomaticLimits.secondLook)
                    }
                } else {
                    cardFor = read.count
                }
            }
            if asked { stopReads(found.body == nil ? .refused : .asked) }
        }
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
            if lastRead != lastDelivered { lastRead = nil }
        }
    }

    /// The application is in the background: a read that ends there says nothing of the setting.
    public func didEnterBackground() { automaticRead?.background = true }
}

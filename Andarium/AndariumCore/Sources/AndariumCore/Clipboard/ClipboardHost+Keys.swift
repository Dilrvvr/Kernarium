// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The keyboard rows K1 to K5x and the Paste control's C1a to C1b of 3.5, and
/// its offer, O1. The outcomes K6 to K9 and C3 are in the procedures.
extension ClipboardHost {
    /// The C1a guard: whether the Paste control can start a tap.
    public var controlAvailable: Bool {
        link == .open && capability && guestElig == .eligible && phase != .away
    }

    /// One key of the physical keyboard, in order. Returns whether GuestDisplay
    /// passes the press or release up the responder chain, which only the V of
    /// a Cmd-V that the bridge claims does (K5p, K5r); Android sees no V then.
    public func hardwareKey(usage: UInt32, pressed: Bool) -> Bool {
        turn { pressed ? keyDown(usage) : keyUp(usage) }
    }

    /// GuestDisplay's release of every key: a lost first responder, a cancelled
    /// press. Lifts the keys Android holds (K9) and forgets the physical ones.
    public func hardwareKeysReleased() {
        turn {
            invalidate()  // P-invalidate, so no queued key is delivered after the lift
            liftKeys()  // K9
            // UIKit cancelled the presses, so no V release will come to pass up.
            vTaken = false
        }
    }

    private func metaEvent(_ pressed: Bool) -> KeyEvent { KeyEvent(usage: metaUsage, pressed: pressed) }

    private func keyDown(_ usage: UInt32) -> Bool {
        if ClipboardKeys.isCommand(usage) {
            // A second Command key is part of the same press.
            let first = commandsDown.isEmpty
            commandsDown.insert(usage)
            guard first else { return false }
            metaUsage = usage
            chordFired = false
            keyUnder = false
            if claimed {
                // K1: Nothing is sent.
                trace("K1")
                cmd = .heldBack
            } else {
                // K1': today's behaviour.
                trace("K1'")
                send(metaEvent(true))
                metaDown = true
                cmd = .down
            }
            return false
        }
        if ClipboardKeys.isOtherModifier(usage) { modifiersDown.insert(usage) }
        if usage == ClipboardKeys.v, claimed, cmd != .up, modifiersDown.isEmpty {
            // K5p: V stays from Android and goes up the responder chain, so UIKit can run the Cmd-V key command.
            guard !vTaken else { return true }
            trace("K5p")
            vTaken = true
            vArmed = true
            keyUnder = true
            return true
        }
        // K2.
        if cmd != .up, !metaDown {
            send(metaEvent(true))
            metaDown = true
        }
        if cmd != .up { keyUnder = true }
        send(KeyEvent(usage: usage, pressed: true))
        return false
    }

    private func keyUp(_ usage: UInt32) -> Bool {
        if ClipboardKeys.isCommand(usage) {
            commandsDown.remove(usage)
            guard commandsDown.isEmpty else { return false }
            // K4.
            if metaDown {
                send(metaEvent(false))
                metaDown = false
            } else if cmd != .up, !chordFired, !keyUnder {
                // A lone tap.
                send(metaEvent(true))
                send(metaEvent(false))
            }
            cmd = .up
            return false
        }
        if ClipboardKeys.isOtherModifier(usage) { modifiersDown.remove(usage) }
        if usage == ClipboardKeys.v, vTaken {
            // K5r: Android saw no V down, so it sees no V up.
            vTaken = false
            if vArmed {
                trace("K5r")
                vArmed = false
                failed()
            }
            return true
        }
        // K3: the up of a key whose down Android has, or will have.
        let queuedDown = queue.contains {
            if case .key(let event, _) = $0 { return event.usage == usage && event.pressed }
            return false
        }
        if androidDown.contains(usage) || queuedDown { send(KeyEvent(usage: usage, pressed: false)) }
        return false
    }

    /// K5, K5x: `paste(_:)` from the Cmd-V key command. The one place the
    /// pasteboard's content is read for a key.
    public func paste() {
        turn {
            guard claimed, vArmed else {
                // K5x: a repeat of the key command, or a paste from a menu.
                trace("K5x")
                return
            }
            trace("K5")
            vArmed = false
            chordFired = true
            // Command may be up before a late `paste(_:)`.
            if cmd != .up { cmd = .heldBack }
            if metaDown {
                send(metaEvent(false))
                metaDown = false
            }
            guard queue.count < Limits.queue else {
                failed()
                return
            }
            // What the person types while the read is under way waits behind it.
            chordNumber += 1
            let number = chordNumber
            queue.append(.reading(number, pressTime: env.now, tag))
            env.readChord { [weak self] found in self?.chordRead(number, found) }
        }
    }

    /// The read of the Cmd-V `number` ended. One that the machine gave up on is not there any more.
    private func chordRead(_ number: Int, _ found: ClipboardChordRead) {
        turn {
            guard
                let index = queue.firstIndex(where: { entry in
                    if case .reading(number, _, _) = entry { true } else { false }
                }), case .reading(_, let pressTime, let entryTag) = queue[index]
            else { return }
            var text = Snapshot.Text.none
            if let body = found.body { text = body.withinCap ? .text(body) : .tooLarge }
            queue[index] = .gesture(Snapshot(text: text, readCount: found.count), pressTime: pressTime, entryTag)
            flush()
        }
    }

    // MARK: The Paste control

    /// C1a and C1x: the Paste control's `paste(itemProviders:)`. Returns the
    /// tap's number, for the providers' load to report with, or nil when the
    /// tap has no load (C1x).
    public func pasteControlActivated() -> Int? {
        turn {
            guard controlAvailable else {
                // C1x.
                trace("C1x")
                failed()
                return nil
            }
            // C1a.
            tapCounter += 1
            trace("C1a", Int64(tapCounter))
            // The earlier load's tap has no outcome: this one supersedes it.
            if loading != nil { env.cancelLoad() }
            loading = Loading(tapNo: tapCounter, epoch: epoch, session: session ?? 0)
            return tapCounter
        }
    }

    /// The counts whose text a look does not ask for: the run's baseline, the one last offered and the one the host
    /// itself wrote; while copies go by themselves, also the one read already, unless it is read now or its text waits
    /// to go. Nil until the run's first look is over, which is for the count alone.
    public var settledCounts: Set<Int>? {
        guard firstLookOver || Self.offersACopyFromBeforeTheRun else { return nil }
        var counts = Set([offerBaseline, lastOffered, ownWriteCount].compactMap(\.self))
        if automatic, readStop == nil {
            // A copy is read whether or not it was offered, and one that could not go is offered.
            if let lastOffered, lastOffered != cardFor { counts.remove(lastOffered) }
            if let lastRead { counts.insert(lastRead) }
            if let cardFor, cardFor != lastOffered { counts.remove(cardFor) }
        } else if automatic, let lastDelivered {
            counts.insert(lastDelivered)
        }
        // While a read is out or its text waits to go, a look says whether there is text there still.
        if let count = automaticText?.count ?? automaticRead?.count { counts.remove(count) }
        return counts
    }

    /// The application looked at the pasteboard. The `count` that the run's first look found is the offer's baseline.
    /// Nil says that it cannot be one, because a copy may have been made while the look waited: the text that is there
    /// is offered then, also when it is older than the run, since a copy that is never offered is the worse mistake.
    public func lookedAtPasteboard(count: Int?) {
        turn {
            if startCountOwed {
                takeBaseCount()
                startCountOwed = baseCount.count == nil
            }
            guard capability, !firstLookOver, !Self.offersACopyFromBeforeTheRun else { return }
            firstLookOver = true
            offerBaseline = count
        }
    }

    /// Whether a copy on this device is to be offered to the person now (O1), by what a look at the pasteboard
    /// found: the Paste control is available, `count` is not settled and the pasteboard holds text. The look is the
    /// application's, because it may take as long as the system's pasteboard service does; it reads the count and
    /// `hasStrings`, never the content. A true answer marks the count as offered.
    public func pasteOfferDue(count c: Int, hasStrings: Bool) -> Bool {
        turn {
            guard controlAvailable, hasStrings, operation == nil, settledCounts?.contains(c) == false else {
                return false
            }
            // While copies go by themselves the control is for one that could not.
            if automatic, readStop == nil || c == lastDelivered, c != cardFor { return false }
            lastOffered = c
            trace("O1", Int64(c))
            return true
        }
    }

    /// Whether a copy made before the run began is offered too. The owner's choice for 1.3: it is not.
    public static let offersACopyFromBeforeTheRun = false

    /// C1b: the providers finished loading for `tapNo`. `body` is nil when
    /// they hold no text.
    public func pasteControlLoaded(tapNo: Int, body: ClipboardFrame.Body?) {
        turn {
            guard let current = loading, current.tapNo == tapNo else {
                // Superseded by a later tap, or H5, H6, H8 or H16 already gave it K8.
                trace("C1b stale")
                return
            }
            trace("C1b", Int64(tapNo))
            loading = nil
            guard let body, body.withinCap else {
                failed()
                return
            }
            if set == nil, phase == .live {
                sendSet(body, readCount: nil, gesture: nil, origin: .control(tapNo: tapNo))
            } else {
                waitingTap = WaitingTap(tapNo: tapNo, body: body, epoch: epoch, session: session ?? 0)
            }
        }
    }
}

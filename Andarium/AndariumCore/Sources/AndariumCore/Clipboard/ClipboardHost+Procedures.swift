// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation

/// The procedures of 3.5: P-apply, P-release, P-clear, P-invalidate, P-flush,
/// send, P-overflow, P-sendSet, P-startTap and P-mark, with the coalescer's
/// H11 and the injection step H12b.
extension ClipboardHost {
    /// P-apply(r, L). Called only when r.seq > androidSeq. `live` is true only
    /// when the caller is in phase Live with the link Open.
    func apply(_ report: Report, live: Bool) {
        // 1.
        androidSeq = report.seq
        androidState = Self.androidState(of: report.clip)
        deferred = (report.kind == .notice && report.deferredFlag) ? report.seq : nil
        if report.kind == .notice, report.reason == .bridge {
            // After a lost answer, Android's bridge text is the SET's: it was delivered.
            if let sent = unanswered, sent.session == session, lastRead == nil {
                lastRead = sent.count
                lastDelivered = sent.count
            }
            unanswered = nil
        }
        guard receivesAndroidCopies else { return }
        switch report.kind {
        case .clip:
            // 2.
            if live {
                let c = count()
                pendingWrite = Staged(report: report, count: c, time: env.continuousNow)
                iosMark = c
            } else {
                pending = Pending(report: report, time: env.continuousNow)
                changedAway = true
                pendingWrite = nil
            }
        case .notice where report.reason == .bridge:
            // 3: Android's clip is text the iPhone already had.
            pendingWrite = nil
            pending = nil
            changedAway = false
            iosMark = nil
        case .notice:
            // 4.
            pendingWrite = nil
            pending = nil
            if live, report.clip != .empty { iosMark = count() }
            if live, report.clip == .empty, lastWriteSensitive, let own = ownWriteCount, count() == own { clear() }
            if !live { changedAway = true }
        }
    }

    /// P-release(r, L): H9r's CLIP flagged release. androidSeq and androidState are unchanged.
    func release(_ report: Report, live: Bool) {
        // 1.
        deferred = nil
        if live {
            // 2: written only if the pasteboard has not changed since the evidence iosMark records.
            if let mark = iosMark { pendingWrite = Staged(report: report, count: mark, time: env.continuousNow) }
        } else if changedAway || (iosMark != nil && iosMark == baseCount.count) {
            // 3: the echo decides as for any report (H14).
            pending = Pending(report: report, time: env.continuousNow)
            changedAway = true
            pendingWrite = nil
        }
    }

    /// P-clear: the pasteboard's items become none.
    func clear() {
        env.clearPasteboard()
        latestLook = nil
        let c = count()
        if let own = ownWriteCount, c == own + 1 { ownWriteCount = c } else { ownWriteCount = nil }
        iosMark = ownWriteCount
        lastWriteSensitive = false
        trace("P-clear")
    }

    /// P-mark: the host's MARK, and phase Syncing until its echo.
    func mark() {
        markN += 1
        env.send(.mark(epoch: epoch, session: session ?? 0, n: markN))
        markDeadline = env.now + Limits.frameWait
        // A baseCount of none here counts as unknown.
        if baseCount == .none { baseCount = .unknown }
        phase = .syncing(markN)
        trace("P-mark", id: markN)
    }

    /// The coalescer of H11: H11a and H11w, or H11b. Returns whether it did anything.
    func coalescerTick() -> Bool {
        guard let staged = pendingWrite else { return false }
        let now = env.now
        guard now >= (lastWriteTime ?? Int64.min / 2) + Limits.writeSpacing else { return false }
        pendingWrite = nil
        // H11a: the staged report is still the newest, the host is Live and connected, S is On, and the
        // pasteboard has not changed since it was staged (or holds no items). A sensitive clip is never
        // written after its two minutes, however the time passed.
        let cPre = count()
        guard staged.report.seq == androidSeq, phase == .live, link == .open, capability,
            cPre == staged.count || !env.pasteboardHasItems, let body = staged.report.body,
            !(staged.report.sensitive && env.continuousNow - staged.time >= Limits.sensitive)
        else {
            // H11b: iosMark is unchanged.
            trace("H11b")
            return true
        }
        // H11w: one item; a sensitive clip stays on this device and expires.
        let sensitive = staged.report.sensitive
        env.writePasteboard(body, options: sensitive ? .sensitive : .none)
        latestLook = nil
        let c = count()
        ownWriteCount = c == cPre + 1 ? c : nil
        // Another change fell into the write: what is there may be Android's own text, so it is not read back.
        if ownWriteCount == nil { lastRead = c }
        iosMark = ownWriteCount
        lastWriteSensitive = sensitive
        lastWriteTime = env.now
        trace("H11w", id: staged.report.seq)
        return true
    }

    // MARK: Keys and the queue

    /// Delivers one key event and updates androidDown.
    func deliver(_ event: KeyEvent) {
        env.deliverKey(usage: event.usage, pressed: event.pressed)
        if event.pressed { androidDown.insert(event.usage) } else { androidDown.remove(event.usage) }
    }

    var metaHeld: Bool {
        androidDown.contains(ClipboardKeys.leftCommand) || androidDown.contains(ClipboardKeys.rightCommand)
    }

    /// P-invalidate: nothing queued or in flight is delivered under the old identity.
    func invalidate() {
        // 1.
        if set?.gesture != nil {
            failed()
            set?.gesture = nil
        }
        // 2.
        if injecting != nil {
            failed()
            injecting = nil
        }
        // 3.
        for entry in queue {
            switch entry {
            case .gesture:
                failed()
            case .key(let event, _):
                if !event.pressed, androidDown.contains(event.usage) { deliver(event) }
            }
        }
        queue.removeAll()
        // 4.
        metaDown = metaHeld
        // 5. An armed Cmd-V does not outlive what armed it: the paste callback that UIKit delivers later is a K5x,
        // and the V stays taken until its release (K5r).
        if vArmed {
            vArmed = false
            failed()
        }
    }

    /// K9, the lift on H16 and an H18 loss: GuestDisplay's release lifts every
    /// key Android holds, Meta included.
    func liftKeys() {
        for usage in androidDown.sorted() { env.deliverKey(usage: usage, pressed: false) }
        androidDown.removeAll()
        metaDown = false
        cmd = .up
        commandsDown.removeAll()
        modifiersDown.removeAll()
        if vArmed {
            vArmed = false
            failed()
        }
        trace("K9")
    }

    /// P-flush.
    func flush() {
        while true {
            // 1.
            if injecting != nil || set?.gesture != nil || queue.isEmpty { return }
            // 2.
            let head = queue[0]
            if case .key(let event, let entryTag) = head {
                queue.removeFirst()
                if entryTag != tag { staleDeliveries += 1 }
                deliver(event)
                continue
            }
            // 3.
            guard set == nil, phase == .live, case .gesture(let snapshot, let pressTime, _) = head else { return }
            queue.removeFirst()
            startPaste(snapshot, pressTime: pressTime)
        }
    }

    /// send(e).
    func send(_ event: KeyEvent) {
        if !queueActive {
            deliver(event)
        } else if queue.count >= Limits.queue {
            overflow()
            deliver(event)
        } else {
            queue.append(.key(event, tag))
        }
    }

    /// P-overflow.
    func overflow() {
        trace("P-overflow")
        if set?.gesture != nil {
            failed()
            set?.gesture = nil
        }
        if injecting != nil {
            failed()
            injecting = nil
        }
        var keys: [KeyEvent] = []
        for entry in queue {
            switch entry {
            case .gesture: failed()
            case .key(let event, _): keys.append(event)
            }
        }
        queue.removeAll()
        for event in keys { deliver(event) }
        startTap()
    }

    // MARK: Requests

    /// Whether a text from this device is marked sensitive in Android, where the release takes the mark: every one
    /// is, as iOS does not say which copies are passwords.
    static func isSensitive(_ body: ClipboardFrame.Body) -> Bool { true }

    /// P-sendSet.
    func sendSet(_ body: ClipboardFrame.Body, readCount: Int?, gesture: Gesture?, origin: Origin) {
        lastIssued += 1
        set = SetState(
            id: lastIssued, readCount: readCount, recDeadline: env.now + Limits.reconcile, gesture: gesture,
            origin: origin)
        // A key SET is based on androidSeq, an automatic one on androidSeq when its read began; a control SET is not.
        let base: UInt64? =
            switch origin {
            case .key: androidSeq
            case .control: nil
            case .automatic(let base): base
            }
        env.send(
            .set(
                epoch: epoch, session: session ?? 0, id: lastIssued, body: body, basedOn: base,
                sensitive: marksSensitive && Self.isSensitive(body)))
        trace("P-sendSet", id: lastIssued)
    }

    /// P-startTap.
    func startTap() {
        // 1.
        guard let waiting = waitingTap, set == nil, phase == .live else { return }
        // 2.
        waitingTap = nil
        // 3: a later tap superseded it.
        guard waiting.tapNo == tapCounter else { return }
        // 4.
        if waiting.epoch == epoch, waiting.session == session, link == .open, capability, guestElig == .eligible {
            sendSet(waiting.body, readCount: nil, gesture: nil, origin: .control(tapNo: waiting.tapNo))
        } else {
            failed()
        }
    }

    // MARK: Gestures

    /// K6: start(snap, t0), from K5 or from P-flush.
    func startPaste(_ snapshot: Snapshot, pressTime: Int64) {
        // 1.
        if env.now >= pressTime + Limits.gesture || !claimed {
            failed()
            return
        }
        // 2.
        if !newerOnPhone(snapshot) {
            injectPaste()  // K7
            return
        }
        // 3.
        guard case .text(let body) = snapshot.text else {
            failed()
            return
        }
        // 4.
        sendSet(
            body, readCount: snapshot.readCount,
            gesture: Gesture(deadline: pressTime + Limits.gesture, tag: tag), origin: .key)
    }

    /// D1(snap), "the iPhone is newer".
    func newerOnPhone(_ snapshot: Snapshot) -> Bool {
        guard snapshot.text != .none else { return false }
        return androidState == .unknown || androidState == .empty || iosMark == nil || snapshot.readCount == nil
            || snapshot.readCount != iosMark
    }

    /// Whether Android holds a modifier, which is the person's: Control, Shift, Option or Meta.
    var androidHoldsModifier: Bool { androidDown.contains { (0xE0...0xE7).contains($0) } }

    /// K7: Left Control down, V down, V up, Left Control up, delivered directly. Android's modifiers are the
    /// person's: Control+V on top of one is another shortcut, and the Control up would release a Control the
    /// person still holds. The paste is not made then, and the person is told (K8).
    func injectPaste() {
        guard !androidHoldsModifier else {
            trace("K7 refused")
            failed()
            return
        }
        trace("K7")
        deliver(KeyEvent(usage: ClipboardKeys.leftControl, pressed: true))
        deliver(KeyEvent(usage: ClipboardKeys.v, pressed: true))
        deliver(KeyEvent(usage: ClipboardKeys.v, pressed: false))
        deliver(KeyEvent(usage: ClipboardKeys.leftControl, pressed: false))
    }

    /// H12b: the injection step that follows H12a or H13n. P-invalidate and
    /// P-overflow cancel it by setting injecting := none.
    func inject() {
        guard let gesture = injecting else { return }
        if env.now < gesture.deadline, gesture.tag.epoch == epoch, gesture.tag.session == (session ?? 0),
            gesture.tag.focusGen == focusGen, guestElig == .eligible, phase == .live, capability, link == .open
        {
            injectPaste()  // K7
        } else {
            failed()
        }
        trace("H12b")
        injecting = nil
        flush()
        startTap()
    }
}

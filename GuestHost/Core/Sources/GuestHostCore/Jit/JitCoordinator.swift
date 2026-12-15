// SPDX-License-Identifier: GPL-2.0-or-later

import Foundation
import Observation

/// What the coordinator reads from the application that owns it, live, each
/// time it needs it: the runtime's side, the guest, the screen and whether the
/// application is in front. The application announces when the wait ends.
@MainActor
public protocol JitCoordinatorHost: AnyObject {
    /// The runtime's side of the JIT, or nil where there is none (a preview, a
    /// test without a runtime).
    var jitDriver: (any JitDriver)? { get }
    /// The guest as the JIT sees it, or nil with none.
    var jitGuestShape: JitShape? { get }
    /// Home shows (no start is under way and no guest runs).
    var jitHomeShowing: Bool { get }
    /// Home shows and there is a guest to start.
    var jitHomeShowingWithGuest: Bool { get }
    /// The application is the active one.
    var jitApplicationActive: Bool { get }
    /// The call to StikDebug ended in a timeout: the application announces it
    /// (VoiceOver), once.
    func jitAnnounceTimeout()
    /// The wait ended because a serving debugger attached.
    func jitAnnounceWaitEnded()
    /// The wait ended with nothing to announce: the JIT stopped being
    /// offered, the launch keeps the engine, Home went away, or the memory
    /// came to be prepared some other way. What held on for the wait is
    /// settled here, as it is at the timeout.
    func jitWaitEndedQuietly()
}

extension JitCoordinatorHost {
    public func jitAnnounceWaitEnded() {}
    public func jitWaitEndedQuietly() {}
}

/// The preparation of the JIT's executable memory and the call to StikDebug,
/// as an application drives them from its screens: when a debugger that
/// serves the request is attached it is asked for what the guest needs, off
/// the main thread; the person may ask StikDebug to attach, and a bounded
/// wait follows; and a start waits for a request that is under way and says
/// whether the guest boots on the JIT. The state is a `JitStatus`; this holds
/// the tasks and the order.
///
/// The words are the application's: its log prefix, its fallback sentence and
/// its announcement. Everything here is main-actor work; only the runtime's
/// preparation (`JitDriver.prepareJit`) takes seconds, and it never blocks the
/// main thread.
@MainActor
@Observable
public final class JitCoordinator {
    /// What the application says about the JIT, and what the process has done
    /// about it. `currentStatus` adds the guest as it is now.
    public var status: JitStatus
    /// The debugger is preparing the executable memory for a start, which the
    /// boot screen says while it takes the seconds it takes.
    public var preparingJit = false
    /// StikDebug can be opened, as read when the attachment is (`refresh`);
    /// a preview plays it.
    public var stikDebugOpenable = false
    /// Whether a preview, which has no runtime, plays prepared memory that
    /// holds the guest.
    public var previewJitFits = true
    /// What the runtime last answered to a request to prepare, or nil before
    /// the first. A runtime that cannot make executable memory answers
    /// `unsupported`, which the status keeps as one failure with the others.
    public private(set) var lastPrepareAnswer: JitAnswer?
    /// The runtime reported that this copy cannot prepare JIT memory.
    public var preparationUnsupported: Bool {
        status.region == .failed && lastPrepareAnswer == .unsupported
    }
    /// Why the last `startOnJit` did not use the JIT, or nil when it used it,
    /// or before the first start.
    public private(set) var lastStartFallback: JitAnswer?

    /// The application that owns this coordinator.
    @ObservationIgnored public weak var host: (any JitCoordinatorHost)?
    /// How the call reaches StikDebug; nil where nothing can (a preview, the
    /// Simulator, a build without the JIT).
    @ObservationIgnored public var stikDebug: StikDebugLink?
    /// Where a start's line about the JIT goes (the console); a test records it.
    @ObservationIgnored public var log: (String) -> Void
    /// Where the coordinator's other lines go, each whole with the
    /// application's name ("Andarium: JIT ready"); a test records them.
    @ObservationIgnored public var console: (String) -> Void = { print($0) }
    /// The clock the wait counts its limit by, in seconds, and what it sleeps
    /// with between two reads; a test replaces both.
    @ObservationIgnored public var waitClock: @MainActor () -> TimeInterval = { MonotonicClock.suspendingSeconds() }
    @ObservationIgnored public var waitSleep: @MainActor (Duration) async -> Void = { duration in
        try? await Task.sleep(for: duration)
    }
    /// What the wait's deadline sleeps with, apart from the poll's
    /// `waitSleep`: a test replaces it to reach the deadline.
    @ObservationIgnored public var deadlineSleep: @MainActor (Duration) async -> Void = { duration in
        try? await Task.sleep(for: duration)
    }
    /// What the watch for a debugger that attaches after a timeout sleeps
    /// with between two reads, apart from the wait's own sleeps: a test
    /// replaces it.
    @ObservationIgnored public var watchSleep: @MainActor (Duration) async -> Void = { duration in
        try? await Task.sleep(for: duration)
    }

    /// The application's name on the lines the coordinator prints.
    @ObservationIgnored public let logPrefix: String
    @ObservationIgnored private let engineName: String
    @ObservationIgnored private let fallbackLine: @MainActor (JitStatus) -> String?
    /// The request to the debugger that is under way, which a start that comes
    /// while it runs waits for.
    @ObservationIgnored private var jitWork: Task<Void, Never>?
    @ObservationIgnored private var waitForFrame: (@MainActor () async -> Void)?
    @ObservationIgnored private var launchPreparation: (@MainActor () -> Void)?
    /// The guest the application offers, which the memory is prepared for
    /// while there is none.
    @ObservationIgnored private var jitStandard: JitShape?
    /// The call to StikDebug, which answers when the system has opened it or
    /// has not, the wait for a debugger that is read at every turn of its
    /// poll, and the deadline that ends the wait whether or not the poll runs
    /// (it pauses while the application is not the active one, and a window
    /// beside StikDebug can stay inactive for as long as the person likes). A
    /// start, Home going away and the memory being prepared end all three.
    @ObservationIgnored private var stikDebugOpening: Task<Void, Never>?
    @ObservationIgnored private var stikDebugPoll: Task<Void, Never>?
    @ObservationIgnored private var stikDebugDeadline: Task<Void, Never>?
    /// The watch that follows a timeout (`watchForLateAttach`), which they
    /// end as well.
    @ObservationIgnored private var stikDebugWatch: Task<Void, Never>?
    /// Tells the tasks of a call that ended from the ones of the call that
    /// replaced it: a task that is still unwinding does nothing.
    @ObservationIgnored private var stikDebugGeneration = 0
    @ObservationIgnored private var askingStart: AskingStart?
    @ObservationIgnored private var startQuestion: JitQuestion?
    @ObservationIgnored private var remembersStartWithoutJit = false
    @ObservationIgnored private let turningOnAgainClearsChoice: Bool

    /// `logPrefix` names the application on the lines it prints ("Andarium:
    /// JIT ready"), which its benchmark tooling reads, and `engineName` the
    /// engine a launch keeps instead of the JIT ("gadget"). `fallbackLine`
    /// says the sentence a start logs when it did not use the JIT, or nil for
    /// none.
    public convenience init(
        status: JitStatus,
        logPrefix: String,
        engineName: String,
        fallbackLine: @escaping @MainActor (JitStatus) -> String?
    ) {
        self.init(
            status: status, logPrefix: logPrefix, engineName: engineName,
            turningOnAgainClearsChoice: true, fallbackLine: fallbackLine)
    }

    init(
        status: JitStatus, logPrefix: String, engineName: String,
        turningOnAgainClearsChoice: Bool, fallbackLine: @escaping @MainActor (JitStatus) -> String?
    ) {
        self.status = status
        self.logPrefix = logPrefix
        self.engineName = engineName
        self.turningOnAgainClearsChoice = turningOnAgainClearsChoice
        self.fallbackLine = fallbackLine
        log = { print(Self.consoleLine(prefix: logPrefix, $0)) }
    }

    /// A sentence as the console shows it: the application's name, a colon and
    /// the sentence on one line, which the tooling that reads a run's console
    /// takes by that shape.
    public nonisolated static func consoleLine(prefix: String, _ sentence: String) -> String {
        "\(prefix): \(sentence)"
    }

    isolated deinit {
        stikDebugOpening?.cancel()
        stikDebugPoll?.cancel()
        stikDebugDeadline?.cancel()
        stikDebugWatch?.cancel()
    }

    private var driver: (any JitDriver)? { host?.jitDriver }
    private var homeShowing: Bool { host?.jitHomeShowing ?? false }
    private var homeShowingWithGuest: Bool { host?.jitHomeShowingWithGuest ?? false }
    private var applicationActive: Bool { host?.jitApplicationActive ?? true }
    private var guestShape: JitShape? { host?.jitGuestShape }

    /// Home offers "Turn on JIT" (`JitStatus.offersTurnOn`).
    public var turnOnOffered: Bool {
        status.offersTurnOn(stikDebugOpenable: stikDebugOpenable, homeShowing: homeShowing)
    }

    /// Home must hold every automatic start while Turn on JIT waits.
    public var startWaitsForStikDebug: Bool {
        status.available && status.policy == .automatic && status.state == .waiting
    }

    /// What Home says now: the process's status with the guest as it is and
    /// whether the memory that was prepared holds it.
    public var currentStatus: JitStatus {
        var current = status
        let shape = guestShape
        current.read(
            debuggerAttached: status.debuggerAttached, guest: shape,
            memoryFitsGuest: shape.map { memoryFits($0) } ?? false)
        return current
    }

    private func memoryFits(_ shape: JitShape) -> Bool {
        guard status.region == .prepared else { return false }
        return driver?.jitMemoryFits(shape) ?? previewJitFits
    }

    /// Reads whether a debugger that serves the request is attached now. A
    /// preview and a test without a driver play one through `status` itself.
    public func refresh() {
        // Where the JIT is not offered the attachment is never read: no probe
        // reaches the process there.
        guard readDebugger() else { return }
        let openable = stikDebug?.canOpen() ?? false
        if stikDebugOpenable != openable { stikDebugOpenable = openable }
        // The words of a timeout are no good where the call cannot be made
        // again: StikDebug is gone, and nothing is offered under them. Nor is
        // the watch for a late attach, which ends with them.
        if !openable, stikDebug != nil, case .timedOut = status.call { endStikDebugWait() }
    }

    /// The attachment alone, which the wait reads at every turn; false where
    /// the JIT is not offered or nothing can be read.
    @discardableResult
    private func readDebugger() -> Bool {
        guard status.available, let driver else { return false }
        status.debuggerAttached = driver.jitDebuggerAttached()
        return true
    }

    // MARK: Home's call to StikDebug

    /// The person asks "Turn on JIT": StikDebug is opened with this process
    /// and its script, and the status waits for the debugger to attach. A tap
    /// where Home does not offer it does nothing. The wait reads the
    /// attachment every half second, while the application is the active one
    /// and Home shows with a virtual machine to start; the first attached read
    /// prepares the memory as for any attached debugger. The wait ends after
    /// 90 seconds whether or not the application is the active one, and
    /// whether or not the system ever says that StikDebug was opened: while
    /// the application is away nothing is read, and a debugger that attaches
    /// after the deadline is served as after any timeout, when the
    /// application becomes the active one, or sooner, while Home shows with the
    /// application the active one (`watchForLateAttach`). A call that cannot be
    /// made, or gets nothing in time, leaves the status off with its words.
    public func turnOn() {
        guard let link = stikDebug else { return }
        guard status.askStikDebug(at: waitClock(), stikDebugOpenable: stikDebugOpenable, homeShowing: homeShowing)
        else { return }
        clearRememberedChoice()
        let before = status.call
        guard let identifier = link.bundleIdentifier(),
            let url = StikDebugRequest.url(bundleIdentifier: identifier, processIdentifier: link.processIdentifier())
        else {
            status.stikDebugDidNotOpen()
            announceTimeout(from: before)
            return
        }
        stopStikDebugTasks()
        let generation = stikDebugGeneration
        let sleep = deadlineSleep
        stikDebugDeadline = Task { [weak self] in
            while let left = self?.stikDebugTimeLeft(generation: generation) {
                await sleep(.seconds(left))
            }
        }
        // The tap makes the application inactive, so the answer may come
        // while the poll is paused; it is heard either way.
        stikDebugOpening = Task { [weak self] in
            let opened = await link.open(url)
            guard let self, !Task.isCancelled, self.stikDebugGeneration == generation, !opened else { return }
            let standing = self.status.call
            self.status.stikDebugDidNotOpen()
            self.stopStikDebugTasks()
            self.announceTimeout(from: standing)
        }
        if applicationActive { startStikDebugPoll() }
    }

    /// The poll of the wait: one at most, which holds the coordinator only
    /// while it looks, never across its sleep.
    private func startStikDebugPoll() {
        stikDebugPoll?.cancel()
        let generation = stikDebugGeneration
        stikDebugPoll = Task { [weak self] in
            while let sleep = self?.stikDebugTick(generation: generation) {
                await sleep(StikDebugRequest.pollInterval)
            }
        }
    }

    /// One look of the wait: what to sleep with before the next, or nil when
    /// the wait is over (it ended, or this poll is no longer the call's).
    private func stikDebugTick(generation: Int) -> (@MainActor (Duration) async -> Void)? {
        guard !Task.isCancelled, generation == stikDebugGeneration else { return nil }
        readDebugger()
        return lookAtWait(at: waitClock()) ? waitSleep : nil
    }

    /// How long until the wait's deadline, in seconds of the wait's clock, or
    /// nil when the wait is over (it ended, or this deadline is no longer the
    /// call's). At the deadline the wait is looked at once more, and it ends.
    /// While the application is the active one the look reads the attachment
    /// as the poll's does. While it is away nothing is read, and what an
    /// earlier read left (the refresh as the application resigned) is no
    /// observation of now: the wait ends from Home, the build and the memory
    /// alone, in a timeout that Home shows at once, and a debugger that is
    /// attached is served at the next activation, which reads it. The sleep
    /// counts the time the device sleeps and the wait's clock does not, so a
    /// sleep that wakes early finds time left and sleeps again.
    private func stikDebugTimeLeft(generation: Int) -> TimeInterval? {
        guard !Task.isCancelled, generation == stikDebugGeneration, case .waiting(let deadline) = status.call
        else { return nil }
        let now = waitClock()
        if now < deadline { return deadline - now }
        let attachmentRead = applicationActive
        if attachmentRead { readDebugger() }
        lookAtWait(at: now, attachmentRead: attachmentRead)
        return nil
    }

    /// A look at the wait with what is read now, or, with `attachmentRead`
    /// false, without a read of the attachment: true while it goes on. When
    /// the wait ends, so do the tasks of the call, the deadline's among them.
    @discardableResult
    private func lookAtWait(at now: TimeInterval, attachmentRead: Bool = true) -> Bool {
        let before = status.call
        switch status.waited(at: now, homeShowing: homeShowingWithGuest, attachmentRead: attachmentRead) {
        case .keepWaiting:
            return true
        case .debuggerAttached:
            stopStikDebugTasks()
            prepareIfAttached()
            host?.jitAnnounceWaitEnded()
            return false
        case .over:
            stopStikDebugTasks()
            announceTimeout(from: before)
            if case .waiting = before, case .none = status.call { host?.jitWaitEndedQuietly() }
            return false
        }
    }

    /// The application announces the call's end in a timeout, once, and a
    /// debugger that attaches later is watched for.
    private func announceTimeout(from before: StikDebugCall) {
        guard case .waiting = before, case .timedOut = status.call else { return }
        host?.jitAnnounceTimeout()
        watchForLateAttach()
    }

    /// Watches for a debugger that attaches after the call timed out: the
    /// person confirms in StikDebug and comes back, and the attach lands a few
    /// seconds later, with no further turn of the application to show it.
    /// Home keeps offering the call again, and Start is not held, but a
    /// debugger that is attached is prepared for as at any other look. The
    /// attachment is read every poll interval for one wait limit, while the
    /// call stands timed out, Home shows with a guest and the application is
    /// the active one, and never otherwise: each of those ends the watch at
    /// once, and the next activation (`settleStikDebugWait`) begins it again.
    /// A debugger that a computer attaches after the limit, with Home in front
    /// throughout, is served at the next activation: the limit keeps a
    /// timed-out Home from waking the process for ever.
    private func watchForLateAttach() {
        stikDebugWatch?.cancel()
        stikDebugWatch = nil
        guard watchesForLateAttach else { return }
        let generation = stikDebugGeneration
        let until = waitClock() + StikDebugRequest.waitLimit
        let sleep = watchSleep
        stikDebugWatch = Task { [weak self] in
            repeat {
                await sleep(StikDebugRequest.pollInterval)
            } while self?.lookForLateAttach(generation: generation, until: until) == true
        }
    }

    private var watchesForLateAttach: Bool {
        guard case .timedOut = status.call else { return false }
        return applicationActive && homeShowingWithGuest
    }

    /// One look of the watch, after its sleep: true while it goes on. It
    /// reads nothing once it can no longer serve what it finds. A debugger
    /// that is attached is prepared for, which ends the call's words.
    private func lookForLateAttach(generation: Int, until: TimeInterval) -> Bool {
        guard !Task.isCancelled, generation == stikDebugGeneration, watchesForLateAttach, waitClock() < until,
            readDebugger()
        else { return false }
        guard status.debuggerAttached else { return true }
        prepareIfAttached()
        return false
    }

    /// Stops the tasks of the call: the open that has not answered, the poll,
    /// the deadline and the watch for a late attach.
    private func stopStikDebugTasks() {
        stikDebugOpening?.cancel()
        stikDebugPoll?.cancel()
        stikDebugDeadline?.cancel()
        stikDebugWatch?.cancel()
        stikDebugGeneration += 1
    }

    /// A start, or Home going away, ends the call and its wait: the guest
    /// starts on the engine it would have, and nothing polls while it runs.
    public func endStikDebugWait() {
        stopStikDebugTasks()
        status.endedWait()
    }

    /// The application left the front or came back. A wait that goes on only
    /// pauses its poll while the application is not the active one (the tap
    /// itself makes it inactive, and the call is still in flight), so nothing
    /// is read meanwhile and the deadline still ends the wait; on the return
    /// the check for an attached debugger has run first, and the poll goes on
    /// if the wait does, to its deadline. A call that timed out has no poll
    /// but the watch for a late attach, which begins again at the return. The
    /// poll and the watch never outlive the active state, whatever the call
    /// stands at when the application resigns: a refresh as it resigns can
    /// have ended the call already.
    public func settleStikDebugWait() {
        guard applicationActive else {
            stikDebugPoll?.cancel()
            stikDebugWatch?.cancel()
            return
        }
        switch status.call {
        case .waiting: startStikDebugPoll()
        case .timedOut: watchForLateAttach()
        case .none: break
        }
    }

    #if DEBUG
    /// Waits for the poll of the wait, if still under way; a call that the
    /// system has not answered is not waited for.
    public func waitForStikDebugCall() async {
        await stikDebugPoll?.value
    }
    #endif

    // MARK: The preparation

    /// Installs the application's display-frame wait and defers its launch
    /// request until the first screen has had a frame. Activation and Home
    /// callbacks can arrive before then.
    public func deferLaunchPreparation(
        standard: JitShape? = nil,
        waitForFrame: @escaping @MainActor () async -> Void,
        prepare: @escaping @MainActor () -> Void
    ) {
        guard status.available else { return }
        if let standard { jitStandard = standard }
        self.waitForFrame = waitForFrame
        launchPreparation = prepare
        refresh()
    }

    /// Called when the root screen appears, or when a start reaches the
    /// screen before the launch wait completes. Only one call prepares.
    public func firstScreenAppeared() async {
        await completeLaunchPreparation()
    }

    private func completeLaunchPreparation(before deadline: TimeInterval? = nil) async {
        guard launchPreparation != nil, !Task.isCancelled else { return }
        refresh()
        if status.debuggerAttached { await waitForFrame?() }
        guard !Task.isCancelled, deadline.map({ waitClock() < $0 }) ?? true,
            let prepare = launchPreparation else { return }
        launchPreparation = nil
        prepare()
    }

    /// Asks the debugger attached to the application for what the JIT needs,
    /// as often as it is called and once for each answer that a retry could
    /// change: the memory is prepared for the guest (`standard` while there is
    /// none, or when `replacingGuest` says the launch is about to make
    /// another), or, for a launch that keeps the interpreting engine, the
    /// debugger is told to go. Nothing is asked of a debugger that is not
    /// attached, of one that already prepared the memory or failed to, or
    /// while a request is under way. The work is off the main thread, Home
    /// does not wait for it, and a start that comes while it runs waits for
    /// it.
    ///
    /// An application calls it after its first frame, when it becomes the
    /// active one with Home showing, and when Home's JIT card appears:
    /// StikDebug spins until it is served and the system ends it within a
    /// minute, and it may attach to the application after it opened. It is
    /// never called for Home while the guest runs: the engine cannot change
    /// mid-run, and the request stops every thread until the debugger serves
    /// it.
    public func prepareIfAttached(standard: JitShape? = nil, replacingGuest: Bool = false) {
        if let standard { jitStandard = standard }
        if launchPreparation != nil {
            refresh()
            return
        }
        guard let shape = (replacingGuest ? nil : guestShape) ?? jitStandard else { return }
        askDebugger(for: shape)
    }

    /// The request to the attached debugger for a guest of `shape`: the task
    /// that is under way, or the one this call starts, or nil for nothing.
    @discardableResult
    public func askDebugger(for shape: JitShape) -> Task<Void, Never>? {
        guard status.available, let driver else { return nil }
        if let jitWork { return jitWork }
        refresh()
        guard launchPreparation == nil, let request = status.request(for: shape) else { return nil }
        let callBeforeRequest = status.call
        status.began(request)
        // The memory is being prepared: a call to StikDebug has done its part.
        if case .prepare = request {
            stopStikDebugTasks()
            clearRememberedChoice()
            startQuestion?.update(reason: .stillPreparing)
        }
        let waitForFrame = waitForFrame
        let work = Task { [weak self] in
            if case .prepare = request {
                await waitForFrame?()
                guard driver.jitDebuggerAttached() else {
                    self?.requestEnded(request, answer: .noDebugger, shape: shape)
                    return
                }
            }
            let answer = await driver.prepareJit(wanted: request.wantsJit, shape: shape)
            self?.requestEnded(request, answer: answer, shape: shape)
        }
        jitWork = work
        // The poll consumes the wait before it asks. On activation the
        // preparation itself consumes it, and the host can now see the work.
        if case .waiting = callBeforeRequest, case .prepare = request {
            host?.jitAnnounceWaitEnded()
        }
        return work
    }

    private func requestEnded(_ request: JitRequest, answer: JitAnswer, shape: JitShape) {
        status.ended(request, with: answer)
        if case .prepare = request { lastPrepareAnswer = answer }
        jitWork = nil
        switch (request, answer) {
        case (.prepare, .ready):
            say("JIT prepared for \(shape.memoryMiB) MiB, \(shape.processorCount) vCPUs")
        case (.detach, _):
            say("this launch keeps the \(engineName) engine; the debugger was told to detach")
        case (.prepare, _):
            say("JIT was not prepared (\(answer))")
        }
        refresh()
        updateStartQuestion()
        askingStart?.wakePreparationWait()
    }

    /// A line of the coordinator's own, with the application's name.
    private func say(_ sentence: String) {
        console(Self.consoleLine(prefix: logPrefix, sentence))
    }

    /// Waits for the request to the debugger, if it is still under way.
    public func waitForJit() async {
        await jitWork?.value
    }

    /// A request to the debugger is under way. The runtime stops every thread
    /// of the process while it serves one, so a guest must not begin before
    /// it ends; an application that waits for it can stop waiting when its
    /// start is stopped, which `waitForJit` cannot.
    public var requestInFlight: Bool { jitWork != nil }

    // MARK: Starts that ask

    public enum AskingStartResult: Equatable, Sendable {
        case jit
        case withoutJit(JitStartFallback, JitFallbackChoice)
        case stopped
    }

    /// Decides a start using its frozen shape, superseding any active decision. With a bound,
    /// only the start's wait ends at the deadline. The preparation continues.
    ///
    /// Supply the app's launch-generation check in `isCurrent` and call
    /// `stopAskingStart()` when invalidating a start to release it immediately.
    /// `present` can answer .stop immediately if the app cannot show the
    /// question. A serving attach can call `askDebugger(for: question.shape)`.
    public func decideStartAsking(
        _ shape: JitShape, boundSeconds: TimeInterval? = nil,
        isCurrent: @MainActor () -> Bool = { true },
        present: @MainActor (JitQuestion) -> Void
    ) async -> AskingStartResult {
        guard !Task.isCancelled, isCurrent() else { return .stopped }
        stopAskingStart()
        let start = AskingStart()
        askingStart = start
        defer {
            if askingStart === start {
                askingStart = nil
                preparingJit = false
            }
        }
        let deadline = boundSeconds.map { waitClock() + $0 }
        return await withTaskCancellationHandler {
            await settleAskingStart(shape, start: start, deadline: deadline, isCurrent: isCurrent, present: present)
        } onCancel: {
            Task { @MainActor in start.stop() }
        }
    }

    /// Releases the active decision, including a question already presented.
    /// The shared debugger preparation can still finish for a later start.
    public func stopAskingStart() {
        askingStart?.stop()
    }

    private func settleAskingStart(
        _ shape: JitShape, start: AskingStart, deadline: TimeInterval?,
        isCurrent: @MainActor () -> Bool, present: @MainActor (JitQuestion) -> Void
    ) async -> AskingStartResult {
        guard !Task.isCancelled, !start.stopped, isCurrent() else { return .stopped }
        if launchPreparation != nil, deadline.map({ waitClock() < $0 }) ?? true {
            await start.waitForLaunchFrame { [self] in await completeLaunchPreparation(before: deadline) }
        }
        guard !Task.isCancelled, !start.stopped, isCurrent() else { return .stopped }
        let timedOut: Bool
        if let deadline, waitClock() >= deadline {
            timedOut = jitWork != nil
        } else {
            timedOut = await waitForStartPreparation(shape, start: start, deadline: deadline, isCurrent: isCurrent)
        }
        guard !Task.isCancelled, !start.stopped, isCurrent() else { return .stopped }

        refresh()
        let current = statusForStart(shape)
        guard !Task.isCancelled, !start.stopped, isCurrent() else { return .stopped }
        guard !current.nextStartUsesJit else { return .jit }
        let reason = startFallbackReason(current)
        guard current.policy == .automatic else {
            return fallbackResult(current, reason: reason, choice: .stated, timedOut: timedOut)
        }
        guard current.available, current.hasJitIntent, case .unavailable(let questionReason) = reason else {
            return fallbackResult(current, reason: reason, choice: .none)
        }
        if remembersStartWithoutJit {
            return fallbackResult(current, reason: reason, choice: .remembered)
        }

        let question = JitQuestion(
            shape: shape, reason: questionReason,
            preparationExceededBound: questionReason == .stillPreparing && (deadline.map { waitClock() >= $0 } ?? false))
        startQuestion = question
        start.question = question
        defer { if startQuestion === question { startQuestion = nil } }
        present(question)
        let resolution = await question.waitForAnswer()
        guard !Task.isCancelled, !start.stopped, isCurrent() else { return .stopped }
        switch resolution.answer {
        case .jit: return .jit
        case .stop: return .stopped
        case .withoutJit:
            // A new preparation can begin in the same turn as the answer.
            if startQuestion === question { remembersStartWithoutJit = true }
            return fallbackResult(current, reason: .unavailable(resolution.reason), choice: .asked)
        }
    }

    /// Call once at handoff, after the app has checked that the start still
    /// goes ahead. A decision alone writes no start line.
    public func logStartDecision(_ result: AskingStartResult) {
        switch result {
        case .jit: say("JIT ready")
        case .withoutJit(let fallback, _):
            if let line = fallback.line { log(line) }
        case .stopped: break
        }
    }

    /// Returns true if preparation was still pending at the start's bound.
    private func waitForStartPreparation(
        _ shape: JitShape, start: AskingStart, deadline: TimeInterval?, isCurrent: @MainActor () -> Bool
    ) async -> Bool {
        defer { if askingStart === start { preparingJit = false } }
        var retried = false
        while askDebugger(for: shape) != nil {
            if case .preparing = status.region { preparingJit = true }
            while jitWork != nil {
                guard !Task.isCancelled, !start.stopped, isCurrent() else { return false }
                if let deadline, waitClock() >= deadline { return true }
                await start.waitForPreparationPoll(sleep: waitSleep)
            }
            guard !Task.isCancelled, !start.stopped, isCurrent(), !retried, status.region == .unprepared,
                deadline.map({ waitClock() < $0 }) ?? true
            else { return false }
            retried = true
        }
        return false
    }

    @MainActor
    private final class AskingStart {
        private(set) var stopped = false
        var question: JitQuestion?
        private var launchFrame: Task<Void, Never>?
        private var preparationWaiter: CheckedContinuation<Void, Never>?
        private var poll: Task<Void, Never>?

        func waitForLaunchFrame(_ complete: @escaping @MainActor () async -> Void) async {
            let task = Task { await complete() }
            launchFrame = task
            defer { launchFrame = nil }
            await task.value
        }

        func waitForPreparationPoll(sleep: @escaping @MainActor (Duration) async -> Void) async {
            guard !stopped, !Task.isCancelled else { return }
            await withCheckedContinuation { continuation in
                preparationWaiter = continuation
                poll = Task { [weak self] in
                    await sleep(JitCoordinator.startPollInterval)
                    if !Task.isCancelled { self?.wakePreparationWait() }
                }
            }
        }

        func wakePreparationWait() {
            poll?.cancel()
            poll = nil
            preparationWaiter?.resume()
            preparationWaiter = nil
        }

        func stop() {
            stopped = true
            launchFrame?.cancel()
            wakePreparationWait()
            question?.answer(.stop)
        }
    }

    private func statusForStart(_ shape: JitShape) -> JitStatus {
        var current = status
        current.read(
            debuggerAttached: status.debuggerAttached, guest: shape, memoryFitsGuest: memoryFits(shape))
        return current
    }

    private func startFallbackReason(_ current: JitStatus) -> JitStartFallback.Reason {
        if case .preparing = current.region, current.available, !current.policy.keepsGadgets {
            return .unavailable(.stillPreparing)
        }
        switch current.fallbackWhenNotUsed {
        case .unsupported: return .unavailable(.unsupported)
        case .disabled: return .disabled
        case .otherSettings: return .unavailable(.otherSettings)
        case .failed: return .unavailable(preparationUnsupported ? .unsupported : .failed)
        case .noDebugger, .ready, nil:
            return current.call == .timedOut && !current.hasJitIntent ? .timedOut : .unavailable(.noDebugger)
        }
    }

    private func fallbackResult(
        _ current: JitStatus, reason: JitStartFallback.Reason, choice: JitFallbackChoice, timedOut: Bool = false
    ) -> AskingStartResult {
        let line: String?
        switch choice {
        case .none, .stated:
            line = timedOut || reason == .unavailable(.stillPreparing)
                ? JitAnswer.preparationTimedOutLog : fallbackLine(current)
        case .asked, .remembered:
            line = reason.log(application: logPrefix, engine: engineName, choice: choice)
        }
        return .withoutJit(JitStartFallback(reason: reason, line: line), choice)
    }

    private func updateStartQuestion() {
        guard let question = startQuestion else { return }
        let current = statusForStart(question.shape)
        if current.nextStartUsesJit {
            question.answer(.jit)
        } else if case .unavailable(let reason) = startFallbackReason(current) {
            question.update(reason: reason)
        }
    }

    private func clearRememberedChoice() {
        guard turningOnAgainClearsChoice else { return }
        remembersStartWithoutJit = false
        // An answered question may still be resuming. Its choice predates
        // this new attempt and must not be remembered when it resumes.
        if startQuestion?.resolution != nil { startQuestion = nil }
    }

    // MARK: Starts with the original decision API

    /// What a start does about the JIT for a guest of `shape`; true when the
    /// guest boots on it. A request that is under way finishes first, and the
    /// boot says "Preparing JIT" meanwhile; a debugger that is attached and
    /// was not asked yet is asked here (Split View or a debugger attached
    /// from the computer gives the application no sign), and a launch that
    /// keeps the interpreting engine lets an attached debugger go, so that the
    /// guest does not run under it. A start that cannot have the JIT runs
    /// without it and never fails; the application's own sentence says why.
    public func startOnJit(_ shape: JitShape) async -> Bool {
        await decideStart(shape, ticket: nil)
    }

    /// The start itself, unbounded when `ticket` is nil. A bounded start has
    /// a ticket, and acts only while the ticket lets it: once its time is up
    /// it neither asks the debugger again, nor says anything, nor writes
    /// state, whatever the preparation it waited for answers. It returns
    /// whether the guest boots on the JIT, and says it in the ticket too.
    @discardableResult
    private func decideStart(_ shape: JitShape, ticket: StartTicket?) async -> Bool {
        guard mayDecide(ticket) else { return false }
        await completeLaunchPreparation(before: ticket?.deadline)
        guard status.available else {
            // Where the JIT is not offered the start still says so when the
            // application asks for the sentence.
            guard mayDecide(ticket) else { return false }
            lastStartFallback = status.fallbackWhenNotUsed
            if let line = fallbackLine(status) { log(line) }
            ticket?.settle(.withoutJit(lastStartFallback ?? .noDebugger))
            return false
        }
        // A bounded start whose time is already up, because the process was
        // held between the start and this first turn, asks and writes nothing.
        guard mayDecide(ticket) else { return false }
        // A request that ended because its debugger had gone leaves the memory
        // unprepared, and another debugger may have attached while the answer
        // was on its way: it is asked once more.
        var retried = false
        while let work = askDebugger(for: shape) {
            if case .preparing = status.region { preparingJit = true }
            await work.value
            guard mayDecide(ticket) else { return false }
            guard !retried, status.region == .unprepared else { break }
            retried = true
        }
        // From here to the end nothing is awaited: what the start decides it
        // settles in the same turn.
        guard mayDecide(ticket) else { return false }
        preparingJit = false
        refresh()
        var current = status
        current.read(
            debuggerAttached: status.debuggerAttached, guest: shape, memoryFitsGuest: memoryFits(shape))
        if current.nextStartUsesJit {
            lastStartFallback = nil
            say("JIT ready")
            ticket?.settle(.jit)
            return true
        }
        lastStartFallback = current.fallbackWhenNotUsed
        if let line = fallbackLine(current) { log(line) }
        ticket?.settle(.withoutJit(lastStartFallback ?? .noDebugger))
        return false
    }

    /// Whether a start may act now: an unbounded one always; a bounded one
    /// while it is running and its deadline has not come. A bounded start
    /// that finds its time up expires here, and does nothing more.
    private func mayDecide(_ ticket: StartTicket?) -> Bool {
        guard let ticket else { return true }
        guard ticket.isRunning else { return false }
        if waitClock() >= ticket.deadline {
            expire(ticket)
            return false
        }
        return true
    }

    /// A bounded start's time is up: the boot screen's "Preparing JIT" ends,
    /// and the preparation itself goes on.
    private func expire(_ ticket: StartTicket) {
        guard ticket.isRunning else { return }
        ticket.expire()
        preparingJit = false
    }

    /// How a bounded start ended (`startOnJit(_:boundSeconds:)`).
    public enum StartResult: Equatable, Sendable {
        /// The memory is prepared for the guest: the start runs on the JIT.
        case jit
        /// The start runs without the JIT, for this reason.
        case withoutJit(JitAnswer)
        /// The preparation was still under way when the bound passed: the
        /// start goes on without waiting, and the preparation goes on too.
        case timedOut
    }

    /// How often a bounded start looks whether the preparation has finished.
    public static let startPollInterval = Duration.milliseconds(50)

    /// A start that never waits for the preparation longer than
    /// `boundSeconds` of the wait's clock: it is `startOnJit` with a deadline.
    /// The start decides once, before the deadline, or is over at it: a
    /// preparation that answers at or after the deadline is not the start's
    /// answer, and the start does nothing with it. When the bound passes the
    /// boot screen's "Preparing JIT" ends, the application's fallback sentence
    /// is not logged (the application says what it makes of `timedOut`), and
    /// the preparation itself is left to finish, so that a later start finds
    /// its result.
    public func startOnJit(_ shape: JitShape, boundSeconds: TimeInterval) async -> StartResult {
        let ticket = StartTicket(deadline: waitClock() + boundSeconds)
        Task { await decideStart(shape, ticket: ticket) }
        while ticket.isRunning {
            if waitClock() >= ticket.deadline {
                expire(ticket)
                break
            }
            await waitSleep(Self.startPollInterval)
        }
        return ticket.result ?? .timedOut
    }

    /// A bounded start's say over its own end: the decision settles it, or
    /// its deadline expires it, whichever comes first, and the other then does
    /// nothing.
    @MainActor
    private final class StartTicket {
        let deadline: TimeInterval
        private(set) var result: StartResult?
        private(set) var isRunning = true

        init(deadline: TimeInterval) {
            self.deadline = deadline
        }

        func settle(_ result: StartResult) {
            guard isRunning else { return }
            self.result = result
            isRunning = false
        }

        func expire() {
            isRunning = false
        }
    }
}

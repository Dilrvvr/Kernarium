// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdint>

namespace uml::audio {

/* An engine that is stale, or whose output node reports no format, is not
 * started as it is. */
[[nodiscard]] constexpr bool mustReplaceEngine(bool stale, bool routeUp) noexcept
{
    return stale || !routeUp;
}

/* Whether the host output's engine may be started as it is. An AVAudioEngine
 * is bound to the output route it was made on. While the app is in the
 * background with its session inactive, iOS takes that route away: the
 * engine's output node then reports no format, starting it fails for the rest
 * of the run, and nothing done to that engine (reconnecting it, preparing it
 * again, taking the session again) brings it back. Only an engine made after
 * the route is there again works, so an engine that was caught by the loss is
 * replaced, never started.
 *
 * Releasing a stream and taking the session back is routine in the
 * foreground, and does not harm the engine, so it does not replace it; the
 * evidence does: the output node has no format, an engine configuration change
 * arrived while the sink held no session, or a start failed. */
class EngineHealth final {
public:
    /* The engine is replaced before it is started. `routeUp` is whether its
     * output node reports a format. */
    [[nodiscard]] bool mustReplace(bool routeUp) const noexcept
    {
        return mustReplaceEngine(stale_, routeUp);
    }

    [[nodiscard]] bool stale() const noexcept { return stale_; }

    void invalidate() noexcept { stale_ = true; }

    /* A fresh engine took the place of the old one. */
    void replaced() noexcept { stale_ = false; }

    /* The engine, or the audio route under it, changed. `fromEngine` is true
     * for the engine's own configuration-change notification and false for a
     * route change of the session; `sessionHeld` is whether the sink held the
     * session when it arrived. An engine's notification without the session
     * means the route went with it, and an output node without a format
     * means the route is gone, whoever said so. */
    void configurationChanged(
        bool fromEngine, bool sessionHeld, bool routeUp) noexcept
    {
        if (!routeUp || (fromEngine && !sessionHeld))
            stale_ = true;
    }

private:
    bool stale_ {};
};

/* Whether a stream that is set up again makes the output's engine stale, so
 * that the next start the session allows begins on a fresh one. On iOS an
 * engine that played a stream and is kept for the next one can stall for most
 * of a second at its first play after the session's category changes under it,
 * which a recording starting over the reopened playback does; an engine made
 * for the stream does not. It is a matter of the stream's second set up and
 * later ones, in front: the first set up finds an engine that has played
 * nothing, a restart with no new parameters keeps the engine and the session
 * (ReleaseDeferral), and a mode that is not the front one starts nothing of
 * its own accord. macOS keeps the engine. `wasSetUp` is whether the sink was
 * set up when the new set up came, which a reset undoes. The mark is only
 * ever made: an engine that is stale already stays so. */
[[nodiscard]] constexpr bool replaceEngineWhenSetUpAgain(
    bool ios, bool wasSetUp, bool inFront) noexcept
{
    return ios && wasSetUp && inFront;
}

/* How long a sink whose output cannot start yet keeps asking, and how often.
 * The route comes back some seconds after the app returns, and nothing
 * announces it, so a sink that starts into a missing route plays muted (the
 * stream keeps its clock) and starts the output again with a fresh engine every
 * `routeRetryInterval`, on the poll that already asks whether another app let
 * go of the session. The same wait covers a session the system would not
 * activate at a start that is not an interruption (the app is not yet active
 * when the guest resumes). After `routeWaitLimit` the output has failed and the
 * usual failure notice is given; only a later change of the route or a new
 * start asks again. */
inline constexpr std::chrono::seconds routeRetryInterval(1);
inline constexpr std::chrono::seconds routeWaitLimit(15);

/* The wait's budget is awake time. A look at the wait that comes this long
 * after the one before it (three polls) means the thread did not run: the app
 * was suspended, and the clock the wait reads counts through a suspension. */
inline constexpr std::chrono::seconds routeWaitGap(3);

/* What the sink waits for. It names the cause in its notices, so that a log
 * tells a refused activation from a missing route. */
enum class WaitCause : std::uint8_t {
    // The output node has no route.
    route,
    // The system would not activate the session.
    session,
    // The output of a stream with a cushion did not start or restart.
    restart,
};

/* The deadline of that wait. A wait ends when the output runs, when the stream
 * stops, is released or is configured again, and when an interruption takes
 * the stream: the interruption owns the mute then, has its own way back, and
 * the route is asked about afresh when it ends, with a full limit.
 *
 * Its budget is awake time: `look` moves the deadline on by a gap that was a
 * suspension, and owes one attempt, which comes before any expiry, so that a
 * wait that slept through a suspension never expires at the wake with no
 * attempt made.
 *
 * A wait remembers whether the app was behind the screen at any time while it
 * lasted (`noticed`), for the debt its expiry leaves (FrontRetry). The wait
 * that pays that debt (`retry`) is asked for once and owes none, whatever the
 * app does while it lasts. */
class RouteWait final {
public:
    using Clock = std::chrono::steady_clock;

    static constexpr auto limit = routeWaitLimit;
    static constexpr auto gap = routeWaitGap;

    /* Starts waiting at `now`, unless a wait is under way: asking again does
     * not extend it, but says what is awaited now. `behindTheScreen` is
     * whether the app was not in front when the wait began (FrontRetry);
     * `retry` is that the wait is the one that pays such a debt. */
    void begin(Clock::time_point now, WaitCause cause, bool behindTheScreen = false,
        bool retry = false) noexcept {
        cause_ = cause;
        if (!waiting_) {
            waiting_ = true;
            since_ = now;
            looked_ = now;
            owed_ = false;
            behind_ = behindTheScreen;
            retry_ = retry;
        }
    }

    /* The app's mode is seen to be `inFront` or not. A wait that has begun
     * in front and then lost the screen is a wait behind it from then on. */
    void noticed(bool inFront) noexcept {
        if (waiting_ && !retry_ && !inFront)
            behind_ = true;
    }

    void end() noexcept
    {
        waiting_ = false;
        owed_ = false;
    }

    [[nodiscard]] bool waiting() const noexcept { return waiting_; }

    [[nodiscard]] WaitCause cause() const noexcept { return cause_; }

    // The app was not in front when the wait began, or at some time since.
    [[nodiscard]] bool wasBehind() const noexcept {
        return waiting_ && behind_;
    }

    // The wait is the one that pays the debt of a wait that ended behind the screen.
    [[nodiscard]] bool retrying() const noexcept {
        return waiting_ && retry_;
    }

    /* The wait is looked at, on the device thread, at every turn and wherever
     * a call that may have blocked ended (a failure site, the beginning of an
     * interruption). When more than `gap` passed since the last look the
     * thread was not running: all
     * of that but the interval of an ordinary turn is not budget, and the
     * answer is how long the gap was (zero for an ordinary turn). One attempt
     * is owed before the wait may expire, unless its budget was spent before
     * the gap: a thread that stalls again and again then never keeps a wait
     * from ending. */
    [[nodiscard]] Clock::duration look(Clock::time_point now) noexcept
    {
        if (!waiting_)
            return Clock::duration::zero();
        const auto passed = now - looked_;
        const bool spent = looked_ - since_ >= limit;
        looked_ = now;
        if (passed <= gap)
            return Clock::duration::zero();
        since_ += passed - routeRetryInterval;
        if (!spent)
            owed_ = true;
        return passed;
    }

    /* An attempt to start the output was made, or the poll that makes it
     * found it must not (another app plays). */
    void attempted() noexcept { owed_ = false; }

    [[nodiscard]] bool attemptOwed() const noexcept { return owed_; }

    [[nodiscard]] bool expired(Clock::time_point now) const noexcept
    {
        return waiting_ && !owed_ && now - since_ >= limit;
    }

private:
    bool waiting_ {};
    bool owed_ {};
    bool behind_ {};
    bool retry_{};
    WaitCause cause_ {WaitCause::route};
    Clock::time_point since_ {};
    Clock::time_point looked_ {};
};

/* What a failed start or restart of the output is. A stream with the cushion's
 * slots on iOS waits for the output in the mute, with the wait's deadline, so
 * that the sound it holds is kept; only the expiry gives up. Everything else
 * fails as it always did: a stream with no cushion, a platform with no mute to
 * wait in, and a failure that is an exception. */
enum class FailureAction : std::uint8_t {
    // The output fails: its periods go back, the session is given back.
    fail,
    // The output waits and is asked again.
    wait,
    // The wait's deadline has passed: the wait ends (see ExpiryAction).
    expire,
};

[[nodiscard]] constexpr FailureAction failureAction(bool cushionSlots,
    bool muteAvailable, bool raised, bool expired) noexcept
{
    if (!cushionSlots || !muteAvailable || raised)
        return FailureAction::fail;
    return expired ? FailureAction::expire : FailureAction::wait;
}

/* How a wait whose deadline passed ends, whoever sees it, the poll or a site:
 * every ticket is retired, once (the wait is over, so no second look finds it
 * expired), the session is given back, the failure is said, and the stream
 * keeps running, so that the next change of the route or the next start asks
 * the output again. */
struct ExpiryAction final {
    // The player stops and the engine pauses first, so that the periods that
    // go back are not played later and no output runs without a session.
    bool stopOutput {};
    bool retireTickets {};
    bool releaseSession {};
    bool sayFailure {};
    bool keepRunning {};
    bool endWait {};

    [[nodiscard]] constexpr bool operator==(const ExpiryAction&) const noexcept =
        default;
};

[[nodiscard]] constexpr ExpiryAction expiryAction() noexcept
{
    return {.stopOutput = true,
        .retireTickets = true,
        .releaseSession = true,
        .sayFailure = true,
        .keepRunning = true,
        .endWait = true};
}

/* The output that a wait behind the screen gave up on, or that would not start
 * there, is asked for once more when the app is in front again. Behind the
 * screen the output can fail for reasons that are over when the person
 * returns: the app was suspended past a wait's deadline, or the session or the
 * engine's start was refused to an app that was not active (RouteWait). A
 * stream that goes on playing to no output until the person pauses and plays
 * again is the result, so the expiry of such a wait leaves one debt, which the
 * first look in front pays: the output waits again, with a full limit of its
 * own, through the poll that declines while another app plays, and with the
 * guards that an attempt the system did not advise has (guardsActivation): the
 * retry does not take the sound from another app, except under the sink's
 * claim in front (frontClaim: the system ended an interruption, and the output
 * has not played since), which takes the session whatever plays. That wait
 * owes nothing: an output that cannot come back is asked once for each wait
 * that was behind the screen at some time, and for each start that failed
 * there, never in a loop. A wait that was in front throughout, and every other
 * failure, asks again only by a change of the route or a new start. */
class FrontRetry final {
public:
    /* The output failed by the expiry of a wait that awaited `cause`; the
     * debt is owed only if the wait was behind the screen at some time. */
    void failed(bool wasBehind, WaitCause cause) noexcept {
        owed_ = wasBehind;
        cause_ = cause;
    }

    // Any other failure, and anything that makes the debt moot.
    void cleared() noexcept { owed_ = false; }

    [[nodiscard]] bool owed() const noexcept { return owed_; }

    // What the wait that is asked again awaits.
    [[nodiscard]] WaitCause cause() const noexcept { return cause_; }

    /* Whether to ask the output again now, once: the app is in front (the
     * effective mode, so not while the host holds the guest), the stream runs
     * and its output is still failed, and nothing else owns the output (an
     * interruption, a mute, a thread taking the session back). A stream that
     * stopped or whose output works again owes nothing. */
    [[nodiscard]] bool due(bool inFront, bool running, bool failedNow,
        bool owned) noexcept
    {
        if (!owed_)
            return false;
        if (!running || !failedNow) {
            owed_ = false;
            return false;
        }
        if (!inFront || owned)
            return false;
        owed_ = false;
        return true;
    }

private:
    bool owed_ {};
    WaitCause cause_ {WaitCause::route};
};

/* What the muted sink does at a turn of the device thread, from what it knows.
 * Nothing activates a session unless the stream runs and is muted (the guest's
 * stop ends both), no attempt is made over one in flight, an expired wait ends
 * before it asks again, and an attempt waits for the poll and for the other
 * apps to be quiet. */
enum class PollAction : std::uint8_t {
    idle,
    // The wait ends (ExpiryAction).
    expire,
    // The session and the engine are taken back, on another thread.
    attempt,
    // The poll was due and another app plays: no attempt.
    declined,
};

struct PollInputs final {
    bool running {};
    bool muted {};
    bool resumptionInFlight {};
    bool interrupted {};
    bool expired {};
    bool pollDue {};
    bool otherAudioPlaying {};
};

[[nodiscard]] constexpr PollAction pollAction(const PollInputs& in) noexcept
{
    if (!in.running || !in.muted)
        return PollAction::idle;
    if (!in.resumptionInFlight && !in.interrupted && in.expired)
        return PollAction::expire;
    if (in.resumptionInFlight || !in.pollDue)
        return PollAction::idle;
    return in.otherAudioPlaying ? PollAction::declined : PollAction::attempt;
}

/* Whether the thread that takes the session back may activate it. An attempt
 * the system did not advise (the poll's, or the end of an interruption with no
 * advice to resume) checks that no other app plays immediately before, inside
 * the session's own guard, which is the only place that keeps another app's
 * session from being taken; one that the system advised is not asked again. */
[[nodiscard]] constexpr bool mayActivate(
    bool unadvised, bool otherAudioPlaying) noexcept
{
    return !unadvised || !otherAudioPlaying;
}

/* Whether the poll's attempts, and the hand-back of what they started, check
 * that no other app plays: those of a stream with the cushion's sound, and
 * those of the wait that pays a debt (FrontRetry), whatever the stream: the
 * app comes back to a session that another app may have taken meanwhile. An
 * attempt under the sink's claim in front does not check. */
[[nodiscard]] constexpr bool guardsActivation(bool cushionStream, bool retryWait) noexcept {
    return cushionStream || retryWait;
}

/* Whether a change of the engine's configuration prepares the engine that
 * is kept. Preparing may activate the session of its own accord, before the
 * poll has asked whether another app plays, so the wait that pays a debt
 * and holds no session does not prepare: its attempt starts a new engine. */
[[nodiscard]] constexpr bool mayPrepareEngine(
    bool stale, bool retryWait, bool sessionHeld) noexcept {
    return !stale && (!retryWait || sessionHeld);
}

/* How an attempt to take the session and the engine back, made on another
 * thread, ended. */
enum class ResumeResult : std::uint8_t {
    // The system would not activate the session: another app still holds it.
    sessionRefused,
    // The activation was not made: what it was decided on moved (the session
    // was taken again, the mode is paused or the host holds the guest).
    superseded,
    // The session is active and the output has no route.
    noRoute,
    engineFailed,
    // The engine runs.
    ready,
};

enum class HandbackAction : std::uint8_t {
    // Stay muted and ask again after the next poll.
    stayMuted,
    // Stay muted and ask again at once: what the attempt started is obsolete.
    askAgain,
    // The session is ours; wait for the route, with the deadline.
    waitForRoute,
    fail,
    play,
};

/* What the device thread does with the attempt's result. A result is obsolete
 * when an interruption began since the attempt started (the interruption owns
 * the stream again, whatever the attempt found) or, for an engine that runs,
 * when the engine's configuration or the route changed since (the engine the
 * attempt started may be gone already), or another app plays
 * (`otherAudioPlaying` is read only where the attempt is guarded:
 * guardsActivation). */
[[nodiscard]] constexpr HandbackAction handback(ResumeResult result,
    bool interruptedSince, bool changedSince,
    bool otherAudioPlaying = false) noexcept
{
    if (interruptedSince)
        return HandbackAction::stayMuted;
    switch (result) {
    case ResumeResult::sessionRefused:
    case ResumeResult::superseded:
        return HandbackAction::stayMuted;
    case ResumeResult::noRoute:
        return HandbackAction::waitForRoute;
    case ResumeResult::engineFailed:
        return HandbackAction::fail;
    case ResumeResult::ready:
        // The session is already taken; another app that plays is a reason to
        // stay muted, not to play over it.
        if (otherAudioPlaying)
            return HandbackAction::stayMuted;
        return changedSince ? HandbackAction::askAgain : HandbackAction::play;
    }
    return HandbackAction::fail;
}

/* What the held pause looks at. Media the person paused is held by the output
 * at once; once the application says the card it shows for it is paused, the
 * engine pauses too, with everything queued kept, so that the system shows
 * that the app is not playing. */
struct HeldPauseInputs final {
    // The host holds the stream's media.
    bool held {};
    // The application says the media session is paused, in the media mode.
    bool confirmed {};
    bool running {};
    bool faulted {};
    // A mute or a rest owns the queued periods.
    bool muted {};
    bool interrupted {};
    // A thread is taking the session or starting the engine.
    bool resuming {};
};

[[nodiscard]] constexpr bool heldPauseDue(const HeldPauseInputs& in) noexcept
{
    return in.held && in.confirmed && in.running && !in.faulted && !in.muted &&
        !in.interrupted && !in.resuming;
}

/* What became of an engine start made off the device thread when a hold ended,
 * and what moved while it was under way. */
struct HeldStartReport final {
    ResumeResult result {ResumeResult::ready};
    // An interruption began since, or a mute owns the queued periods.
    bool interrupted {};
    // The output is paused now (or the host holds the guest).
    bool paused {};
    // A pause that has ended since asked the thread to give up.
    bool cancelled {};
    // The host holds the media again, or the stream stopped.
    bool heldAgain {};
    // The engine or the route changed under the start.
    bool changed {};
    // The session the thread took is still good.
    bool claimed {true};
    // The engine that would not start raised, which is terminal.
    bool raised {};
    // Starts made since the hold ended, this one included.
    int starts {1};
};

enum class HeldStartAction : std::uint8_t {
    // The player resumes with what it holds.
    play,
    // The media stays paused: nothing plays.
    stay,
    // A mute or an interruption owns the queue: what the thread started stops.
    halt,
    // The output is paused: the plan stops it and gives the session back.
    applyPause,
    // The change is dealt with first, and the start is made again.
    followChange,
    // What the start was decided on moved: make it again.
    again,
    waitForSession,
    waitForRoute,
    fail,
};

// Starts after which a hold's end waits for the output instead of trying on.
inline constexpr int maximumHeldStarts = 3;

/* An engine that would not start behind media that is paused again, or a
 * stream that stopped, has nothing to play: the queue stays, and the next end
 * of the hold starts again. Anything else fails the output. */
[[nodiscard]] constexpr bool heldFailureKeeps(
    const HeldStartReport& report) noexcept
{
    return report.heldAgain && !report.raised && !report.interrupted &&
        !report.paused;
}

[[nodiscard]] constexpr HeldStartAction heldStartDone(
    const HeldStartReport& report) noexcept
{
    if (report.result == ResumeResult::engineFailed) {
        return heldFailureKeeps(report) ? HeldStartAction::stay
                                        : HeldStartAction::fail;
    }
    if (report.interrupted)
        return HeldStartAction::halt;
    if (report.paused)
        return HeldStartAction::applyPause;
    if (report.heldAgain)
        return HeldStartAction::stay;
    switch (report.result) {
    case ResumeResult::sessionRefused:
        return HeldStartAction::waitForSession;
    case ResumeResult::noRoute:
        return HeldStartAction::waitForRoute;
    case ResumeResult::superseded:
    case ResumeResult::ready:
    case ResumeResult::engineFailed:
        break;
    }
    if (report.result == ResumeResult::superseded || report.cancelled ||
        !report.claimed) {
        return report.starts < maximumHeldStarts
            ? HeldStartAction::again
            : HeldStartAction::waitForSession;
    }
    // A route that keeps moving is waited for, as a missing one is: following
    // the change after the last start would start on the device thread.
    if (report.changed) {
        return report.starts < maximumHeldStarts
            ? HeldStartAction::followChange
            : HeldStartAction::waitForRoute;
    }
    return HeldStartAction::play;
}

} // namespace uml::audio

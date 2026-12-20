// SPDX-License-Identifier: GPL-2.0-or-later

#include "playback_mute_clock.hpp"
#include "playback_output_recovery.hpp"
#include "require.hpp"

#include <chrono>

namespace {

using uml::audio::EngineHealth;
using uml::audio::expiryAction;
using uml::audio::ExpiryAction;
using uml::audio::FailureAction;
using uml::audio::failureAction;
using uml::audio::FrontRetry;
using uml::audio::guardsActivation;
using uml::audio::handback;
using uml::audio::HandbackAction;
using uml::audio::heldPauseDue;
using uml::audio::HeldPauseInputs;
using uml::audio::HeldStartAction;
using uml::audio::heldStartDone;
using uml::audio::HeldStartReport;
using uml::audio::maximumHeldStarts;
using uml::audio::mayActivate;
using uml::audio::mayPrepareEngine;
using uml::audio::mustReplaceEngine;
using uml::audio::MuteClock;
using uml::audio::PollAction;
using uml::audio::pollAction;
using uml::audio::PollInputs;
using uml::audio::replaceEngineWhenSetUpAgain;
using uml::audio::ResumeResult;
using uml::audio::RouteWait;
using uml::audio::WaitCause;
using uml::testing::require;
using namespace std::chrono;

const RouteWait::Clock::time_point origin {seconds(1000)};

// An engine is started as it is only when it is trusted and its output node
// reports a route.
void anEngineWithoutARouteIsNeverStarted()
{
    require(!mustReplaceEngine(false, true), "a trusted engine with a route runs");
    require(mustReplaceEngine(false, false),
        "an output node with no format is replaced, not started");
    require(mustReplaceEngine(true, true), "a stale engine is replaced");
    require(mustReplaceEngine(true, false), "and so is one with no route too");

    EngineHealth health;
    require(!health.mustReplace(true) && !health.stale(),
        "a new engine is fit to start");
    require(health.mustReplace(false), "unless its route is gone");
}

// Releasing a stream does not touch the engine's health; evidence does.
void evidenceMakesAnEngineStale()
{
    EngineHealth health;
    health.configurationChanged(true, true, true);
    require(!health.stale(),
        "the engine's own change with the session held and a route is routine");
    health.configurationChanged(false, false, true);
    require(!health.stale(),
        "a route change of the session says nothing about the engine while "
        "its output still has a route");

    health.configurationChanged(true, false, true);
    require(health.stale() && health.mustReplace(true),
        "the engine's own change with no session held means the route went "
        "with it");
    health.replaced();
    require(!health.stale() && !health.mustReplace(true),
        "a fresh engine is fit to start");

    health.configurationChanged(false, true, false);
    require(health.stale(),
        "a change that leaves the output node without a route stales the "
        "engine, whoever reported it");
    health.replaced();

    health.invalidate();
    require(health.mustReplace(true), "a failed start invalidates the engine");
}

// A stale mark stays until the engine is replaced: a later routine change does
// not clear it.
void aStaleMarkOutlivesRoutineChanges()
{
    EngineHealth health;
    health.invalidate();
    health.configurationChanged(true, true, true);
    require(health.stale(), "a routine change does not make an engine trusted");
    health.replaced();
    require(!health.stale(), "only a replacement does");
}

// The wait for the route is bounded, asking again does not extend it, and it
// can be begun again once it has ended.
void theWaitForTheRouteIsBounded()
{
    RouteWait wait;
    require(!wait.waiting() && !wait.expired(origin + hours(1)),
        "a sink that is not waiting never expires");

    wait.begin(origin, WaitCause::route);
    require(wait.waiting(), "the wait begins");
    require(!wait.expired(origin + RouteWait::limit - nanoseconds(1)),
        "it has not expired a nanosecond before its limit");
    require(wait.expired(origin + RouteWait::limit),
        "it expires at its limit");

    wait.begin(origin + RouteWait::limit - seconds(1), WaitCause::route);
    require(wait.expired(origin + RouteWait::limit),
        "asking again does not extend a wait that is under way");

    wait.end();
    require(!wait.waiting() && !wait.expired(origin + hours(1)),
        "a wait that has ended does not expire");

    const auto later = origin + minutes(5);
    wait.begin(later, WaitCause::route);
    require(!wait.expired(later + RouteWait::limit - nanoseconds(1)) &&
            wait.expired(later + RouteWait::limit),
        "a new wait has a full limit of its own");
}

// The limit and the cadence are the named constants the sink uses.
void theBoundAndTheCadenceAreNamed()
{
    require(uml::audio::routeWaitLimit == seconds(15) &&
            RouteWait::limit == uml::audio::routeWaitLimit,
        "the wait for the output is bounded at 15 s");
    require(uml::audio::routeRetryInterval == seconds(1),
        "and asks again once a second");
    require(uml::audio::routeWaitGap == seconds(3) &&
            RouteWait::gap == uml::audio::routeWaitGap,
        "a look that comes three seconds late was a suspension");
}

// A wait says what it awaits, and asking again with another cause changes
// that without extending the deadline.
void aWaitSaysWhatItAwaits()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::session);
    require(wait.cause() == WaitCause::session, "a refused session is awaited");
    wait.begin(origin + seconds(5), WaitCause::route);
    require(wait.cause() == WaitCause::route,
        "and the route once the session is there");
    require(wait.expired(origin + RouteWait::limit),
        "the deadline stays that of the first request");
}

// An interruption ends a wait, and the route is asked about afresh, with a
// full limit, when the interruption ends.
void anInterruptionRestartsTheDeadline()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::route);
    wait.end();
    require(!wait.expired(origin + hours(1)),
        "an interruption that outlasts the limit expires nothing");
    const auto resumed = origin + minutes(2);
    wait.begin(resumed, WaitCause::route);
    require(!wait.expired(resumed + RouteWait::limit - nanoseconds(1)) &&
            wait.expired(resumed + RouteWait::limit),
        "the route is asked about with a full limit of its own");
}

// What the device thread does with the result of the thread that takes the
// session and the engine back.
void aHandbackActsOnWhatIsCurrent()
{
    auto act = [](ResumeResult result, bool interrupted, bool changed) {
        return handback(result, interrupted, changed);
    };
    require(act(ResumeResult::ready, false, false) == HandbackAction::play,
        "an engine that runs plays");
    require(act(ResumeResult::ready, false, true) == HandbackAction::askAgain,
        "an engine the route or its configuration changed under while it "
        "started is asked for again, not played");
    require(act(ResumeResult::noRoute, false, false) ==
            HandbackAction::waitForRoute,
        "a session that took with no route waits for the route, with the "
        "deadline");
    require(act(ResumeResult::noRoute, false, true) ==
            HandbackAction::waitForRoute,
        "whatever changed meanwhile");
    require(act(ResumeResult::sessionRefused, false, false) ==
            HandbackAction::stayMuted,
        "a session another app holds stays muted");
    require(act(ResumeResult::engineFailed, false, false) ==
            HandbackAction::fail,
        "an engine that would not start is a failure");
    for (const auto result : {ResumeResult::sessionRefused, ResumeResult::noRoute,
             ResumeResult::engineFailed, ResumeResult::ready}) {
        require(act(result, true, false) == HandbackAction::stayMuted &&
                act(result, true, true) == HandbackAction::stayMuted,
            "an interruption that began meanwhile owns the stream again, "
            "whatever the result was");
    }
}


// What a failed start or restart is, from what the sink knows. A stream with
// the cushion's slots on iOS waits; every other stream fails as before.
void aFailedStartIsAWaitOnlyForACushionStreamOnIos()
{
    require(failureAction(true, true, false, false) == FailureAction::wait,
        "a stream with the cushion's slots waits for the output");
    require(failureAction(true, true, false, true) == FailureAction::expire,
        "and ends the wait when its deadline has passed");
    for (const bool expired : {false, true}) {
        require(failureAction(false, true, false, expired) ==
                FailureAction::fail,
            "a stream without the cushion's slots fails as it always did");
        require(failureAction(true, false, false, expired) ==
                FailureAction::fail,
            "so does one on a platform with no mute to wait in");
        require(failureAction(true, true, true, expired) == FailureAction::fail,
            "and an exception is terminal");
    }
}

// An expiry is one action, whoever sees it: the poll or a site.
void anExpiryRetiresOnceAndKeepsTheStreamRunning()
{
    const ExpiryAction action = expiryAction();
    require(action.stopOutput && action.retireTickets &&
            action.releaseSession && action.sayFailure && action.keepRunning &&
            action.endWait,
        "the wait ends: the output stopped, tickets retired, the session given "
        "back, the failure said, the stream still running");

    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    const auto due = origin + RouteWait::limit;
    // The poll sees it first, and applies the action: the wait is over.
    require(failureAction(true, true, false, wait.expired(due)) ==
            FailureAction::expire,
        "a site that fails past the deadline gets the same action");
    wait.end();
    // Nothing is retired a second time: no one finds the wait expired again.
    require(!wait.expired(due + seconds(1)) &&
            failureAction(true, true, false, wait.expired(due + seconds(1))) ==
                FailureAction::wait,
        "once ended, a wait is not found expired again, and a failure after "
        "it is a new wait, not a second expiry");
}

// The deadline belongs to the wait: a hand-back that did not play ends the
// mute, and the wait it was in goes on with its first deadline.
void aHandbackThatDidNotPlayKeepsTheFirstDeadline()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    // The sink keeps the wait before the hand-back ends it.
    const RouteWait carried = wait;
    wait.end();
    const auto later = origin + seconds(9);
    require(!wait.waiting(), "the hand-back ended the wait");
    // The player would not play: the wait goes on, from what was kept.
    wait = carried;
    wait.begin(later, WaitCause::restart);
    require(wait.waiting() &&
            !wait.expired(origin + RouteWait::limit - nanoseconds(1)),
        "the wait is still under way");
    require(wait.expired(origin + RouteWait::limit),
        "and expires at the first deadline, not nine seconds later");
    // Without the kept wait the same failure would have a fresh limit.
    RouteWait fresh;
    fresh.begin(later, WaitCause::restart);
    require(!fresh.expired(origin + RouteWait::limit),
        "(a wait begun again at the failure would have been given a full "
        "limit)");
}

// The wait's budget is awake time: a gap far beyond the poll's interval was a
// suspension and is no budget; an ordinary turn, however late, is.
void aSuspensionIsNotBudget()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    auto at = origin;
    for (int turn = 0; turn < 10; ++turn) {
        at += seconds(1);
        require(wait.look(at) == RouteWait::Clock::duration::zero(),
            "a poll an interval after the last is an ordinary turn");
    }
    at += RouteWait::gap;
    require(wait.look(at) == RouteWait::Clock::duration::zero(),
        "a turn that is as late as the gap allows is still awake time");
    // That turn ended at 13 s of the wait; 4 s remain.
    require(!wait.expired(origin + RouteWait::limit - nanoseconds(1)) &&
            wait.expired(origin + RouteWait::limit),
        "ordinary turns, late or not, move no deadline");

    const auto woke = at + seconds(60);
    require(wait.look(woke) == seconds(60),
        "a look a minute after the last says how long it was");
    require(!wait.expired(woke + seconds(1)),
        "the minute was not budget: the wait is not expired at the wake");
    wait.attempted();
    // The turn that the look found late is awake: 59 s of the 60 were not.
    require(!wait.expired(origin + RouteWait::limit + seconds(59) -
                nanoseconds(1)) &&
            wait.expired(origin + RouteWait::limit + seconds(59)),
        "the deadline moved on by the minute less its ordinary turn");
}

// A wake gets one attempt before any expiry, also from a wait that was nearly
// over when the app stopped.
void aWakeIsOwedOneAttemptBeforeAnExpiry()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    auto at = origin;
    for (int turn = 0; turn < 14; ++turn) {
        at += seconds(1);
        (void)wait.look(at);
    }
    const auto woke = at + seconds(40);
    require(wait.look(woke) == seconds(40), "the thread slept");
    require(wait.attemptOwed(), "an attempt is owed");
    // The wait had 1 s left when it slept; 15 s later it is still not
    // expired, until the attempt was made.
    require(!wait.expired(woke + RouteWait::limit + seconds(1)),
        "no expiry before the attempt");
    wait.attempted();
    require(!wait.attemptOwed() && wait.expired(woke + seconds(1)),
        "and the attempt having been made, the deadline (1 s on) is due");

    // An ordinary turn owes nothing.
    RouteWait quiet;
    quiet.begin(origin, WaitCause::restart);
    for (int turn = 1; turn <= 14; ++turn)
        (void)quiet.look(origin + seconds(turn));
    require(!quiet.attemptOwed() && quiet.expired(origin + seconds(15)),
        "no gap, nothing owed: the expiry is due at its limit");
    // A wait that ends owes nothing to the next one.
    wait.end();
    wait.begin(woke, WaitCause::route);
    (void)wait.look(woke + seconds(100));
    wait.end();
    wait.begin(woke + seconds(200), WaitCause::route);
    require(!wait.attemptOwed() && !wait.expired(woke + seconds(200)),
        "a new wait owes nothing of the last one's sleep");
    // Nothing is looked at, or owed, while no wait is under way.
    wait.end();
    require(wait.look(woke + seconds(500)) ==
                RouteWait::Clock::duration::zero() &&
            !wait.attemptOwed() && !wait.expired(woke + seconds(500)),
        "a stream that is not waiting has no sleep to count");
}

// Work that took the thread seconds, inside one turn, is no gap: a held wait
// whose player keeps saying it will not play, 2 s a time, plus the poll's
// second, is a wait that ends at its limit, not one that is taken for a
// suspension at every turn and never ends.
void aSlowFailingStartIsNoSuspension()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    auto at = origin;
    int turns = 0;
    bool suspended = false;
    while (!wait.expired(at) && turns < 30) {
        at += seconds(1);
        suspended = suspended ||
            wait.look(at) != RouteWait::Clock::duration::zero();
        wait.attempted();
        // The hand-back: the player's start, which says no. The failure site
        // looks at the wait before it tests the deadline.
        at += milliseconds(2050);
        suspended = suspended ||
            wait.look(at) != RouteWait::Clock::duration::zero();
        ++turns;
    }
    require(!suspended, "two seconds of the thread's own work are no gap");
    require(wait.expired(at) && turns <= 6,
        "the wait ends at its limit: 5 turns of 3.05 s, not never");
}

// A thread that stalls again and again, a little beyond the gap, does not keep
// the wait for ever: each stall costs the wait the stall, not the turn it
// came in, whether it is starved of the processor or suspended.
void stallsThatRecurDoNotKeepAWaitForEver()
{
    for (const auto stall : {milliseconds(3100), milliseconds(4000)}) {
        RouteWait wait;
        wait.begin(origin, WaitCause::restart);
        auto at = origin;
        int turns = 0;
        while (!wait.expired(at) && turns < 40) {
            at += stall;
            (void)wait.look(at);
            // The poll asked, or found another app playing.
            wait.attempted();
            ++turns;
        }
        require(wait.expired(at), "the wait ends");
        require(turns <= 16, "after the awake time it was given, 15 turns");
    }

    // A gap that comes after the budget was spent owes nothing: an attempt
    // that was in flight hid the expiry, and the stall ends nothing.
    RouteWait spent;
    spent.begin(origin, WaitCause::restart);
    auto time = origin;
    for (int turn = 0; turn < 16; ++turn) {
        time += seconds(1);
        (void)spent.look(time);
    }
    time += seconds(5);
    require(spent.look(time) == seconds(5), "a stall");
    require(!spent.attemptOwed() && spent.expired(time),
        "the budget was spent before it: no attempt is owed, the wait ends");
}

// A call that blocked across a suspension and failed (a failure site looks
// before it tests the deadline): the minute it slept is no budget, and an
// attempt comes before the wait ends.
void aFailureAfterABlockingCallDoesNotEndAWaitForTheTimeItSlept()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    (void)wait.look(origin + seconds(1));
    const auto at = origin + seconds(61);
    require(wait.look(at) == seconds(60), "the failure site finds the gap");
    require(!wait.expired(at), "and the wait is not found expired by it");
    wait.attempted();
    require(!wait.expired(at), "which the minute is no part of");
}

// A wait that an interruption ends while the app was asleep reports its gap to
// the look that comes before it ends (the sink looks there, and restarts the
// mute's clock), and none to the look that comes after.
void aWaitThatAnInterruptionEndsReportsItsGapBefore()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    require(wait.look(origin + seconds(1)) ==
            RouteWait::Clock::duration::zero(),
        "an ordinary turn");
    const auto woke = origin + seconds(61);
    require(wait.look(woke) == seconds(60), "the look before it ends");
    wait.end();
    require(wait.look(woke + seconds(1)) == RouteWait::Clock::duration::zero(),
        "after it ended there is nothing to look at");
}

// The mute's catch-up is awake time too: periods that fell due while the
// thread slept were not played, and are not completed in a burst at the wake.
void aCatchUpOverAGapCompletesNothing()
{
    MuteClock clock(48000, 2048);
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    clock.restart(origin);
    // An ordinary turn completes what is due, one period every 42.7 ms.
    auto at = origin + milliseconds(500);
    require(wait.look(at) == RouteWait::Clock::duration::zero(),
        "an ordinary turn");
    int completed = 0;
    while (clock.take(at))
        ++completed;
    require(completed == 11, "an ordinary turn catches up with its periods");

    const auto woke = at + seconds(30);
    const auto gap = wait.look(woke);
    require(gap == seconds(30), "the thread slept");
    // What the sink does with the gap: the schedule starts again.
    if (gap != RouteWait::Clock::duration::zero())
        clock.restart(woke);
    completed = 0;
    while (clock.take(woke))
        ++completed;
    require(completed == 0, "nothing is completed for the gap");
    require(clock.deadline() == woke + nanoseconds(42'666'666),
        "the periods go on from the wake");
    while (clock.take(woke + milliseconds(100)))
        ++completed;
    require(completed == 2, "at the rate of real audio from there");
}

// A wait ends for good when the guest stops its stream, and nothing takes the
// session after it.
void nothingActivatesAfterTheGuestsStop()
{
    PollInputs in;
    in.running = true;
    in.muted = true;
    in.pollDue = true;
    require(pollAction(in) == PollAction::attempt,
        "a muted, running stream asks again when the poll is due");
    in.running = false;
    require(pollAction(in) == PollAction::idle,
        "the guest's stop ends the asking");
    in.expired = true;
    require(pollAction(in) == PollAction::idle,
        "and ends the expiry with it");
    in.running = true;
    in.muted = false;
    require(pollAction(in) == PollAction::idle &&
            pollAction({.running = true, .muted = false, .expired = true,
                .pollDue = true}) == PollAction::idle,
        "a stream that is not muted asks for nothing");
}

// The poll's turn: an expired wait ends before it asks again, an attempt in
// flight is not asked over, and another app's session is not taken.
void thePollEndsAnExpiredWaitBeforeItAsksAgain()
{
    PollInputs in;
    in.running = true;
    in.muted = true;
    in.pollDue = true;
    in.expired = true;
    require(pollAction(in) == PollAction::expire,
        "an expired wait ends");
    in.interrupted = true;
    require(pollAction(in) == PollAction::attempt,
        "an interruption ends a wait, so it is never reported as an expiry");
    in.interrupted = false;
    in.resumptionInFlight = true;
    require(pollAction(in) == PollAction::idle,
        "an attempt in flight is waited for, before the expiry and the poll");
    in = PollInputs {.running = true, .muted = true};
    require(pollAction(in) == PollAction::idle,
        "nothing is asked before the poll is due");
    in.pollDue = true;
    in.otherAudioPlaying = true;
    require(pollAction(in) == PollAction::declined,
        "the poll does not take the session while another app plays");
}

// After an expiry the stream still runs: the next change or start asks
// again, with a limit of its own.
void aStartAfterAnExpiryWaitsAgain()
{
    RouteWait wait;
    wait.begin(origin, WaitCause::restart);
    require(wait.expired(origin + RouteWait::limit), "the wait expired");
    wait.end();
    require(expiryAction().keepRunning,
        "the expiry kept the stream running, so a change restarts it");
    const auto next = origin + minutes(3);
    require(failureAction(true, true, false, wait.expired(next)) ==
            FailureAction::wait,
        "a failure at the next start is a wait, not an expiry");
    wait.begin(next, WaitCause::restart);
    require(!wait.expired(next + RouteWait::limit - nanoseconds(1)) &&
            wait.expired(next + RouteWait::limit),
        "with a full limit of its own");
}

// The other-audio check comes before the session is taken, for an attempt
// made from a wait; at the hand-back it can only keep the stream muted.
void anotherAppsSessionIsNotTaken()
{
    require(!mayActivate(true, true),
        "an attempt from a wait does not take the session while another app "
        "plays");
    require(mayActivate(true, false), "and takes it when none does");
    require(mayActivate(false, true),
        "an attempt the system advised is not asked again");
    require(handback(ResumeResult::ready, false, false, true) ==
            HandbackAction::stayMuted,
        "at the hand-back another app that plays keeps the stream muted");
    require(handback(ResumeResult::ready, false, false, false) ==
            HandbackAction::play,
        "and none lets it play");
    require(handback(ResumeResult::ready, false, true, true) ==
            HandbackAction::stayMuted,
        "ahead of a change that asks again");
    require(handback(ResumeResult::engineFailed, false, false, true) ==
            HandbackAction::fail,
        "an engine that did not start is not made a wait of by it");
}

// The engine pauses with held media only once the card it shows is paused,
// and never while something else owns the engine or the queue.
void onlyAConfirmedPausePausesTheEngine()
{
    constexpr HeldPauseInputs due {
        .held = true, .confirmed = true, .running = true};
    require(heldPauseDue(due), "a confirmed pause of held media pauses");
    const auto but = [&](auto change) {
        auto inputs = due;
        change(inputs);
        return heldPauseDue(inputs);
    };
    require(!but([](auto& in) { in.held = false; }),
        "media the host does not hold plays on");
    require(!but([](auto& in) { in.confirmed = false; }),
        "a Pause the guest has not answered, or refused, pauses no engine");
    require(!but([](auto& in) { in.running = false; }), "no stopped stream");
    require(!but([](auto& in) { in.faulted = true; }), "no failed output");
    require(!but([](auto& in) { in.muted = true; }), "the mute owns it");
    require(!but([](auto& in) { in.interrupted = true; }),
        "the interruption owns it");
    require(!but([](auto& in) { in.resuming = true; }),
        "a thread owns the engine");
}

// A start made when a hold ends plays only if nothing moved while it was made,
// and whatever it found, the stream is left with something that goes on: a
// player, an owner of the output, another start within the bound, a bounded
// wait, or a failure.
void aHeldStartPlaysOnlyWhatIsStillWanted()
{
    require(maximumHeldStarts == 3, "three starts, then the wait");
    using Action = HeldStartAction;
    for (const auto result : {ResumeResult::ready, ResumeResult::noRoute,
             ResumeResult::sessionRefused, ResumeResult::superseded,
             ResumeResult::engineFailed}) {
        for (unsigned flags = 0; flags < 128U; ++flags) {
            for (int starts = 0; starts <= maximumHeldStarts + 1; ++starts) {
                const HeldStartReport r {
                    .result = result,
                    .interrupted = (flags & 1U) != 0,
                    .paused = (flags & 2U) != 0,
                    .cancelled = (flags & 4U) != 0,
                    .heldAgain = (flags & 8U) != 0,
                    .changed = (flags & 16U) != 0,
                    .claimed = (flags & 32U) == 0,
                    .raised = (flags & 64U) != 0,
                    .starts = starts,
                };
                const auto action = heldStartDone(r);
                const bool failed = result == ResumeResult::engineFailed;
                const bool keeps = r.heldAgain && !r.raised &&
                    !r.interrupted && !r.paused;
                require((action == Action::fail) == (failed && !keeps),
                    "an engine that would not start fails the output, except "
                    "behind media paused again");
                require(!failed || action == Action::fail ||
                        action == Action::stay,
                    "and behind that nothing else is done");
                require((action != Action::again &&
                            action != Action::followChange) ||
                        starts < maximumHeldStarts,
                    "another start is made only within the bound");
                const bool owned =
                    r.interrupted || r.paused || r.heldAgain;
                require((action == Action::play) ==
                        (result == ResumeResult::ready && !owned &&
                            !r.cancelled && r.claimed && !r.changed),
                    "only a start that found everything as it was decided on "
                    "plays");
                if (failed)
                    continue;
                if (r.interrupted) {
                    require(action == Action::halt,
                        "an interruption owns the output");
                } else if (r.paused) {
                    require(action == Action::applyPause,
                        "a quiesced guest's output stops");
                } else if (r.heldAgain) {
                    require(action == Action::stay,
                        "a second Pause or a stop keeps the media where it is");
                } else if (result == ResumeResult::sessionRefused) {
                    require(action == Action::waitForSession,
                        "another app holds the session");
                } else if (result == ResumeResult::noRoute) {
                    require(action == Action::waitForRoute, "no route yet");
                } else if (result == ResumeResult::superseded ||
                    r.cancelled || !r.claimed) {
                    require(action == (starts < maximumHeldStarts
                                    ? Action::again
                                    : Action::waitForSession),
                        "a decision that moved is taken again, and not for "
                        "ever");
                } else if (r.changed) {
                    require(action == (starts < maximumHeldStarts
                                    ? Action::followChange
                                    : Action::waitForRoute),
                        "a change of the route is followed by another start, "
                        "and a route that keeps moving is waited for");
                }
            }
        }
    }
}


// What the sink does when a wait ends: it reads where the wait began before it
// ends it, leaves the debt that only a wait behind the screen owes, and says
// what the wait awaited.
void expire(RouteWait& wait, FrontRetry& retry)
{
    const bool wasBehind = wait.wasBehind();
    const auto cause = wait.cause();
    retry.failed(wasBehind, cause);
    wait.end();
}

// A wait that began behind the screen remembers it for as long as it lasts, and
// asking again, from anywhere, does not change where it began.
void aWaitRemembersWhereItBegan()
{
    RouteWait wait;
    require(!wait.wasBehind(), "no wait began anywhere");
    wait.begin(origin, WaitCause::session, true);
    wait.begin(origin + seconds(1), WaitCause::route, false);
    require(wait.wasBehind(), "asking again in front does not move the beginning of the wait");
    wait.end();
    require(!wait.wasBehind(), "a wait that ended began nowhere");
    wait.begin(origin + seconds(5), WaitCause::session);
    require(!wait.wasBehind(), "a wait begins in front unless said");
    wait.end();
    wait.begin(origin + seconds(9), WaitCause::session, true);
    wait.begin(origin + seconds(10), WaitCause::route, true);
    require(wait.wasBehind() && wait.cause() == WaitCause::route, "and says what it awaits now");
}

// Behind the screen the app was suspended past the wait's deadline: the wait
// ran out with no look, so the minutes of the suspension counted. Back in front
// the output is asked for once more, and the wait that asks begins in front.
void aSuspendedWaitIsAskedAgainOnceInFront()
{
    RouteWait wait;
    FrontRetry retry;
    wait.begin(origin, WaitCause::session, true);
    // The thread did not run for twelve minutes: nothing looked at the wait.
    const auto thawed = origin + minutes(12);
    require(wait.expired(thawed), "the wait counted the suspension and ended");
    expire(wait, retry);
    require(retry.owed() && retry.cause() == WaitCause::session,
        "the failure left a debt for the session it awaited");

    // The first looks after the thaw find the app behind the screen still.
    require(!retry.due(false, true, true, false) && retry.owed(),
        "the sink asks nothing while the app is not in front");
    require(!retry.due(false, true, true, false) && retry.owed(),
        "and the debt waits");
    // The mode says front.
    require(retry.due(true, true, true, false), "in front it asks");
    require(!retry.owed() && !retry.due(true, true, true, false),
        "once");

    // The wait it begins is a wait in front, with a full limit of its own.
    wait.begin(thawed, retry.cause(), false, true);
    require(wait.waiting() && !wait.wasBehind(), "it begins in front");
    require(!wait.expired(thawed + RouteWait::limit - nanoseconds(1)) &&
            wait.expired(thawed + RouteWait::limit),
        "with the full limit");
}

// The asking is the mute's poll: it declines while another app plays, takes the
// session when that app is quiet, and a wait that other app outlasts ends as a
// failure that asks no more.
void theRetryNeverTakesTheSoundFromAnotherApp()
{
    RouteWait wait;
    FrontRetry retry;
    wait.begin(origin, WaitCause::session, true);
    const auto thawed = origin + minutes(2);
    expire(wait, retry);
    require(retry.due(true, true, true, false), "front: the retry is due");
    wait.begin(thawed, retry.cause(), false, true);
    auto at = thawed;
    // The first look of the wait's poll finds another app playing.
    const PollInputs playing {.running = true,
        .muted = true,
        .pollDue = true,
        .otherAudioPlaying = true};
    require(pollAction(playing) == PollAction::declined,
        "another app that plays is not asked for the session");
    int declined = 0;
    while (!wait.expired(at)) {
        require(pollAction({.running = true,
                    .muted = true,
                    .expired = wait.expired(at),
                    .pollDue = true,
                    .otherAudioPlaying = true}) == PollAction::declined,
            "every poll of the wait declines");
        wait.attempted();
        ++declined;
        at += seconds(1);
    }
    require(declined == 15, "for the wait's whole limit");
    require(pollAction({.running = true,
                .muted = true,
                .expired = true,
                .pollDue = true,
                .otherAudioPlaying = true}) == PollAction::expire,
        "and then the wait ends");
    expire(wait, retry);
    require(!retry.owed() && !retry.due(true, true, true, false),
        "a wait that began in front owes nothing: no loop");

    // The other app is quiet in the middle of a wait: the poll takes the session.
    FrontRetry second;
    RouteWait again;
    again.begin(thawed, WaitCause::session, true);
    expire(again, second);
    require(second.due(true, true, true, false), "due again");
    again.begin(at, second.cause(), false, true);
    require(pollAction({.running = true,
                .muted = true,
                .pollDue = true,
                .otherAudioPlaying = false}) == PollAction::attempt,
        "the output is asked for as soon as no other app plays");
}

// An output whose route never comes back fails again after its one retry, and
// stays failed until a change of the route or a start: each person's return to
// the front owes nothing more.
void aRouteThatNeverComesBackIsAskedOnce()
{
    RouteWait wait;
    FrontRetry retry;
    auto at = origin;
    wait.begin(at, WaitCause::route, true);
    at += RouteWait::limit;
    require(wait.expired(at), "behind the screen the wait ended");
    expire(wait, retry);
    int asked = 0;
    for (int fronts = 0; fronts < 5; ++fronts) {
        // The app goes behind the screen and comes back.
        require(!retry.due(false, true, true, false), "behind: no ask");
        at += minutes(1);
        if (retry.due(true, true, true, false)) {
            ++asked;
            wait.begin(at, retry.cause(), false, true);
            at += RouteWait::limit;
            require(wait.expired(at), "the route did not come back");
            expire(wait, retry);
        }
    }
    require(asked == 1, "the route was asked for once, not once a return");
    require(expiryAction().keepRunning,
        "the stream runs on, failed, as before");
}

// A wait that ended in front, any other failure, a stream that stopped and an
// output that plays again owe nothing; something else that owns the output, or
// a host that holds the guest, keeps the debt for later.
void onlyAWaitBehindTheScreenLeavesADebt()
{
    RouteWait wait;
    FrontRetry retry;
    wait.begin(origin, WaitCause::restart, false);
    expire(wait, retry);
    require(!retry.owed() && !retry.due(true, true, true, false),
        "a wait that ended in front owes nothing");

    wait.begin(origin, WaitCause::restart, true);
    expire(wait, retry);
    retry.cleared();
    require(!retry.due(true, true, true, false),
        "another failure after it owes nothing");

    wait.begin(origin, WaitCause::restart, true);
    expire(wait, retry);
    require(!retry.due(true, false, true, false) && !retry.owed(),
        "a stream that stopped owes nothing");
    wait.begin(origin, WaitCause::restart, true);
    expire(wait, retry);
    require(!retry.due(true, true, false, false) && !retry.owed(),
        "an output that plays again owes nothing");

    wait.begin(origin, WaitCause::restart, true);
    expire(wait, retry);
    require(!retry.due(true, true, true, true) && retry.owed(),
        "an interruption, a mute or a thread taking the session owns the "
        "output: the debt waits");
    require(!retry.due(false, true, true, false) && retry.owed(),
        "so does a host that holds the guest (the mode is not front)");
    require(retry.due(true, true, true, false), "and is paid when it ends");
}

// Each output owes for itself, once, and one output's failure or retry leaves
// the other alone.
void twoOutputsAreAskedEachOnce()
{
    RouteWait firstWait;
    RouteWait secondWait;
    FrontRetry first;
    FrontRetry second;
    firstWait.begin(origin, WaitCause::session, true);
    secondWait.begin(origin + seconds(2), WaitCause::route, true);
    expire(firstWait, first);
    require(!second.owed(), "the second output has not failed");
    expire(secondWait, second);
    require(first.cause() == WaitCause::session &&
            second.cause() == WaitCause::route,
        "each asks for what it waited for");

    require(first.due(true, true, true, false), "the first asks");
    require(!first.due(true, true, true, false), "once");
    require(second.owed() && second.due(true, true, true, false),
        "the second asks for itself");
    require(!second.due(true, true, true, false), "once");

    // The first output fails again in front; the second plays.
    firstWait.begin(origin + minutes(1), first.cause(), false, true);
    expire(firstWait, first);
    require(!first.owed(), "a wait of the retry owes nothing");
    FrontRetry third;
    RouteWait thirdWait;
    thirdWait.begin(origin, WaitCause::route, true);
    expire(thirdWait, third);
    require(!first.due(true, true, true, false) &&
            third.due(true, true, true, false),
        "a debt of another output is not paid by the first's look");
}

// The app leaves the front while a wait that began in front is under way, and the app is suspended past the
// deadline: the wait was behind the screen at some time, so its expiry leaves the debt a wait that began there does.
void aWaitThatLeftTheFrontOwesTheDebt() {
    RouteWait wait;
    FrontRetry retry;
    wait.begin(origin, WaitCause::session, false);
    wait.noticed(true);
    require(!wait.wasBehind(), "in front throughout, it was never behind");
    wait.noticed(false);
    require(wait.wasBehind(), "the app left the front while the wait went on");
    wait.noticed(true);
    require(wait.wasBehind(), "and coming back does not undo it");
    // The thread did not run for twelve minutes.
    require(wait.expired(origin + minutes(12)));
    expire(wait, retry);
    require(retry.owed() && retry.cause() == WaitCause::session, "the expiry left a debt");
    require(retry.due(true, true, true, false), "paid in front");

    // A wait that ends does not carry it into the next one.
    wait.begin(origin + minutes(20), WaitCause::route, false);
    require(!wait.wasBehind(), "the next wait began in front");
    // What is noticed with no wait under way is nothing.
    wait.end();
    wait.noticed(false);
    wait.begin(origin + minutes(30), WaitCause::route, false);
    require(!wait.wasBehind(), "a look at the mode with no wait is not remembered");
}

// The wait that pays the debt owes none, whatever the app does while it lasts: an output that cannot come back is
// asked once.
void theRetryWaitOwesNothingWhateverTheAppDoes() {
    RouteWait wait;
    FrontRetry retry;
    wait.begin(origin, WaitCause::session, false, true);
    require(wait.retrying() && !wait.wasBehind());
    wait.noticed(false);
    require(wait.retrying() && !wait.wasBehind(),
        "the app left the front during the retry: the retry stays ineligible");
    expire(wait, retry);
    require(!retry.owed() && !retry.due(true, true, true, false), "no second retry");
    require(!wait.retrying(), "a wait that ended is no retry");
    wait.begin(origin + minutes(1), WaitCause::session, false);
    require(!wait.retrying(), "and the next one begins as an ordinary wait");
    // Asking again from anywhere does not make a running wait a retry, or the retry an ordinary wait.
    wait.begin(origin + minutes(1) + seconds(1), WaitCause::route, false, true);
    require(!wait.retrying(), "an ordinary wait stays one");
    wait.end();
    wait.begin(origin + minutes(2), WaitCause::route, false, true);
    wait.begin(origin + minutes(2) + seconds(1), WaitCause::session, false, false);
    require(wait.retrying(), "and a retry stays one");
}

// The retry's attempts have the guards of an attempt the system did not advise, on every stream: the front poll saw
// quiet, and another app may have resumed while the attempt waited for the session. Streams with no cushion are the
// ones whose ordinary waits have none.
void theRetryIsGuardedOnEveryStream() {
    for (const bool cushion : {false, true}) {
        RouteWait wait;
        wait.begin(origin, WaitCause::session, false, true);
        // What the sink does with the attempt's result once it holds the session.
        const auto afterTaking = [&](bool otherAppPlays) {
            return handback(ResumeResult::ready, false, false,
                guardsActivation(cushion, wait.retrying()) && otherAppPlays);
        };
        require(guardsActivation(cushion, wait.retrying()),
            "the retry's attempt checks that no other app plays");
        require(!mayActivate(guardsActivation(cushion, wait.retrying()), true) &&
                mayActivate(guardsActivation(cushion, wait.retrying()), false),
            "the session's own guard declines while another app plays");
        require(afterTaking(true) == HandbackAction::stayMuted,
            "another app that began to play meanwhile keeps the sound");
        require(afterTaking(false) == HandbackAction::play, "and with none the output plays");
        wait.end();
        require(guardsActivation(cushion, wait.retrying()) == cushion,
            "an ordinary wait is guarded as its stream always was");
        require(afterTaking(true) == (cushion ? HandbackAction::stayMuted : HandbackAction::play));
    }
}

// A change of the engine's configuration prepares the engine that is kept, except in the retry that holds no session:
// preparing may activate the session before the poll has asked whether another app plays.
void aRetryThatHoldsNoSessionDoesNotPrepare() {
    require(mayPrepareEngine(false, false, false), "an ordinary wait prepares");
    require(mayPrepareEngine(false, false, true));
    require(!mayPrepareEngine(false, true, false), "the retry without a session does not");
    require(mayPrepareEngine(false, true, true), "the retry with the session does");
    require(!mayPrepareEngine(true, false, true) && !mayPrepareEngine(true, true, true),
        "a stale engine is never prepared again");
}

// Only a stream that is set up again, in front, on iOS, makes its engine stale: every other set up keeps the engine, and
// whatever the set up does, an engine that is stale already stays so.
void aStreamSetUpAgainInFrontOnIosReplacesItsEngine() {
    for (int flags = 0; flags < 8; ++flags) {
        const bool ios = (flags & 4) != 0;
        const bool wasSetUp = (flags & 2) != 0;
        const bool inFront = (flags & 1) != 0;
        const bool replaces = replaceEngineWhenSetUpAgain(ios, wasSetUp, inFront);
        require(replaces == (flags == 7), "iOS, a stream already set up, and the front mode are all needed");

        EngineHealth fit;
        if (replaces)
            fit.invalidate();
        require(fit.stale() == replaces, "the engine of a set up that does not replace it stays fit");
        EngineHealth stale;
        stale.invalidate();
        if (replaces)
            stale.invalidate();
        require(stale.stale() && stale.mustReplace(true), "a stale engine stays stale, whatever the set up says");
    }
}

} // namespace

int main()
{
    anEngineWithoutARouteIsNeverStarted();
    evidenceMakesAnEngineStale();
    aStaleMarkOutlivesRoutineChanges();
    theWaitForTheRouteIsBounded();
    theBoundAndTheCadenceAreNamed();
    aWaitSaysWhatItAwaits();
    anInterruptionRestartsTheDeadline();
    aHandbackActsOnWhatIsCurrent();
    aFailedStartIsAWaitOnlyForACushionStreamOnIos();
    anExpiryRetiresOnceAndKeepsTheStreamRunning();
    aHandbackThatDidNotPlayKeepsTheFirstDeadline();
    aSuspensionIsNotBudget();
    aWakeIsOwedOneAttemptBeforeAnExpiry();
    aSlowFailingStartIsNoSuspension();
    stallsThatRecurDoNotKeepAWaitForEver();
    aWaitThatAnInterruptionEndsReportsItsGapBefore();
    aFailureAfterABlockingCallDoesNotEndAWaitForTheTimeItSlept();
    aCatchUpOverAGapCompletesNothing();
    nothingActivatesAfterTheGuestsStop();
    thePollEndsAnExpiredWaitBeforeItAsksAgain();
    aStartAfterAnExpiryWaitsAgain();
    anotherAppsSessionIsNotTaken();
    onlyAConfirmedPausePausesTheEngine();
    aHeldStartPlaysOnlyWhatIsStillWanted();
    aWaitRemembersWhereItBegan();
    aSuspendedWaitIsAskedAgainOnceInFront();
    theRetryNeverTakesTheSoundFromAnotherApp();
    aRouteThatNeverComesBackIsAskedOnce();
    onlyAWaitBehindTheScreenLeavesADebt();
    twoOutputsAreAskedEachOnce();
    aWaitThatLeftTheFrontOwesTheDebt();
    theRetryWaitOwesNothingWhateverTheAppDoes();
    theRetryIsGuardedOnEveryStream();
    aRetryThatHoldsNoSessionDoesNotPrepare();
    aStreamSetUpAgainInFrontOnIosReplacesItsEngine();
    return 0;
}

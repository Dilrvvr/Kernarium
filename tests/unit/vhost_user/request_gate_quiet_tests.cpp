// SPDX-License-Identifier: GPL-2.0-or-later
// The request gate's hold that waits for the guest's requests to be quiet
// (RequestGate::holdWhenQuiet), and what the server tells the gate about the
// requests its device still owes an answer behind a fence.
//
// "Quiet" is no request running, none owed an answer, and none begun or ended
// for the quiet time. The rows: quiet at once; busy, then quiet; a request in
// the quiet window starts it again; never quiet (the hold lands at the limit,
// said so); a request owed behind a fence is busy; the gate closes exactly once
// and in the step that decided; and what was parked runs after the release. The
// server rows run the real transport with a device that defers its requests.
// The front end is the GPU tests', so their support header and protocol header
// are on the path.
#include "held_request_harness.hpp"
#include "request_gate.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace uml::virtio::held_request_harness;
using uml::gpu::RequestGate;
using Clock = RequestGate::Clock;
using Quiet = RequestGate::Quiet;

/* Far longer than any row waits: a row that reaches it has lost its wake. */
constexpr auto farAway = 20s;
constexpr auto drain = 100ms;

std::chrono::milliseconds since(Clock::time_point began)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began);
}

/* The hold with its limit counted from now, as for a caller that has just
 * asked. */
template <class Limit>
RequestGate::QuietHold holdWhenQuiet(
    RequestGate& gate, std::chrono::milliseconds quiet, Limit limit, std::chrono::milliseconds drainTime)
{
    return gate.holdWhenQuiet(quiet, Clock::now() + limit, drainTime);
}

/* A request that begins and ends: the gate sees an event at its end. */
void aRequest(RequestGate& gate, std::chrono::milliseconds lasting = 0ms)
{
    auto entry = gate.enter();
    require(static_cast<bool>(entry), "the open gate refused a request");
    if (lasting > 0ms)
        std::this_thread::sleep_for(lasting);
}

/* ---- The gate alone. */

/* A guest that has been still for the quiet time is held at once, whatever the
 * limit. */
void aGuestThatHasBeenStillIsHeldAtOnce()
{
    RequestGate gate;
    const auto began = Clock::now();
    const auto result = holdWhenQuiet(gate, 200ms, farAway, drain);
    require(result.outcome == Quiet::idle, "a gate that never saw a request was not quiet");
    require(result.waited < 100ms && since(began) < 100ms, "a still guest was made to wait");
    require(result.drained);
    require(gate.state() == RequestGate::State::held && !gate.enter());

    /* A request long past is as good as none. */
    gate.release();
    aRequest(gate);
    std::this_thread::sleep_for(60ms);
    const auto later = holdWhenQuiet(gate, 40ms, farAway, drain);
    require(later.outcome == Quiet::idle && later.waited < 40ms,
            "a request that ended longer ago than the quiet time was waited for");
}

/* The quiet time runs from the guest's last event: a request that has just
 * ended is waited out. */
void theQuietTimeRunsFromTheLastRequest()
{
    RequestGate gate;
    aRequest(gate);
    const auto began = Clock::now();
    const auto result = holdWhenQuiet(gate, 120ms, farAway, drain);
    require(result.outcome == Quiet::idle);
    require(result.waited >= 110ms && result.waited < 1500ms,
            "the hold did not wait out the quiet time since the last request");
    require(since(began) >= 110ms);
    require(gate.held());
}

/* A request that is running is not quiet, however long it takes; the quiet
 * time counts from its end. */
void busyThenQuiet()
{
    RequestGate gate;
    auto entry = std::make_unique<RequestGate::Entry>(gate.enter());
    require(static_cast<bool>(*entry));
    std::thread ends([&] {
        std::this_thread::sleep_for(150ms);
        entry.reset();
    });
    const auto result = holdWhenQuiet(gate, 60ms, farAway, drain);
    ends.join();
    require(result.outcome == Quiet::idle, "a request that ended was not followed by a quiet hold");
    require(result.waited >= 195ms && result.waited < 3000ms,
            "the hold did not wait for the running request and then the quiet time");
    require(result.drained);
}

/* A request that begins inside the quiet window starts the window again. */
void aRequestInTheQuietWindowStartsItAgain()
{
    RequestGate gate;
    aRequest(gate);
    std::thread again([&] {
        std::this_thread::sleep_for(80ms);
        aRequest(gate);
    });
    const auto result = holdWhenQuiet(gate, 120ms, farAway, drain);
    again.join();
    require(result.outcome == Quiet::idle);
    /* 80 ms to the second request, then a whole quiet time of 120 ms. */
    require(result.waited >= 195ms && result.waited < 3000ms,
            "a request inside the quiet window did not start it again");
}

/* A guest that never is quiet is held at the limit, and the report says so. */
void aGuestThatIsNeverQuietIsHeldAtTheLimit()
{
    RequestGate gate;
    std::atomic_bool stop {false};
    std::atomic_bool started {false};
    std::thread busy([&] {
        while (!stop.load()) {
            auto entry = gate.enter();
            if (!entry)
                break;
            started.store(true);
            std::this_thread::sleep_for(5ms);
        }
    });
    while (!started.load())
        std::this_thread::sleep_for(1ms);
    const auto began = Clock::now();
    const auto result = holdWhenQuiet(gate, 150ms, 400ms, 500ms);
    stop.store(true);
    busy.join();
    require(result.outcome == Quiet::limit, "a busy guest was reported quiet");
    require(result.waited >= 390ms && result.waited < 1500ms,
            "the hold was not taken at the limit");
    require(since(began) < 3000ms);
    require(gate.held());
    require(result.drained, "the one request that ran at the limit was waited for");
}

/* At the limit the hold waits for a request that is running, as hold() does,
 * and says when it did not end in time. */
void aHoldAtTheLimitWaitsForTheRunningRequestOnce()
{
    RequestGate gate;
    auto entry = std::make_unique<RequestGate::Entry>(gate.enter());
    require(static_cast<bool>(*entry));
    const auto began = Clock::now();
    const auto result = holdWhenQuiet(gate, 20ms, 100ms, 150ms);
    require(result.outcome == Quiet::limit);
    require(!result.drained, "a request still running was reported as drained");
    require(since(began) >= 240ms && since(began) < 2000ms,
            "the limit and the drain were not waited for in turn");
    entry.reset();
    gate.release();
}

/* A limit of nothing holds at once unless the guest is quiet already. */
void aLimitOfNothingHoldsAtOnce()
{
    RequestGate busyGate;
    auto entry = std::make_unique<RequestGate::Entry>(busyGate.enter());
    const auto busy = holdWhenQuiet(busyGate, 100ms, 0ms, 0ms);
    require(busy.outcome == Quiet::limit && busy.waited < 100ms && busyGate.held());
    entry.reset();

    RequestGate stillGate;
    const auto still = holdWhenQuiet(stillGate, 100ms, 0ms, 0ms);
    require(still.outcome == Quiet::idle && stillGate.held());
}

/* The deadline is the caller's, and a call that reaches the gate after it finds
 * it passed: the gate closes at once, however much time the quiet wait would
 * have had from the call. */
void aDeadlineThatHasPassedClosesAtOnce()
{
    RequestGate busy;
    aRequest(busy);
    const auto passed = Clock::now() - 300ms;
    const auto began = Clock::now();
    const auto result = busy.holdWhenQuiet(2000ms, passed, 0ms);
    require(result.outcome == Quiet::limit && busy.held(), "a deadline that had passed was waited for");
    require(since(began) < 250ms, "the gate was not closed at once");

    /* A request that enters after the closing is refused: real admission. */
    require(!busy.enter(), "a request entered after the deadline");
}

/* A call that wakes late at the deadline has found the limit: the guest was
 * quiet only if the quiet time was complete by then. The quiet time here ends at
 * 30 ms and the deadline is at 20 ms; the call is made at 40 ms, when the guest
 * has been still for the whole quiet time. */
void aQuietTimeThatEndsPastTheDeadlineIsTheLimit()
{
    RequestGate gate;
    const auto lastRequest = Clock::now();
    aRequest(gate);
    std::this_thread::sleep_for(40ms);
    const auto result = gate.holdWhenQuiet(30ms, lastRequest + 20ms, 0ms);
    require(result.outcome == Quiet::limit, "a quiet time that ended after the deadline was reported as quiet");
    require(gate.held());

    /* One that ends by the deadline is quiet, however late the call is. */
    RequestGate early;
    const auto first = Clock::now();
    aRequest(early);
    std::this_thread::sleep_for(60ms);
    const auto quiet = early.holdWhenQuiet(30ms, first + 50ms, 0ms);
    require(quiet.outcome == Quiet::idle, "a quiet time that was complete by the deadline was not quiet");
}

/* How long the call waited is the time to the closing: the wait for a request
 * that still runs, after it, is not in it. */
void theWaitedTimeEndsAtTheClosing()
{
    RequestGate gate;
    auto entry = std::make_unique<RequestGate::Entry>(gate.enter());
    require(static_cast<bool>(*entry));
    const auto began = Clock::now();
    const auto result = holdWhenQuiet(gate, 100ms, 0ms, 400ms);
    require(result.outcome == Quiet::limit && !result.drained, "a request that runs was not waited for");
    require(since(began) >= 380ms, "the drain was not waited for");
    require(result.waited < 150ms, "the time of the drain was counted as waiting for quiet");
    require(result.closedAt >= began && result.closedAt - began < 150ms, "the closing was not stamped when it happened");
    entry.reset();
    gate.release();
}

/* A call that closes the gate ends the wait of the others, whether it found the
 * guest quiet or reached its limit. */
void aCallThatClosesTheGateEndsTheWaitOfTheOthers()
{
    for (const bool byLimit : {false, true}) {
        RequestGate gate;
        /* The last request is just now, so that quiet is a time away. */
        aRequest(gate);
        gate.setOwed(byLimit ? 1 : 0);
        std::atomic<Quiet> firstOutcome {Quiet::idle};
        const auto began = Clock::now();
        std::thread first([&] {
            /* Quiet only after 3 s, and a deadline of 10 s: it would wait for one of them. */
            firstOutcome.store(holdWhenQuiet(gate, 3000ms, 10000ms, 0ms).outcome);
        });
        std::this_thread::sleep_for(80ms);
        const auto second = byLimit ? holdWhenQuiet(gate, 3000ms, 100ms, 0ms) : holdWhenQuiet(gate, 50ms, 10000ms, 0ms);
        require(second.outcome == (byLimit ? Quiet::limit : Quiet::idle), "the second call did not close the gate");
        first.join();
        require(firstOutcome.load() == Quiet::alreadyHeld, "the call that waited did not find the gate closed");
        require(since(began) < 1500ms, "the call that waited was not woken by the closing");
    }
}

/* A request the device deferred behind a fence is the guest waiting on it: the
 * guest is not quiet until it is answered, nor for the quiet time after. */
void aRequestOwedAnAnswerIsBusy()
{
    RequestGate gate;
    gate.setOwed(1);
    const auto began = Clock::now();
    std::thread answered([&] {
        std::this_thread::sleep_for(150ms);
        gate.setOwed(0);
    });
    const auto result = holdWhenQuiet(gate, 60ms, farAway, drain);
    answered.join();
    require(result.outcome == Quiet::idle);
    require(result.waited >= 195ms && result.waited < 3000ms && since(began) >= 195ms,
            "the hold did not wait for the answer and then the quiet time");

    RequestGate stuck;
    stuck.setOwed(2);
    const auto limit = holdWhenQuiet(stuck, 20ms, 150ms, drain);
    require(limit.outcome == Quiet::limit && limit.waited >= 140ms,
            "a request owed an answer was taken for quiet");
    /* The count is what the server says, not a sum of the calls. */
    stuck.release();
    stuck.setOwed(1);
    stuck.setOwed(1);
    stuck.setOwed(0);
    require(holdWhenQuiet(stuck, 0ms, 0ms, 0ms).outcome == Quiet::idle);
}

/* The gate is closed once, by the call that found the guest quiet; a hold that
 * finds it closed leaves it as it is and says so. */
void theHoldIsAppliedOnce()
{
    RequestGate gate;
    require(holdWhenQuiet(gate, 0ms, 0ms, 0ms).outcome == Quiet::idle);
    require(gate.state() == RequestGate::State::held);
    const auto again = holdWhenQuiet(gate, 100ms, farAway, drain);
    require(again.outcome == Quiet::alreadyHeld && again.waited < 100ms,
            "a gate that was closed already was waited on");
    require(gate.state() == RequestGate::State::held);

    /* A discarding gate is closed too, and stays discarding. */
    require(gate.discard() && gate.discarding());
    require(holdWhenQuiet(gate, 0ms, farAway, drain).outcome == Quiet::alreadyHeld);
    require(gate.discarding());

    /* Another thread closing the gate meanwhile ends the wait. */
    RequestGate other;
    auto entry = std::make_unique<RequestGate::Entry>(other.enter());
    std::thread closes([&] {
        std::this_thread::sleep_for(100ms);
        (void)other.hold(drain);
    });
    const auto began = Clock::now();
    const auto result = holdWhenQuiet(other, 50ms, farAway, drain);
    closes.join();
    require(result.outcome == Quiet::alreadyHeld, "the other hold did not end the wait");
    require(since(began) < 5000ms && other.held());
    entry.reset();
}

/* No request slips between "seen quiet" and "closed": a request that enters
 * after the call returned is refused, and none was inside when it decided. */
void noRequestSlipsBetweenTheDecisionAndTheHold()
{
    for (int round = 0; round < 40; ++round) {
        RequestGate gate;
        std::atomic_int inside {0};
        std::atomic_bool stop {false};
        std::atomic_int enteredAfter {0};
        std::atomic_bool returned {false};
        std::thread producer([&, round] {
            std::mt19937 random(static_cast<unsigned>(round));
            while (!stop.load()) {
                auto entry = gate.enter();
                if (entry) {
                    if (returned.load())
                        ++enteredAfter;
                    ++inside;
                    std::this_thread::sleep_for(std::chrono::microseconds(random() % 1500));
                    --inside;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(random() % 3000));
            }
        });
        const auto result = holdWhenQuiet(gate, 2ms, 1500ms, 500ms);
        returned.store(true);
        const int insideAtReturn = inside.load();
        std::this_thread::sleep_for(15ms);
        stop.store(true);
        producer.join();
        require(enteredAfter.load() == 0, "a request entered a closed gate");
        require(!gate.enter(), "the gate was open after the hold");
        if (result.outcome == Quiet::idle)
            require(insideAtReturn == 0, "a request was running when the guest was called quiet");
    }
}

/* After the hold the requests wait; the release opens the gate, wakes the
 * server's descriptor, and lets them in. */
void theReleaseLetsParkedWorkGo()
{
    RequestGate gate;
    require(holdWhenQuiet(gate, 0ms, 0ms, 0ms).outcome == Quiet::idle);
    require(!gate.enter());
    pollfd wake {.fd = gate.wakeDescriptor(), .events = POLLIN};
    require(::poll(&wake, 1, 0) == 0, "the hold woke the server");
    gate.release();
    require(::poll(&wake, 1, 1000) == 1, "the release did not wake the server");
    gate.acknowledgeWake();
    require(static_cast<bool>(gate.enter()));
}

/* ---- The requesters whose requests wait. */

std::vector<std::uint32_t> waitersOf(const RequestGate& gate)
{
    std::array<std::uint32_t, RequestGate::maximumWaiters> out {};
    const auto count = gate.waiters(out);
    return {out.begin(), out.begin() + static_cast<std::ptrdiff_t>(count)};
}

/* A requester is named only while the gate is closed, once, in the order it
 * began to wait; one that is forgotten leaves the rest in their order; none is
 * named for the number 0.
 * Mutant: an open gate names a requester, or a requester is named twice. */
void theGateNamesItsWaitersOnceAndInOrder()
{
    RequestGate gate;
    gate.noteWaiter(7);
    require(waitersOf(gate).empty(), "an open gate named a waiter");
    require(gate.hold(0ms));
    gate.noteWaiter(7);
    gate.noteWaiter(0);
    gate.noteWaiter(9);
    gate.noteWaiter(7);
    gate.noteWaiter(4);
    gate.noteWaiter(2);
    require(waitersOf(gate) == std::vector<std::uint32_t> {7, 9, 4, 2},
        "the waiters were not named once each in the order they began to wait");
    gate.forgetWaiter(9);
    gate.forgetWaiter(12);
    require(waitersOf(gate) == std::vector<std::uint32_t> {7, 4, 2}, "a forgotten waiter left the others out of order");
    std::array<std::uint32_t, 1> room {};
    require(gate.waiters(room) == 1 && room[0] == 7, "more waiters than the room were copied");
    require(gate.waiters(std::span<std::uint32_t> {}) == 0);
}

/* The set is bounded: a guest that makes more requesters than the bound is
 * named the first of them, and the gate takes no more memory.
 * Mutant: the bound is not honoured. */
void theSetOfWaitersIsBounded()
{
    RequestGate gate;
    require(gate.hold(0ms));
    for (std::uint32_t requester = 1; requester <= RequestGate::maximumWaiters + 10; ++requester)
        gate.noteWaiter(requester);
    const auto named = waitersOf(gate);
    require(named.size() == RequestGate::maximumWaiters && named.front() == 1 &&
                named.back() == RequestGate::maximumWaiters,
        "the set of waiters passed its bound");
    gate.forgetWaiter(1);
    gate.noteWaiter(1000);
    require(waitersOf(gate).back() == 1000, "a forgotten waiter did not make room");
}

/* The set lasts as long as the closing: the release, the discard of a guest
 * that is ending, the return to a plain hold for the next guest, and the
 * server's own clear (the end of its connection) all empty it.
 * Mutant: one of them leaves the set. */
void theSetOfWaitersLastsAsLongAsTheClosing()
{
    RequestGate gate;
    require(gate.hold(0ms));
    gate.noteWaiter(3);
    gate.release();
    require(waitersOf(gate).empty(), "the release left a waiter");
    gate.noteWaiter(3);
    require(waitersOf(gate).empty(), "a gate that opened took a waiter");

    require(gate.hold(0ms));
    gate.noteWaiter(3);
    require(gate.discard());
    require(waitersOf(gate).empty(), "the discard of a guest that ends left a waiter");
    gate.noteWaiter(5);
    require(waitersOf(gate).empty(), "a discarding gate took a waiter");
    gate.returnToHold();
    gate.noteWaiter(5);
    require(waitersOf(gate) == std::vector<std::uint32_t> {5});
    gate.returnToHold();
    require(waitersOf(gate).empty(), "the next guest's plain hold kept the last one's waiter");

    gate.noteWaiter(6);
    gate.clearWaiters();
    require(waitersOf(gate).empty() && gate.held(), "the clear opened the gate or left a waiter");
}

/* ---- The server and the answers it owes. */

/* A device that defers the guest's request is the guest waiting behind a
 * fence: the gate does not count the guest quiet until the device answers, and
 * the end of the connection, which resets the device, forgets what it owed. */
void aRequestTheDeviceHoldsIsOwedAndAnswered()
{
    auto device = std::make_unique<HoldingDevice>(HoldingDevice::Options {});
    auto* recorder = device.get();
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    SplitRing ring;
    TestQueue requests {ring, requestQueue, requestLayout};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, negotiated);
        configureMemory(socket, ring.descriptor());
        requests.start(socket, true, true);
        requests.postRequest(1);
        requests.writeKickPipe();
        awaitCondition([&] { return recorder->held() == 1; });

        /* The request is not running, and the guest waits for its answer: busy
         * through the quiet time and to the limit. */
        std::this_thread::sleep_for(60ms);
        const auto owed = holdWhenQuiet(*gate, 20ms, 250ms, drain);
        require(owed.outcome == Quiet::limit && owed.waited >= 240ms,
                "a request the device holds was taken for quiet");
        gate->release();
        awaitCondition([&] { return !gate->held(); });

        /* The device answers while the hold waits: quiet follows the answer. */
        std::thread answers([&] {
            std::this_thread::sleep_for(150ms);
            recorder->finish(1);
        });
        const auto began = Clock::now();
        const auto quiet = holdWhenQuiet(*gate, 40ms, farAway, drain);
        answers.join();
        require(quiet.outcome == Quiet::idle, "the answer did not make the guest quiet");
        require(since(began) >= 150ms + 30ms);
        awaitCondition([&] { return requests.usedIndex() == 1; });
        require(requests.responseAt(0, 2) == responseTo(1), "the answer was lost");

        /* A second request is owed again, and the end of the connection, which
         * resets the device, forgets it. */
        gate->release();
        requests.postRequest(2);
        requests.writeKickPipe();
        awaitCondition([&] { return recorder->held() == 1; });
        const auto busy = holdWhenQuiet(*gate, 20ms, 150ms, drain);
        require(busy.outcome == Quiet::limit, "the second request was taken for quiet");
        gate->release();
    });
    const auto forgotten = holdWhenQuiet(*gate, 0ms, 0ms, 0ms);
    require(forgotten.outcome == Quiet::idle, "the end of the connection left a request owed");
}

/* ---- The device's notice of a closing. */

/* The device's answer to the closing numbered `holds`, from the server's
 * thread: after `delay`, once the gate has closed that many times. */
std::thread noticeAnswers(
    RequestGate& gate, std::uint64_t holds, bool settled, std::chrono::milliseconds delay)
{
    return std::thread([&gate, holds, settled, delay] {
        while (gate.holds() < holds)
            std::this_thread::sleep_for(1ms);
        std::this_thread::sleep_for(delay);
        gate.noticeDone(holds, settled);
    });
}

/* A gate whose device asked to be told of a closing, on a served connection,
 * is not done closing until the device has said it settled what it had in
 * flight, which is not a call of the device that the gate counts: the hold
 * returns when the device says so, false when it says it could not or does not
 * say in time, and not on a notice of an earlier closing.
 * Mutant: hold() returns once no call is running, whatever the notice; or
 * takes any notice for the one it waits for. */
void aClosingWaitsForTheDevicesNotice()
{
    RequestGate gate;
    gate.noticeHolds(true);
    gate.serving(true);

    const auto began = Clock::now();
    require(!gate.hold(80ms), "a hold was done before the device said it settled");
    require(since(began) >= 70ms, "the hold gave up before its budget");
    gate.release();

    auto answers = noticeAnswers(gate, 2, true, 100ms);
    const auto waited = Clock::now();
    require(gate.hold(farAway), "the device's notice did not end the hold");
    require(since(waited) >= 90ms, "the hold ended before the device's notice");
    answers.join();
    gate.release();

    auto refuses = noticeAnswers(gate, 3, false, 20ms);
    require(!gate.hold(farAway), "a device that could not settle was taken for settled");
    refuses.join();
    gate.release();

    /* The notice of a closing that is over settles nothing of the next. */
    require(!gate.hold(60ms));
    gate.noticeDone(3, true);
    require(!gate.hold(60ms), "a notice of an earlier closing settled this one");
    gate.release();
}

/* The wait for the notice is bounded by the connection and the closing: a
 * gate that is not served has no one to settle it, the end of the served
 * connection ends the wait (the device's reset settles what it had), and an
 * opened gate has nothing to wait for. The device is given until the hold's
 * own budget.
 * Mutant: a gate nobody serves waits for a notice that cannot come, or the
 * connection's end leaves the hold waiting. */
void theNoticeIsWaitedForOnlyWhileTheConnectionIsServed()
{
    RequestGate gate;
    gate.noticeHolds(true);
    require(gate.hold(farAway), "a gate nobody serves waited for the device's notice");
    gate.release();

    gate.serving(true);
    std::thread ends([&] {
        while (gate.holds() < 2)
            std::this_thread::sleep_for(1ms);
        std::this_thread::sleep_for(60ms);
        gate.serving(false);
    });
    require(gate.hold(farAway), "the end of the connection left the hold waiting");
    ends.join();
    gate.release();

    gate.serving(true);
    const auto began = Clock::now();
    require(!gate.hold(100ms));
    const auto deadline = gate.noticeDeadline();
    require(deadline >= began + 100ms && deadline <= Clock::now() + 100ms,
            "the device was not given the hold's budget");
    gate.release();
}

/* The hold that waited for quiet reports the notice as it does a running
 * call: not drained when the device did not settle within the drain time.
 * Mutant: holdWhenQuiet() does not look at the notice. */
void aHoldWhenQuietReportsTheNotice()
{
    RequestGate gate;
    gate.noticeHolds(true);
    gate.serving(true);

    auto answers = noticeAnswers(gate, 1, true, 40ms);
    const auto settled = holdWhenQuiet(gate, 0ms, farAway, 2s);
    answers.join();
    require(settled.outcome == Quiet::idle && settled.drained,
            "the notice did not settle the hold that waited for quiet");
    gate.release();

    const auto silent = holdWhenQuiet(gate, 0ms, farAway, 80ms);
    require(silent.outcome == Quiet::idle && !silent.drained,
            "a closing the device did not settle was reported drained");
    /* Found closed by another: what that moment shows. */
    const auto found = holdWhenQuiet(gate, 0ms, farAway, 80ms);
    require(found.outcome == Quiet::alreadyHeld && !found.drained);
    gate.release();

    /* A request just ended, so the quiet time cannot be over by the limit. */
    aRequest(gate);
    auto refuses = noticeAnswers(gate, 3, false, 20ms);
    const auto limit = holdWhenQuiet(gate, 50ms, 10ms, 2s);
    refuses.join();
    require(limit.outcome == Quiet::limit && !limit.drained,
            "the limit hold took a device that could not settle for settled");
    gate.release();
}

/* The device's own work enters the gate as `Activity::timer`, and so does a
 * guest picture capture's permission to begin GPU work, which it keeps until
 * the work is committed. A closing waits for such an entry and for the device's
 * notice together, whichever ends first: a hold with a capture still past its
 * permission is not drained by the notice, and one the capture has let go of
 * is not drained before the notice. A capture that asks after the closing
 * gets no entry.
 * Mutant: the notice drains the hold while a timer entry runs, or the end of
 * the entry drains it before the notice. */
void aCapturesEntryAndTheNoticeAreBothWaitedFor()
{
    RequestGate gate;
    gate.noticeHolds(true);
    gate.serving(true);

    /* The capture outlasts the notice. */
    auto capture = gate.enter(RequestGate::Activity::timer);
    require(static_cast<bool>(capture), "the open gate refused a capture's entry");
    auto answers = noticeAnswers(gate, 1, true, 0ms);
    require(!gate.hold(100ms), "the notice drained a hold that a capture's entry still held");
    answers.join();
    require(!static_cast<bool>(gate.enter(RequestGate::Activity::timer)),
            "a capture was given an entry after the closing");
    std::atomic<bool> drained {false};
    std::thread waits([&] { drained = gate.hold(farAway); });
    std::this_thread::sleep_for(60ms);
    require(!drained, "the hold was drained with a capture's entry still held");
    capture = {};
    waits.join();
    require(drained, "a hold that the notice had settled waited for a capture that was gone");
    gate.release();

    /* The notice outlasts the capture. */
    capture = gate.enter(RequestGate::Activity::timer);
    require(static_cast<bool>(capture));
    auto slow = noticeAnswers(gate, 2, true, 120ms);
    const auto began = Clock::now();
    std::thread lets([&] {
        std::this_thread::sleep_for(20ms);
        capture = {};
    });
    require(gate.hold(farAway), "the notice did not drain the hold after the capture's entry left");
    require(since(began) >= 100ms, "the end of a capture's entry drained the hold before the notice");
    lets.join();
    slow.join();
    gate.release();
}

/* A closing that finds no connection to tell is answered at once, and the
 * server that begins serving afterwards is told how many closings there have
 * been, so that it notices only those that follow: a closing that landed
 * between the gate's setup and the first connection (or between two
 * connections) already answered quiet and must not run the device's work
 * afterwards.
 * Mutant: serving() reports nothing, so the server counts from where it last
 * looked. */
void servingReportsTheClosingsThatFoundNoConnection()
{
    RequestGate gate;
    gate.noticeHolds(true);
    require(gate.serving(false) == 0);
    require(gate.hold(farAway), "a gate nobody serves waited for a notice");
    gate.release();
    require(gate.hold(farAway), "a gate nobody serves waited for a notice");
    gate.release();
    require(gate.serving(true) == 2,
            "serving() did not count the closings that found no connection");
    gate.release();
    require(!gate.hold(60ms), "a closing of a served gate was answered without a notice");
    require(gate.holds() == 3);
    gate.serving(false);
    require(gate.serving(true) == 3);
    gate.release();
}

/* What a notice that is still owed does when the gate is discarded or
 * released: discarding does not settle it (the device's work is what the
 * guest's requests complete behind, so it is waited for), and releasing ends
 * it (the gate is open: nothing is held back, so nothing is left to settle).
 * Mutant: discard() settles the notice, or release() leaves it owed. */
void aNoticeOwedIsNotSettledByDiscardingButEndsWithTheRelease()
{
    RequestGate gate;
    gate.noticeHolds(true);
    (void)gate.serving(true);

    std::atomic<bool> done {false};
    std::atomic<bool> result {false};
    std::thread waits([&] {
        result = gate.hold(farAway);
        done = true;
    });
    while (gate.holds() < 1)
        std::this_thread::sleep_for(1ms);
    require(gate.discard(), "the held gate did not discard");
    std::this_thread::sleep_for(80ms);
    require(!done, "discarding settled a notice that was still owed");
    gate.noticeDone(1, true);
    waits.join();
    require(result, "the device's notice did not settle a discarding gate");
    gate.release();

    done = false;
    std::thread released([&] {
        result = gate.hold(farAway);
        done = true;
    });
    while (gate.holds() < 2)
        std::this_thread::sleep_for(1ms);
    std::this_thread::sleep_for(40ms);
    require(!done);
    gate.release();
    released.join();
    require(result, "a release left the hold waiting for a notice nobody would settle");
}

} // namespace

/* With a case's name as its argument, runs that case alone. */
int main(int argc, char** argv)
{
    struct Case {
        std::string name;
        std::function<void()> run;
    };
    const std::vector<Case> cases {
        {"still-guest", aGuestThatHasBeenStillIsHeldAtOnce},
        {"quiet-time-from-last-request", theQuietTimeRunsFromTheLastRequest},
        {"busy-then-quiet", busyThenQuiet},
        {"request-in-window", aRequestInTheQuietWindowStartsItAgain},
        {"never-quiet", aGuestThatIsNeverQuietIsHeldAtTheLimit},
        {"limit-drain", aHoldAtTheLimitWaitsForTheRunningRequestOnce},
        {"limit-of-nothing", aLimitOfNothingHoldsAtOnce},
        {"deadline-passed", aDeadlineThatHasPassedClosesAtOnce},
        {"quiet-past-deadline", aQuietTimeThatEndsPastTheDeadlineIsTheLimit},
        {"waited-to-closing", theWaitedTimeEndsAtTheClosing},
        {"closing-wakes-others", aCallThatClosesTheGateEndsTheWaitOfTheOthers},
        {"owed-is-busy", aRequestOwedAnAnswerIsBusy},
        {"applied-once", theHoldIsAppliedOnce},
        {"no-slip", noRequestSlipsBetweenTheDecisionAndTheHold},
        {"release-lets-work-go", theReleaseLetsParkedWorkGo},
        {"waiters-once-in-order", theGateNamesItsWaitersOnceAndInOrder},
        {"waiters-bounded", theSetOfWaitersIsBounded},
        {"waiters-last-as-long-as-closing", theSetOfWaitersLastsAsLongAsTheClosing},
        {"server-owes-answers", aRequestTheDeviceHoldsIsOwedAndAnswered},
        {"closing-waits-for-notice", aClosingWaitsForTheDevicesNotice},
        {"notice-only-while-served", theNoticeIsWaitedForOnlyWhileTheConnectionIsServed},
        {"quiet-hold-reports-notice", aHoldWhenQuietReportsTheNotice},
        {"capture-entry-and-notice", aCapturesEntryAndTheNoticeAreBothWaitedFor},
        {"serving-reports-closings", servingReportsTheClosingsThatFoundNoConnection},
        {"notice-owed-discard-release", aNoticeOwedIsNotSettledByDiscardingButEndsWithTheRelease},
    };
    try {
        for (const auto& test : cases) {
            if (argc > 1 && std::string {argv[1]} != test.name)
                continue;
            test.run();
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("request gate quiet hold ok");
    return 0;
}

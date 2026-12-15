// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The application's hold of the guest's GPU requests (kernarium_runtime_set_gpu_hold) as the runtime runs it
 * (KernariumGpuHold.hpp), over the real request gate, the real camera control (`BackgroundVideo`) and the real run loop's
 * Lifecycle: how long a hold waits for the guest's camera when its caller's deadline leaves little, what happens when the
 * edge's own bound and the hold that waits for the camera meet, and that a guest that restarts while a hold is pending
 * does not boot behind the gate.
 *
 * The times are the application's, halved, with the edge's own: a drain of 0.5 s for a request that runs, a camera bound
 * of 1 s, an edge budget of 2 s, and the bound that holds a kept-running job's GPU 0.75 s after the edge. Every row's
 * clock starts at the edge, not at the call of the hold.
 */
#include "KernariumGpuHold.hpp"
#include "KernariumRestartLoop.hpp"
#include "camera/background_video.hpp"
#include "require.hpp"
#include "vhost_user/request_gate.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;
using kernarium::gpu_hold::Gate;
using kernarium::gpu_hold::Timing;
using uml::camera::BackgroundVideo;
using uml::testing::require;
using Clock = BackgroundVideo::Clock;

constexpr std::chrono::milliseconds edgeBudget {2000};
constexpr std::chrono::milliseconds boundAfterTheEdge {750};
constexpr Timing halfTiming {500ms, 1000ms};

std::chrono::milliseconds since(Clock::time_point began)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began);
}

/* The in-process GPU service as the gate uses it, over the real request gate. `beforeClosing` lets a row decide when the
 * call that closes the gate gets to do it, and `beforeOpening` when the call that gives the requests back opens it. */
class FakeGpu final {
public:
    bool holdRequests(std::chrono::milliseconds budget) noexcept
    {
        if (beforeClosing) beforeClosing();
        std::int64_t unset = -1;
        closedAt.compare_exchange_strong(unset, Clock::now().time_since_epoch().count());
        return gate.hold(budget);
    }
    uml::gpu::RequestGate::QuietHold holdRequestsWhenQuiet(
        std::chrono::milliseconds quiet, Clock::time_point deadline, std::chrono::milliseconds drain) noexcept
    {
        if (beforeClosing) beforeClosing();
        std::int64_t unset = -1;
        closedAt.compare_exchange_strong(unset, Clock::now().time_since_epoch().count());
        const auto hold = gate.holdWhenQuiet(quiet, deadline, drain);
        quietClosedAt = hold.closedAt;
        return hold;
    }
    void releaseRequests() noexcept
    {
        if (beforeOpening) beforeOpening();
        gate.release();
    }
    [[nodiscard]] bool requestsHeld() const noexcept { return gate.held(); }

    uml::gpu::RequestGate gate;
    std::function<void()> beforeClosing;
    std::function<void()> beforeOpening;
    /* When the gate closed, or was found closed, in the last call that holds it when the requests are quiet. */
    Clock::time_point quietClosedAt;
    /* When the first call that closes the gate began, in the clock's own count; -1 before. */
    std::atomic<std::int64_t> closedAt {-1};

    [[nodiscard]] std::chrono::milliseconds closedAfter(Clock::time_point edge) const
    {
        const auto at = closedAt.load();
        require(at >= 0, "the gate was never closed");
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point(Clock::duration(at)) - edge);
    }
};

/* What the runtime keeps and the gate works on. */
struct Runtime final {
    explicit Runtime(Timing timing = {}) : gate(mutex, active, lifecycle, timing)
    {
        active = &gpu;
        /* As the runtime's registration of a guest's GPU service does (ActiveGpuRegistration): the run loop reads the
         * gate itself, so a restarted guest keeps waiting after the application's request is cleared and until the gate
         * opens. */
        lifecycle.setGpuHeld([this] { return gpu.requestsHeld(); });
    }
    std::mutex mutex;
    FakeGpu gpu;
    FakeGpu* active {};
    kernarium::restart::Lifecycle lifecycle;
    Gate<FakeGpu> gate;
};

/* The guest's camera layer for a recording that never stops: it answers the request to end the video, and leaves the
 * streams running. */
class StubbornCamera final {
public:
    explicit StubbornCamera(BackgroundVideo& control) : control_(control)
    {
        control_.attach([this] { requested_.store(true); });
        thread_ = std::thread([this] {
            std::uint64_t request = 0;
            while (!quit_.load()) {
                if (requested_.exchange(false) && control_.take(request)) control_.ended(request, 1);
                std::this_thread::sleep_for(1ms);
            }
        });
    }
    ~StubbornCamera()
    {
        quit_.store(true);
        thread_.join();
        control_.detach();
    }

private:
    BackgroundVideo& control_;
    std::atomic<bool> requested_ {};
    std::atomic<bool> quit_ {};
    std::thread thread_;
};

/* A camera control that answers at once, and records what it was asked. */
struct RecordingVideo final {
    BackgroundVideo::Outcome end(Clock::time_point deadline)
    {
        deadlines.push_back(deadline);
        return {1, true, true};
    }
    void abandon() { ++abandons; }
    std::vector<Clock::time_point> deadlines;
    int abandons {};
};

const auto saysNothing = [](const std::string&) {};

void sleepUntil(Clock::time_point when) { std::this_thread::sleep_until(when); }

/* ---- What the camera's wait is. */

void aDeadlineLeavesTheCameraWhatIsLeftAfterTheDrain()
{
    const Timing timing {1000ms, 2000ms};
    const auto wait = [&](int held) { return std::chrono::duration_cast<std::chrono::milliseconds>(kernarium::gpu_hold::cameraWait(held, timing)); };
    require(wait(1) == 2000ms, "a hold with no deadline waits for the camera's own bound");
    require(wait(3) == 0ms && wait(1000) == 0ms, "a deadline that leaves no more than the drain leaves the camera nothing");
    require(wait(1100) == 100ms, "and one that leaves a little more, a little");
    require(wait(2500) == 1500ms, "2.5 s left: the drain's second, and 1.5 s for the camera");
    require(wait(3000) == 2000ms && wait(4000) == 2000ms, "and never more than the camera's bound");
}

void aHoldWithADeadlineWaitsForTheCameraOnlyWithinIt()
{
    Runtime runtime {Timing {1000ms, 2000ms}};
    RecordingVideo video;
    auto began = Clock::now();
    (void)runtime.gate.set(2500, &video, saysNothing);
    require(video.deadlines.size() == 1, "the video was asked once");
    auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(video.deadlines[0] - began);
    require(wait >= 1500ms && wait < 1700ms, "within what the deadline leaves after the drain: 1.5 s, not the camera's 2 s");
    require(runtime.gpu.requestsHeld(), "and the gate was held");

    RecordingVideo bounded;
    began = Clock::now();
    (void)runtime.gate.set(1, &bounded, saysNothing);
    wait = std::chrono::duration_cast<std::chrono::milliseconds>(bounded.deadlines.at(0) - began);
    require(wait >= 2000ms && wait < 2200ms, "a hold with no deadline waits for the camera's own bound");

    RecordingVideo late;
    (void)runtime.gate.set(900, &late, saysNothing);
    require(late.deadlines.empty() && late.abandons == 0, "a deadline with nothing left after the drain does not wait for the camera");
    require(runtime.gpu.requestsHeld() && runtime.lifecycle.gpuHoldRequested(), "and holds");

    RecordingVideo bound;
    (void)runtime.gate.set(kernarium::gpu_hold::atOnce, &bound, saysNothing);
    require(bound.deadlines.empty() && bound.abandons == 1, "the bound's hold waits for nothing and ends a wait that is pending");

    /* A deadline that leaves less than the drain does not shorten the drain: on a gate that is not held yet, with a request
     * that runs, the gate waits its whole drain and the camera is not asked. */
    Runtime fresh {Timing {500ms, 1000ms}};
    std::optional<uml::gpu::RequestGate::Entry> stuck;
    stuck.emplace(fresh.gpu.gate.enter());
    require(bool(*stuck), "a request is running");
    RecordingVideo none;
    const auto freshBegan = Clock::now();
    const int outcome = fresh.gate.set(300, &none, saysNothing);
    const auto took = since(freshBegan);
    require(none.deadlines.empty(), "nothing is left for the camera");
    require(outcome == 0 && fresh.gpu.requestsHeld(), "the gate is held, with the request still running");
    require(took >= 450ms && took < 800ms, "after the whole drain, not after the 300 ms the deadline left");
}

/* A guest with no camera (the desktop Linux guest) is held and released as any, with no wait. */
void aGuestWithNoCameraIsHeldAndReleasedWithoutAWait()
{
    Runtime runtime {Timing {1000ms, 2000ms}};
    const auto began = Clock::now();
    require(runtime.gate.set(kernarium::gpu_hold::withCamera, nullptr, saysNothing) == 1, "the hold is in effect");
    require(runtime.gpu.requestsHeld() && runtime.lifecycle.gpuHoldRequested(), "the gate is held and the hold is asked for");
    require(since(began) < 500ms, "with no wait for a camera");
    require(runtime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing) == 1, "a hold at once of a held gate is in effect");
    require(runtime.gate.set(kernarium::gpu_hold::released, nullptr, saysNothing) == 1, "the requests are given back");
    require(!runtime.gpu.requestsHeld() && !runtime.lifecycle.gpuHoldRequested(), "the gate is open and nothing is asked for");
    runtime.active = nullptr;
    require(runtime.gate.set(kernarium::gpu_hold::withCamera, nullptr, saysNothing) == -1, "no guest runs: the hold waits for the next");
    require(runtime.lifecycle.gpuHoldRequested(), "and is kept");
    require(runtime.gate.set(kernarium::gpu_hold::released, nullptr, saysNothing) == -1 && !runtime.lifecycle.gpuHoldRequested(),
            "and given back");
}

/* Two holds that meet wait for a request that runs once, and the second is told what the first's wait found: the request
 * outlasted the drain (0), and still does. */
void aSecondHoldOfAGateThatDidNotDrainIsToldSo()
{
    Runtime runtime {Timing {300ms, 1000ms}};
    std::optional<uml::gpu::RequestGate::Entry> stuck;
    stuck.emplace(runtime.gpu.gate.enter());
    require(bool(*stuck), "a request is running");

    int first = -2;
    int second = -2;
    const auto began = Clock::now();
    std::thread closer([&] { first = runtime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing); });
    std::this_thread::sleep_for(60ms);
    require(runtime.gpu.requestsHeld(), "the first hold has closed the gate and waits for the request");
    std::thread meeting([&] { second = runtime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing); });
    closer.join();
    meeting.join();
    require(first == 0, "the first hold found the request still running after the drain");
    require(second == 0, "and the hold that met it is told the same, not that the requests are drained");
    require(since(began) < 300ms + 250ms, "after one wait for the request, not two");
    require(runtime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing) == 0, "a later hold of the held gate is told so as well");

    /* The requests are given back and the request ends: the next hold finds nothing to wait for. */
    (void)runtime.gate.set(kernarium::gpu_hold::released, nullptr, saysNothing);
    stuck.reset();
    require(runtime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing) == 1, "a gate that drained is held with 1");
    require(runtime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing) == 1, "and so is a hold that meets it");
}

/* ---- The hold that waits for the guest's requests to be quiet (Gate::setWhenIdle). */

using kernarium::gpu_hold::IdleOutcome;
using kernarium::gpu_hold::IdleReport;

/* A request of the guest that begins now and ends after `lasting`. */
void aGuestRequest(Runtime& runtime, std::chrono::milliseconds lasting = 0ms)
{
    auto entry = runtime.gpu.gate.enter();
    require(bool(entry), "the open gate refused a request");
    if (lasting > 0ms) std::this_thread::sleep_for(lasting);
}

/* A guest that has been still is held after the quiet time, and the call says it waited for it. */
void aGuestThatGoesQuietIsHeldAfterTheQuietTime()
{
    Runtime runtime {halfTiming};
    aGuestRequest(runtime);
    IdleReport report;
    const auto began = Clock::now();
    const int result = runtime.gate.setWhenIdle(150ms, 1500ms, nullptr, saysNothing, report);
    require(result == 1, "the hold is in effect, with nothing running");
    require(report.outcome == IdleOutcome::idle, "the guest was quiet");
    require(report.waited >= 140ms && report.waited < 700ms && since(began) < 700ms, "after the quiet time since its last request");
    require(runtime.gpu.requestsHeld() && runtime.lifecycle.gpuHoldRequested(), "the gate is held and the hold is asked for");

    /* A guest that was still when asked is held at once. */
    runtime.gate.release();
    std::this_thread::sleep_for(200ms);
    const auto stillBegan = Clock::now();
    require(runtime.gate.setWhenIdle(150ms, 1500ms, nullptr, saysNothing, report) == 1, "held again");
    require(report.outcome == IdleOutcome::idle && report.waited < 100ms && since(stillBegan) < 100ms, "with no wait");
}

/* Busy, then quiet; and a request in the quiet window starts it again. The guest's request runs on past the whole quiet
 * time, so that a gate that counts the quiet time from the call, and not from the guest's last request, has its time
 * out before the guest has been quiet at all; the thread's waits only ever run longer than they say, never shorter. The
 * next request is made while the first still runs: an open gate admits it whatever the host does with the thread, and a
 * refusal fails the row. What the row asks of the gate is read from timestamps that the gate and the thread took
 * themselves: it closed no sooner than a quiet time after the last request, and no later than a generous bound after
 * it, and the report's wait lies between the two figures that the call's beginning and the gate's closing fix. */
void aRequestInTheQuietWindowStartsItAgainAtTheGate()
{
    constexpr auto quiet = 150ms;
    constexpr auto generous = 2000ms;
    Runtime runtime {halfTiming};
    auto running = std::make_unique<uml::gpu::RequestGate::Entry>(runtime.gpu.gate.enter());
    std::mutex mutex;
    std::condition_variable atTheDoor;
    bool callIsAtTheDoor = false;
    runtime.gpu.beforeClosing = [&] {
        {
            std::lock_guard lock(mutex);
            callIsAtTheDoor = true;
        }
        atTheDoor.notify_all();
    };
    /* While the second request still runs, and after it ended: the gate's own note of the last event is between them. */
    Clock::time_point lastEvent;
    Clock::time_point lastEventEnded;
    std::thread ends([&] {
        {
            std::unique_lock lock(mutex);
            require(atTheDoor.wait_for(lock, 5s, [&] { return callIsAtTheDoor; }), "the call that waits did not begin");
        }
        std::this_thread::sleep_for(quiet + 50ms);
        {
            auto next = runtime.gpu.gate.enter();
            require(bool(next), "the gate refused a request while the guest was busy");
            running.reset();
            /* The second request lasts, so that its end is the gate's last event and its beginning is not. */
            std::this_thread::sleep_for(100ms);
            lastEvent = Clock::now();
        }
        lastEventEnded = Clock::now();
    });
    IdleReport report;
    const auto began = Clock::now();
    const int result = runtime.gate.setWhenIdle(quiet, 5000ms, nullptr, saysNothing, report);
    ends.join();
    require(result == 1 && report.outcome == IdleOutcome::idle, "the guest went quiet in the end");
    const auto closed = runtime.gpu.quietClosedAt;
    require(closed >= lastEvent + quiet, "the quiet time counts from the last request");
    require(closed < lastEventEnded + quiet + generous, "the gate closed long after the quiet time");
    /* The report counts from a moment between `began` and the gate's receiving the call, to the gate's closing. */
    const auto toClosing = [&](Clock::time_point from) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(closed - from);
    };
    const auto callReceived = Clock::time_point(Clock::duration(runtime.gpu.closedAt.load()));
    require(report.waited >= toClosing(callReceived) && report.waited <= toClosing(began),
            "the report's wait is from the call to the closing of the gate");
}

/* A guest that is never quiet is held at the limit, and the call says so. */
void aBusyGuestIsHeldAtTheLimit()
{
    Runtime runtime {halfTiming};
    std::atomic_bool stop {false};
    std::atomic_bool started {false};
    std::thread busy([&] {
        while (!stop.load()) {
            auto entry = runtime.gpu.gate.enter();
            if (!entry) break;
            started.store(true);
            std::this_thread::sleep_for(5ms);
        }
    });
    while (!started.load()) std::this_thread::sleep_for(1ms);
    IdleReport report;
    const auto began = Clock::now();
    const int result = runtime.gate.setWhenIdle(150ms, 400ms, nullptr, saysNothing, report);
    stop.store(true);
    busy.join();
    require(report.outcome == IdleOutcome::limit, "the guest was never quiet");
    require(report.waited >= 390ms && report.waited < 1200ms && since(began) < 1500ms, "the hold was taken at the limit");
    require(result == 1 && runtime.gpu.requestsHeld(), "and is in effect");

    /* A request that still runs at the limit is waited for once, as for any hold, and the next hold is told so. */
    Runtime stuckRuntime {Timing {300ms, 1000ms}};
    auto stuck = stuckRuntime.gpu.gate.enter();
    require(bool(stuck), "a request is running");
    const auto stuckBegan = Clock::now();
    const int stuckResult = stuckRuntime.gate.setWhenIdle(100ms, 200ms, nullptr, saysNothing, report);
    require(stuckResult == 0 && report.outcome == IdleOutcome::limit, "held at the limit with the request still running");
    require(since(stuckBegan) >= 480ms && since(stuckBegan) < 1000ms, "after the limit and the drain, once");
    require(report.waited >= 190ms && report.waited < 350ms, "the report ends at the closing, not after the drain");
    require(stuckRuntime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing) == 0, "a later hold is told the same");
}

/* A request the guest waits on behind a fence is busy, and its answer makes the guest quiet. */
void aRequestOwedBehindAFenceIsBusy()
{
    Runtime runtime {halfTiming};
    runtime.gpu.gate.setOwed(1);
    std::thread answered([&] {
        std::this_thread::sleep_for(150ms);
        runtime.gpu.gate.setOwed(0);
    });
    IdleReport report;
    const int result = runtime.gate.setWhenIdle(60ms, 5000ms, nullptr, saysNothing, report);
    answered.join();
    require(result == 1 && report.outcome == IdleOutcome::idle, "quiet once the fence was answered");
    require(report.waited >= 200ms && report.waited < 2000ms, "and not before");

    Runtime stuck {halfTiming};
    stuck.gpu.gate.setOwed(1);
    require(stuck.gate.setWhenIdle(20ms, 200ms, nullptr, saysNothing, report) == 1, "held");
    require(report.outcome == IdleOutcome::limit && report.waited >= 190ms, "a fence never answered is held at the limit");
}

/* No guest, and a hold that was taken already: nothing to wait for, and the hold is asked for all the same. */
void aHoldWhenIdleWithNothingToWaitForSaysSo()
{
    Runtime runtime {halfTiming};
    IdleReport report;
    runtime.active = nullptr;
    require(runtime.gate.setWhenIdle(150ms, 1500ms, nullptr, saysNothing, report) == -1, "no guest runs");
    require(report.outcome == IdleOutcome::noGuest && report.waited < 100ms, "nothing was waited for");
    require(runtime.lifecycle.gpuHoldRequested(), "the hold waits for the next guest");
    require(runtime.gate.set(kernarium::gpu_hold::released, nullptr, saysNothing) == -1 && !runtime.lifecycle.gpuHoldRequested(),
            "and is given back");

    runtime.active = &runtime.gpu;
    require(runtime.gate.set(kernarium::gpu_hold::atOnce, nullptr, saysNothing) == 1, "the bound took the hold first");
    const auto began = Clock::now();
    require(runtime.gate.setWhenIdle(150ms, 1500ms, nullptr, saysNothing, report) == 1, "the answer is the first hold's");
    require(report.outcome == IdleOutcome::alreadyHeld && report.waited < 100ms && since(began) < 100ms, "found held, with no wait");

    /* The release after it opens the gate, and what waited runs. */
    require(runtime.gate.set(kernarium::gpu_hold::released, nullptr, saysNothing) == 1, "the requests are given back");
    require(!runtime.gpu.requestsHeld() && static_cast<bool>(runtime.gpu.gate.enter()), "parked requests go in");
}

/* The camera's wait is inside the limit, and a limit with nothing left asks nothing of it. */
void theCamerasWaitIsInsideTheLimit()
{
    Runtime runtime {halfTiming};
    RecordingVideo video;
    auto began = Clock::now();
    IdleReport report;
    (void)runtime.gate.setWhenIdle(50ms, 400ms, &video, saysNothing, report);
    require(video.deadlines.size() == 1, "the video was asked once");
    auto wait = std::chrono::duration_cast<std::chrono::milliseconds>(video.deadlines[0] - began);
    require(wait >= 380ms && wait < 500ms, "within the limit, not the camera's whole second");
    require(report.outcome == IdleOutcome::idle, "the video ended at once and the guest was quiet");

    Runtime roomy {halfTiming};
    RecordingVideo roomyVideo;
    began = Clock::now();
    (void)roomy.gate.setWhenIdle(50ms, 5000ms, &roomyVideo, saysNothing, report);
    wait = std::chrono::duration_cast<std::chrono::milliseconds>(roomyVideo.deadlines.at(0) - began);
    require(wait >= 980ms && wait < 1100ms, "a roomy limit leaves the camera its own bound");

    /* A limit with nothing left (the display's wait used it all) still tells the camera its video ended, and waits for
     * nothing. */
    Runtime none {halfTiming};
    RecordingVideo late;
    began = Clock::now();
    (void)none.gate.setWhenIdle(50ms, 0ms, &late, saysNothing, report);
    require(late.deadlines.size() == 1 && late.abandons == 0, "a limit of nothing did not tell the camera its video ended");
    require(late.deadlines[0] - began < 100ms, "and it was given no time to answer");
    require(none.gpu.requestsHeld() && none.lifecycle.gpuHoldRequested(), "and holds");

    /* A video that never stops costs the limit and not more: the wait is the limit's, and the hold follows at once. */
    Runtime stubborn {halfTiming};
    BackgroundVideo control;
    StubbornCamera camera {control};
    const auto stubbornBegan = Clock::now();
    const int result = stubborn.gate.setWhenIdle(50ms, 300ms, &control, saysNothing, report);
    require(result == 1 && stubborn.gpu.requestsHeld(), "held");
    require(since(stubbornBegan) >= 290ms && since(stubbornBegan) < 600ms, "after the limit, once, not the limit twice");
    require(report.waited >= 290ms && report.waited < 600ms, "and the report counts the camera's wait");
}

/* The leave whose display wait used the whole limit still ends the guest's camera video: the real control gets its
 * request, the worker is woken, and the hold is not held up for the answer. */
void theCameraIsToldItsVideoEndedEvenWhenTheLimitIsUsedUp()
{
    Runtime runtime {halfTiming};
    BackgroundVideo control;
    std::atomic_int wakes {0};
    control.attach([&] { wakes.fetch_add(1); });
    IdleReport report;
    const auto began = Clock::now();
    const int result = runtime.gate.setWhenIdle(50ms, 0ms, &control, saysNothing, report);
    require(result == 1 && runtime.gpu.requestsHeld(), "the hold is taken");
    require(since(began) < 250ms, "the hold was held up for the camera");
    require(wakes.load() == 1, "the camera's worker was not told its video ended");
    std::uint64_t request = 0;
    require(control.take(request) && request == 1, "the camera's request was not left for its worker");
    control.detach();
}

/* A reader of the guest's graphics memory holds the runtime's mutex when the leave asks for the hold. The limit is a
 * deadline from the call: the hold's wait for the mutex is part of it, and a request that tries to enter after it finds
 * the gate closed. The guest here is never quiet (a request is owed behind a fence), so only the deadline closes the gate;
 * its requests are real admissions at the gate. */
void aHoldThatWaitsForTheRuntimeMutexStillMeetsItsDeadline()
{
    Runtime runtime {halfTiming};
    runtime.gpu.gate.setOwed(1);
    std::unique_lock reader(runtime.mutex);
    const auto began = Clock::now();
    std::atomic<std::int64_t> lastAdmitted {-1};
    std::atomic<std::int64_t> firstRefused {-1};
    std::thread guest([&] {
        const auto until = Clock::now() + 5s;
        while (Clock::now() < until) {
            auto entry = runtime.gpu.gate.enter();
            const auto at = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count();
            if (!entry) {
                firstRefused.store(at);
                return;
            }
            lastAdmitted.store(at);
            std::this_thread::sleep_for(2ms);
        }
    });
    IdleReport report;
    int result = -2;
    std::thread hold([&] { result = runtime.gate.setWhenIdle(2000ms, 400ms, nullptr, saysNothing, report); });
    std::this_thread::sleep_for(400ms);
    reader.unlock();
    hold.join();
    guest.join();
    require(result == 1 && report.outcome == IdleOutcome::limit, "the guest was never quiet: the hold was taken at the limit");
    require(firstRefused.load() >= 0, "the gate never refused the guest's requests");
    require(firstRefused.load() <= 400 + 250, "a request was admitted well after the deadline: the wait for the mutex was added to it");
    require(lastAdmitted.load() < firstRefused.load(), "a request was admitted after the gate closed");
    require(report.waited >= 390ms && report.waited < 400ms + 250ms, "the report counts from the call, and ends at the deadline");
}

/* The report's milliseconds are the structure's 32 bits, saturated. */
void aReportedTimeSaturatesInTheStructure()
{
    using kernarium::gpu_hold::reportedMilliseconds;
    constexpr std::uint32_t most = 0xFFFFFFFFU;
    require(reportedMilliseconds(230ms) == 230U && reportedMilliseconds(0ms) == 0U, "a time that fits is as it is");
    require(reportedMilliseconds(std::chrono::milliseconds {-3}) == 0U, "a time before the call is nothing");
    require(reportedMilliseconds(std::chrono::milliseconds {4294967294LL}) == 4294967294U, "the last time below the limit is as it is");
    require(reportedMilliseconds(std::chrono::milliseconds {4294967295LL}) == most, "the limit is the limit");
    require(reportedMilliseconds(std::chrono::milliseconds {4294967296LL}) == most, "a time past it does not wrap");
    require(reportedMilliseconds(std::chrono::milliseconds::max()) == most, "nor does the longest");
}

/* The edge's bound takes the hold at its time while the hold that waits for quiet is still waiting, and the main path is
 * back inside the edge. */
void theBoundMeetsAHoldThatWaitsForQuiet()
{
    Runtime runtime {halfTiming};
    BackgroundVideo video;
    StubbornCamera camera {video};
    std::atomic_bool stop {false};
    std::atomic_bool started {false};
    std::thread busy([&] {
        while (!stop.load()) {
            auto entry = runtime.gpu.gate.enter();
            if (!entry) break;
            started.store(true);
            std::this_thread::sleep_for(3ms);
        }
    });
    while (!started.load()) std::this_thread::sleep_for(1ms);

    const auto edge = Clock::now();
    std::thread bound([&] {
        sleepUntil(edge + boundAfterTheEdge);
        (void)runtime.gate.set(kernarium::gpu_hold::atOnce, &video, saysNothing);
    });
    /* The main path has waited 100 ms for the display; the bound leaves it the rest of its time. */
    sleepUntil(edge + 100ms);
    IdleReport report;
    (void)runtime.gate.setWhenIdle(150ms, boundAfterTheEdge - since(edge), &video, saysNothing, report);
    const auto returned = since(edge);
    bound.join();
    stop.store(true);
    busy.join();
    require(report.outcome == IdleOutcome::limit || report.outcome == IdleOutcome::alreadyHeld,
            "the guest never was quiet; the limit or the bound's hold ended the wait");
    require(runtime.gpu.closedAfter(edge) <= boundAfterTheEdge + 150ms, "the gate closes at the bound's time");
    require(returned < edgeBudget && returned <= boundAfterTheEdge + halfTiming.drain + 250ms,
            "and the main path is back inside the edge, after the one drain");
    require(runtime.gpu.requestsHeld() && runtime.lifecycle.gpuHoldRequested(), "the gate is held and the hold is asked for");
}

/* ---- The edge's own bound and the hold that waits for the camera. A job whose display stays on, a video that never
 * stops and one GPU request that never ends: the clock starts at the edge. */

struct EdgeRun final {
    std::chrono::milliseconds closed {};
    std::chrono::milliseconds returned {};
};

/* `timerAt` and `mainAt`: when, after the edge, the bound's hold and the main path's hold begin (the main path has waited
 * for the display, a time at most the bound's). A negative time leaves the call out. */
EdgeRun theEdge(std::chrono::milliseconds timerAt, std::chrono::milliseconds mainAt)
{
    Runtime runtime {halfTiming};
    BackgroundVideo video;
    StubbornCamera camera {video};
    auto stuck = runtime.gpu.gate.enter();
    require(bool(stuck), "a request is running");

    const auto edge = Clock::now();
    std::thread bound;
    if (timerAt >= 0ms) {
        bound = std::thread([&] {
            sleepUntil(edge + timerAt);
            (void)runtime.gate.set(kernarium::gpu_hold::atOnce, &video, saysNothing);
        });
    }
    EdgeRun run;
    if (mainAt >= 0ms) {
        sleepUntil(edge + mainAt);
        const auto left = edgeBudget - since(edge);
        (void)runtime.gate.set(static_cast<int>(left.count()), &video, saysNothing);
        run.returned = since(edge);
    }
    if (bound.joinable()) bound.join();
    run.closed = runtime.gpu.closedAfter(edge);
    require(runtime.gpu.requestsHeld() && runtime.lifecycle.gpuHoldRequested(), "the gate is held and the hold is asked for");
    return run;
}

void theBoundHoldsByItsTimeAndTheMainPathEndsInsideTheEdge()
{
    /* The bound fires first, and the main path meets its hold already in progress. */
    const auto timerFirst = theEdge(boundAfterTheEdge, boundAfterTheEdge + 20ms);
    require(timerFirst.closed <= boundAfterTheEdge + 150ms, "the bound closes the gate at its time, not after another camera wait");
    require(timerFirst.returned < edgeBudget, "and the main path is back inside the edge's deadline");
    require(timerFirst.returned <= boundAfterTheEdge + halfTiming.drain + 200ms, "as soon as the bound's drain ends: a drain that is waited for once");
    /* The main path takes its hold first: the bound's lands while it waits for the camera, and ends that wait. */
    const auto mainFirst = theEdge(boundAfterTheEdge, boundAfterTheEdge - 20ms);
    require(mainFirst.closed <= boundAfterTheEdge + 150ms, "the bound closes the gate at its time while the main path waits");
    require(mainFirst.returned < edgeBudget, "and the main path, whose wait it ended, is back inside the edge's deadline");
    require(mainFirst.returned <= boundAfterTheEdge + halfTiming.drain + 200ms, "as soon as the bound's drain ends, not when its own wait would have");
}

void aMainPathThatCameLateWaitsForTheCameraOnlyWhatTheEdgeLeaves()
{
    /* No bound fires (it was withdrawn, or its thread has not run): the main path alone, after a display wait of the
     * bound's length. What the edge leaves after the drain is 1.25 s - 0.5 s = 0.75 s, not the camera's second. */
    const auto run = theEdge(-1ms, boundAfterTheEdge);
    require(run.closed >= boundAfterTheEdge + 600ms, "the main path waited for the camera");
    require(run.closed <= edgeBudget - 500ms + 150ms, "but only until the edge budget less the drain, so the drain ends inside the edge");
    /* The allowance is nominal: the camera's wait and the drain together use what the edge left, so the hold is back at
     * the deadline, to within the wake-ups of its timers. */
    require(run.returned <= edgeBudget + 150ms, "and the hold is back at the edge's deadline");
    require(run.returned <= run.closed + halfTiming.drain + 200ms, "after the one drain the request that runs costs");
}

/* ---- A guest that restarts while the hold waits for the camera does not boot behind the gate. */

class RestartingGuest final : public kernarium::restart::Machine {
public:
    /* When the application's hold arrives: while the old guest runs (its camera is still to answer), or while the
     * restarted guest's boot is being built. `gateClosesBeforeAdmission` is for the second: the hold's close has landed
     * by the time the loop would run the guest. */
    enum class When { whileTheOldGuestRuns, whileTheNextBootIsBuilt };

    explicit RestartingGuest(When when = When::whileTheOldGuestRuns, bool gateClosesBeforeAdmission = false)
        : when_(when), gateClosesBeforeAdmission_(gateClosesBeforeAdmission)
    {
        runtime.gpu.beforeClosing = [this] {
            const auto until = Clock::now() + 5s;
            while (!letTheGateClose_.load() && Clock::now() < until) std::this_thread::sleep_for(1ms);
        };
        /* The release clears the application's request and, after it, opens the gate. The gate opens here only once the loop
         * has looked at the cleared request twice since: it found the gate still closed and went on waiting, or it ran the
         * guest behind the closed gate. What a loop that wakes between the two steps does is then the same on every run, and
         * not what the scheduler leaves of the window. */
        runtime.gpu.beforeOpening = [this] {
            const auto looked = waits.load();
            const bool progressed = waitForProgress([&] { return waits.load() >= looked + 2 || entered.load() >= 2; });
            require(progressed, "the loop did not look at the cleared request");
        };
    }
    ~RestartingGuest() override
    {
        letTheGateClose_.store(true);
        if (hold_.joinable()) hold_.join();
        video.detach();
    }

    /* The application asks for the hold; it waits for the guest's camera first. */
    void askForTheHold()
    {
        hold_ = std::thread([this] { (void)runtime.gate.set(kernarium::gpu_hold::withCamera, &video, saysNothing); });
    }
    void letTheGateClose()
    {
        letTheGateClose_.store(true);
        if (hold_.joinable()) hold_.join();
    }

    bool startBoot(unsigned number, bool) override
    {
        if (when_ == When::whileTheNextBootIsBuilt && number == 1) {
            /* The application leaves the foreground while the restarted guest's services are being made: the old
             * guest's wait is over and the loop's guard has looked already. */
            askForTheHold();
            const auto until = Clock::now() + 5s;
            while (!runtime.lifecycle.gpuHoldRequested() && Clock::now() < until) std::this_thread::sleep_for(1ms);
            require(runtime.lifecycle.gpuHoldRequested(), "the hold is asked for while the boot is built");
            if (gateClosesBeforeAdmission_) letTheGateClose();
        }
        started.store(number + 1);
        return true;
    }
    int enter() override
    {
        entered.fetch_add(1);
        progressed();
        if (started.load() == 1 && when_ == When::whileTheNextBootIsBuilt) return 0;
        if (started.load() == 1) {
            video.attach([] {});
            askForTheHold();
            /* The guest's camera layer answers, and the guest restarts. */
            std::uint64_t request = 0;
            const auto until = Clock::now() + 5s;
            while (!video.take(request) && Clock::now() < until) std::this_thread::sleep_for(1ms);
            require(request != 0, "the hold ended the guest's video");
            video.ended(request, 1);
            return 0;
        }
        /* The restarted guest's first GPU request. */
        enteredWhilePending = runtime.lifecycle.gpuHoldRequested();
        enteredWithGateHeld = runtime.gpu.requestsHeld();
        enteredAdmitted = bool(runtime.gpu.gate.enter());
        return 0;
    }
    bool runEnd(kernarium::restart::RunEnd& end) override
    {
        end.kind = started.load() == 1 ? kernarium::restart::RunEnd::Kind::restart : kernarium::restart::RunEnd::Kind::powerOff;
        return true;
    }
    bool startRefusedForMemory() noexcept override { return false; }
    /* The old guest's camera goes with it, which ends the wait that was for it. */
    void stopBoot() noexcept override { video.detach(); }
    void resetLink() noexcept override {}
    bool stopRequested() noexcept override { return false; }
    bool bootHeld() noexcept override { return runtime.lifecycle.held(); }
    void waitWhileHeld(std::chrono::milliseconds slice) override
    {
        waits.fetch_add(1);
        progressed();
        runtime.lifecycle.waitWhileHeld(slice);
    }
    void pause(std::chrono::milliseconds delay) override { std::this_thread::sleep_for(delay); }
    kernarium::restart::Clock::time_point now() noexcept override { return kernarium::restart::Clock::now(); }
    void say(const std::string&) noexcept override {}
    void restarting(unsigned) noexcept override {}
    bool consoleAnswers() noexcept override { return true; }
    void booted(unsigned, bool) noexcept override {}

    Runtime runtime {halfTiming};
    BackgroundVideo video;
    std::atomic<unsigned> started {};
    std::atomic<unsigned> entered {};
    std::atomic<unsigned> waits {};
    bool enteredWithGateHeld {};
    bool enteredWhilePending {};
    bool enteredAdmitted {};

private:
    /* The loop has counted a wait or an entry. */
    void progressed()
    {
        {
            std::lock_guard lock(progress_);
        }
        progressedCondition_.notify_all();
    }
    /* Whether `done` holds before the row's usual 5 s end. */
    template <class Done>
    bool waitForProgress(Done done)
    {
        std::unique_lock lock(progress_);
        return progressedCondition_.wait_for(lock, 5s, done);
    }

    std::mutex progress_;
    std::condition_variable progressedCondition_;
    const When when_;
    const bool gateClosesBeforeAdmission_;
    std::thread hold_;
    std::atomic<bool> letTheGateClose_ {};
};

void aGuestThatRestartsWhileTheHoldWaitsForTheCameraBootsAfterTheRelease()
{
    RestartingGuest guest;
    int result = -1;
    std::thread loop([&] {
        result = kernarium::restart::run(guest, {.consolePoll = 1ms, .consoleBound = 20ms, .heldPoll = 1ms});
    });
    const auto until = Clock::now() + 5s;
    /* The loop has the guest restarted and waits at the boot guard, with the hold asked for and the gate still open. */
    while (guest.waits.load() < 3 && Clock::now() < until) std::this_thread::sleep_for(1ms);
    require(guest.waits.load() >= 3, "the restarted guest's boot waits for the hold that is pending");
    require(!guest.runtime.gpu.requestsHeld(), "the gate has not closed yet: the hold waits for the old guest's camera");
    /* The hold's camera wait ended with the old guest's camera; its close lands now, while the boot is held back. */
    guest.letTheGateClose();
    require(guest.runtime.gpu.requestsHeld(), "the gate is closed");
    require(guest.started.load() == 1, "and the restarted guest has not begun to boot behind it");
    /* The application returns. */
    (void)guest.runtime.gate.set(kernarium::gpu_hold::released, &guest.video, saysNothing);
    loop.join();
    require(result == 0, "the launch ends");
    require(guest.started.load() == 2, "the restarted guest boots once the requests are given back");
    require(!guest.enteredWithGateHeld && guest.enteredAdmitted, "and its GPU requests are answered");
}

/* The review's interleaving: the old guest ended and the loop's guard found no hold; the application leaves while the next
 * boot is built, and the loop is about to run the guest. It must not: a guest that boots behind a closed gate (or one that
 * is closing) runs without 3D for the whole boot. `gateClosesBeforeAdmission` is the hold whose close has landed; without
 * it the close still waits for the guest's requests, and only the request for the hold is there. */
void aHoldThatArrivesWhileTheNextBootIsBuiltKeepsTheRestartedGuestOutUntilTheRelease(bool gateClosesBeforeAdmission)
{
    RestartingGuest guest {RestartingGuest::When::whileTheNextBootIsBuilt, gateClosesBeforeAdmission};
    int result = -1;
    std::thread loop([&] {
        result = kernarium::restart::run(guest, {.consolePoll = 1ms, .consoleBound = 20ms, .heldPoll = 1ms});
    });
    const auto until = Clock::now() + 5s;
    while ((guest.started.load() < 2 || (guest.waits.load() < 3 && guest.entered.load() < 2)) && Clock::now() < until)
        std::this_thread::sleep_for(1ms);
    require(guest.started.load() == 2, "the restarted guest's boot was built");
    require(guest.entered.load() == 1 && guest.waits.load() >= 3,
            "the loop waits for the hold that arrived while the boot was built, and has not run the restarted guest");
    require(guest.runtime.gpu.requestsHeld() == gateClosesBeforeAdmission, "the gate is as the hold has left it");
    guest.letTheGateClose();
    require(guest.runtime.gpu.requestsHeld(), "the hold's close lands");
    std::this_thread::sleep_for(30ms);
    require(guest.entered.load() == 1, "and the restarted guest is still not run behind it");
    /* The application returns. */
    (void)guest.runtime.gate.set(kernarium::gpu_hold::released, &guest.video, saysNothing);
    loop.join();
    require(result == 0, "the launch ends");
    require(guest.entered.load() == 2, "the restarted guest runs once the requests are given back");
    require(!guest.enteredWhilePending && !guest.enteredWithGateHeld && guest.enteredAdmitted,
            "with no hold pending, and its GPU requests answered");
}

void aHoldThatArrivesWhileTheNextBootIsBuiltAndHasClosedTheGate()
{
    aHoldThatArrivesWhileTheNextBootIsBuiltKeepsTheRestartedGuestOutUntilTheRelease(true);
}

void aHoldThatArrivesWhileTheNextBootIsBuiltAndHasNotClosedTheGateYet()
{
    aHoldThatArrivesWhileTheNextBootIsBuiltKeepsTheRestartedGuestOutUntilTheRelease(false);
}

} // namespace

int main(int argc, char** argv)
{
    /* A row's name on the command line runs that row alone. */
    const char* const only = argc > 1 ? argv[1] : nullptr;
#define ROW(name) \
    if (only == nullptr || std::string(only) == #name) name()
    ROW(aDeadlineLeavesTheCameraWhatIsLeftAfterTheDrain);
    ROW(aHoldWithADeadlineWaitsForTheCameraOnlyWithinIt);
    ROW(aGuestWithNoCameraIsHeldAndReleasedWithoutAWait);
    ROW(aSecondHoldOfAGateThatDidNotDrainIsToldSo);
    ROW(aGuestThatGoesQuietIsHeldAfterTheQuietTime);
    ROW(aRequestInTheQuietWindowStartsItAgainAtTheGate);
    ROW(aBusyGuestIsHeldAtTheLimit);
    ROW(aRequestOwedBehindAFenceIsBusy);
    ROW(aHoldWhenIdleWithNothingToWaitForSaysSo);
    ROW(theCamerasWaitIsInsideTheLimit);
    ROW(theCameraIsToldItsVideoEndedEvenWhenTheLimitIsUsedUp);
    ROW(aHoldThatWaitsForTheRuntimeMutexStillMeetsItsDeadline);
    ROW(aReportedTimeSaturatesInTheStructure);
    ROW(theBoundMeetsAHoldThatWaitsForQuiet);
    ROW(theBoundHoldsByItsTimeAndTheMainPathEndsInsideTheEdge);
    ROW(aMainPathThatCameLateWaitsForTheCameraOnlyWhatTheEdgeLeaves);
    ROW(aGuestThatRestartsWhileTheHoldWaitsForTheCameraBootsAfterTheRelease);
    ROW(aHoldThatArrivesWhileTheNextBootIsBuiltAndHasClosedTheGate);
    ROW(aHoldThatArrivesWhileTheNextBootIsBuiltAndHasNotClosedTheGateYet);
#undef ROW
    return 0;
}

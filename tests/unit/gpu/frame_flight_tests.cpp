// SPDX-License-Identifier: GPL-2.0-or-later

/* A presentation has one frame on the host GPU at a time, and its end waits
 * for that frame: the process may leave soon after, and a command buffer still
 * queued then is work the host's kernel has to finish. The flight is what the
 * wait and the claim share, so the test drives it from two threads with a
 * stand-in for Metal's completion: a thread that releases the frame later.
 *
 * It fails when the close does not wait for a frame that is out, when a late
 * claim is let through after the close, when the wait gives up before its
 * bound or never gives up, and when a frame that completes wakes nobody. */

#include "frame_flight.hpp"
#include "require.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

using uml::gpu::FrameFlight;
using uml::testing::require;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {

void oneFrameAtATime()
{
    FrameFlight flight;
    require(flight.available(), "a fresh flight was not available");
    require(flight.claim(), "a fresh flight refused a frame");
    require(flight.inFlight(), "a claimed frame was not in flight");
    require(!flight.available(), "a flight with a frame out was available");
    require(!flight.claim(), "a second frame was let through");
    flight.release();
    require(!flight.inFlight(), "a released frame was still in flight");
    require(flight.claim(), "a released flight refused a frame");
    flight.release();
}

void aSettleWithNothingOutIsImmediate()
{
    FrameFlight flight;
    const auto begun = Clock::now();
    require(flight.settle(10s), "an empty flight did not settle");
    require(Clock::now() - begun < 1s, "an empty flight waited");
}

void aCloseWaitsForTheFrameThatIsOut()
{
    FrameFlight flight;
    require(flight.claim());
    std::atomic_bool completed {};
    /* Metal's thread, completing the frame 150 ms from now. */
    std::thread completion([&] {
        std::this_thread::sleep_for(150ms);
        completed.store(true);
        flight.release();
    });
    const auto begun = Clock::now();
    const bool settled = flight.close(30s);
    const auto waited = Clock::now() - begun;
    require(settled, "the close gave up on a frame that completed");
    require(completed.load(), "the close returned before the frame completed");
    require(waited >= 100ms, "the close did not wait for the frame");
    require(waited < 10s, "the close waited past the frame's completion");
    completion.join();
}

void aFrameThatNeverCompletesIsWaitedForOnlyTheBound()
{
    FrameFlight flight;
    require(flight.claim());
    const auto begun = Clock::now();
    const bool settled = flight.close(250ms);
    const auto waited = Clock::now() - begun;
    require(!settled, "the close claimed a frame settled that is still out");
    require(waited >= 240ms, "the close gave up before its bound");
    require(waited < 5s, "the close waited past its bound");
    require(flight.inFlight(), "the close dropped a frame that is out");
}

void aClosedFlightTakesNoNewFrame()
{
    FrameFlight flight;
    require(flight.close(1s));
    require(!flight.available(), "a closed flight was available");
    require(!flight.claim(), "a closed flight took a frame");
    require(flight.settle(1s), "a closed empty flight did not settle");
}

void aDrawThatRacesTheCloseEitherCompletesOrIsRefused()
{
    /* The close and the claim from two threads, many times: after the close
     * returns settled, no frame is out, and none can start. */
    for (int round = 0; round < 200; ++round) {
        FrameFlight flight;
        std::atomic_bool stop {};
        std::atomic_int started {};
        std::thread drawer([&] {
            while (!stop.load()) {
                if (!flight.claim())
                    continue;
                started.fetch_add(1);
                std::this_thread::sleep_for(100us);
                flight.release();
            }
        });
        std::this_thread::sleep_for(300us);
        require(flight.close(10s), "the close did not settle");
        require(!flight.inFlight(), "a frame was out after the close");
        const auto afterClose = started.load();
        std::this_thread::sleep_for(500us);
        require(started.load() == afterClose,
            "a frame started after the close returned");
        stop.store(true);
        drawer.join();
    }
}

void aSettleDoesNotCloseTheFlight()
{
    FrameFlight flight;
    require(flight.claim());
    std::thread completion([&] {
        std::this_thread::sleep_for(50ms);
        flight.release();
    });
    require(flight.settle(30s), "the settle gave up on a frame that completed");
    completion.join();
    require(flight.claim(), "a settle closed the flight");
    flight.release();
}

} // namespace

int main()
{
    oneFrameAtATime();
    aSettleWithNothingOutIsImmediate();
    aCloseWaitsForTheFrameThatIsOut();
    aFrameThatNeverCompletesIsWaitedForOnlyTheBound();
    aClosedFlightTakesNoNewFrame();
    aDrawThatRacesTheCloseEitherCompletesOrIsRefused();
    aSettleDoesNotCloseTheFlight();
    std::puts("frame flight tests passed");
    return 0;
}

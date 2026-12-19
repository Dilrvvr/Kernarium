// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The video services' open streams at the end of a process.
 *
 * A guest's hardware encoder and decoder sessions end before the process does.
 * The ends that unwind nothing reach the services through the exit drain, for
 * as long as a `StreamsExitDrain` lives: it closes the service's request gate,
 * which has the service's thread run the device's notice of the closing (the
 * two video devices end their streams there). The service here is the gate
 * alone, with a thread that answers its notice as a server does.
 *
 * Each case runs in a forked child, because the drain is one for the process.
 *
 * The cases fail when the drain does not close the gate, closes it after the
 * registration is gone, closes it before the drain is asked for, waits longer
 * than the streams' own bound for a service that does not answer, waits out
 * the bound for one that does, waits for a service whose own thread the exit
 * began on, or a video service does not hold its drain for as long as it lives.
 */
#include "exit_drain.hpp"
#include "in_process_service.hpp"
#include "request_gate.hpp"
#include "require.hpp"
#include "streams_exit_drain.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using uml::gpu::RequestGate;
using uml::testing::require;
using uml::video::StreamsExitDrain;

long millisecondsSince(Clock::time_point begun) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begun).count();
}

void theExitDrainClosesTheGate() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    const auto gate = std::make_shared<RequestGate>();
    StreamsExitDrain streams{gate};
    require(!gate->held(), "registering closed the gate");
    require(uml::device::drain_before_exit(2s) == uml::device::ExitDrainOutcome::settled,
        "the drain settles");
    require(gate->held(), "the drain left the service's gate open");
}

void anUnregisteredDrainLeavesTheGateOpen() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    const auto gate = std::make_shared<RequestGate>();
    {
        StreamsExitDrain streams{gate};
    }
    require(uml::device::drain_before_exit(2s) == uml::device::ExitDrainOutcome::settled,
        "the drain settles");
    require(!gate->held(), "a registration that is gone closed the gate");
}

/* A service that never answers its notice, as a device stuck in a hardware
 * call: the exit waits for the streams' own bound and not for the drain's. */
void aServiceThatDoesNotAnswerIsWaitedForNoLongerThanTheBound() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    const auto gate = std::make_shared<RequestGate>();
    gate->noticeHolds(true);
    (void)gate->serving(true);
    StreamsExitDrain streams{gate};
    const auto begun = Clock::now();
    const auto outcome = uml::device::drain_before_exit(uml::device::exit_drain_bound);
    const auto milliseconds = millisecondsSince(begun);
    require(outcome == uml::device::ExitDrainOutcome::settled, "the drain settles");
    require(gate->held(), "the gate was not closed");
    require(milliseconds >= 900, "the exit did not wait for the service at all");
    require(milliseconds < 2500, "the exit waited past the streams' bound for the service");
}

/* A service whose thread answers the notice, as the server does between two
 * requests, is not waited out. */
void aServiceThatAnswersIsNotWaitedOutFor() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    const auto gate = std::make_shared<RequestGate>();
    gate->noticeHolds(true);
    (void)gate->serving(true);
    std::atomic<bool> noticed{};
    std::atomic<bool> stop{};
    std::thread service([&] {
        while (!stop) {
            const auto holds = gate->holds();
            if (holds != 0 && gate->held()) {
                gate->noticeDone(holds, true);
                noticed = true;
                return;
            }
            std::this_thread::sleep_for(1ms);
        }
    });
    StreamsExitDrain streams{gate};
    const auto begun = Clock::now();
    const auto outcome = uml::device::drain_before_exit(uml::device::exit_drain_bound);
    const auto milliseconds = millisecondsSince(begun);
    stop = true;
    service.join();
    require(outcome == uml::device::ExitDrainOutcome::settled, "the drain settles");
    require(noticed, "the service was not told of the closing");
    require(milliseconds < 500, "the exit waited out the bound for a service that answered");
}

/* The exit begins on the service's own thread, as a fault in the device does:
 * that thread stands in its handler and answers nothing, so a drain that waits
 * for the service waits for the thread that waits for it. */
void anExitThatBeganOnTheServiceThreadDoesNotWaitForIt() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    const auto gate = std::make_shared<RequestGate>();
    gate->noticeHolds(true);
    (void)gate->serving(true);
    StreamsExitDrain streams{gate};
    long milliseconds = -1;
    auto outcome = uml::device::ExitDrainOutcome::not_started;
    std::thread service([&] {
        streams.bindServiceThread();
        const auto begun = Clock::now();
        outcome = uml::device::drain_before_exit(uml::device::exit_drain_bound);
        milliseconds = millisecondsSince(begun);
    });
    service.join();
    require(outcome == uml::device::ExitDrainOutcome::settled, "the drain settles");
    require(milliseconds >= 0 && milliseconds < 500,
        "the drain that began on the service's thread waited for that thread");
    require(!gate->held(), "the gate was closed on a thread that cannot answer");
}

/* The decoder service registers its streams' drain and keeps it for as long
 * as it lives: with every slot taken but one, the service takes that one, and
 * it is free again once the service is gone. */
void theServiceKeepsADrainSlotForAsLongAsItLives() {
    const auto none = [](void*, uml::device::ExitDrainRegistration::Clock::time_point) noexcept {};
    std::vector<std::unique_ptr<uml::device::ExitDrainRegistration>> fillers;
    try {
        for (;;)
            fillers.push_back(std::make_unique<uml::device::ExitDrainRegistration>(none, nullptr));
    } catch (const std::length_error&) {
    }
    require(!fillers.empty(), "no slot was taken");
    fillers.pop_back();
    auto service = uml::video::makeInProcessService();
    require(service != nullptr, "the service was not made");
    bool taken = false;
    try {
        uml::device::ExitDrainRegistration extra{none, nullptr};
    } catch (const std::length_error&) {
        taken = true;
    }
    require(taken, "the service holds no exit drain slot");
    service.reset();
    try {
        uml::device::ExitDrainRegistration extra{none, nullptr};
    } catch (const std::length_error&) {
        require(false, "the service's slot was not freed with it");
    }
}

bool inChild(void (*run)()) {
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child == 0) {
        ::alarm(60);
        try {
            run();
        } catch (const std::exception& error) {
            std::fprintf(stderr, "%s\n", error.what());
            ::_exit(1);
        }
        ::_exit(0);
    }
    int status = 0;
    return child > 0 && ::waitpid(child, &status, 0) == child && WIFEXITED(status) &&
        WEXITSTATUS(status) == 0;
}

} // namespace

int main() {
    struct Case {
        const char* name;
        void (*run)();
    };
    static const Case cases[] = {
        {"theExitDrainClosesTheGate", theExitDrainClosesTheGate},
        {"anUnregisteredDrainLeavesTheGateOpen", anUnregisteredDrainLeavesTheGateOpen},
        {"aServiceThatDoesNotAnswerIsWaitedForNoLongerThanTheBound",
            aServiceThatDoesNotAnswerIsWaitedForNoLongerThanTheBound},
        {"aServiceThatAnswersIsNotWaitedOutFor", aServiceThatAnswersIsNotWaitedOutFor},
        {"anExitThatBeganOnTheServiceThreadDoesNotWaitForIt",
            anExitThatBeganOnTheServiceThreadDoesNotWaitForIt},
        {"theServiceKeepsADrainSlotForAsLongAsItLives",
            theServiceKeepsADrainSlotForAsLongAsItLives},
    };
    unsigned failed = 0;
    for (const auto& entry : cases) {
        if (!inChild(entry.run)) {
            std::fprintf(stderr, "%s failed\n", entry.name);
            ++failed;
        }
    }
    if (failed != 0)
        return 1;
    std::puts("video streams exit ok");
    return 0;
}

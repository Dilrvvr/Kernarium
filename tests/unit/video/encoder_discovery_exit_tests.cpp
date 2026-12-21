// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The video encoder's capability discovery at the end of a process.
 *
 * Discovery opens hardware encoder sessions on a thread that nothing joins, so
 * every end settles it first. The clean end calls `settle_encoder_discovery`;
 * the ends that unwind nothing reach it through the exit drain, for as long as
 * an `EncoderDiscoveryExitDrain` lives. The discovery is the encoder's unit-test
 * variant, which reports whether the process's service was made and whether its
 * probes were told that the process is ending; no encoder session is opened,
 * and the product's discovery is never started.
 *
 * Each case runs in a forked child, because the end of the process is a flag
 * of the process.
 *
 * The cases fail when the exit drain does not settle the discovery, settles it
 * after the registration is gone, or settles it before the drain is asked for;
 * when settling makes the discovery it is about to end; when the clean end does
 * not end it; when an exit that began on the discovery's own thread waits
 * for that thread; and when a discovery that hangs keeps more than its share
 * of a short bound from the callback registered after it.
 */
#include "apple/video_encoder_internal.hpp"
#include "encoder_discovery_exit.hpp"
#include "exit_drain.hpp"
#include "require.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace std::chrono_literals;
using uml::platform::apple_encoder::processDiscoveryCreated;
using uml::platform::apple_encoder::productionDiscoveryCancelled;
using uml::testing::require;

void theExitDrainSettlesTheDiscovery() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    uml::video::EncoderDiscoveryExitDrain registration;
    require(!productionDiscoveryCancelled(), "a process that is not ending is not told so");
    require(uml::device::drain_before_exit(2s) == uml::device::ExitDrainOutcome::settled,
        "the drain settles");
    require(productionDiscoveryCancelled(), "the discovery was ended by it");
    require(!processDiscoveryCreated(), "and no service was made to end");
}

void anUnregisteredDiscoveryIsNotSettledByTheDrain() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    {
        uml::video::EncoderDiscoveryExitDrain registration;
    }
    require(uml::device::drain_before_exit(2s) == uml::device::ExitDrainOutcome::settled,
        "the drain settles");
    require(!productionDiscoveryCancelled(), "a registration that is gone is not called");
}

void aDrainThatIsNotAskedForDoesNotSettle() {
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    uml::video::EncoderDiscoveryExitDrain registration;
    require(
        !productionDiscoveryCancelled() && !processDiscoveryCreated(), "registering ends nothing");
}

void theCleanEndSettlesTheDiscoveryAndMakesNoService() {
    require(!productionDiscoveryCancelled(), "a process that is not ending is not told so");
    require(uml::video::settle_encoder_discovery(uml::video::encoder_discovery_settle_bound),
        "nothing runs");
    require(productionDiscoveryCancelled(), "the discovery was ended");
    require(!processDiscoveryCreated(), "without making a service to end");
}

/* The exit begins on the discovery's own thread, as a fault in a session call
 * does: the handler there waits for the drain, so a drain that waits for the
 * discovery waits for the thread that waits for it. The hardware list is the
 * step that is stuck in the handler. */
void anExitThatBeganOnTheDiscoveryThreadDoesNotWaitForIt() {
    using Clock = std::chrono::steady_clock;
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    uml::video::EncoderDiscoveryExitDrain registration;

    std::atomic<bool> first {true};
    std::atomic<bool> ended {};
    std::atomic<long> milliseconds {-1};
    std::atomic<int> outcome {-1};
    uml::platform::apple_encoder::DiscoveryHooks hooks;
    hooks.run = [](const uml::platform::apple_encoder::Probe&) {
        return uml::platform::apple_encoder::Stream {};
    };
    hooks.countSessions = [](const uml::platform::VideoEncodeSettings&) { return 1U; };
    hooks.listedProfiles = [](uml::platform::VideoCodec) { return std::set<std::string> {}; };
    hooks.pause = [](unsigned) {};
    hooks.now = [] { return std::uint64_t {1}; };
    hooks.load = [] { return std::optional<uml::platform::apple_encoder::Discovery> {}; };
    hooks.store = [](const uml::platform::apple_encoder::Discovery&) {};
    hooks.hardwareListed = [&](uml::platform::VideoCodec) -> std::optional<bool> {
        if (first.exchange(false)) {
            const auto begun = Clock::now();
            outcome = static_cast<int>(uml::device::drain_before_exit(5s));
            milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - begun).count();
            ended = true;
        }
        return false;
    };
    auto service = uml::platform::apple_encoder::makeDiscoveryService(std::move(hooks));
    uml::platform::apple_encoder::adoptAsProcessDiscovery(*service);
    service->start();
    for (unsigned waited = 0; !ended && waited < 20'000; waited += 10)
        std::this_thread::sleep_for(10ms);
    require(ended, "the drain ended");
    require(outcome == static_cast<int>(uml::device::ExitDrainOutcome::settled),
        "and settled");
    require(milliseconds >= 0 && milliseconds < 1000,
        "the drain that began on the discovery's thread waited for that thread");
    require(productionDiscoveryCancelled(), "the discovery was told that the process ends");
    require(service->stop(10s), "and it ends at its next step");
}

/* What a callback registered after the discovery's saw of the drain. */
struct LaterCallback {
    std::atomic<bool> ran {};
    std::atomic<long> millisecondsLeft {-1};
};

void recordTheShare(
    void* context, uml::device::ExitDrainRegistration::Clock::time_point deadline) noexcept {
    auto& later = *static_cast<LaterCallback*>(context);
    later.millisecondsLeft = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - uml::device::ExitDrainRegistration::Clock::now()).count();
    later.ran = true;
}

/* A discovery that hangs in a hardware call, when a fault or a guest crash
 * gives the drain its short bound, keeps no more than its share of it: the
 * callback registered after it (the GPU service's) still runs, with about the
 * rest of the bound to settle in. */
void aHungDiscoveryLeavesTheRestOfAShortBound() {
    using Clock = std::chrono::steady_clock;
    require(uml::device::start_exit_drain(), "the drain's thread starts");
    uml::video::EncoderDiscoveryExitDrain registration;
    LaterCallback later;
    uml::device::ExitDrainRegistration afterIt {recordTheShare, &later};

    std::atomic<bool> inTheCall {};
    std::atomic<bool> release {};
    uml::platform::apple_encoder::DiscoveryHooks hooks;
    hooks.run = [](const uml::platform::apple_encoder::Probe&) {
        return uml::platform::apple_encoder::Stream {};
    };
    hooks.countSessions = [](const uml::platform::VideoEncodeSettings&) { return 1U; };
    hooks.listedProfiles = [](uml::platform::VideoCodec) { return std::set<std::string> {}; };
    hooks.pause = [](unsigned) {};
    hooks.now = [] { return std::uint64_t {1}; };
    hooks.load = [] { return std::optional<uml::platform::apple_encoder::Discovery> {}; };
    hooks.store = [](const uml::platform::apple_encoder::Discovery&) {};
    hooks.hardwareListed = [&](uml::platform::VideoCodec) -> std::optional<bool> {
        inTheCall = true;
        for (unsigned waited = 0; !release && waited < 10'000; waited += 5)
            std::this_thread::sleep_for(5ms);
        return false;
    };
    auto service = uml::platform::apple_encoder::makeDiscoveryService(std::move(hooks));
    uml::platform::apple_encoder::adoptAsProcessDiscovery(*service);
    service->start();
    for (unsigned waited = 0; !inTheCall && waited < 10'000; waited += 10)
        std::this_thread::sleep_for(10ms);
    require(inTheCall, "the discovery reached its hardware call");

    const auto begun = Clock::now();
    const auto outcome = uml::device::drain_before_exit(uml::device::exit_drain_fault_bound);
    const auto milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begun).count();
    release = true;
    require(later.ran, "a hung discovery kept the callback after it from running");
    require(later.millisecondsLeft >= 700,
        "a hung discovery took more than its share of a short bound");
    require(outcome == uml::device::ExitDrainOutcome::settled, "and the drain settled");
    require(milliseconds < 2500, "the drain kept past its short bound");
    require(service->stop(10s), "the hung discovery ends at its next step");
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
        {"theExitDrainSettlesTheDiscovery", theExitDrainSettlesTheDiscovery},
        {"anUnregisteredDiscoveryIsNotSettledByTheDrain",
            anUnregisteredDiscoveryIsNotSettledByTheDrain},
        {"aDrainThatIsNotAskedForDoesNotSettle", aDrainThatIsNotAskedForDoesNotSettle},
        {"theCleanEndSettlesTheDiscoveryAndMakesNoService",
            theCleanEndSettlesTheDiscoveryAndMakesNoService},
        {"anExitThatBeganOnTheDiscoveryThreadDoesNotWaitForIt",
            anExitThatBeganOnTheDiscoveryThreadDoesNotWaitForIt},
        {"aHungDiscoveryLeavesTheRestOfAShortBound", aHungDiscoveryLeavesTheRestOfAShortBound},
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
    std::puts("video encoder discovery exit ok");
    return 0;
}

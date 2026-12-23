// SPDX-License-Identifier: GPL-2.0-or-later

/* A reclaim of cached GPU memory and the hold of a backgrounded application
 * (ReclaimGate): the hold waits for a reclaim under way and lets none run, and
 * its end waits for nothing, a reclaim under way included. */

#include "reclaim_gate.hpp"
#include "require.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <semaphore>
#include <thread>

namespace {

using uml::gpu::ReclaimGate;
using uml::testing::require;

/* What a step that must not wait is given, and what a step that must wait is
 * watched for. */
constexpr std::chrono::seconds prompt{10};
constexpr std::chrono::milliseconds watched{200};

/* A reclaim that stays inside until the test lets it go. */
struct Reclaim final {
    explicit Reclaim(ReclaimGate& gate)
        : result(std::async(std::launch::async, [this, &gate] {
              return gate.run([this]() -> std::uint64_t {
                  inside.release();
                  go.acquire();
                  return 7;
              });
          })) {
        inside.acquire();
    }

    std::binary_semaphore inside{0};
    std::binary_semaphore go{0};
    std::future<std::uint64_t> result;
};

void aReturnDoesNotWaitForAReclaim() {
    ReclaimGate gate;
    Reclaim reclaim(gate);
    auto opened = std::async(std::launch::async, [&gate] { gate.setHeld(false); });
    const bool returned = opened.wait_for(prompt) == std::future_status::ready;
    reclaim.go.release();
    require(returned, "the end of a hold waited for the reclaim under way");
    require(reclaim.result.get() == 7, "the reclaim's result was lost");
}

void aHoldWaitsForTheReclaimAndStopsTheNext() {
    ReclaimGate gate;
    Reclaim reclaim(gate);
    auto held = std::async(std::launch::async, [&gate] { gate.setHeld(true); });
    const bool early = held.wait_for(watched) == std::future_status::ready;
    reclaim.go.release();
    require(held.wait_for(prompt) == std::future_status::ready, "the hold never landed");
    require(!early, "a hold did not wait for the reclaim under way");
    require(gate.held(), "the hold was not set");
    bool ran = false;
    require(gate.run([&ran]() -> std::uint64_t {
        ran = true;
        return 1;
    }) == 0 &&
            !ran,
        "a reclaim ran while held");
    gate.setHeld(false);
    require(gate.run([]() -> std::uint64_t { return 3; }) == 3, "no reclaim after the hold");
}

void aChangeBetweenReclaimsWaitsForTheOneUnderWay() {
    ReclaimGate gate;
    Reclaim reclaim(gate);
    std::atomic<bool> changed{false};
    auto change =
        std::async(std::launch::async, [&] { gate.between([&] { changed.store(true); }); });
    std::this_thread::sleep_for(watched);
    const bool early = changed.load();
    reclaim.go.release();
    require(change.wait_for(prompt) == std::future_status::ready && changed.load(),
        "the change was never made");
    require(!early, "a change was made while a reclaim ran");
}

} // namespace

int main() {
    aReturnDoesNotWaitForAReclaim();
    aHoldWaitsForTheReclaimAndStopsTheNext();
    aChangeBetweenReclaimsWaitsForTheOneUnderWay();
    return 0;
}

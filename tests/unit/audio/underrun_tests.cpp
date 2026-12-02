// SPDX-License-Identifier: GPL-2.0-or-later

// When the host output has run out of the guest's sound: the player's last
// period consumed with nothing behind it, and the next one arriving later than
// one output cycle.

#include "playback_underrun.hpp"
#include "require.hpp"

#include <cstdint>

namespace {

using uml::audio::UnderrunWatch;
using uml::testing::require;

constexpr std::uint64_t millisecond = 1'000'000;
constexpr std::uint64_t cycle = 5 * millisecond;

void aSteadyStreamNeverRunsDry()
{
    UnderrunWatch watch;
    for (std::uint64_t at = 1; at < 100; ++at) {
        watch.consumed(3, at * 5 * millisecond);
        require(!watch.arrived(3, at * 5 * millisecond + millisecond, cycle));
    }
}

void aPeriodThatArrivesMoreThanACycleAfterTheLastWasConsumedIsAnUnderrun()
{
    UnderrunWatch watch;
    watch.consumed(0, 100 * millisecond);
    require(watch.arrived(0, 100 * millisecond + cycle + 1, cycle));
    // It is counted once.
    require(!watch.arrived(0, 130 * millisecond, cycle));
}

void aPeriodWithinTheCycleIsNotHeard()
{
    UnderrunWatch watch;
    watch.consumed(0, 100 * millisecond);
    require(!watch.arrived(0, 100 * millisecond + cycle, cycle));
    // Nor does a late one count after it: the mark went with the arrival.
    require(!watch.arrived(0, 200 * millisecond, cycle));
}

void aStreamThatEndsCountsNothing()
{
    UnderrunWatch watch;
    watch.consumed(0, 100 * millisecond);
    // No period arrives, and nothing is asked: the stream stopped.
    watch.forget();
    require(!watch.arrived(0, 500 * millisecond, cycle));
}

void aPeriodThatFindsTheOutputHoldingOthersEndsNoUnderrun()
{
    // The arrival raced the completion handler: the mark it stores comes after,
    // and the next arrival, which finds periods queued, clears it.
    UnderrunWatch watch;
    watch.consumed(0, 100 * millisecond);
    require(!watch.arrived(1, 200 * millisecond, cycle));
    require(!watch.arrived(0, 300 * millisecond, cycle));
}

void everyRunDryCountsOnce()
{
    UnderrunWatch watch;
    unsigned underruns = 0;
    std::uint64_t at = 0;
    for (unsigned run = 0; run < 5; ++run) {
        at += 50 * millisecond;
        watch.consumed(2, at);
        watch.consumed(0, at + cycle);
        at += 40 * millisecond;
        underruns += watch.arrived(0, at, cycle) ? 1U : 0U;
        // The stream goes on, with periods queued.
        underruns += watch.arrived(3, at + millisecond, cycle) ? 1U : 0U;
    }
    require(underruns == 5);
}

} // namespace

int main()
{
    aSteadyStreamNeverRunsDry();
    aPeriodThatArrivesMoreThanACycleAfterTheLastWasConsumedIsAnUnderrun();
    aPeriodWithinTheCycleIsNotHeard();
    aStreamThatEndsCountsNothing();
    aPeriodThatFindsTheOutputHoldingOthersEndsNoUnderrun();
    everyRunDryCountsOnce();
    return 0;
}

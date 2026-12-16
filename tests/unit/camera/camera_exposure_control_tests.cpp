// SPDX-License-Identifier: GPL-2.0-or-later
// The exposure the Apple backend writes for a manual exposure the guest set, and when the exposure it reports has
// settled after a change (no camera is opened).
#include "exposure_control.hpp"
#include "require.hpp"

#include <limits>
#include <thread>
#include <vector>

using namespace uml::platform;
using uml::testing::require;

namespace {

constexpr double shortest = 1.0 / 8000.0, longest = 1.0 / 3.0;
constexpr float lowestIso = 50.0f, highestIso = 1600.0f;

std::optional<ExposureWrite> within(std::uint64_t nanoseconds, float iso)
{
    return exposureWriteWithin(nanoseconds, iso, shortest, longest, lowestIso, highestIso);
}

void aValueInRangeIsWrittenAsItIs()
{
    const auto exposure = within(10'000'000, 200.0f);
    require(exposure && std::abs(exposure->seconds - 0.01) < 1e-12 && exposure->iso == 200.0f, "an exposure inside the range is kept");
}

void aDurationOutsideTheFormatsRangeIsBroughtInside()
{
    const auto long30s = within(30'000'000'000ull, 100.0f);
    require(long30s && long30s->seconds == longest, "a 30 s exposure is the longest the format takes");
    const auto zero = within(0, 100.0f);
    require(zero && zero->seconds == shortest, "no duration is the shortest");
    const auto brief = within(1000, 100.0f);
    require(brief && brief->seconds == shortest, "and so is one shorter than the format's");
}

void aSensitivityOutsideTheFormatsRangeIsBroughtInside()
{
    require(within(10'000'000, 25.0f)->iso == lowestIso, "a lower sensitivity is the lowest");
    require(within(10'000'000, 6400.0f)->iso == highestIso, "a higher one is the highest");
    require(within(10'000'000, std::numeric_limits<float>::quiet_NaN())->iso == lowestIso, "no number is the lowest");
}

void aFormatThatStatesNoRangeLeavesTheExposureUnwritten()
{
    require(!exposureWriteWithin(1, 100.0f, 0.0, 0.0, lowestIso, highestIso), "no durations");
    require(!exposureWriteWithin(1, 100.0f, longest, shortest, lowestIso, highestIso), "inverted durations");
    require(!exposureWriteWithin(1, 100.0f, shortest, longest, 0.0f, 0.0f), "no sensitivities");
    require(!exposureWriteWithin(1, 100.0f, std::numeric_limits<double>::quiet_NaN(), longest, lowestIso, highestIso), "a number that is none");
}

constexpr std::uint64_t second = 1'000'000'000ull;

void aCameraThatWroteNothingIsSettled()
{
    ExposureSettle settle;
    require(!settle.searching(5 * second, 5 * second), "nothing was written: nothing to wait for");
}

void aWrittenChangeIsSearchingUntilTheDeviceSaysWhereItApplies()
{
    ExposureSettle settle;
    settle.written(10 * second);
    require(settle.searching(10 * second, 10 * second + 1), "the change is on its way and no frame says where it applies");
    require(settle.searching(10 * second + 100, 10 * second + 200), "a frame that came after the call is not known to show it");
    settle.reached(10 * second + 300'000'000);
    require(settle.searching(10 * second + 200'000'000, 10 * second + 400'000'000), "a frame before the sync time is the old setting's");
    require(!settle.searching(10 * second + 300'000'000, 10 * second + 400'000'000), "the frame the change applies from has settled");
    require(!settle.searching(10 * second + 350'000'000, 10 * second + 400'000'000), "and so has every one after it");
}

void everyChangeInFlightIsWaitedFor()
{
    ExposureSettle settle;
    settle.written(10 * second);
    settle.written(10 * second + 1000);
    settle.reached(10 * second + 100'000'000);
    require(settle.searching(10 * second + 500'000'000, 10 * second + 500'000'001), "one of two answered: still waiting");
    settle.reached(10 * second + 200'000'000);
    require(!settle.searching(10 * second + 500'000'000, 10 * second + 500'000'001), "both answered");
    require(settle.searching(10 * second + 150'000'000, 10 * second + 500'000'001), "and the later sync time counts");
}

void aRefusedChangeWaitsForNothing()
{
    ExposureSettle settle;
    settle.written(10 * second);
    settle.reached(0);
    require(!settle.searching(10 * second + 1, 10 * second + 2), "a change the device refused leaves the frames settled");
    settle.reached(0);
    require(!settle.searching(10 * second + 1, 10 * second + 2), "an answer too many is no harm");
}

void aHandlerThatNeverComesIsNotWaitedForBeyondTheBound()
{
    ExposureSettle settle;
    settle.written(10 * second);
    require(settle.searching(10 * second + 1, 10 * second + ExposureSettle::boundNanoseconds), "within the bound");
    require(!settle.searching(10 * second + 1, 10 * second + ExposureSettle::boundNanoseconds + 1), "past it the frames are reported as they are");
}

void theThreadsOfTheFramesAndTheHandlerAgree()
{
    ExposureSettle settle;
    constexpr int rounds = 2000;
    std::thread handler([&] {
        for (int round = 0; round < rounds; ++round) settle.reached(std::uint64_t(round) + 1);
    });
    for (int round = 0; round < rounds; ++round) {
        settle.written(10 * second);
        (void)settle.searching(std::uint64_t(round), 10 * second);
    }
    handler.join();
    // Every write was answered or absorbed: nothing is left pending beyond the writes the handler had not yet answered.
    while (settle.searching(2 * rounds, 10 * second)) settle.reached(0);
    require(!settle.searching(2 * rounds, 10 * second), "the state is consistent after the threads end");
}

}  // namespace

int main()
{
    aValueInRangeIsWrittenAsItIs();
    aDurationOutsideTheFormatsRangeIsBroughtInside();
    aSensitivityOutsideTheFormatsRangeIsBroughtInside();
    aFormatThatStatesNoRangeLeavesTheExposureUnwritten();
    aCameraThatWroteNothingIsSettled();
    aWrittenChangeIsSearchingUntilTheDeviceSaysWhereItApplies();
    everyChangeInFlightIsWaitedFor();
    aRefusedChangeWaitsForNothing();
    aHandlerThatNeverComesIsNotWaitedForBeyondTheBound();
    theThreadsOfTheFramesAndTheHandlerAgree();
    return 0;
}

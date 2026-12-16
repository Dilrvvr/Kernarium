// SPDX-License-Identifier: GPL-2.0-or-later
// The exposure the Apple backend writes for a manual exposure the guest set, and when the exposure it reports has
// settled after a change (no camera is opened).
#include "exposure_control.hpp"
#include "require.hpp"

#include <limits>
#include <mutex>
#include <thread>
#include <vector>

using namespace uml::platform;
using uml::testing::require;

namespace {

constexpr ExposureDuration shortest {1, 8000}, longest {1, 3};
constexpr float lowestIso = 50.0f, highestIso = 1600.0f;

std::optional<ExposureWrite> within(std::uint64_t nanoseconds, float iso)
{
    return exposureWriteWithin(nanoseconds, iso, shortest, longest, lowestIso, highestIso);
}

double secondsOf(ExposureDuration duration)
{
    return double(duration.value) / double(duration.timescale);
}

bool same(ExposureDuration first, ExposureDuration second)
{
    return compareExposureDurations(first, second) == 0;
}

void aValueInRangeIsWrittenAsItIs()
{
    const auto exposure = within(10'000'000, 200.0f);
    require(exposure && std::abs(secondsOf(exposure->duration) - 0.01) < 1e-12 && exposure->iso == 200.0f, "an exposure inside the range is kept");
}

void aDurationOutsideTheFormatsRangeIsBroughtInside()
{
    const auto long30s = within(30'000'000'000ull, 100.0f);
    require(long30s && same(long30s->duration, longest), "a 30 s exposure is the longest the format takes");
    const auto zero = within(0, 100.0f);
    require(zero && same(zero->duration, shortest), "no duration is the shortest");
    const auto brief = within(1000, 100.0f);
    require(brief && same(brief->duration, shortest), "and so is one shorter than the format's");
    const auto huge = within(~0ull, 100.0f);
    require(huge && same(huge->duration, longest), "a duration no time can state is the longest");
}

// A device raises for a duration shorter than its shortest, and the shortest of a format is often not a whole number of
// nanoseconds: 1/30000 s is 33333.3 ns, which truncated to 33333 ns is under it.
void aDurationJustUnderAFormatsShortestIsTheShortest()
{
    for (const std::int32_t scale : {30000, 44000, 60000, 76923}) {
        const ExposureDuration least {1, scale};
        const std::uint64_t floor = exposureNanosecondsFloor(least);
        const std::uint64_t ceiling = exposureNanosecondsCeiling(least);
        require(ceiling == floor + 1, "the shortest is not a whole number of nanoseconds");
        for (const std::uint64_t wanted : {std::uint64_t(1), floor - 1, floor, ceiling - 1}) {
            const auto written = exposureWriteWithin(wanted, 100.0f, least, longest, lowestIso, highestIso);
            require(written && written->duration.value == 1 && written->duration.timescale == scale,
                    "a duration under the shortest is the shortest exactly as the device states it");
        }
        const auto atCeiling = exposureWriteWithin(ceiling, 100.0f, least, longest, lowestIso, highestIso);
        require(atCeiling && compareExposureDurations(atCeiling->duration, least) >= 0 && atCeiling->duration.timescale == 1'000'000'000,
                "a duration the device takes is written as asked, never shorter than the shortest");
        require(exposureNanosecondsCeiling(least) * 1.0 >= secondsOf(least) * 1e9, "the range stated to the guest starts at or above the device's");
    }
}

void theRangeStatedToTheGuestLiesInsideTheDevicesOwn()
{
    require(exposureNanosecondsCeiling({1, 30000}) == 33334, "1/30000 s, rounded up");
    require(exposureNanosecondsCeiling({1, 44000}) == 22728, "1/44000 s, rounded up");
    require(exposureNanosecondsCeiling({1, 76923}) == 13001, "1/76923 s, rounded up");
    require(exposureNanosecondsFloor({1, 3}) == 333'333'333, "1/3 s, rounded down");
    require(exposureNanosecondsFloor({1, 1000}) == exposureNanosecondsCeiling({1, 1000}), "a whole number is itself both ways");
    require(exposureNanosecondsCeiling({0, 1000}) == 0 && exposureNanosecondsFloor({1, 0}) == 0, "no duration, no nanoseconds");
}

void aSensitivityOutsideTheFormatsRangeIsBroughtInside()
{
    require(within(10'000'000, 25.0f)->iso == lowestIso, "a lower sensitivity is the lowest");
    require(within(10'000'000, 6400.0f)->iso == highestIso, "a higher one is the highest");
    require(within(10'000'000, std::numeric_limits<float>::quiet_NaN())->iso == lowestIso, "no number is the lowest");
}

void aFormatThatStatesNoRangeLeavesTheExposureUnwritten()
{
    require(!exposureWriteWithin(1, 100.0f, {0, 1}, {0, 1}, lowestIso, highestIso), "no durations");
    require(!exposureWriteWithin(1, 100.0f, longest, shortest, lowestIso, highestIso), "inverted durations");
    require(!exposureWriteWithin(1, 100.0f, shortest, longest, 0.0f, 0.0f), "no sensitivities");
    require(!exposureWriteWithin(1, 100.0f, {1, 0}, longest, lowestIso, highestIso), "a duration without a scale");
    require(!exposureWriteWithin(1, 100.0f, shortest, {-1, 3}, lowestIso, highestIso), "a duration that runs backwards");
}

void aWriteOfTheExposureIsMadeOnlyWhenTheExposureChanges()
{
    CameraSettings held;
    CameraSettings wanted = held;
    require(!exposureChanged(held, wanted, true, false), "the same settings leave the exposure alone");
    wanted.torch = true;
    wanted.zoomRatio = 2.0f;
    wanted.focusMode = CameraFocusMode::locked;
    wanted.whiteBalanceMode = CameraWhiteBalanceMode::locked;
    wanted.focusTriggerSerial = 7;
    require(!exposureChanged(held, wanted, true, false), "a change of the torch, the zoom, the focus or the white balance does too");
    require(exposureChanged(held, wanted, false, false), "a camera nothing was written to yet is written");
    require(exposureChanged(held, wanted, true, true), "and one the device's state of which is not known");
    for (int which = 0; which < 5; ++which) {
        CameraSettings other = held;
        switch (which) {
        case 0: other.exposureMode = CameraExposureMode::manual; break;
        case 1: other.exposureBiasStops = 1.0f; break;
        case 2: other.exposureNanoseconds = 5; break;
        case 3: other.iso = 400; break;
        default: other.aeRegion = CameraRegion {0.1f, 0.1f, 0.2f, 0.2f, 1}; break;
        }
        require(exposureChanged(held, other, true, false), "a change of the exposure's own settings is written");
    }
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
    const auto ticket = settle.written(10 * second);
    require(settle.searching(10 * second, 10 * second + 1), "the change is on its way and no frame says where it applies");
    require(settle.searching(10 * second + 100, 10 * second + 200), "a frame that came after the call is not known to show it");
    settle.reached(ticket, 10 * second + 300'000'000);
    require(settle.searching(10 * second + 200'000'000, 10 * second + 400'000'000), "a frame before the sync time is the old setting's");
    require(!settle.searching(10 * second + 300'000'000, 10 * second + 400'000'000), "the frame the change applies from has settled");
    require(!settle.searching(10 * second + 350'000'000, 10 * second + 400'000'000), "and so has every one after it");
}

void everyChangeInFlightIsWaitedFor()
{
    ExposureSettle settle;
    const auto first = settle.written(10 * second);
    const auto second_ = settle.written(10 * second + 1000);
    settle.reached(first, 10 * second + 100'000'000);
    require(settle.searching(10 * second + 500'000'000, 10 * second + 500'000'001), "one of two answered: still waiting");
    settle.reached(second_, 10 * second + 200'000'000);
    require(!settle.searching(10 * second + 500'000'000, 10 * second + 500'000'001), "both answered");
    require(settle.searching(10 * second + 150'000'000, 10 * second + 500'000'001), "and the later sync time counts");
}

void aRefusedChangeWaitsForNothing()
{
    ExposureSettle settle;
    const auto ticket = settle.written(10 * second);
    settle.reached(ticket, 0);
    require(!settle.searching(10 * second + 1, 10 * second + 2), "a change the device refused leaves the frames settled");
}

void anAnswerThatNoChangeWaitsForCountsForNothing()
{
    ExposureSettle settle;
    const auto first = settle.written(10 * second);
    const auto other = settle.written(10 * second + 10);
    settle.reached(first, 10 * second + 50'000'000);
    settle.reached(first, 10 * second + 900'000'000);
    require(settle.searching(10 * second + 700'000'000, 10 * second + 700'000'001), "a second answer does not answer the other change");
    settle.reached(other + 5, 10 * second + 900'000'000);
    require(settle.searching(10 * second + 700'000'000, 10 * second + 700'000'001), "nor does one for a change that was never written");
    settle.reached(other, 10 * second + 60'000'000);
    require(!settle.searching(10 * second + 70'000'000, 10 * second + 700'000'001), "the change's own does; nothing is left waiting");
    require(settle.searching(10 * second + 40'000'000, 10 * second + 700'000'001), "the earlier frames are the old setting's");
}

void everyWriteAnsweredLeavesNothingWaiting()
{
    ExposureSettle settle;
    std::uint64_t now = 10 * second;
    for (int pair = 0; pair < 1000; ++pair) {
        const auto ticket = settle.written(now);
        require(settle.searching(now, now + 1), "a change written is waited for");
        settle.reached(ticket, now + 20'000'000);
        require(!settle.searching(now + 20'000'000, now + 30'000'000), "and not once it is answered, however many came before");
        now += 50'000'000;
    }
}

void aHandlerThatNeverComesIsNotWaitedForBeyondTheBound()
{
    ExposureSettle settle;
    (void)settle.written(10 * second);
    require(settle.searching(10 * second + 1, 10 * second + ExposureSettle::boundNanoseconds), "within the bound");
    require(!settle.searching(10 * second + 1, 10 * second + ExposureSettle::boundNanoseconds + 1), "past it the frames are reported as they are");
}

void aChangeAfterAnUnansweredOneStartsAfresh()
{
    ExposureSettle settle;
    const auto lost = settle.written(10 * second);
    const std::uint64_t later = 10 * second + 5 * second;
    const auto next = settle.written(later);
    require(settle.searching(later, later + 1), "the new change is waited for");
    settle.reached(next, later + 30'000'000);
    require(!settle.searching(later + 30'000'000, later + 40'000'000), "its own settles it, though the first was never answered");
    settle.reached(lost, later + 900'000'000);
    require(!settle.searching(later + 50'000'000, later + 60'000'000), "the answer of the given-up change that comes late counts for nothing");
}

void whenAnOpenEndsNothingOfItIsWaitedForAndNoLateAnswerCounts()
{
    ExposureSettle settle;
    const auto ticket = settle.written(10 * second);
    settle.reset();
    require(!settle.searching(10 * second, 10 * second + 1), "nothing is waited for after the reset");
    const auto again = settle.written(10 * second + 100);
    settle.reached(ticket, 10 * second + 5'000'000'000ull);
    require(settle.searching(10 * second + 200, 10 * second + 300), "the answer of the earlier open is not the new open's");
    settle.reached(again, 10 * second + 200'000'000);
    require(!settle.searching(10 * second + 200'000'000, 10 * second + 300'000'000), "its own is");

    // The same on a clock that has run less than the bound: the reset, not the age of the wait, ends the old one.
    ExposureSettle early;
    const auto before = early.written(100);
    early.reset();
    const auto after = early.written(200);
    early.reached(before, 1000);
    early.reached(after, 300);
    require(!early.searching(300, 301), "an answer from before the reset does not wait for, or move, the new open's change");
}

void theThreadsOfTheFramesAndTheHandlerAgree()
{
    ExposureSettle settle;
    constexpr int rounds = 2000;
    std::mutex mutex;
    std::vector<ExposureSettle::Ticket> tickets;
    std::thread handler([&] {
        int answered = 0;
        while (answered < rounds) {
            ExposureSettle::Ticket ticket = 0;
            {
                std::lock_guard lock(mutex);
                if (!tickets.empty()) {
                    ticket = tickets.back();
                    tickets.pop_back();
                }
            }
            if (ticket == 0) continue;
            settle.reached(ticket, 10 * second + std::uint64_t(answered));
            ++answered;
        }
    });
    for (int round = 0; round < rounds; ++round) {
        const auto ticket = settle.written(10 * second);
        {
            std::lock_guard lock(mutex);
            tickets.push_back(ticket);
        }
        (void)settle.searching(std::uint64_t(round), 10 * second);
    }
    handler.join();
    // Every write was answered once: nothing is left waiting, and a frame after the last sync time is settled.
    require(!settle.searching(11 * second, 10 * second), "the state is consistent after the threads end");
}

}  // namespace

int main()
{
    aValueInRangeIsWrittenAsItIs();
    aDurationOutsideTheFormatsRangeIsBroughtInside();
    aDurationJustUnderAFormatsShortestIsTheShortest();
    theRangeStatedToTheGuestLiesInsideTheDevicesOwn();
    aSensitivityOutsideTheFormatsRangeIsBroughtInside();
    aFormatThatStatesNoRangeLeavesTheExposureUnwritten();
    aWriteOfTheExposureIsMadeOnlyWhenTheExposureChanges();
    aCameraThatWroteNothingIsSettled();
    aWrittenChangeIsSearchingUntilTheDeviceSaysWhereItApplies();
    everyChangeInFlightIsWaitedFor();
    aRefusedChangeWaitsForNothing();
    anAnswerThatNoChangeWaitsForCountsForNothing();
    everyWriteAnsweredLeavesNothingWaiting();
    aHandlerThatNeverComesIsNotWaitedForBeyondTheBound();
    aChangeAfterAnUnansweredOneStartsAfresh();
    whenAnOpenEndsNothingOfItIsWaitedForAndNoLateAnswerCounts();
    theThreadsOfTheFramesAndTheHandlerAgree();
    return 0;
}

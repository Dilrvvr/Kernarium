// SPDX-License-Identifier: GPL-2.0-or-later
//
// The offset between a camera's monotonic frame stamps and the boot time the camera service wants.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "camera_clock.hpp"

using namespace andarium::camera;

namespace {

void require(bool condition, const char* what)
{
    if (!condition) {
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, what);
        std::abort();
    }
}

void check_one_sample()
{
    // The boot time is read between the two monotonic reads; the middle of them is the monotonic time of the read.
    require(clock_offset({1000, 1500, 1000}) == 500, "no span: the offset is the plain difference");
    require(clock_offset({1000, 5000, 1100}) == 5000 - 1050, "the middle of the two monotonic reads");
    require(clock_offset({1000, 5000, 1101}) == 5000 - 1050, "odd spans round down, the error is under a nanosecond");
    require(clock_offset({1'000'000'000, 1'000'500'000, 1'000'000'400}) == 500'000 - 200, "a big clock with a small span");
    // A boot time behind the monotonic clock (never in practice) is a negative offset, not a wrap.
    require(clock_offset({5000, 4000, 5000}) == -1000, "a negative offset");
}

void check_the_narrowest_sample_wins()
{
    // The first sample was interrupted for 400 us (the true offset is 10'000'000); the third is tight.
    const std::array<ClockSample, 4> samples = {{
        {100'000'000, 110'400'000, 100'800'000},
        {101'000'000, 111'002'000, 101'004'000},
        {102'000'000, 112'000'000, 102'000'400},
        {103'000'000, 113'050'000, 103'000'600},
    }};
    require(best_clock_offset(samples) == 112'000'000 - 102'000'200, "the narrowest span gives the offset");
    // Equal spans keep the first.
    const std::array<ClockSample, 2> equal = {{{0, 100, 10}, {0, 200, 10}}};
    require(best_clock_offset(equal) == 95, "the first of equal spans");
    require(best_clock_offset({}) == 0, "no sample, no offset");
}

void check_stamps_follow_the_buffer_not_the_clock()
{
    // The offset is one number for the open: two frames a frame apart stay a frame apart, whatever
    // the time the calls ran, and the stamps never run backwards.
    const std::int64_t offset = best_clock_offset(std::array<ClockSample, 1>{{{10, 7010, 12}}});
    std::int64_t last = 0;
    for (std::int64_t frame = 0; frame < 100; ++frame) {
        const auto stamp = boottime_of(1'000'000'000 + frame * 33'333'333, offset);
        require(stamp > last, "stamps of one open increase");
        if (frame) require(stamp - last == 33'333'333, "and keep the frame interval exactly");
        last = stamp;
    }
}

} // namespace

int main()
{
    check_one_sample();
    check_the_narrowest_sample_wins();
    check_stamps_follow_the_buffer_not_the_clock();
    return 0;
}

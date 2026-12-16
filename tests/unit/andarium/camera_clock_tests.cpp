// SPDX-License-Identifier: GPL-2.0-or-later
//
// The offset between a camera's monotonic frame stamps and the boot time the camera service wants, and the one sequence
// of stamps of a camera's open.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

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

// A guest's two clocks: the monotonic one stops while it sleeps, the boot-time one does not. `offset` is their difference.
struct Guest {
    std::int64_t monotonic = 1'000'000'000;
    std::int64_t offset = 50'000'000'000;
    int measurements = 0;

    void sleep(std::int64_t ns) { offset += ns; }
    void run(std::int64_t ns) { monotonic += ns; }
    [[nodiscard]] std::int64_t boottime() const { return monotonic + offset; }
    // What the HAL's two ways of reading the offset give: one reading, and the best of several (which counts).
    [[nodiscard]] std::int64_t quick(std::int64_t jitter = 0) const { return offset + jitter; }
    [[nodiscard]] auto measure()
    {
        return [this] {
            ++measurements;
            return offset;
        };
    }
};

void check_stamps_of_one_open_always_increase()
{
    Guest guest;
    SensorClock clock;
    // A stand-in is stamped as it is made; the real frame after it is older than it (the pipeline took 40 ms): it is stamped
    // just after it, and the frame after that keeps its own time again.
    const auto standin = clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    require(standin == guest.boottime(), "the first stamp is the frame's time on the boot-time clock");
    const auto real = clock.stamp(guest.monotonic - 40'000'000, guest.quick(), guest.measure());
    require(real == standin + 1, "an older frame after a stand-in is stamped just after it");
    const auto tie = clock.stamp(guest.monotonic - 40'000'000, guest.quick(), guest.measure());
    require(tie == real + 1, "two frames of one instant are two stamps");
    guest.run(100'000'000);
    const auto fresh = clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    require(fresh == guest.boottime(), "a frame that is later than the last keeps its own time");

    // A still is stamped when it is handed over; the video frame after it was taken before that.
    const auto still = clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    require(still == fresh + 1, "a frame of the very instant of the last is stamped after it");
    const auto video = clock.stamp(guest.monotonic - 20'000'000, guest.quick(), guest.measure());
    require(video == still + 1, "and the video frame taken before the still was handed over after it");
}

void check_the_offset_is_measured_once_and_kept_while_the_guest_runs()
{
    Guest guest;
    SensorClock clock;
    for (int frame = 0; frame < 200; ++frame) {
        guest.run(33'333'333);
        // Each frame's own reading of the offset is off by the delay of its thread, up to some milliseconds either way.
        const std::int64_t jitter = (frame % 7 - 3) * 1'200'000;
        require(clock.stamp(guest.monotonic, guest.quick(jitter), guest.measure()) == guest.boottime(),
                "stamps on the kept offset, whatever one reading of it said");
    }
    require(guest.measurements == 1, "the best of several is taken once");
}

void check_the_offset_follows_a_sleep_of_the_guest_forward()
{
    Guest guest;
    SensorClock clock;
    // A preview runs, the guest sleeps for 10 s, a recording starts. Audio reads the boot-time clock itself.
    for (int frame = 0; frame < 10; ++frame) {
        guest.run(33'333'333);
        (void)clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    }
    const auto before = guest.boottime();
    guest.sleep(10'000'000'000);
    guest.run(33'333'333);
    const auto preview = clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    require(preview == guest.boottime(), "the preview's stamp is the boot time after the sleep");
    require(preview - before >= 10'000'000'000, "a frame after the sleep is 10 s after the one before it");
    // A recording is a new stream of the same open: its frames, and the preview's next ones, are in step with the audio.
    for (int frame = 0; frame < 30; ++frame) {
        guest.run(33'333'333);
        require(clock.stamp(guest.monotonic, guest.quick(), guest.measure()) == guest.boottime(),
                "the recording's stamps are the audio's clock");
    }
    require(guest.measurements == 2, "measured at the first frame and once more after the sleep");
}

void check_the_offset_never_goes_back_and_a_slow_reading_is_not_a_sleep()
{
    Guest guest;
    SensorClock clock;
    guest.run(33'333'333);
    (void)clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    // A reading that was delayed 9 ms between its two clock reads is not a sleep: the best of several says so.
    guest.run(33'333'333);
    const auto slow = clock.stamp(guest.monotonic, guest.quick(9'000'000), guest.measure());
    require(slow == guest.boottime() && guest.measurements == 2, "a delayed reading is checked and the kept offset stays");
    // An offset that reads smaller does not move the stamps back.
    const auto kept = *clock.offset();
    guest.offset -= 3'000'000;
    guest.run(33'333'333);
    const auto after = clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    require(*clock.offset() == kept && after > slow, "the offset only moves forward");
    // Under the sleep threshold a measurement does not move it either.
    guest.offset = kept + 4'000'000;
    guest.run(33'333'333);
    (void)clock.stamp(guest.monotonic, guest.quick(), guest.measure());
    require(*clock.offset() == kept, "a few milliseconds are no sleep");
    // A delayed reading is checked, and the best of several that is not a sleep ahead (a little ahead, or behind) is no move.
    guest.run(33'333'333);
    (void)clock.stamp(guest.monotonic, guest.quick(9'000'000), guest.measure());
    require(*clock.offset() == kept, "a delayed reading that the measure puts a few milliseconds ahead does not move it");
    guest.offset = kept - 3'000'000;
    guest.run(33'333'333);
    (void)clock.stamp(guest.monotonic, guest.quick(9'000'000), guest.measure());
    require(*clock.offset() == kept, "nor one that the measure puts behind");
}

void check_many_streams_stamp_one_sequence()
{
    SensorClock clock;
    constexpr int threads = 4, frames = 2000;
    std::vector<std::vector<std::int64_t>> stamps(threads);
    std::vector<std::thread> pool;
    for (int thread = 0; thread < threads; ++thread)
        pool.emplace_back([&, thread] {
            for (int frame = 0; frame < frames; ++frame)
                stamps[thread].push_back(clock.stamp(1'000'000'000 + frame * 10'000, 50'000'000'000, [] { return std::int64_t{50'000'000'000}; }));
        });
    for (auto& worker : pool) worker.join();
    std::vector<std::int64_t> all;
    for (const auto& one : stamps) {
        for (std::size_t index = 1; index < one.size(); ++index) require(one[index] > one[index - 1], "one stream's stamps increase");
        all.insert(all.end(), one.begin(), one.end());
    }
    std::sort(all.begin(), all.end());
    require(std::adjacent_find(all.begin(), all.end()) == all.end(), "no two frames of the open share a stamp");
}

} // namespace

int main()
{
    check_one_sample();
    check_the_narrowest_sample_wins();
    check_stamps_follow_the_buffer_not_the_clock();
    check_stamps_of_one_open_always_increase();
    check_the_offset_is_measured_once_and_kept_while_the_guest_runs();
    check_the_offset_follows_a_sleep_of_the_guest_forward();
    check_the_offset_never_goes_back_and_a_slow_reading_is_not_a_sleep();
    check_many_streams_stamp_one_sequence();
    return 0;
}

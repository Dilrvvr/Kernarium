// SPDX-License-Identifier: Apache-2.0
//
// The clock of a camera's frames. The host stamps a frame with CLOCK_MONOTONIC,
// the camera service wants CLOCK_BOOTTIME, and the two differ by an offset that
// only a suspend changes. The offset is read once for a camera that is opened,
// from a few samples, and every stream of that open adds it to every stamp. An
// offset read again for each frame carries the jitter of two system calls (about
// half a millisecond) into the stamps, and a frame stamped earlier than the one
// before it is a frame the camera service drops (CTS: the timestamps of a
// preview must increase).
//
// A sample reads the boot time between two reads of the monotonic clock. The
// middle of the two monotonic reads is the best guess at the monotonic time of
// the boot time read, wrong by at most half the span between them, so of several
// samples the one with the narrowest span is the best.
//
// The stamps of one open of a camera are one sequence (SensorClock): the offset
// is kept for the open, moves forward when the guest slept, and a stamp is
// later than every stamp before it, whichever stream or kind of frame it is of.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>

namespace andarium::camera {

struct ClockSample {
    std::int64_t monotonic_before_ns = 0;
    std::int64_t boottime_ns = 0;
    std::int64_t monotonic_after_ns = 0;
};

// The offset that one sample gives: the boot time less the middle of the monotonic reads.
[[nodiscard]] constexpr std::int64_t clock_offset(const ClockSample& sample) noexcept
{
    return sample.boottime_ns -
           (sample.monotonic_before_ns + (sample.monotonic_after_ns - sample.monotonic_before_ns) / 2);
}

// The offset of the sample whose monotonic reads are closest together (the first of equals), or 0
// for no sample.
[[nodiscard]] constexpr std::int64_t best_clock_offset(std::span<const ClockSample> samples) noexcept
{
    const ClockSample* best = nullptr;
    for (const auto& sample : samples) {
        const auto span = sample.monotonic_after_ns - sample.monotonic_before_ns;
        if (!best || span < best->monotonic_after_ns - best->monotonic_before_ns) best = &sample;
    }
    return best ? clock_offset(*best) : 0;
}

// A monotonic time as boot time.
[[nodiscard]] constexpr std::int64_t boottime_of(std::int64_t monotonic_ns, std::int64_t offset_ns) noexcept
{
    return monotonic_ns + offset_ns;
}

// The stamps of the frames of one open of a camera, on the boot-time clock the camera service wants.
//
// One offset serves every frame of every stream of the open: the first frame's, which is the best of
// several samples, and a later one only when the guest slept. The monotonic clock stops while the
// guest sleeps and the boot-time clock does not, so the offset (their difference) grows by the time
// slept; frames that kept the old one would lag the audio, which reads the boot-time clock itself,
// by that time. A frame's own reading of the offset (`quick_offset_ns`, one reading, wrong by what
// the thread was delayed between its two clock reads) says so by exceeding the kept one by more than
// a few milliseconds; the best of several (`measure`) then says whether it is the guest's sleep, and
// only a greater offset is taken. An offset never moves back, so that a stamp does not.
//
// A stamp is later than the one before it, by a nanosecond where it would not be: a frame that is
// older than the one the guest was given before it (a still is stamped when it is handed over; a
// stand-in is stamped as it is made) is stamped just after it, and two frames of one instant are
// two stamps. The camera service drops a frame that is not later than its predecessor.
class SensorClock {
public:
    // How much a frame's offset must exceed the kept one for the guest to have slept (a thread's delay
    // between two reads is far shorter, and a wrong reading is checked by `measure` anyway).
    static constexpr std::int64_t slept_ns = 5'000'000;

    // The stamp of a frame the kernel stamped at `monotonic_ns` (CLOCK_MONOTONIC); `quick_offset_ns` is
    // the offset read now, with one sample, and `measure()` the best of several.
    template <class Measure>
    [[nodiscard]] std::int64_t stamp(std::int64_t monotonic_ns, std::int64_t quick_offset_ns, Measure&& measure)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!offset_) {
            offset_ = measure();
        } else if (quick_offset_ns - *offset_ > slept_ns) {
            const std::int64_t live = measure();
            if (live - *offset_ > slept_ns) offset_ = live;
        }
        std::int64_t stamp = boottime_of(monotonic_ns, *offset_);
        if (stamp <= floor_) stamp = floor_ + 1;
        floor_ = stamp;
        return stamp;
    }

    // The offset kept, once a frame was stamped.
    [[nodiscard]] std::optional<std::int64_t> offset() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        return offset_;
    }

private:
    mutable std::mutex mutex_;
    std::optional<std::int64_t> offset_;
    std::int64_t floor_ = 0;
};

} // namespace andarium::camera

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
#pragma once

#include <cstddef>
#include <cstdint>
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

} // namespace andarium::camera

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What the Apple backend writes for a camera's exposure and when the exposure
// it reports is settled, as pure code: the backend (apple/camera_capture.mm)
// calls it and the tests call the same.

#include "camera.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <set>

namespace uml::platform {

// A duration as the device states it (a CMTime): `value` / `timescale` seconds. The device's own units are kept because
// it raises for a duration just under its shortest, and a duration in nanoseconds cannot say 1/30000 s.
struct ExposureDuration {
    std::int64_t value {};
    std::int32_t timescale {};
};

[[nodiscard]] inline bool exposureDurationUsable(ExposureDuration duration) noexcept
{
    return duration.value > 0 && duration.timescale > 0;
}

// -1, 0 or 1 as `first` is shorter than, as long as or longer than `second`; both are usable.
[[nodiscard]] inline int compareExposureDurations(ExposureDuration first, ExposureDuration second) noexcept
{
    const __int128 left = __int128(first.value) * second.timescale;
    const __int128 right = __int128(second.value) * first.timescale;
    return left < right ? -1 : (left > right ? 1 : 0);
}

// The duration in whole nanoseconds that is never shorter than `duration` (its ceiling) and the one never longer (its
// floor): the range a camera states to the guest is the one its device takes, not a nanosecond outside it.
[[nodiscard]] inline std::uint64_t exposureNanosecondsCeiling(ExposureDuration duration) noexcept
{
    if (!exposureDurationUsable(duration)) return 0;
    const __int128 scaled = __int128(duration.value) * 1'000'000'000 + duration.timescale - 1;
    return std::uint64_t(scaled / duration.timescale);
}

[[nodiscard]] inline std::uint64_t exposureNanosecondsFloor(ExposureDuration duration) noexcept
{
    if (!exposureDurationUsable(duration)) return 0;
    return std::uint64_t(__int128(duration.value) * 1'000'000'000 / duration.timescale);
}

struct ExposureWrite {
    ExposureDuration duration;
    float iso {};
};

// The exposure to write for the one the guest set, within what the device's running format takes. The device raises an
// exception for a duration or sensitivity outside its format's range, and one raised value must not cost the guest the
// rest of its settings (the backend writes each setting alone), so the guest's value is brought into range first. A
// duration that falls outside is the format's own bound, exactly as the device states it: its shortest is often not a
// whole number of nanoseconds (1/30000 s), and a value truncated to nanoseconds is shorter than it. A format that states
// no usable range (a zero or inverted one) leaves the exposure unwritten.
[[nodiscard]] inline std::optional<ExposureWrite> exposureWriteWithin(std::uint64_t wantedNanoseconds, float wantedIso,
                                                                        ExposureDuration shortest, ExposureDuration longest,
                                                                        float lowestIso, float highestIso) noexcept
{
    if (!exposureDurationUsable(shortest) || !exposureDurationUsable(longest) || compareExposureDurations(longest, shortest) < 0)
        return std::nullopt;
    if (!std::isfinite(lowestIso) || !std::isfinite(highestIso) || lowestIso <= 0.0f || highestIso < lowestIso) return std::nullopt;
    // Nanoseconds that do not fit the device's own 32-bit scale and 63-bit value are no exposure the device takes.
    constexpr std::uint64_t scale = 1'000'000'000;
    const std::uint64_t capped = std::min<std::uint64_t>(wantedNanoseconds, std::uint64_t(INT64_MAX));
    ExposureDuration duration {std::int64_t(capped), std::int32_t(scale)};
    if (!exposureDurationUsable(duration) || compareExposureDurations(duration, shortest) < 0) duration = shortest;
    else if (compareExposureDurations(duration, longest) > 0) duration = longest;
    const float sensitivity = std::isfinite(wantedIso) ? wantedIso : lowestIso;
    return ExposureWrite {duration, std::clamp(sensitivity, lowestIso, highestIso)};
}

// Whether a write of the guest's settings changes the exposure the device holds, so that the backend writes it (and
// waits for it to settle) only then: a setting of the focus, the zoom or the torch alone leaves the exposure alone.
// `applied` says that the camera's settings were written before; `force` that the device's state is not known.
[[nodiscard]] inline bool exposureChanged(const CameraSettings& held, const CameraSettings& wanted, bool applied, bool force) noexcept
{
    return force || !applied || wanted.exposureMode != held.exposureMode || wanted.exposureBiasStops != held.exposureBiasStops ||
        wanted.exposureNanoseconds != held.exposureNanoseconds || wanted.iso != held.iso || wanted.aeRegion != held.aeRegion;
}

// Whether the exposure a camera reports has settled after the guest changed it. A device takes a change of exposure at a
// frame of its own choosing and says which (the completion handler's sync time), and the frames before it are of the old
// setting: they must not be reported as converged. The state belongs to one open of the camera and is made new, or reset,
// when that ends. Every time is on one clock, the capture's: the one the frames' timestamps are on.
//
// A change is written (written()) and answered (reached()) through the ticket the first gives: an answer that no change
// waits for (one for a change given up, a second one, one from before a reset) counts for nothing, so no answer settles or
// holds the exposure for a change that is not its own. Frames and the handlers are on different threads. A handler that
// never comes (a device that went away) lets go of the wait after a bound, and a change written after that starts afresh.
class ExposureSettle {
public:
    static constexpr std::uint64_t boundNanoseconds = 1'000'000'000;
    using Ticket = std::uint64_t;

    // A change is about to be written (before the call, so that its handler cannot come first).
    [[nodiscard]] Ticket written(std::uint64_t nowNanoseconds)
    {
        std::lock_guard lock(mutex_);
        // The change before this one was given up (its time ran out): its answer, if it ever comes, is not waited for.
        if (!waiting_.empty() && nowNanoseconds > writtenAt_ + boundNanoseconds) {
            waiting_.clear();
            sync_ = 0;
        }
        writtenAt_ = nowNanoseconds;
        waiting_.insert(++last_);
        return last_;
    }

    // The change was applied from the frame at `syncNanoseconds` on (zero: the change was refused, so no frame waits for it).
    void reached(Ticket ticket, std::uint64_t syncNanoseconds)
    {
        std::lock_guard lock(mutex_);
        if (waiting_.erase(ticket) == 0) return;
        sync_ = std::max(sync_, syncNanoseconds);
    }

    // The open of the camera ends: nothing is waited for, and no answer of before counts afterwards.
    void reset()
    {
        std::lock_guard lock(mutex_);
        waiting_.clear();
        writtenAt_ = 0;
        sync_ = 0;
    }

    // Whether a frame taken at `frameNanoseconds` may not show the change yet, at `nowNanoseconds`.
    [[nodiscard]] bool searching(std::uint64_t frameNanoseconds, std::uint64_t nowNanoseconds) const
    {
        std::lock_guard lock(mutex_);
        if (writtenAt_ == 0 || nowNanoseconds > writtenAt_ + boundNanoseconds) return false;
        return !waiting_.empty() || frameNanoseconds < sync_;
    }

private:
    mutable std::mutex mutex_;
    std::set<Ticket> waiting_;
    Ticket last_ {};
    std::uint64_t writtenAt_ {};
    std::uint64_t sync_ {};
};

}  // namespace uml::platform

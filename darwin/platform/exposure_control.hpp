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

// The exposure a camera states to the guest is the range every format of it takes, as the device states each (a
// duration as a CMTime, a sensitivity as a float): the format a capture runs in is one of them, and the guest's request at
// the edge of the range must be one the device can take, or its result would show the device's bound and not the request.
// The range of a camera with no format that states a usable one stays empty.
struct ExposureLimits {
    ExposureDuration shortest;
    ExposureDuration longest;
    std::uint32_t lowestIso {};
    std::uint32_t highestIso {};
    bool any {};

    // One more format: the range narrows to what it takes too. The sensitivities are as whole numbers the way a camera
    // states them: the lowest rounded up, the highest rounded down. A format that states no usable range changes nothing.
    void take(ExposureDuration least, ExposureDuration most, float lowIso, float highIso) noexcept
    {
        if (!exposureDurationUsable(least) || !exposureDurationUsable(most) || compareExposureDurations(most, least) < 0) return;
        if (!std::isfinite(lowIso) || !std::isfinite(highIso) || lowIso <= 0.0f || highIso < lowIso) return;
        const auto low = std::uint32_t(std::ceil(lowIso));
        const auto high = std::uint32_t(std::floor(highIso));
        if (!any) {
            shortest = least;
            longest = most;
            lowestIso = low;
            highestIso = high;
            any = true;
            return;
        }
        if (compareExposureDurations(least, shortest) > 0) shortest = least;
        if (compareExposureDurations(most, longest) < 0) longest = most;
        lowestIso = std::max(lowestIso, low);
        highestIso = std::min(highestIso, high);
    }

    // Whether what the formats share is a range at all (two formats that share nothing leave none).
    [[nodiscard]] bool usable() const noexcept
    {
        return any && compareExposureDurations(longest, shortest) >= 0 && highestIso >= lowestIso && lowestIso > 0;
    }
};

// What a frame was exposed with: a time in nanoseconds and a sensitivity. Zero is a reading not given.
struct ExposureReading {
    std::uint64_t nanoseconds {};
    std::uint32_t iso {};
};

// A frame's own attachment states the exposure of that frame in the camera's standard steps (a time as 1/N of a second
// for a whole N, a sensitivity on the series of third-stops), and the device's own reading, taken a moment later, is
// exact. They state the same exposure when the device's reading rounds to the frame's value. The time's step at a time t
// is t * t (one whole N), so its rounding is half that.
[[nodiscard]] inline bool exposureTimeAgrees(std::uint64_t deviceNanoseconds, std::uint64_t frameNanoseconds) noexcept
{
    if (deviceNanoseconds == 0 || frameNanoseconds == 0) return false;
    const double device = double(deviceNanoseconds), frame = double(frameNanoseconds);
    return std::abs(device - frame) <= 0.55 * frame * frame / 1e9 + 1.0;
}

// Adjacent standard sensitivities are at most 28 % apart (the third-stop series is rounded to 1250, 1600, 2000, 2500 ...).
[[nodiscard]] inline bool exposureSensitivityAgrees(std::uint32_t deviceIso, std::uint32_t frameIso) noexcept
{
    if (deviceIso == 0 || frameIso == 0) return false;
    const double ratio = double(deviceIso) / double(frameIso);
    return ratio >= 1.0 / 1.15 && ratio <= 1.15;
}

// Whether a reading is the one asked, to the step the device's exposure comes in: it takes a duration at the nearest
// of its own line times and a sensitivity at the nearest of its own gains, a few percent off the value written.
[[nodiscard]] inline bool exposureNearAsked(std::uint64_t reading, std::uint64_t asked) noexcept
{
    if (reading == 0 || asked == 0) return false;
    const double ratio = double(reading) / double(asked);
    return ratio >= 1.0 / 1.05 && ratio <= 1.05;
}

// The exposure a frame states to the guest. `frame` is the frame's own attachment (a part it does not give is zero),
// `device` the device's exact reading as the frame is delivered, `asked` the manual exposure the guest wrote and the
// device holds (none when the exposure is the device's own).
// - The device's reading replaces the frame's where they state the same exposure, so that a sensitivity of 56 is not
//   stated as 50 nor an exposure of 19.7 ms as 19.6.
// - A part that is the one asked, within the device's steps, is stated as asked: the guest sees the value it set. A frame
//   that has not reached it yet (the device ramps to a new exposure over some frames) states what it was taken with.
[[nodiscard]] inline ExposureReading frameExposureOf(ExposureReading frame, ExposureReading device,
                                                      std::optional<ExposureReading> asked) noexcept
{
    ExposureReading shown = frame;
    if (shown.nanoseconds == 0) shown.nanoseconds = device.nanoseconds;
    else if (exposureTimeAgrees(device.nanoseconds, shown.nanoseconds)) shown.nanoseconds = device.nanoseconds;
    if (shown.iso == 0) shown.iso = device.iso;
    else if (exposureSensitivityAgrees(device.iso, shown.iso)) shown.iso = device.iso;
    if (asked) {
        if (exposureNearAsked(shown.nanoseconds, asked->nanoseconds)) shown.nanoseconds = asked->nanoseconds;
        if (exposureNearAsked(shown.iso, asked->iso)) shown.iso = asked->iso;
    }
    return shown;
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
        asked_.reset();
        held_.reset();
    }

    // The manual exposure the guest wrote and the device took (none: the exposure is the device's own).
    void asked(std::optional<ExposureReading> reading)
    {
        std::lock_guard lock(mutex_);
        asked_ = reading;
        held_.reset();
    }

    // The exposure a locked device holds, as the guest sees it: the first reading from the lock on, stated again while the
    // device's reading stays within its own step of it (a locked device's reading still wanders a few percent). A reading
    // beyond that is a new exposure, and is held from then on. A write of the exposure lets go of it (asked()).
    [[nodiscard]] ExposureReading held(ExposureReading current)
    {
        std::lock_guard lock(mutex_);
        const bool same = held_ && exposureNearAsked(current.nanoseconds, held_->nanoseconds) &&
            exposureNearAsked(current.iso, held_->iso);
        if (!same) held_ = current;
        return *held_;
    }

    [[nodiscard]] std::optional<ExposureReading> asked() const
    {
        std::lock_guard lock(mutex_);
        return asked_;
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
    std::optional<ExposureReading> asked_;
    std::optional<ExposureReading> held_;
};

}  // namespace uml::platform

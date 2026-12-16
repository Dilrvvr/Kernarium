// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What the Apple backend writes for a camera's exposure and when the exposure
// it reports is settled, as pure code: the backend (apple/camera_capture.mm)
// calls it and the tests call the same.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>

namespace uml::platform {

struct ExposureWrite {
    double seconds {};
    float iso {};
};

// The exposure to write for the one the guest set, within what the device's running format takes. The device raises an
// exception for a duration or sensitivity outside its format's range, and one raised value must not cost the guest the
// rest of its settings (the backend writes each setting alone), so the guest's value is brought into range first. A
// format that states no usable range (a zero or inverted one) leaves the exposure unwritten.
[[nodiscard]] inline std::optional<ExposureWrite> exposureWriteWithin(std::uint64_t wantedNanoseconds, float wantedIso,
                                                                        double shortestSeconds, double longestSeconds, float lowestIso,
                                                                        float highestIso) noexcept
{
    if (!std::isfinite(shortestSeconds) || !std::isfinite(longestSeconds) || shortestSeconds <= 0.0 || longestSeconds < shortestSeconds)
        return std::nullopt;
    if (!std::isfinite(lowestIso) || !std::isfinite(highestIso) || lowestIso <= 0.0f || highestIso < lowestIso) return std::nullopt;
    const double wanted = double(wantedNanoseconds) * 1e-9;
    const float sensitivity = std::isfinite(wantedIso) ? wantedIso : lowestIso;
    return ExposureWrite {std::clamp(wanted, shortestSeconds, longestSeconds), std::clamp(sensitivity, lowestIso, highestIso)};
}

// Whether the exposure a camera reports has settled after the guest changed it. A device takes a change of exposure at a
// frame of its own choosing and says which (the completion handler's sync time), and the frames before it are of the old
// setting: they must not be reported as converged. Frames and the handler are on different threads, so the state is
// atomic; a handler that never comes (a device that went away) lets go of the wait after a bound.
class ExposureSettle {
public:
    static constexpr std::uint64_t boundNanoseconds = 1'000'000'000;

    // A change is about to be written (before the call, so that its handler cannot come first).
    void written(std::uint64_t nowNanoseconds) noexcept
    {
        writtenAt_.store(nowNanoseconds, std::memory_order_relaxed);
        pending_.fetch_add(1, std::memory_order_acq_rel);
    }

    // The change was applied from the frame at `syncNanoseconds` on (zero: the change was refused, so no frame waits for it).
    void reached(std::uint64_t syncNanoseconds) noexcept
    {
        std::uint64_t seen = sync_.load(std::memory_order_relaxed);
        while (syncNanoseconds > seen && !sync_.compare_exchange_weak(seen, syncNanoseconds, std::memory_order_acq_rel)) {
        }
        std::uint32_t pending = pending_.load(std::memory_order_acquire);
        while (pending > 0 && !pending_.compare_exchange_weak(pending, pending - 1, std::memory_order_acq_rel)) {
        }
    }

    // Whether a frame taken at `frameNanoseconds` may not show the change yet, at `nowNanoseconds`.
    [[nodiscard]] bool searching(std::uint64_t frameNanoseconds, std::uint64_t nowNanoseconds) const noexcept
    {
        const std::uint64_t at = writtenAt_.load(std::memory_order_relaxed);
        if (at == 0 || nowNanoseconds > at + boundNanoseconds) return false;
        return pending_.load(std::memory_order_acquire) > 0 || frameNanoseconds < sync_.load(std::memory_order_acquire);
    }

private:
    std::atomic<std::uint64_t> writtenAt_ {};
    std::atomic<std::uint64_t> sync_ {};
    std::atomic<std::uint32_t> pending_ {};
};

}  // namespace uml::platform

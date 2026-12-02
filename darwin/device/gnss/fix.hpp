// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>

namespace uml::gnss {

/* One position of the host. An absent optional field is left out of the
 * stream, never written as zero. */
struct Fix final {
    /* The fix's own time: UTC, in nanoseconds since 1970-01-01. */
    std::int64_t utcNs {};
    /* WGS 84, in degrees. */
    double latitude {};
    double longitude {};
    /* The host knows the position only roughly (iOS's reduced accuracy),
     * and the stream says so. */
    bool approximate {};
    /* Meters above sea level, and above the WGS 84 ellipsoid. */
    std::optional<double> altitude;
    std::optional<double> ellipsoidalAltitude;
    /* Meters of radius for the horizontal accuracy, and of the vertical one. */
    std::optional<double> horizontalAccuracy;
    std::optional<double> verticalAccuracy;
    /* Meters per second, and its accuracy. */
    std::optional<double> speed;
    std::optional<double> speedAccuracy;
    /* Degrees clockwise from true north, and its accuracy. */
    std::optional<double> course;
    std::optional<double> courseAccuracy;
};

/* How the receiver holds the host's newest fix. The host reports a position
 * when its source gives a new one, and a device that stands still gives none
 * for long stretches, so silence means "unchanged": a fix stays current for
 * `holdNs` after it was measured, and the receiver repeats it each epoch.
 *
 * Within `freshNs` of its measurement a fix is reported as measured. After
 * that a precise fix has its horizontal accuracy widened by `walkingSpeed`
 * meters for each further second, the most a walker could have drifted since,
 * so a stale position says so. An approximate fix is never widened: the guest
 * holds it to at least 2000 m anyway. A precise fix whose speed is known to be
 * at least a walking pace is a moving device that may have lost its signal,
 * and is current for `freshNs` only.
 *
 * The age is how long ago the fix was measured as the host's clock said when
 * the receiver was first given it, plus the time since by a monotonic clock
 * that counts a suspend: that is the instant of the measurement on the
 * monotonic clock, which the endpoint keeps for the sample and never starts
 * over, so neither a correction of the wall clock nor reporting the same
 * sample again makes it younger. */
inline constexpr std::int64_t holdNs =
    std::chrono::nanoseconds(std::chrono::minutes(20)).count();
inline constexpr std::int64_t freshNs =
    std::chrono::nanoseconds(std::chrono::seconds(10)).count();
/* Meters per second. */
inline constexpr double walkingSpeed = 1.5;

/* How long before `nowNs` something measured at `measuredNs` was: nothing for
 * a time in the future, and never an overflow. */
[[nodiscard]] inline std::int64_t ageOf(
    std::int64_t measuredNs,
    std::int64_t nowNs) noexcept
{
    std::int64_t age {};
    if (__builtin_sub_overflow(nowNs, measuredNs, &age))
        return nowNs > measuredNs ? std::numeric_limits<std::int64_t>::max() : 0;
    return age > 0 ? age : 0;
}

/* How old `fix` may get and still be reported: past it, it is gone. */
[[nodiscard]] inline std::int64_t holdLimitNs(const Fix& fix) noexcept
{
    const bool moving = !fix.approximate && fix.speed &&
        *fix.speed >= walkingSpeed;
    return moving ? freshNs : holdNs;
}

/* `fix` as the receiver reports it `ageNs` after it was measured (the
 * accuracy widened with its age), or none once it is no longer worth
 * reporting. */
[[nodiscard]] inline std::optional<Fix> heldFix(
    const Fix& fix,
    std::int64_t ageNs) noexcept
{
    if (ageNs > holdLimitNs(fix))
        return std::nullopt;
    Fix held = fix;
    if (!held.approximate && held.horizontalAccuracy && ageNs > freshNs) {
        held.horizontalAccuracy = *held.horizontalAccuracy +
            walkingSpeed * static_cast<double>(ageNs - freshNs) / 1e9;
    }
    return held;
}

/* A source of fixes that stands in for the host's own, such as the
 * launcher's `--location` or a test's. Its calls are made one at a time, on
 * the device's thread. */
class FixSource {
public:
    virtual ~FixSource() = default;

    /* The newest fix as of `nowUtcNs`, if there is one. */
    [[nodiscard]] virtual std::optional<Fix> latest(std::int64_t nowUtcNs) = 0;
    /* The guest powered its receiver on or off at `nowUtcNs`. */
    virtual void powerChanged(bool /* powered */, std::int64_t /* nowUtcNs */)
    {
    }
};

} // namespace uml::gnss

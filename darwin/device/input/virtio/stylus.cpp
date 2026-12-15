// SPDX-License-Identifier: GPL-2.0-or-later

#include "stylus.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>

namespace uml::input::virtio {
namespace {

constexpr double halfPi = std::numbers::pi / 2.0;
/* An azimuth vector no longer than this has no direction. */
constexpr double vanishingVector = 1e-6;
/* What a contact of unknown force says, the middle of the range. */
constexpr std::int32_t unknownContactPressure = 2048;

bool finite(double value) noexcept
{
    return std::isfinite(value);
}

/* An angle in radians as the raw tilt of a reader that reads 5730 units to the
 * radian, clamped to the axis. The clamp is made before the conversion, so
 * nothing overflows the integer. */
std::int32_t rawTilt(double radians) noexcept
{
    const double raw = std::clamp(
        std::round(radians * protocol::stylusTiltResolution),
        -static_cast<double>(protocol::stylusTiltMaximum),
        static_cast<double>(protocol::stylusTiltMaximum));
    return static_cast<std::int32_t>(raw);
}

struct Tilt final {
    std::int32_t x {};
    std::int32_t y {};
};

/* A reader (Android's) decodes the two raw tilts to the angle from the normal
 * acos(cos tx cos ty) and the direction atan2(-sin tx, sin ty). The stylus at
 * altitude a toward the unit vector u leans the angle theta = pi/2 - a from the
 * normal, which is reached when
 *     sin tx = r ux and sin ty = r uy,
 * with r = s sqrt(2 / (1 + sqrt(1 - 4 ux^2 uy^2 s^2))) and s = sin(theta);
 * a raw tilt positive for the cap leaning to +x or +y is the convention both
 * Linux and Android's decode share. */
Tilt tiltOf(const StylusSample& sample) noexcept
{
    if (!finite(sample.altitude) || !finite(sample.azimuthX) ||
        !finite(sample.azimuthY))
        return {};
    const double length = std::hypot(sample.azimuthX, sample.azimuthY);
    if (!(length > vanishingVector))
        return {};
    const double ux = sample.azimuthX / length;
    const double uy = sample.azimuthY / length;
    const double theta = std::clamp(halfPi - sample.altitude, 0.0, halfPi);
    const double s = std::sin(theta);
    const double r = s *
        std::sqrt(2.0 /
                  (1.0 + std::sqrt(std::max(
                             0.0, 1.0 - 4.0 * ux * ux * uy * uy * s * s))));
    const double tx = std::asin(std::clamp(r * ux, -1.0, 1.0));
    const double ty = std::asin(std::clamp(r * uy, -1.0, 1.0));
    return {rawTilt(tx), rawTilt(ty)};
}

std::int32_t pressureOf(const StylusSample& sample) noexcept
{
    if (sample.noForce || !finite(sample.force))
        return unknownContactPressure;
    const double scaled =
        std::round(sample.force * protocol::stylusPressureMaximum);
    return static_cast<std::int32_t>(std::clamp(
        scaled, 1.0, static_cast<double>(protocol::stylusPressureMaximum)));
}

std::int32_t distanceOf(const StylusSample& sample) noexcept
{
    if (!finite(sample.distance))
        return 0;
    return static_cast<std::int32_t>(std::round(
        std::clamp(sample.distance, 0.0, 1.0) * protocol::stylusDistanceMaximum));
}

std::int32_t positionOf(double value) noexcept
{
    return static_cast<std::int32_t>(std::round(std::clamp(
        value, 0.0, static_cast<double>(protocol::touchscreenAbsoluteMaximum))));
}

} // namespace

std::optional<StylusReport> encodeStylus(const StylusSample& sample) noexcept
{
    if (!finite(sample.x) || !finite(sample.y))
        return std::nullopt;
    const bool tool = sample.inRange || sample.contact;
    const bool hover = tool && !sample.contact;
    const Tilt tilt = tiltOf(sample);

    StylusReport report;
    const auto append = [&](std::uint16_t type, std::uint16_t code,
                            std::int32_t value) {
        report.events[report.count++] = {type, code, value};
    };
    append(protocol::eventKey, protocol::buttonToolPen,
           tool && !sample.eraser ? 1 : 0);
    append(protocol::eventKey, protocol::buttonToolRubber,
           tool && sample.eraser ? 1 : 0);
    append(protocol::eventKey, protocol::buttonTouch, sample.contact ? 1 : 0);
    append(protocol::eventKey, protocol::buttonStylus,
           tool && sample.button ? 1 : 0);
    append(protocol::eventAbsolute, protocol::absoluteX, positionOf(sample.x));
    append(protocol::eventAbsolute, protocol::absoluteY, positionOf(sample.y));
    append(protocol::eventAbsolute, protocol::absolutePressure,
           sample.contact ? pressureOf(sample) : 0);
    append(protocol::eventAbsolute, protocol::absoluteTiltX, tilt.x);
    append(protocol::eventAbsolute, protocol::absoluteTiltY, tilt.y);
    append(protocol::eventAbsolute, protocol::absoluteDistance,
           hover ? distanceOf(sample) : 0);
    append(protocol::eventSynchronize, protocol::synchronizeReport, 0);
    return report;
}

std::array<protocol::InputEvent, stylusNeutralReportSize>
stylusNeutralReport() noexcept
{
    return {{
        {protocol::eventKey, protocol::buttonToolPen, 0},
        {protocol::eventKey, protocol::buttonToolRubber, 0},
        {protocol::eventKey, protocol::buttonTouch, 0},
        {protocol::eventKey, protocol::buttonStylus, 0},
        {protocol::eventAbsolute, protocol::absolutePressure, 0},
        {protocol::eventAbsolute, protocol::absoluteDistance, 0},
        {protocol::eventSynchronize, protocol::synchronizeReport, 0},
    }};
}

} // namespace uml::input::virtio

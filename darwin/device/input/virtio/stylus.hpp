// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "protocol.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <span>

namespace uml::input::virtio {

/* One sample of a stylus as the host knows it, which the encoder turns into
 * the report of the guest's stylus device (DeviceKind::stylus). The host's
 * state machine decides what a sample says; the encoder only writes it. */
struct StylusSample final {
    /* The position in the touchscreen's range, 0 through
     * protocol::touchscreenAbsoluteMaximum on both axes. A value outside the
     * range is clamped to it; one that is not finite drops the sample. */
    double x {};
    double y {};
    /* The force of a contact as a fraction of the stylus's maximum, 0 through
     * 1. A force that is not a number, or not finite, is as unknown as one
     * `noForce` says is. */
    double force {};
    bool noForce {};
    /* How far the tip is from level, in radians: 0 flat on the glass and a
     * quarter turn upright. */
    double altitude {};
    /* The direction from the tip toward the cap, as a unit vector in the
     * display's frame (x to the right, y down). Zero length says the stylus
     * has no direction, and reports it upright. */
    double azimuthX {};
    double azimuthY {};
    /* How far a hovering tip is from the glass, 0 at the glass through 1 at
     * the limit of its range. */
    double distance {};
    /* The stylus is near the glass, and touching it. A touching stylus is
     * also near. */
    bool inRange {};
    bool contact {};
    /* The eraser end is the tool. */
    bool eraser {};
    /* The barrel button is held. */
    bool button {};
};

/* The events of one report. A report of the encoder always carries all of
 * them, in this order:
 *  - BTN_TOOL_PEN, BTN_TOOL_RUBBER, BTN_TOUCH, BTN_STYLUS;
 *  - ABS_X, ABS_Y, ABS_PRESSURE, ABS_TILT_X, ABS_TILT_Y, ABS_DISTANCE;
 *  - SYN_REPORT.
 * The guest's input core drops a value that has not changed, so a reader sees
 * only what moved. */
inline constexpr std::size_t stylusReportSize = 11;

struct StylusReport final {
    std::array<protocol::InputEvent, stylusReportSize> events {};
    std::size_t count {};

    [[nodiscard]] std::span<const protocol::InputEvent> span() const noexcept
    {
        return {events.data(), count};
    }
};

/* The report for `sample`, or nothing for a sample whose position is not
 * finite. The encoder holds no state.
 *
 *  - The tool is the pen, or the eraser for `eraser`, while the sample is in
 *    range or in contact, and none otherwise; every frame with BTN_TOUCH set
 *    carries exactly one tool, because a reader that sees a touch without a
 *    tool takes it for a finger and loses the lift. The barrel button is
 *    reported only with a tool.
 *  - Pressure is 0 unless in contact. A contact is never 0: the force scaled
 *    to 1 through 4095, or the middle of the range, 2048, when the force is
 *    unknown or not finite.
 *  - Distance is the hover distance scaled to 0 through 1000, and 0 in
 *    contact and out of range. A hover at the glass stays a hover.
 *  - Tilt turns the altitude and the direction into the two axis tilts a
 *    reader decodes back to the same angle from the normal and the same
 *    direction; an altitude or a direction that is not finite, or has no
 *    direction, is upright. */
[[nodiscard]] std::optional<StylusReport> encodeStylus(
    const StylusSample& sample) noexcept;

/* The report that leaves the guest's stylus idle and nowhere: every key up,
 * pressure and distance 0, with no position or tilt. The device queues it
 * first, and again after every reset. */
inline constexpr std::size_t stylusNeutralReportSize = 7;

[[nodiscard]] std::array<protocol::InputEvent, stylusNeutralReportSize>
stylusNeutralReport() noexcept;

} // namespace uml::input::virtio

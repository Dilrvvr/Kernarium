// SPDX-License-Identifier: GPL-2.0-or-later

// The guest's stylus: the device's identity and ranges, the encoder that turns
// a sample of the host's stylus into a report (position, pressure, tilt, hover
// distance, the tool and the button), and what the queue owes the guest around
// a reset and an overflow. A model of the guest's input core reads every report
// the queue delivers, and requires on each frame what Android's reader needs: a
// touch comes with exactly one tool, so a lift is never taken for a finger's.

#include "in_process_service.hpp"
#include "named_tests.hpp"
#include "require.hpp"
#include "stylus.hpp"
#include "virtio_input_device.hpp"
#include "wire_bytes.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <numbers>
#include <random>
#include <span>
#include <string>
#include <vector>

namespace {

using uml::input::virtio::DeviceKind;
using uml::input::virtio::EventQueue;
using uml::input::virtio::InProcessInputService;
using uml::input::virtio::StylusReport;
using uml::input::virtio::StylusSample;
using uml::input::virtio::VirtioInputDevice;
using uml::input::virtio::encodeStylus;
using uml::input::virtio::stylusNeutralReport;
namespace protocol = uml::input::virtio::protocol;

using uml::testing::require;

using Events = std::vector<protocol::InputEvent>;

constexpr double pi = std::numbers::pi;
constexpr double nan = std::numeric_limits<double>::quiet_NaN();
constexpr double infinity = std::numeric_limits<double>::infinity();
// EventQueue's limit: 372 reports of eleven events fit, and a 373rd does not.
constexpr std::size_t queueCapacity = 4096;
constexpr std::size_t reportsThatFit = queueCapacity / 11U;

// What the device is configured with.

protocol::InputConfig configuration(VirtioInputDevice& device)
{
    return uml::testing::loadExact<protocol::InputConfig>(
        device.configuration());
}

void select(
    VirtioInputDevice& device,
    std::uint8_t selected,
    std::uint8_t subselected)
{
    device.writeConfiguration(0, 0, std::span {&selected, 1U});
    device.writeConfiguration(1, 0, std::span {&subselected, 1U});
}

bool bit(const protocol::InputConfig& config, std::uint16_t index)
{
    return (config.value.bitmap[index / 8U] & (1U << (index % 8U))) != 0;
}

// Whether exactly `codes` are set in the bitmap.
bool holdsExactly(
    const protocol::InputConfig& config,
    std::initializer_list<std::uint16_t> codes)
{
    for (std::uint16_t code = 0; code < 128U * 8U; ++code) {
        const bool expected =
            std::find(codes.begin(), codes.end(), code) != codes.end();
        if (bit(config, code) != expected)
            return false;
    }
    return true;
}

struct Range final {
    std::int32_t minimum;
    std::int32_t maximum;
    std::uint32_t resolution;
};

Range rangeOf(VirtioInputDevice& device, std::uint16_t axis)
{
    select(device, protocol::configAbsoluteInfo,
           static_cast<std::uint8_t>(axis));
    const auto config = configuration(device);
    if (config.size == 0)
        return {0, -1, 0};
    require(config.size == sizeof(protocol::InputAbsoluteInfo));
    return {
        static_cast<std::int32_t>(config.value.absolute.minimum),
        static_cast<std::int32_t>(config.value.absolute.maximum),
        config.value.absolute.resolution,
    };
}

bool operator==(const Range& left, const Range& right)
{
    return left.minimum == right.minimum && left.maximum == right.maximum &&
        left.resolution == right.resolution;
}

std::string text(const protocol::InputConfig& config)
{
    return {config.value.string.data(), config.size};
}

void theStylusIsADirectTabletWithSignedTiltAndHoverRanges()
{
    auto events = std::make_shared<EventQueue>();
    VirtioInputDevice device(DeviceKind::stylus, events);
    require(device.queueCount() == 2);
    require(device.features() == 0);
    require(std::strcmp(device.name(), "Virtio stylus") == 0);

    select(device, protocol::configIdName, 0);
    require(text(configuration(device)) == "Kernarium Stylus");
    select(device, protocol::configIdSerial, 0);
    require(text(configuration(device)) == "kernarium-stylus-0");
    select(device, protocol::configIdDeviceIds, 0);
    const auto ids = configuration(device);
    require(ids.size == sizeof(protocol::InputDeviceIds));
    require(ids.value.ids.bus == protocol::busVirtual);
    require(ids.value.ids.vendor == 0x1af4);
    require(ids.value.ids.product == 6);
    require(ids.value.ids.version == 1);

    select(device, protocol::configPropertyBits, 0);
    const auto properties = configuration(device);
    require(properties.size == 1);
    require(holdsExactly(properties, {protocol::propertyDirect}));

    select(device, protocol::configEventBits, protocol::eventKey);
    require(holdsExactly(
        configuration(device),
        {protocol::buttonToolPen, protocol::buttonToolRubber,
         protocol::buttonTouch, protocol::buttonStylus}));
    select(device, protocol::configEventBits, protocol::eventAbsolute);
    require(holdsExactly(
        configuration(device),
        {protocol::absoluteX, protocol::absoluteY, protocol::absolutePressure,
         protocol::absoluteDistance, protocol::absoluteTiltX,
         protocol::absoluteTiltY}));
    // Neither relative motion, nor LEDs, nor switches.
    for (const std::uint8_t type :
         std::initializer_list<std::uint8_t> {
             protocol::eventRelative, protocol::eventLed,
             protocol::eventSwitch}) {
        select(device, protocol::configEventBits, type);
        require(configuration(device).size == 0);
    }

    const std::int32_t horizontal =
        static_cast<std::int32_t>(protocol::touchscreenAbsoluteMaximum);
    require(rangeOf(device, protocol::absoluteX) ==
            Range {0, horizontal, protocol::stylusPositionResolution});
    require(rangeOf(device, protocol::absoluteY) ==
            Range {0, horizontal, protocol::stylusPositionResolution});
    require(rangeOf(device, protocol::absolutePressure) ==
            Range {0, 4095, 0});
    require(rangeOf(device, protocol::absoluteDistance) ==
            Range {0, 1000, 0});
    // The tilt is signed, with 5730 units to the radian.
    require(rangeOf(device, protocol::absoluteTiltX) ==
            Range {-9000, 9000, 5730});
    require(rangeOf(device, protocol::absoluteTiltY) ==
            Range {-9000, 9000, 5730});
    // The multitouch axes are not the stylus's.
    require(rangeOf(device, protocol::absoluteMtPositionX).maximum == -1);
    require(rangeOf(device, protocol::absoluteMtSlot).maximum == -1);
}

void theOtherDevicesHaveNoStylusAndOnlyTheTouchscreenIsDirect()
{
    for (const auto kind :
         {DeviceKind::keyboard, DeviceKind::mouse, DeviceKind::pointer}) {
        auto events = std::make_shared<EventQueue>();
        VirtioInputDevice device(kind, events);
        select(device, protocol::configPropertyBits, 0);
        require(configuration(device).size == 0);
    }
    auto events = std::make_shared<EventQueue>();
    VirtioInputDevice touchscreen(DeviceKind::touchscreen, events);
    select(touchscreen, protocol::configPropertyBits, 0);
    require(holdsExactly(
        configuration(touchscreen), {protocol::propertyDirect}));
    select(touchscreen, protocol::configEventBits, protocol::eventKey);
    require(!bit(configuration(touchscreen), protocol::buttonToolPen));
    require(!bit(configuration(touchscreen), protocol::buttonStylus));
}

// The encoder.

struct Expected final {
    int pen;
    int rubber;
    int touch;
    int button;
    int x;
    int y;
    int pressure;
    int tiltX;
    int tiltY;
    int distance;
};

void requireReport(
    const std::optional<StylusReport>& report,
    const Expected& expected)
{
    require(report.has_value());
    require(report->count == uml::input::virtio::stylusReportSize);
    const auto events = report->span();
    const std::array<std::pair<std::pair<std::uint16_t, std::uint16_t>, int>,
                     11>
        layout {{
            {{protocol::eventKey, protocol::buttonToolPen}, expected.pen},
            {{protocol::eventKey, protocol::buttonToolRubber}, expected.rubber},
            {{protocol::eventKey, protocol::buttonTouch}, expected.touch},
            {{protocol::eventKey, protocol::buttonStylus}, expected.button},
            {{protocol::eventAbsolute, protocol::absoluteX}, expected.x},
            {{protocol::eventAbsolute, protocol::absoluteY}, expected.y},
            {{protocol::eventAbsolute, protocol::absolutePressure},
             expected.pressure},
            {{protocol::eventAbsolute, protocol::absoluteTiltX},
             expected.tiltX},
            {{protocol::eventAbsolute, protocol::absoluteTiltY},
             expected.tiltY},
            {{protocol::eventAbsolute, protocol::absoluteDistance},
             expected.distance},
            {{protocol::eventSynchronize, protocol::synchronizeReport}, 0},
        }};
    for (std::size_t index = 0; index < layout.size(); ++index) {
        require(events[index].type == layout[index].first.first);
        require(events[index].code == layout[index].first.second);
        require(events[index].value == layout[index].second);
    }
}

// A stylus 45 degrees up leaning toward +x (the cap to the right).
StylusSample sample(double x, double y)
{
    StylusSample result;
    result.x = x;
    result.y = y;
    result.altitude = pi / 4.0;
    result.azimuthX = 1.0;
    result.azimuthY = 0.0;
    return result;
}

StylusSample hoverAt(double x, double y, double distance = 0.5)
{
    auto result = sample(x, y);
    result.inRange = true;
    result.distance = distance;
    return result;
}

StylusSample contactAt(double x, double y, double force = 0.5)
{
    auto result = sample(x, y);
    result.inRange = true;
    result.contact = true;
    result.force = force;
    return result;
}

StylusSample outAt(double x, double y)
{
    return sample(x, y);
}

// At 45 degrees up the stylus leans 45 degrees from the normal; toward +x all
// of it is on the x axis.
constexpr int rawTilt45 = 4500;

void aHoverReportIsElevenEventsInOrder()
{
    requireReport(
        encodeStylus(hoverAt(1000, 2000, 0.25)),
        {1, 0, 0, 0, 1000, 2000, 0, rawTilt45, 0, 250});
    // At the glass it is still a hover.
    requireReport(
        encodeStylus(hoverAt(5, 6, 0.0)),
        {1, 0, 0, 0, 5, 6, 0, rawTilt45, 0, 0});
    auto far = hoverAt(5, 6, 1.0);
    far.button = true;
    requireReport(
        encodeStylus(far), {1, 0, 0, 1, 5, 6, 0, rawTilt45, 0, 1000});
}

// The codes on the wire are the guest kernel's (input-event-codes.h), written
// out here as numbers so that a change to a protocol constant is seen.
void theCodesOnTheWireAreTheLinuxCodes()
{
    const auto report = encodeStylus(contactAt(100, 200, 1.0));
    require(report.has_value());
    struct Wire final {
        std::uint16_t type;
        std::uint16_t code;
    };
    // EV_KEY 1, EV_ABS 3, EV_SYN 0.
    constexpr std::array<Wire, 11> expected {{
        {1, 0x140}, // BTN_TOOL_PEN
        {1, 0x141}, // BTN_TOOL_RUBBER
        {1, 0x14a}, // BTN_TOUCH
        {1, 0x14b}, // BTN_STYLUS
        {3, 0x00},  // ABS_X
        {3, 0x01},  // ABS_Y
        {3, 0x18},  // ABS_PRESSURE
        {3, 0x1a},  // ABS_TILT_X
        {3, 0x1b},  // ABS_TILT_Y
        {3, 0x19},  // ABS_DISTANCE
        {0, 0x00},  // SYN_REPORT
    }};
    const auto events = report->span();
    require(events.size() == expected.size());
    for (std::size_t index = 0; index < expected.size(); ++index) {
        require(events[index].type == expected[index].type);
        require(events[index].code == expected[index].code);
    }
}

void aContactReportCarriesThePressureAndNoDistance()
{
    auto touching = contactAt(32767, 0, 1.0);
    touching.distance = 0.7;
    requireReport(
        encodeStylus(touching), {1, 0, 1, 0, 32767, 0, 4095, rawTilt45, 0, 0});
    requireReport(
        encodeStylus(contactAt(7, 8, 0.5)),
        {1, 0, 1, 0, 7, 8, 2048, rawTilt45, 0, 0});
}

void anOutOfRangeSampleReportsNoToolTouchPressureOrDistance()
{
    auto out = outAt(300, 400);
    // Even with a force, a distance and the button.
    out.force = 0.9;
    out.distance = 0.9;
    out.button = true;
    requireReport(
        encodeStylus(out), {0, 0, 0, 0, 300, 400, 0, rawTilt45, 0, 0});
}

void theEraserIsTheRubberToolInHoverAndInContact()
{
    auto hover = hoverAt(10, 20);
    hover.eraser = true;
    requireReport(
        encodeStylus(hover), {0, 1, 0, 0, 10, 20, 0, rawTilt45, 0, 500});
    auto touching = contactAt(10, 20);
    touching.eraser = true;
    requireReport(
        encodeStylus(touching),
        {0, 1, 1, 0, 10, 20, 2048, rawTilt45, 0, 0});
    // Out of range there is no tool, whatever end it is.
    auto out = outAt(10, 20);
    out.eraser = true;
    requireReport(
        encodeStylus(out), {0, 0, 0, 0, 10, 20, 0, rawTilt45, 0, 0});
}

void aContactAlwaysCarriesExactlyOneTool()
{
    // A sample that says contact but not range still sets the tool: a touch
    // without one is a finger to Android, which loses the lift.
    auto touching = outAt(11, 12);
    touching.contact = true;
    touching.force = 0.5;
    requireReport(
        encodeStylus(touching), {1, 0, 1, 0, 11, 12, 2048, rawTilt45, 0, 0});
    touching.eraser = true;
    requireReport(
        encodeStylus(touching), {0, 1, 1, 0, 11, 12, 2048, rawTilt45, 0, 0});
}

void theButtonIsReportedOnlyWithATool()
{
    auto held = outAt(1, 2);
    held.button = true;
    requireReport(encodeStylus(held), {0, 0, 0, 0, 1, 2, 0, rawTilt45, 0, 0});
    held.inRange = true;
    requireReport(
        encodeStylus(held), {1, 0, 0, 1, 1, 2, 0, rawTilt45, 0, 0});
    held.contact = true;
    held.force = 1.0;
    requireReport(
        encodeStylus(held), {1, 0, 1, 1, 1, 2, 4095, rawTilt45, 0, 0});
}

void aSampleWithoutAFinitePositionIsDropped()
{
    for (const double bad : {nan, infinity, -infinity}) {
        require(!encodeStylus(contactAt(bad, 1)).has_value());
        require(!encodeStylus(contactAt(1, bad)).has_value());
        require(!encodeStylus(hoverAt(bad, bad)).has_value());
        require(!encodeStylus(outAt(1, bad)).has_value());
    }
}

void thePositionIsRoundedAndClampedToTheRange()
{
    requireReport(
        encodeStylus(outAt(-5.0, 40000.0)),
        {0, 0, 0, 0, 0, 32767, 0, rawTilt45, 0, 0});
    requireReport(
        encodeStylus(outAt(0.49, 32766.5)),
        {0, 0, 0, 0, 0, 32767, 0, rawTilt45, 0, 0});
    requireReport(
        encodeStylus(outAt(100.4, 100.6)),
        {0, 0, 0, 0, 100, 101, 0, rawTilt45, 0, 0});
}

std::int32_t pressureOf(StylusSample sample)
{
    const auto report = encodeStylus(sample);
    require(report.has_value());
    return report->events[6].value;
}

void aContactIsNeverPressureZero()
{
    for (const double force : {0.0, 1e-9, 1e-5, 0.0001, -1.0, -0.0}) {
        require(pressureOf(contactAt(0, 0, force)) == 1);
    }
    require(pressureOf(contactAt(0, 0, 1.0 / 4095.0)) == 1);
    require(pressureOf(contactAt(0, 0, 1.5 / 4095.0)) == 2);
    require(pressureOf(contactAt(0, 0, 0.5)) == 2048);
    require(pressureOf(contactAt(0, 0, 4094.0 / 4095.0)) == 4094);
    require(pressureOf(contactAt(0, 0, 1.0)) == 4095);
    require(pressureOf(contactAt(0, 0, 3.0)) == 4095);
    require(pressureOf(contactAt(0, 0, infinity)) == 2048);
}

void anUnknownForceIsTheMiddleOfTheRange()
{
    for (const double force : {nan, infinity, -infinity}) {
        require(pressureOf(contactAt(0, 0, force)) == 2048);
    }
    auto unknown = contactAt(0, 0, 0.9);
    unknown.noForce = true;
    require(pressureOf(unknown) == 2048);
    unknown.force = 0.0;
    require(pressureOf(unknown) == 2048);
}

void pressureIsZeroWhileHoveringAndOutOfRange()
{
    for (const double force : {0.0, 0.5, 1.0, nan}) {
        auto hover = hoverAt(0, 0);
        hover.force = force;
        require(pressureOf(hover) == 0);
        auto out = outAt(0, 0);
        out.force = force;
        require(pressureOf(out) == 0);
    }
}

std::int32_t distanceOf(StylusSample sample)
{
    const auto report = encodeStylus(sample);
    require(report.has_value());
    return report->events[9].value;
}

void theHoverDistanceIsScaledClampedAndZeroWhenNotHovering()
{
    require(distanceOf(hoverAt(0, 0, 0.0)) == 0);
    require(distanceOf(hoverAt(0, 0, 0.0004)) == 0);
    require(distanceOf(hoverAt(0, 0, 0.0006)) == 1);
    require(distanceOf(hoverAt(0, 0, 0.5)) == 500);
    require(distanceOf(hoverAt(0, 0, 1.0)) == 1000);
    require(distanceOf(hoverAt(0, 0, 2.0)) == 1000);
    require(distanceOf(hoverAt(0, 0, -0.3)) == 0);
    for (const double bad : {nan, infinity, -infinity})
        require(distanceOf(hoverAt(0, 0, bad)) == 0);
    auto touching = contactAt(0, 0);
    touching.distance = 0.9;
    require(distanceOf(touching) == 0);
    auto out = outAt(0, 0);
    out.distance = 0.9;
    require(distanceOf(out) == 0);
}

// What Android's reader decodes the two raw tilts to, in single precision as
// it does it (TouchInputMapper.cpp): the angle from the normal and the
// direction, which is the one from the cap to the tip measured from the top of
// the screen clockwise.
struct Decoded final {
    double tilt;
    double orientation;
};

Decoded androidDecode(int rawX, int rawY)
{
    const float scale = 1.0F / static_cast<float>(protocol::stylusTiltResolution);
    const float x = static_cast<float>(rawX) * scale;
    const float y = static_cast<float>(rawY) * scale;
    const float tilt = std::acos(std::cos(x) * std::cos(y));
    const float orientation = std::atan2(-std::sin(x), std::sin(y));
    return {
        static_cast<double>(tilt) * 180.0 / pi,
        static_cast<double>(orientation) * 180.0 / pi,
    };
}

// The physical stylus at altitude `a` with its cap toward the unit vector
// (ux, uy): the cap's direction gives the angle from the normal and, from the
// cap to the tip, the direction. It never goes through the encoder.
Decoded physicalPose(double altitude, double ux, double uy)
{
    const double capX = std::cos(altitude) * ux;
    const double capY = std::cos(altitude) * uy;
    const double capZ = std::sin(altitude);
    return {
        std::acos(std::clamp(capZ, -1.0, 1.0)) * 180.0 / pi,
        std::atan2(-capX, capY) * 180.0 / pi,
    };
}

double angleDifference(double a, double b)
{
    return std::fabs(std::remainder(a - b, 360.0));
}

struct RawTilt final {
    std::int32_t x;
    std::int32_t y;
};

RawTilt tiltOf(const StylusSample& sample)
{
    const auto report = encodeStylus(sample);
    require(report.has_value());
    require(report->events[7].code == protocol::absoluteTiltX);
    require(report->events[8].code == protocol::absoluteTiltY);
    return {report->events[7].value, report->events[8].value};
}

StylusSample leaning(double altitude, double ux, double uy)
{
    auto result = hoverAt(100, 100);
    result.altitude = altitude;
    result.azimuthX = ux;
    result.azimuthY = uy;
    return result;
}

void theTiltDecodesToTheStylusesPoseInAndroid()
{
    std::size_t samples = 0;
    double worstTilt = 0;
    double worstOrientation = 0;
    double worstOrientationAbove10 = 0;
    double worstAzimuthOffset = 0;
    std::vector<std::pair<double, double>> vectors;
    for (int degrees = -180; degrees <= 180; ++degrees) {
        const double radians = degrees * pi / 180.0;
        vectors.emplace_back(std::cos(radians), std::sin(radians));
    }
    vectors.insert(vectors.end(), {{1, 0}, {0, 1}, {-1, 0}, {0, -1}});
    for (int half = 0; half <= 180; ++half) {
        const double altitude = half * 0.5 * pi / 180.0;
        for (const auto& [ux, uy] : vectors) {
            const auto raw = tiltOf(leaning(altitude, ux, uy));
            const auto decoded = androidDecode(raw.x, raw.y);
            require(std::isfinite(decoded.tilt));
            require(std::isfinite(decoded.orientation));
            const auto pose = physicalPose(altitude, ux, uy);
            ++samples;
            worstTilt = std::max(worstTilt, std::fabs(decoded.tilt - pose.tilt));
            // A raw tilt is positive for a cap leaning toward +x or +y.
            const double cap[] = {
                std::cos(altitude) * ux, std::cos(altitude) * uy};
            const std::int32_t raws[] = {raw.x, raw.y};
            for (int axis = 0; axis < 2; ++axis) {
                if (std::fabs(cap[axis]) > 0.02 && raws[axis] != 0) {
                    require((raws[axis] > 0) == (cap[axis] > 0));
                }
            }
            if (pose.tilt >= 2.0) {
                worstOrientation = std::max(
                    worstOrientation,
                    angleDifference(decoded.orientation, pose.orientation));
            }
            if (pose.tilt >= 10.0) {
                worstOrientationAbove10 = std::max(
                    worstOrientationAbove10,
                    angleDifference(decoded.orientation, pose.orientation));
                // Android's orientation is UIKit's azimuth less a quarter turn.
                const double azimuth = std::atan2(uy, ux) * 180.0 / pi;
                worstAzimuthOffset = std::max(
                    worstAzimuthOffset,
                    angleDifference(decoded.orientation, azimuth - 90.0));
            }
        }
    }
    require(samples == 181U * vectors.size());
    require(worstTilt <= 0.01);
    require(worstOrientation <= 0.2);
    require(worstOrientationAbove10 <= 0.05);
    require(worstAzimuthOffset <= 0.05);
}

void theTiltOfTheSpotCasesIsTheDesignsTable()
{
    const double thirty = 30.0 * pi / 180.0;
    const double half = std::sqrt(0.5);
    const struct {
        double ux;
        double uy;
        int rawX;
        int rawY;
        double orientation;
    } cases[] = {
        {1, 0, 6000, 0, -90.0},
        {0, 1, 0, 6000, 0.0},
        {-1, 0, -6000, 0, 90.0},
        {0, -1, 0, -6000, 180.0},
        {half, half, 4500, 4500, -45.0},
    };
    for (const auto& one : cases) {
        const auto raw = tiltOf(leaning(thirty, one.ux, one.uy));
        require(std::abs(raw.x - one.rawX) <= 1);
        require(std::abs(raw.y - one.rawY) <= 1);
        const auto decoded = androidDecode(raw.x, raw.y);
        require(std::fabs(decoded.tilt - 60.0) < 0.01);
        require(angleDifference(decoded.orientation, one.orientation) < 0.05);
    }
}

void anUprightOrDirectionlessStylusReportsTiltZero()
{
    const auto upright = tiltOf(leaning(pi / 2.0, 1, 0));
    require(upright.x == 0 && upright.y == 0);
    // No direction: the vector has no length (and a vanishing one counts).
    for (const double length : {0.0, 1e-7, -1e-7}) {
        const auto raw = tiltOf(leaning(0.0, length, 0));
        require(raw.x == 0 && raw.y == 0);
    }
    // A stylus flat on the glass reaches the end of the axis, and never past.
    const auto flat = tiltOf(leaning(0.0, 1, 0));
    require(flat.x == 9000 && flat.y == 0);
    const auto diagonal = tiltOf(leaning(0.0, std::sqrt(0.5), std::sqrt(0.5)));
    require(diagonal.x == 9000 && diagonal.y == 9000);
    const auto flatBack = tiltOf(leaning(0.0, -1, 0));
    require(flatBack.x == -9000 && flatBack.y == 0);
    // An altitude below the glass or above upright is held to flat or upright.
    const auto below = tiltOf(leaning(-1.0, 1, 0));
    require(below.x == 9000 && below.y == 0);
    const auto above = tiltOf(leaning(3.0, 1, 0));
    require(above.x == 0 && above.y == 0);
}

void aValueThatIsNotFiniteIsItsNeutralValueAndNothingElseChanges()
{
    const auto reference = encodeStylus(contactAt(123, 456, 0.5));
    require(reference.has_value());
    const auto expectTiltZeroOnly = [&](StylusSample bad) {
        const auto report = encodeStylus(bad);
        require(report.has_value());
        for (std::size_t index = 0; index < report->count; ++index) {
            const auto code = report->events[index].code;
            if (report->events[index].type == protocol::eventAbsolute &&
                (code == protocol::absoluteTiltX ||
                 code == protocol::absoluteTiltY)) {
                require(report->events[index].value == 0);
            } else {
                require(report->events[index].value ==
                        reference->events[index].value);
            }
        }
    };
    for (const double bad : {nan, infinity, -infinity}) {
        auto altitude = contactAt(123, 456, 0.5);
        altitude.altitude = bad;
        expectTiltZeroOnly(altitude);
        auto vectorX = contactAt(123, 456, 0.5);
        vectorX.azimuthX = bad;
        expectTiltZeroOnly(vectorX);
        auto vectorY = contactAt(123, 456, 0.5);
        vectorY.azimuthY = bad;
        expectTiltZeroOnly(vectorY);
    }
    // A distance that is not finite is the glass, with the rest unchanged.
    auto hover = hoverAt(123, 456, nan);
    requireReport(
        encodeStylus(hover), {1, 0, 0, 0, 123, 456, 0, rawTilt45, 0, 0});
}

void theNeutralReportIsSevenEventsWithEveryKeyUp()
{
    const auto report = stylusNeutralReport();
    require(report.size() == uml::input::virtio::stylusNeutralReportSize);
    const protocol::InputEvent expected[] = {
        {protocol::eventKey, protocol::buttonToolPen, 0},
        {protocol::eventKey, protocol::buttonToolRubber, 0},
        {protocol::eventKey, protocol::buttonTouch, 0},
        {protocol::eventKey, protocol::buttonStylus, 0},
        {protocol::eventAbsolute, protocol::absolutePressure, 0},
        {protocol::eventAbsolute, protocol::absoluteDistance, 0},
        {protocol::eventSynchronize, protocol::synchronizeReport, 0},
    };
    for (std::size_t index = 0; index < report.size(); ++index) {
        require(report[index].type == expected[index].type);
        require(report[index].code == expected[index].code);
        require(report[index].value == expected[index].value);
    }
}

// The guest's input core, as far as a reader of the stylus sees it.

struct Frame final {
    bool pen {};
    bool rubber {};
    bool touch {};
    bool button {};
    std::int32_t x {};
    std::int32_t y {};
    std::int32_t pressure {};
    std::int32_t tiltX {};
    std::int32_t tiltY {};
    std::int32_t distance {};
};

class Guest final {
public:
    // Applies events as the input core does, and requires on every frame (each
    // SYN_REPORT) what a reader needs of it.
    void apply(std::span<const protocol::InputEvent> events)
    {
        for (const auto& event : events) {
            if (event.type == protocol::eventKey) {
                if (event.code == protocol::buttonToolPen)
                    now_.pen = event.value != 0;
                else if (event.code == protocol::buttonToolRubber)
                    now_.rubber = event.value != 0;
                else if (event.code == protocol::buttonTouch)
                    now_.touch = event.value != 0;
                else if (event.code == protocol::buttonStylus)
                    now_.button = event.value != 0;
                else
                    require(false, "a key the stylus does not have");
            } else if (event.type == protocol::eventAbsolute) {
                switch (event.code) {
                case protocol::absoluteX: now_.x = event.value; break;
                case protocol::absoluteY: now_.y = event.value; break;
                case protocol::absolutePressure:
                    now_.pressure = event.value;
                    break;
                case protocol::absoluteTiltX: now_.tiltX = event.value; break;
                case protocol::absoluteTiltY: now_.tiltY = event.value; break;
                case protocol::absoluteDistance:
                    now_.distance = event.value;
                    break;
                default:
                    require(false, "an axis the stylus does not have");
                }
            } else if (event.type == protocol::eventSynchronize) {
                frame();
            } else {
                require(false, "an event type the stylus does not have");
            }
        }
    }

    [[nodiscard]] const std::vector<Frame>& frames() const { return frames_; }
    // What a reader saw happen, frame by frame: IN and OUT for the tool, DOWN
    // and UP for the touch, in the order each frame did them.
    [[nodiscard]] const std::string& trace() const { return trace_; }
    // Nothing is held: no tool, no touch, no button. The axes keep the last
    // values they were given, which a reader ignores while there is no tool.
    [[nodiscard]] bool neutral() const
    {
        return !now_.pen && !now_.rubber && !now_.touch && !now_.button;
    }
    // Neutral, with the pressure and the distance at rest too, as the neutral
    // report leaves them.
    [[nodiscard]] bool idle() const
    {
        return neutral() && now_.pressure == 0 && now_.distance == 0;
    }
    [[nodiscard]] const Frame& state() const { return now_; }

private:
    void frame()
    {
        // The invariant: a touch has exactly one tool, no frame has both, and
        // the barrel button only exists with a tool.
        require(!(now_.pen && now_.rubber), "both tools in one frame");
        if (now_.touch)
            require(now_.pen != now_.rubber, "a touch without exactly one tool");
        if (now_.button)
            require(now_.pen || now_.rubber, "a button without a tool");
        const bool tool = now_.pen || now_.rubber;
        const bool hadTool = last_.pen || last_.rubber;
        if (tool && !hadTool)
            trace_ += trace_.empty() ? "IN" : " IN";
        if (now_.touch && !last_.touch)
            trace_ += trace_.empty() ? "DOWN" : " DOWN";
        if (!now_.touch && last_.touch)
            trace_ += trace_.empty() ? "UP" : " UP";
        if (!tool && hadTool)
            trace_ += trace_.empty() ? "OUT" : " OUT";
        frames_.push_back(now_);
        last_ = now_;
    }

    Frame now_;
    Frame last_;
    std::vector<Frame> frames_;
    std::string trace_;
};

// A queue the way the runtime has it: fixed, with the neutral report first.
struct Rig final {
    Rig()
        : queue(std::make_shared<EventQueue>())
    {
        queue->setResetReport(stylusNeutralReport());
    }

    void send(const StylusSample& sample)
    {
        const auto report = encodeStylus(sample);
        require(report.has_value());
        require(!queue->enqueue(report->span()));
    }

    // What the guest reads until the queue is empty.
    Events drain()
    {
        Events events;
        protocol::InputEvent event {};
        while (queue->take(event))
            events.push_back(event);
        guest.apply(events);
        return events;
    }

    // Fills the queue with whole hover or contact reports, as many as fit.
    void fill(bool contact)
    {
        for (std::size_t index = 0; index < reportsThatFit; ++index) {
            const double x = static_cast<double>(index);
            send(contact ? contactAt(x, 5.0) : hoverAt(x, 5.0));
        }
    }

    std::shared_ptr<EventQueue> queue;
    Guest guest;
};

void aStylusQueueStartsWithTheNeutralReport()
{
    Rig rig;
    const auto first = rig.drain();
    const auto neutral = stylusNeutralReport();
    require(first.size() == neutral.size());
    for (std::size_t index = 0; index < first.size(); ++index) {
        require(first[index].type == neutral[index].type);
        require(first[index].code == neutral[index].code);
        require(first[index].value == neutral[index].value);
    }
    require(rig.guest.idle());
}

void theNeutralReportComesFirstAfterAReset()
{
    Rig rig;
    VirtioInputDevice device(DeviceKind::stylus, rig.queue);
    (void)rig.drain();
    rig.send(contactAt(100, 200));
    rig.send(contactAt(110, 210));
    // The guest, mid-stroke, resets the device before reading what is queued:
    // the queue forgets it and the first thing the guest reads is the neutral
    // report, then what the host sends after.
    rig.guest.apply(std::array<protocol::InputEvent, 3> {{
        {protocol::eventKey, protocol::buttonToolPen, 1},
        {protocol::eventKey, protocol::buttonTouch, 1},
        {protocol::eventSynchronize, protocol::synchronizeReport, 0},
    }});
    require(!rig.guest.neutral());
    device.reset();
    rig.send(hoverAt(300, 400));
    const auto after = rig.drain();
    const auto neutral = stylusNeutralReport();
    require(after.size() == neutral.size() + uml::input::virtio::stylusReportSize);
    for (std::size_t index = 0; index < neutral.size(); ++index) {
        require(after[index].type == neutral[index].type);
        require(after[index].code == neutral[index].code);
        require(after[index].value == neutral[index].value);
    }
    // After the neutral report the guest is idle; the hover brings the tool.
    require(rig.guest.frames().size() >= 2);
    const auto& idle = rig.guest.frames()[rig.guest.frames().size() - 2];
    require(!idle.pen && !idle.touch && idle.pressure == 0);
    require(rig.guest.state().pen && !rig.guest.state().touch);
}

void aResetBeforeAnyReportStillLeadsWithTheNeutralReport()
{
    Rig rig;
    VirtioInputDevice device(DeviceKind::stylus, rig.queue);
    device.reset();
    device.reset();
    const auto events = rig.drain();
    // Each reset forgets the queue, so the neutral report is there once.
    require(events.size() == stylusNeutralReport().size());
}

void theServiceQueuesTheNeutralReportForTheStylusOnly()
{
    InProcessInputService stylus(DeviceKind::stylus);
    protocol::InputEvent event {};
    Events events;
    while (stylus.events()->take(event))
        events.push_back(event);
    require(events.size() == stylusNeutralReport().size());
    require(events[0].code == protocol::buttonToolPen);
    require(events.back().type == protocol::eventSynchronize);
    stylus.stop();

    InProcessInputService touchscreen(DeviceKind::touchscreen);
    require(!touchscreen.events()->take(event));
    touchscreen.stop();
}

void aFullStylusStreamRoundTripsThroughTheQueue()
{
    Rig rig;
    (void)rig.drain();
    rig.send(hoverAt(10, 10, 0.4));
    rig.send(contactAt(10, 10, 0.25));
    rig.send(contactAt(20, 30, 0.75));
    rig.send(hoverAt(20, 30, 0.1));
    rig.send(outAt(20, 30));
    const auto events = rig.drain();
    require(events.size() == 5U * uml::input::virtio::stylusReportSize);
    require(rig.guest.trace() == "IN DOWN UP OUT");
    const auto& frames = rig.guest.frames();
    require(frames.size() == 6);  // the neutral report's frame, then five
    require(frames[1].distance == 400 && !frames[1].touch);
    require(frames[2].touch && frames[2].pressure == 1024 &&
            frames[2].distance == 0);
    require(frames[3].x == 20 && frames[3].y == 30 &&
            frames[3].pressure == 3071);
    require(!frames[4].touch && frames[4].pen && frames[4].distance == 100);
    require(!frames[5].pen && rig.guest.neutral());
}

// Overflow: a report the queue cannot hold is dropped whole, and the queue
// ends everything the guest holds in one frame before the next report it
// accepts, or when the guest has read it all.

void anOverflowAtTheDownReleasesTheHoverAndTheNextContactIsADown()
{
    Rig rig;
    (void)rig.drain();
    rig.fill(false);
    // The contact does not fit.
    rig.send(contactAt(900, 900));
    (void)rig.drain();
    require(rig.guest.trace() == "IN OUT");
    require(rig.guest.neutral());
    rig.send(contactAt(901, 901));
    (void)rig.drain();
    require(rig.guest.trace() == "IN OUT IN DOWN");
    require(rig.guest.state().touch && rig.guest.state().pen);
}

void anOverflowAtAMoveEndsTheStrokeAndTheNextReportStartsANewOne()
{
    Rig rig;
    (void)rig.drain();
    rig.fill(true);
    rig.send(contactAt(900, 900));
    rig.send(contactAt(901, 900));
    (void)rig.drain();
    // The guest saw the stroke begin, then it was ended in one frame, and
    // nothing stays down.
    require(rig.guest.trace() == "IN DOWN UP OUT");
    require(rig.guest.neutral());
    // The next report, with the queue empty, is a new stroke.
    rig.send(contactAt(902, 900));
    (void)rig.drain();
    require(rig.guest.trace() == "IN DOWN UP OUT IN DOWN");
}

void aReportThatFitsAfterAnOverflowIsPrecededByTheRelease()
{
    Rig rig;
    (void)rig.drain();
    rig.fill(true);
    rig.send(contactAt(900, 900));
    // The guest reads part of the queue, which makes room for a report.
    protocol::InputEvent event {};
    Events head;
    for (std::size_t index = 0; index < 5U * 11U; ++index) {
        require(rig.queue->take(event));
        head.push_back(event);
    }
    rig.guest.apply(head);
    rig.send(contactAt(902, 900));
    (void)rig.drain();
    // UP and OUT come from the release the queue adds ahead of the report, and
    // the report itself starts the next stroke.
    require(rig.guest.trace() == "IN DOWN UP OUT IN DOWN");
    require(rig.guest.state().touch);
}

void anOverflowAtTheFinalLiftIsReleasedWhenTheGuestHasReadEverything()
{
    Rig rig;
    (void)rig.drain();
    rig.fill(true);
    // The lift does not fit, and the person sends nothing more.
    rig.send(hoverAt(900, 900));
    const auto events = rig.drain();
    require(rig.guest.trace() == "IN DOWN UP OUT");
    require(rig.guest.neutral());
    // The release is one frame: every key up together, nothing else.
    const auto& frames = rig.guest.frames();
    // The neutral report's frame, the contacts, then the release.
    require(frames.size() == reportsThatFit + 2U);
    // The release is the pen, the touch and the report that ends them.
    require(events.size() == reportsThatFit * 11U + 3U);
    const auto& last = frames.back();
    require(!last.pen && !last.rubber && !last.touch && !last.button);
    // Drained, there is nothing more, and no second release.
    protocol::InputEvent event {};
    require(!rig.queue->take(event));
}

void theReleaseKeepsAnEraserAndAButtonInOneFrameToo()
{
    Rig rig;
    (void)rig.drain();
    auto eraser = contactAt(1, 1);
    eraser.eraser = true;
    eraser.button = true;
    rig.send(eraser);
    for (std::size_t index = 1; index < reportsThatFit; ++index)
        rig.send(eraser);
    auto lift = hoverAt(1, 1);
    lift.eraser = true;
    rig.send(lift);
    (void)rig.drain();
    require(rig.guest.trace() == "IN DOWN UP OUT");
    require(rig.guest.neutral());
    require(!rig.guest.state().button && !rig.guest.state().rubber);
}

void anEveryStreamOfRandomSamplesKeepsTheInvariantThroughOverflows()
{
    std::mt19937 random(0x5eed);
    const auto unit = [&] {
        return std::uniform_real_distribution<double>(0.0, 1.0)(random);
    };
    Rig rig;
    for (int round = 0; round < 40; ++round) {
        const int burst = static_cast<int>(random() % 700U);
        for (int index = 0; index < burst; ++index) {
            StylusSample next = outAt(unit() * 32767.0, unit() * 32767.0);
            next.altitude = unit() * pi / 2.0;
            const double angle = unit() * 2.0 * pi;
            next.azimuthX = std::cos(angle);
            next.azimuthY = std::sin(angle);
            next.force = unit();
            next.distance = unit();
            const auto kind = random() % 6U;
            next.inRange = kind != 0;
            next.contact = kind >= 3;
            // Some samples say contact only, as a producer's bug would.
            if (kind == 5)
                next.inRange = false;
            next.eraser = random() % 4U == 0;
            next.button = random() % 3U == 0;
            rig.send(next);
        }
        // Sometimes the guest drains everything, sometimes a part.
        protocol::InputEvent event {};
        Events read;
        const std::size_t limit = random() % 2U == 0 ?
            queueCapacity : random() % 3000U;
        while (read.size() < limit && rig.queue->take(event))
            read.push_back(event);
        // A reader reads whole frames, as the guest's does: finish this one.
        while (!read.empty() && read.back().type != protocol::eventSynchronize &&
               rig.queue->take(event))
            read.push_back(event);
        rig.guest.apply(read);
    }
    (void)rig.drain();
    // A final lift ends it all, as the host's does.
    rig.send(outAt(0, 0));
    (void)rig.drain();
    require(rig.guest.neutral());
}

} // namespace

int main(int argc, char** argv)
{
    static const std::array<uml::testing::NamedTest, 31> tests {{
        {"the-stylus-is-a-direct-tablet-with-signed-tilt-and-hover-ranges",
         theStylusIsADirectTabletWithSignedTiltAndHoverRanges},
        {"the-other-devices-have-no-stylus-and-only-the-touchscreen-is-direct",
         theOtherDevicesHaveNoStylusAndOnlyTheTouchscreenIsDirect},
        {"a-hover-report-is-eleven-events-in-order",
         aHoverReportIsElevenEventsInOrder},
        {"the-codes-on-the-wire-are-the-linux-codes",
         theCodesOnTheWireAreTheLinuxCodes},
        {"a-contact-report-carries-the-pressure-and-no-distance",
         aContactReportCarriesThePressureAndNoDistance},
        {"an-out-of-range-sample-reports-no-tool-touch-pressure-or-distance",
         anOutOfRangeSampleReportsNoToolTouchPressureOrDistance},
        {"the-eraser-is-the-rubber-tool-in-hover-and-in-contact",
         theEraserIsTheRubberToolInHoverAndInContact},
        {"a-contact-always-carries-exactly-one-tool",
         aContactAlwaysCarriesExactlyOneTool},
        {"the-button-is-reported-only-with-a-tool",
         theButtonIsReportedOnlyWithATool},
        {"a-sample-without-a-finite-position-is-dropped",
         aSampleWithoutAFinitePositionIsDropped},
        {"the-position-is-rounded-and-clamped-to-the-range",
         thePositionIsRoundedAndClampedToTheRange},
        {"a-contact-is-never-pressure-zero", aContactIsNeverPressureZero},
        {"an-unknown-force-is-the-middle-of-the-range",
         anUnknownForceIsTheMiddleOfTheRange},
        {"pressure-is-zero-while-hovering-and-out-of-range",
         pressureIsZeroWhileHoveringAndOutOfRange},
        {"the-hover-distance-is-scaled-clamped-and-zero-when-not-hovering",
         theHoverDistanceIsScaledClampedAndZeroWhenNotHovering},
        {"the-tilt-decodes-to-the-stylus-pose-in-android",
         theTiltDecodesToTheStylusesPoseInAndroid},
        {"the-tilt-of-the-spot-cases-is-the-designs-table",
         theTiltOfTheSpotCasesIsTheDesignsTable},
        {"an-upright-or-directionless-stylus-reports-tilt-zero",
         anUprightOrDirectionlessStylusReportsTiltZero},
        {"a-value-that-is-not-finite-is-its-neutral-value-and-nothing-else-changes",
         aValueThatIsNotFiniteIsItsNeutralValueAndNothingElseChanges},
        {"the-neutral-report-is-seven-events-with-every-key-up",
         theNeutralReportIsSevenEventsWithEveryKeyUp},
        {"a-stylus-queue-starts-with-the-neutral-report",
         aStylusQueueStartsWithTheNeutralReport},
        {"the-neutral-report-comes-first-after-a-reset",
         theNeutralReportComesFirstAfterAReset},
        {"a-reset-before-any-report-still-leads-with-the-neutral-report",
         aResetBeforeAnyReportStillLeadsWithTheNeutralReport},
        {"the-service-queues-the-neutral-report-for-the-stylus-only",
         theServiceQueuesTheNeutralReportForTheStylusOnly},
        {"a-full-stylus-stream-round-trips-through-the-queue",
         aFullStylusStreamRoundTripsThroughTheQueue},
        {"an-overflow-at-the-down-releases-the-hover-and-the-next-contact-is-a-down",
         anOverflowAtTheDownReleasesTheHoverAndTheNextContactIsADown},
        {"an-overflow-at-a-move-ends-the-stroke-and-the-next-report-starts-a-new-one",
         anOverflowAtAMoveEndsTheStrokeAndTheNextReportStartsANewOne},
        {"a-report-that-fits-after-an-overflow-is-preceded-by-the-release",
         aReportThatFitsAfterAnOverflowIsPrecededByTheRelease},
        {"an-overflow-at-the-final-lift-is-released-when-the-guest-has-read-everything",
         anOverflowAtTheFinalLiftIsReleasedWhenTheGuestHasReadEverything},
        {"the-release-keeps-an-eraser-and-a-button-in-one-frame-too",
         theReleaseKeepsAnEraserAndAButtonInOneFrameToo},
        {"every-stream-of-random-samples-keeps-the-invariant-through-overflows",
         anEveryStreamOfRandomSamplesKeepsTheInvariantThroughOverflows},
    }};
    if (argc > 1) {
        for (const auto& test : tests) {
            if (std::strcmp(test.name, argv[1]) == 0)
                return uml::testing::runNamedTests(
                    std::span<const uml::testing::NamedTest>(&test, 1));
        }
        std::fprintf(stderr, "no such case: %s\n", argv[1]);
        return EXIT_FAILURE;
    }
    return uml::testing::runNamedTests(tests);
}

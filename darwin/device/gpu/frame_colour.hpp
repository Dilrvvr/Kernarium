// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "capture_writer.hpp"
#include "display.hpp"

#include <cstdint>
#include <optional>

namespace uml::gpu {

/* What a display shows a frame as, from the description the guest gave it:
 *
 *   srgb       the frame has no description, or states sRGB SDR: shown exactly
 *              as it always was, which tags nothing;
 *   displayP3  it states Display P3 primaries with the sRGB transfer and no
 *              HDR metadata: the glass and the frame mirror are tagged, and a
 *              capture is a Display P3 file;
 *   other      anything else a guest can state (BT.2020, the YCC and theatre
 *              colorimetries, any HDR transfer): shown as an sRGB frame is,
 *              and refused by a capture, which never guesses.
 */
enum class FrameColour : std::uint8_t {
    srgb,
    displayP3,
    other,
};

/* The DRM_MODE_COLORIMETRY_* values of the Linux connector Colorspace
 * property (include/drm/drm_connector.h) the classification names: DCI_P3_RGB_D65
 * is P3 primaries with a D65 white, which the colour extension takes with the
 * sRGB transfer as Display P3. DCI_P3_RGB_THEATER (12) is the cinema white and
 * a gamma of 2.6, which no display here shows. */
inline constexpr std::uint32_t colorimetryDefault = 0;
inline constexpr std::uint32_t colorimetryDciP3RgbD65 = 11;

[[nodiscard]] constexpr FrameColour frameColour(
    const FrameDescription& description) noexcept
{
    if (description.hdr())
        return FrameColour::other;
    switch (description.colorimetry) {
    case colorimetryDefault:
        return FrameColour::srgb;
    case colorimetryDciP3RgbD65:
        return FrameColour::displayP3;
    default:
        return FrameColour::other;
    }
}

/* What a capture's file says the frame's codes mean; none for a frame the
 * capture does not write. */
[[nodiscard]] constexpr std::optional<CaptureEncoding> captureEncodingOf(
    FrameColour colour) noexcept
{
    switch (colour) {
    case FrameColour::srgb:
        return CaptureEncoding {};
    case FrameColour::displayP3:
        return CaptureEncoding {.primaries = CapturePrimaries::displayP3};
    case FrameColour::other:
        break;
    }
    return std::nullopt;
}

} // namespace uml::gpu

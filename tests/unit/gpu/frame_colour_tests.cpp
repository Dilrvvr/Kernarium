// SPDX-License-Identifier: GPL-2.0-or-later

/* What a display makes of a frame's description (frame_colour.hpp): a frame
 * with none, or one that states sRGB SDR, is the sRGB frame the display has
 * always shown; only Display P3 primaries with a D65 white, the sRGB transfer
 * and no HDR metadata is a Display P3 frame; every other description a guest
 * can state is `other`, which a capture refuses and the glass shows as it
 * shows an sRGB frame. The DRM values are those of the Linux connector
 * Colorspace property, not of the tests of the device. */

#include "frame_colour.hpp"
#include "require.hpp"

#include <cstdint>
#include <cstdio>

namespace {

using uml::gpu::CaptureEncoding;
using uml::gpu::CapturePrimaries;
using uml::gpu::CaptureTransfer;
using uml::gpu::FrameColour;
using uml::gpu::FrameDescription;
using uml::gpu::captureEncodingOf;
using uml::gpu::frameColour;
using uml::testing::require;

/* DRM_MODE_COLORIMETRY_* of include/drm/drm_connector.h in the kernel the
 * guests run, by number. */
constexpr std::uint32_t drmDefault = 0;
constexpr std::uint32_t drmBt709Ycc = 2;
constexpr std::uint32_t drmOpRgb = 7;
constexpr std::uint32_t drmBt2020Rgb = 9;
constexpr std::uint32_t drmBt2020Ycc = 10;
constexpr std::uint32_t drmDciP3RgbD65 = 11;
constexpr std::uint32_t drmDciP3RgbTheater = 12;
constexpr std::uint32_t drmBt601Ycc = 15;

constexpr std::uint8_t eotfSdr = 0;
constexpr std::uint8_t eotfHdrGamma = 1;
constexpr std::uint8_t eotfPq = 2;
constexpr std::uint8_t eotfHlg = 3;

FrameDescription described(
    std::uint32_t colorimetry, bool metadata = false, std::uint8_t eotf = 0)
{
    FrameDescription description;
    description.colorimetry = colorimetry;
    description.hasMetadata = metadata;
    description.eotf = eotf;
    return description;
}

void checkClassification()
{
    require(frameColour(FrameDescription {}) == FrameColour::srgb,
        "a frame with no description is sRGB");
    require(frameColour(described(drmDefault)) == FrameColour::srgb,
        "Default colorimetry is sRGB");
    require(frameColour(described(drmDefault, true, eotfSdr)) == FrameColour::srgb,
        "metadata with the SDR transfer describes an SDR frame");
    require(frameColour(described(drmDciP3RgbD65)) == FrameColour::displayP3,
        "DCI-P3 D65 colorimetry is Display P3");
    require(frameColour(described(drmDciP3RgbD65, true, eotfSdr)) == FrameColour::displayP3,
        "Display P3 with SDR metadata is still Display P3");

    /* Every colorimetry the connector can state but those two. */
    for (std::uint32_t colorimetry = 1; colorimetry <= 15; ++colorimetry) {
        if (colorimetry == drmDciP3RgbD65)
            continue;
        require(frameColour(described(colorimetry)) == FrameColour::other,
            "a colorimetry that is neither Default nor DCI-P3 D65 is other");
    }
    require(frameColour(described(drmDciP3RgbTheater)) == FrameColour::other,
        "the theatre DCI-P3 (value 12) is not Display P3");
    require(frameColour(described(drmBt2020Rgb)) == FrameColour::other, "BT.2020 RGB is other");
    require(frameColour(described(drmBt2020Ycc)) == FrameColour::other, "BT.2020 YCC is other");
    require(frameColour(described(drmBt709Ycc)) == FrameColour::other, "BT.709 YCC is other");
    require(frameColour(described(drmOpRgb)) == FrameColour::other, "opRGB is other");
    require(frameColour(described(drmBt601Ycc)) == FrameColour::other, "BT.601 YCC is other");

    /* An HDR transfer makes the frame HDR whatever its primaries. */
    for (const std::uint8_t eotf : {eotfHdrGamma, eotfPq, eotfHlg}) {
        require(frameColour(described(drmDefault, true, eotf)) == FrameColour::other,
            "an HDR transfer on sRGB colorimetry is other");
        require(frameColour(described(drmDciP3RgbD65, true, eotf)) == FrameColour::other,
            "an HDR transfer on Display P3 colorimetry is other");
        require(frameColour(described(drmBt2020Rgb, true, eotf)) == FrameColour::other,
            "BT.2020 with an HDR transfer is other");
    }
    /* An HDR EOTF without metadata is not stated, so it is not HDR. */
    require(frameColour(described(drmDciP3RgbD65, false, eotfPq)) == FrameColour::displayP3,
        "an EOTF without the metadata flag is no metadata");
}

void checkEncodings()
{
    const auto srgb = captureEncodingOf(FrameColour::srgb);
    require(srgb.has_value() && *srgb == CaptureEncoding {},
        "an sRGB frame is captured as 8-bit sRGB");
    const auto p3 = captureEncodingOf(FrameColour::displayP3);
    require(p3.has_value() && p3->primaries == CapturePrimaries::displayP3 &&
                p3->transfer == CaptureTransfer::srgb && p3->bitDepth == 8,
        "a Display P3 frame is captured as 8-bit Display P3 with the sRGB transfer");
    require(!captureEncodingOf(FrameColour::other).has_value(),
        "a frame of any other description has no encoding a capture writes");
}

} // namespace

int main()
{
    checkClassification();
    checkEncodings();
    std::puts("frame colour: ok");
    return 0;
}

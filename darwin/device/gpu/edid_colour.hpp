// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "colour_capability.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace uml::gpu::edid_colour {

inline constexpr std::size_t blockSize = 128;

/* What build() made of a capability, for the device to say. */
enum class Outcome : std::uint8_t {
    /* The capability is off: today's EDID, the base block alone. */
    plain,
    /* The base block with Display P3 primaries and a CTA-861 extension. */
    wide,
    /* The wide EDID with BT.2020 and ICtCp colorimetry and the HDR static
     * metadata block. */
    hdr,
    /* The capability is on but the driver did not negotiate the colour
     * extension: today's EDID. */
    notNegotiated,
    /* HDR with a luminance code under minimumHdrLuminanceCode, which only a
     * test may ask for: today's EDID. */
    refusedHeadroom,
};

struct Result {
    Outcome outcome {Outcome::plain};
    /* The base block, or the base block and one extension block. */
    std::vector<std::uint8_t> bytes;
};

/* The EDID a driver gets of a display with `capability`, built on `base`, the
 * base block the device always states. The colour blocks go to a driver that
 * negotiated the colour extension only; every other driver, and a capability
 * that is off, gets `base` as it is. An HDR capability needs a luminance code
 * of at least minimumHdrLuminanceCode unless `allowLowHeadroom` (a test
 * fixture) lets a lower one through. */
[[nodiscard]] Result build(
    std::span<const std::uint8_t, blockSize> base,
    const ColourCapability& capability,
    bool negotiated,
    bool allowLowHeadroom);

/* The pieces build() makes of, for a test to check against bytes it works out
 * by hand. */
struct Chromaticity {
    double x;
    double y;
};
struct Primaries {
    Chromaticity red;
    Chromaticity green;
    Chromaticity blue;
    Chromaticity white;
};
inline constexpr Primaries srgbPrimaries {
    {0.640, 0.330}, {0.300, 0.600}, {0.150, 0.060}, {0.3127, 0.3290}};
inline constexpr Primaries displayP3Primaries {
    {0.680, 0.320}, {0.265, 0.690}, {0.150, 0.060}, {0.3127, 0.3290}};

/* Bytes 25 to 34 of a base block: each coordinate is a 10-bit fraction of
 * 1024, the two low bits of red and green in byte 25, of blue and white in
 * byte 26, and the eight high bits of each in the eight bytes after. */
[[nodiscard]] std::array<std::uint8_t, 10> encodeChromaticity(
    const Primaries& primaries) noexcept;

/* The CTA-861 Colorimetry Data Block (extended tag 5): the first flag byte
 * has BT.2020 RGB, YCC and cYCC, the second ST 2113 RGB (Display P3) and
 * ICtCp. */
inline constexpr std::uint8_t colorimetryBt2020Rgb = 0x80;
inline constexpr std::uint8_t colorimetryBt2020Ycc = 0x40;
inline constexpr std::uint8_t colorimetryBt2020Cycc = 0x20;
inline constexpr std::uint8_t colorimetrySt2113Rgb = 0x80;
inline constexpr std::uint8_t colorimetryIctcp = 0x40;

/* The HDR Static Metadata Data Block (extended tag 6): EOTF flags, then the
 * type 1 descriptor, then the desired content maximum and maximum
 * frame-average luminance codes and the minimum luminance code. */
inline constexpr std::uint8_t eotfSdr = 0x01;
inline constexpr std::uint8_t eotfPq = 0x04;
inline constexpr std::uint8_t eotfHlg = 0x08;
/* The minimum luminance code of every HDR block: 50 * 2^(CV/32) * (64/255)^2
 * / 100 cd/m2. */
inline constexpr std::uint8_t hdrMinimumLuminanceCode = 64;

[[nodiscard]] std::uint8_t eotfFlagsOf(HdrTransfer transfer) noexcept;

/* The DRM_MODE_COLORIMETRY_* values and the HDR EOTFs of a frame description
 * (virtio_gpu_uml.h): Default, and the values the colorimetry block lists
 * (BT.2020 RGB and YCC; not cYCC). */
inline constexpr std::uint32_t drmColorimetryDefault = 0;
inline constexpr std::uint32_t drmColorimetryBt2020Rgb = 9;
inline constexpr std::uint32_t drmColorimetryBt2020Ycc = 10;
inline constexpr std::uint32_t drmColorimetryDciP3RgbD65 = 11;
inline constexpr std::uint8_t drmEotfSdr = 0;
inline constexpr std::uint8_t drmEotfPq = 2;
inline constexpr std::uint8_t drmEotfHlg = 3;

/* Whether the EDID that `build` makes of `capability` for a driver that
 * negotiated the colour extension lists what a frame description states: the
 * colorimetry among the ones its colorimetry block names (Default always;
 * Display P3 with a wide capability; BT.2020 RGB and YCC and Display P3 with
 * an HDR one),
 * and the EOTF among the ones its HDR static metadata block names (SDR
 * always; PQ or HLG as the capability's transfer lists them). A driver that
 * describes a frame by what the display did not offer is refused
 * (`VirtioGpuDevice::scanoutDescription`), so that no description reaches the
 * glass or a capture that the display did not advertise. */
[[nodiscard]] constexpr bool advertisesDescription(
    const ColourCapability& capability,
    bool allowLowHeadroom,
    std::uint32_t colorimetry,
    std::uint8_t eotf) noexcept
{
    /* An HDR capability whose headroom the product refuses has no colour
     * blocks at all (`build`), the wide ones included. */
    const bool hdr = capability.hdr &&
        (capability.luminanceCode >= minimumHdrLuminanceCode || allowLowHeadroom);
    const bool wide = hdr || (capability.wide && !capability.hdr);
    switch (colorimetry) {
    case drmColorimetryDefault:
        break;
    case drmColorimetryDciP3RgbD65:
        if (!wide)
            return false;
        break;
    case drmColorimetryBt2020Rgb:
    case drmColorimetryBt2020Ycc:
        if (!hdr)
            return false;
        break;
    default:
        return false;
    }
    switch (eotf) {
    case drmEotfSdr:
        return true;
    case drmEotfPq:
        return hdr && capability.transfer != HdrTransfer::hlg;
    case drmEotfHlg:
        return hdr && capability.transfer != HdrTransfer::pq;
    default:
        return false;
    }
}

} // namespace uml::gpu::edid_colour

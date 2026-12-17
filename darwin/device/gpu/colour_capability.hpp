// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace uml::gpu {

/* Which HDR transfer functions a display with an HDR mode states: the EOTF
 * flags of the EDID's HDR static metadata block. */
enum class HdrTransfer : std::uint8_t {
    pq,
    hlg,
    both,
};

/* The HDR static metadata block states a luminance as a code of one byte,
 * 50 * 2^(code/32) cd/m2. A display shows HDR only with a code of at least
 * 84, about 308 cd/m2 or 1.52 times an SDR white of 203 cd/m2: below that
 * there is no headroom to show a highlight in. */
inline constexpr std::uint8_t minimumHdrLuminanceCode = 84;

/* What the display tells its guest it can show, as the EDID states it: the
 * host-internal colour capability {W, E, CV, T} of the display's colour
 * extension. All of it is off by default, which is the sRGB display the guest
 * has always seen.
 *
 *   wide           W: Display P3 primaries and its colorimetry;
 *   hdr            E: also BT.2020 and ICtCp colorimetry and the HDR static
 *                  metadata block; it implies `wide`;
 *   luminanceCode  CV: the block's desired maximum luminance, which the
 *                  caller computes from its headroom H (the ratio of the
 *                  display's peak to an SDR white of 203 cd/m2) with
 *                  luminanceCodeForHeadroom;
 *   transfer       T: the transfer functions the block lists. */
struct ColourCapability {
    bool wide {};
    bool hdr {};
    std::uint8_t luminanceCode {};
    HdrTransfer transfer {HdrTransfer::both};

    [[nodiscard]] bool operator==(const ColourCapability&) const = default;
};

/* What only a test launcher sets next to the capability: the 10-bit scanout
 * formats on offer (the product does not offer them), and a pass for an HDR
 * capability whose headroom the product would refuse. */
struct ColourTestOptions {
    bool offerScanout10Bit {};
    bool allowLowHeadroom {};

    [[nodiscard]] bool operator==(const ColourTestOptions&) const = default;
};

struct DisplayColourOptions {
    ColourCapability capability;
    ColourTestOptions test;
    /* A run of the product that states W, the application's wide-colour
     * switch (InProcessGpuOptions::wideColour): the capability is the Display
     * P3 gamut and the 10-bit scanout formats are on offer, which together
     * give the guest wide colour at ten bits. A run that does not state it has
     * the display it has always had. */
    bool wideRun{};

    [[nodiscard]] bool operator==(const DisplayColourOptions&) const = default;
};

/* The options of a run that states W: the Display P3 gamut, and the 10-bit
 * formats the wide display needs to be free of banding. Nothing else is
 * stated: no HDR, no test option. */
[[nodiscard]] constexpr DisplayColourOptions wideRunColourOptions() noexcept {
    return {.capability = {.wide = true}, .test = {}, .wideRun = true};
}

/* Whether a run that asks for wide colour is granted it, decided once before
 * the guest boots: the host is an iPhone or an iPad (never the iOS Simulator,
 * whose display is drawn by software, nor an iPad app on a Mac or a Vision
 * Pro, which paces no wide screen) and the screen of the boot view's own
 * window scene has a Display P3 gamut (NativeDisplay::grantedWideColour). */
[[nodiscard]] constexpr bool wideColourGranted(
    bool simulator, bool macOrVision, bool screenShowsDisplayP3) noexcept
{
    return !simulator && !macOrVision && screenShowsDisplayP3;
}

/* The luminance code of a display whose peak is `headroom` times an SDR
 * white of 203 cd/m2: floor(32 * log2(headroom * 203 / 50)), within one byte.
 * A headroom that is not positive has the code 0. */
[[nodiscard]] inline std::uint8_t luminanceCodeForHeadroom(double headroom) noexcept
{
    if (!(headroom > 0.0))
        return 0;
    const double code = std::floor(32.0 * std::log2(headroom * 203.0 / 50.0));
    return static_cast<std::uint8_t>(std::clamp(code, 0.0, 255.0));
}

/* What a luminance code states, in cd/m2 (CTA-861-H, 7.5.13). */
[[nodiscard]] inline double luminanceOfCode(std::uint8_t code) noexcept
{
    return 50.0 * std::exp2(static_cast<double>(code) / 32.0);
}

} // namespace uml::gpu

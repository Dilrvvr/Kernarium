// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "colour_capability.hpp"

#include <optional>
#include <string_view>

namespace uml::gpu {

/* The display colour a test launcher states with `--display-colour=`: what the
 * display tells its guest it can show (colour_capability.hpp). Only the test
 * launcher that names it links this; no product accepts the option, so every
 * product display is the sRGB one the guest has always seen.
 *
 *   srgb                  no capability, which is also the default;
 *   p3                    a Display P3 display (W);
 *   p3-hdr:<CV>:<T>       an HDR display (E) whose desired maximum luminance
 *                         code is CV (0 to 255) and whose EDID lists the
 *                         transfer T: pq, hlg or both;
 *   low-headroom          p3-hdr with CV 83, the largest code under the
 *                         headroom HDR needs, which the product's EDID builder
 *                         refuses and this fixture asks it to state anyway.
 *
 * Returns nothing for any other text. */
[[nodiscard]] std::optional<DisplayColourOptions> parseDisplayColour(
    std::string_view text) noexcept;

} // namespace uml::gpu

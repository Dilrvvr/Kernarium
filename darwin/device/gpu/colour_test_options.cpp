// SPDX-License-Identifier: GPL-2.0-or-later

#include "colour_test_options.hpp"

#include <charconv>
#include <cstdint>

namespace uml::gpu {

std::optional<DisplayColourOptions> parseDisplayColour(
    std::string_view text) noexcept
{
    DisplayColourOptions options;
    if (text == "srgb")
        return options;
    if (text == "p3") {
        options.capability.wide = true;
        return options;
    }
    if (text == "low-headroom") {
        options.capability = {
            .wide = true,
            .hdr = true,
            .luminanceCode = 83,
            .transfer = HdrTransfer::both};
        options.test.allowLowHeadroom = true;
        return options;
    }
    constexpr std::string_view hdrPrefix = "p3-hdr:";
    if (!text.starts_with(hdrPrefix))
        return std::nullopt;
    text.remove_prefix(hdrPrefix.size());
    const auto colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0)
        return std::nullopt;
    const auto code = text.substr(0, colon);
    const auto transfer = text.substr(colon + 1);
    unsigned value = 0;
    const auto [end, error] =
        std::from_chars(code.data(), code.data() + code.size(), value);
    if (error != std::errc {} || end != code.data() + code.size() ||
        value > 255) {
        return std::nullopt;
    }
    options.capability.wide = true;
    options.capability.hdr = true;
    options.capability.luminanceCode = static_cast<std::uint8_t>(value);
    if (transfer == "pq")
        options.capability.transfer = HdrTransfer::pq;
    else if (transfer == "hlg")
        options.capability.transfer = HdrTransfer::hlg;
    else if (transfer == "both")
        options.capability.transfer = HdrTransfer::both;
    else
        return std::nullopt;
    return options;
}

} // namespace uml::gpu

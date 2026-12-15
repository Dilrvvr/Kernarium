// SPDX-License-Identifier: GPL-2.0-or-later

// The capability sets of a host that cannot render to the 10-bit and
// half-float formats, as the test launcher serves them to a guest
// (withheld_render_caps_test.hpp). The contract under test: exactly the two
// formats' render bits are gone, from the Virgl and the Virgl2 set, and the
// renderer this test links serves its sets through the hook that removes them.

#include "host_gl_test_support.hpp"
#include "protocol.hpp"
#include "virgl_renderer.hpp"
#include "withheld_render_caps_test.hpp"

#include <virgl_hw.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <vector>

namespace {

using uml::gpu::testing::skipWithoutRenderer;

int failureCount = 0;

void check(bool condition, const char* description)
{
    if (condition)
        return;
    std::fprintf(stderr, "Withheld render caps: %s\n", description);
    ++failureCount;
}

constexpr std::array<std::uint32_t, 2> wideFormats {
    VIRGL_FORMAT_R10G10B10A2_UNORM, VIRGL_FORMAT_R16G16B16A16_FLOAT};

[[nodiscard]] bool bit(
    const std::vector<std::uint8_t>& capset,
    std::size_t maskOffset,
    std::uint32_t format)
{
    virgl_supported_format_mask mask {};
    std::memcpy(&mask, capset.data() + maskOffset, sizeof(mask));
    return ((mask.bitmask[format / 32U] >> (format % 32U)) & 1U) != 0U;
}

// The two bits and no others: every other byte of a set full of ones stays.
void clearsTheTwoRenderBitsAlone()
{
    std::vector<std::uint8_t> capset(sizeof(virgl_caps_v2), 0xffU);
    auto expected = capset;
    for (const auto format : wideFormats) {
        const std::size_t word =
            offsetof(virgl_caps_v1, render) + format / 32U * sizeof(std::uint32_t);
        std::uint32_t value = 0;
        std::memcpy(&value, expected.data() + word, sizeof(value));
        value &= ~(1U << (format % 32U));
        std::memcpy(expected.data() + word, &value, sizeof(value));
    }
    uml::gpu::testing::withholdWideRenderCaps(capset);
    check(capset == expected, "other bits than the two render bits changed");

    std::vector<std::uint8_t> shortSet(offsetof(virgl_caps_v1, render) + 4U, 0xffU);
    const auto untouched = shortSet;
    uml::gpu::testing::withholdWideRenderCaps(shortSet);
    check(shortSet == untouched, "a set without a whole render mask changed");
}

} // namespace

int main()
{
    clearsTheTwoRenderBitsAlone();

    // Each Virgl set as the renderer serves it, and as the library fills it.
    std::array<std::vector<std::uint8_t>, 2> served;
    std::array<std::vector<std::uint8_t>, 2> filled;
    const std::array<std::uint32_t, 2> sets {
        uml::gpu::protocol::virglCapsetId, uml::gpu::protocol::virgl2CapsetId};
    try {
        uml::gpu::VirglRenderer renderer;
        for (std::size_t index = 0; index < sets.size(); ++index) {
            const auto capset = renderer.capset(sets[index]);
            served[index] = capset.data;
            filled[index].resize(capset.data.size());
            virgl_renderer_fill_caps(
                sets[index], capset.maximumVersion, filled[index].data());
        }
    } catch (const std::exception& error) {
        if (failureCount != 0)
            return 1;
        return skipWithoutRenderer(error);
    }

    constexpr std::size_t render = offsetof(virgl_caps_v1, render);
    constexpr std::size_t sampler = offsetof(virgl_caps_v1, sampler);
    for (std::size_t index = 0; index < sets.size(); ++index) {
        check(served[index].size() >= sizeof(virgl_caps_v1),
            "a capability set is too short to hold its masks");
        if (failureCount != 0)
            return 1;
        for (const auto format : wideFormats) {
            // The control: this host does render to the format.
            check(bit(filled[index], render, format),
                "the host's own set does not list a wide format as renderable");
            check(!bit(served[index], render, format),
                "the served set still lists a wide format as renderable");
            check(bit(served[index], sampler, format),
                "the served set lost a wide format's sampler bit");
        }
        check(bit(served[index], render, VIRGL_FORMAT_R8G8B8A8_UNORM),
            "the served set lost the 8-bit render format");
        auto expected = filled[index];
        uml::gpu::testing::withholdWideRenderCaps(expected);
        check(served[index] == expected,
            "the served set differs from the host's own beyond the two bits");
    }

    if (failureCount != 0)
        return 1;
    std::fputs("Withheld render caps: ok\n", stderr);
    return 0;
}

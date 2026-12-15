// SPDX-License-Identifier: GPL-2.0-or-later

#include "withheld_render_caps_test.hpp"

extern "C" {
#include <virgl_hw.h>
#include <virglrenderer.h>
}

#include <array>
#include <cstddef>
#include <cstring>

namespace uml::gpu::testing {

void withholdWideRenderCaps(std::span<std::uint8_t> capset) noexcept
{
    // Both Virgl capability sets begin with virgl_caps_v1.
    constexpr std::size_t offset = offsetof(virgl_caps_v1, render);
    virgl_supported_format_mask render {};
    if (capset.size() < offset + sizeof(render))
        return;
    std::memcpy(&render, capset.data() + offset, sizeof(render));
    for (const std::uint32_t format : std::array<std::uint32_t, 2> {
             VIRGL_FORMAT_R10G10B10A2_UNORM, VIRGL_FORMAT_R16G16B16A16_FLOAT}) {
        render.bitmask[format / 32U] &= ~(1U << (format % 32U));
    }
    std::memcpy(capset.data() + offset, &render, sizeof(render));
}

} // namespace uml::gpu::testing

extern "C" void uml_testing_virgl_renderer_fill_caps(
    std::uint32_t set,
    std::uint32_t version,
    void* caps)
{
    // The Virtio-GPU identifiers of the Virgl and Virgl2 sets.
    constexpr std::uint32_t virglSet = 1;
    constexpr std::uint32_t virgl2Set = 2;

    virgl_renderer_fill_caps(set, version, caps);
    if (set != virglSet && set != virgl2Set)
        return;
    std::uint32_t maximumVersion = 0;
    std::uint32_t maximumSize = 0;
    virgl_renderer_get_cap_set(set, &maximumVersion, &maximumSize);
    uml::gpu::testing::withholdWideRenderCaps(
        {static_cast<std::uint8_t*>(caps), maximumSize});
}

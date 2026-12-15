// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Test support: a host that cannot render to the 10-bit and half-float
// formats. uml_gpu_renderer_withheld_caps_test is the renderer with its Virgl
// capability query going through the hook below, and only the test launcher
// and the unit test link it.

#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::gpu::testing {

// Clears the render bits of RGBA 10:10:10:2 and RGBA half float in a Virgl or
// Virgl2 capability set. Everything else, their sampler bits included, stays
// as it is; a set too short to hold the render mask is left alone.
void withholdWideRenderCaps(std::span<std::uint8_t> capset) noexcept;

} // namespace uml::gpu::testing

// Stands for virgl_renderer_fill_caps in that renderer.
extern "C" void uml_testing_virgl_renderer_fill_caps(
    std::uint32_t set,
    std::uint32_t version,
    void* caps);

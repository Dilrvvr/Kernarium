// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "host_gl_test_support.hpp"
#include "host_gpu_memory.hpp"
#include "require.hpp"
#include "virgl_renderer.hpp"

#include <sys/uio.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <vector>

/* Setup shared by the tests that give the renderer a device memory budget.
 *
 * Such a test sets the budget to what the process holds plus a room that its
 * guest then fills. The host GPU driver can charge the process for work of its
 * own before the guest has asked for anything: on some hosts a renderer's
 * first submission adds hundreds of MiB to the graphics ledger (the usage the
 * pool counts), ramping in about 15 ms, and the ledger gives them back when
 * the renderer is gone and about a second after the last submission. A budget
 * measured from the idle process then starts below the usage and refuses
 * everything. warmedUsage() measures from a renderer that has submitted, and
 * warmRenderer() puts the renderer under test in the same state before its
 * guest asks for anything; nothing may pause between warmRenderer() and the
 * guest's first work, or the charge can be gone again when it starts. */
namespace uml::gpu::testing::budget {

inline constexpr std::uint64_t mebibyte = 1024ULL * 1024ULL;

/* The larger of Metal's allocation and the graphics footprint: the baseline
 * and the peak a test samples. With nothing imported it is a lower bound of
 * the pool's own usage, which also counts resident heaps and what is reserved,
 * not equal to it. */
[[nodiscard]] inline std::uint64_t used() noexcept
{
    return std::max(uml::platform::hostGpuAllocatedBytes(),
        uml::platform::hostGraphicsFootprintBytes());
}

namespace detail {

inline std::uint64_t warmUp(
    uml::gpu::VirglRenderer& renderer, std::uint32_t side)
{
    constexpr std::uint32_t resourceId = 0x40000000;
    ::uml::testing::require(
        renderer.createResource3d(uml::gpu::VirglRenderer::Resource3d {
            .resourceId = resourceId,
            .target = pipeTexture2d,
            .format = virglFormatR8g8b8a8Unorm,
            .bind = virglBindRenderTarget | virglBindSamplerView,
            .width = side,
            .height = side,
            .depth = 1,
            .arraySize = 1,
            .lastLevel = 0,
        }) == 0,
        "the warm-up texture could not be created");
    std::vector<std::uint8_t> storage(static_cast<std::size_t>(side) * side *
        4U);
    // The renderer keeps this array, not a copy of it.
    std::array<iovec, 1> vectors {
        iovec {.iov_base = storage.data(), .iov_len = storage.size()}};
    ::uml::testing::require(renderer.attachBacking(resourceId, vectors) == 0,
        "the warm-up texture's guest storage could not be attached");
    const uml::gpu::VirglRenderer::Box box {
        .width = side,
        .height = side,
        .depth = 1,
    };
    ::uml::testing::require(
        renderer.transferResource(true, resourceId, 0, 0, side * 4U, 0, box,
            0) == 0 &&
            renderer.transferResource(false, resourceId, 0, 0, side * 4U, 0,
                box, 0) == 0,
        "the warm-up transfer was refused");
    const std::uint64_t held = used();
    renderer.detachBacking(resourceId);
    renderer.unrefResource(resourceId);
    return held;
}

} // namespace detail

/* Takes `renderer` through one transfer of a `side` square texture, to the
 * host and back, so that its first submission has completed and the driver has
 * charged the process; the texture is released. Returns what the process held
 * while the texture was stored. The renderer's own context makes it, with a
 * resource id the tests do not use. A failure of the warm-up itself, an
 * allocation included, aborts: only a renderer that will not start may skip a
 * test, and a caller's catch for that must not see this. */
inline std::uint64_t warmRenderer(
    uml::gpu::VirglRenderer& renderer, std::uint32_t side = 1024)
{
    try {
        return detail::warmUp(renderer, side);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "the warm-up failed: %s\n", error.what());
        std::abort();
    }
}

/* What the process holds once the host GPU driver has been used: the usage a
 * test's room is added to. It runs an unbudgeted renderer through
 * warmRenderer() and takes the usage while that renderer is alive, since the
 * driver's charge goes with the renderer; the larger of that and what is held
 * once the renderer is gone is the base. Throws what a renderer that will not
 * start throws, for the test to skip with, and nothing else. */
[[nodiscard]] inline std::uint64_t warmedUsage(std::uint32_t side = 1024)
{
    std::uint64_t warm = 0;
    {
        uml::gpu::VirglRenderer::setDeviceMemoryLimit(0);
        const auto renderer = std::make_unique<uml::gpu::VirglRenderer>();
        warm = warmRenderer(*renderer, side);
    }
    return std::max(used(), warm);
}

} // namespace uml::gpu::testing::budget

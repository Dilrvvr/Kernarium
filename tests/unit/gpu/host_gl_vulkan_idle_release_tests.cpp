// SPDX-License-Identifier: GPL-2.0-or-later

// A Vulkan device keeps the command storage it recorded into for reuse, and
// gives back what it has not used for a second only when it records again. A
// Venus guest that stops drawing would therefore keep tens of MiB for as long
// as its device lives. The renderer releases it: when a Venus context has been
// quiet for two idle intervals, and in the reclaim that critical memory
// pressure and a refused reservation run. Nothing is released while the context
// is active, or while the request gate holds the host's GPU.
//
// The process's Vulkan devices share one list of caches, so a device this test
// makes itself stands for the guest's: what its submissions leave behind is
// what a release finds. The release call is also the observer: it returns how
// many bytes it gave back, which is zero once the renderer has taken them.

/* The renderer's Vulkan release is one of its unstable calls. */
#define VIRGL_RENDERER_UNSTABLE_APIS
#include "gpu_cache_reclaim.hpp"
#include "host_gl_test_support.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "virgl_renderer.hpp"
#include "vulkan_draw_test.hpp"

#include <virglrenderer.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <thread>

namespace {

using namespace std::chrono_literals;
using uml::gpu::testing::skipWithoutRenderer;
using uml::testing::require;
using uml::gpu::test::DrawContext;
using uml::gpu::test::SubmitStormConfig;

constexpr std::uint32_t venusContext = 11;
/* Longer than the second the driver waits before it gives storage up. */
constexpr auto settle = 1200ms;
/* The idle interval is the production default, a second: the two the release
 * waits and the slack a loaded host needs. */
constexpr auto idleLimit = 8s;
/* A reclaim that has nothing to wait for takes less than this; one that waits
 * for a footprint which has already fallen takes ten milliseconds, unless
 * something else leaves the footprint meanwhile. */
constexpr auto unwaitedReclaim = 8ms;

/* Submits enough work to leave command storage cached on the device. */
void record(DrawContext &device)
{
    SubmitStormConfig config;
    config.submissions = 64;
    config.outstanding = 16;
    const auto result = device.submit_storm(config);
    require(result.values.size() == config.submissions,
        "the submissions did not finish");
    for (std::uint32_t index = 0; index < config.submissions; ++index) {
        require(result.values[index] == index + 1u,
            "a submission did not reach the GPU");
    }
}

[[nodiscard]] double mib(std::uint64_t bytes) noexcept
{
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

/* The service thread's loop: wait until something is due, then trim. Stops
 * once nothing is waiting. */
void serveUntilQuiet(uml::gpu::VirglRenderer &renderer)
{
    const auto deadline = std::chrono::steady_clock::now() + idleLimit;
    while (const auto delay = renderer.nextIdleTrimDelay()) {
        require(std::chrono::steady_clock::now() < deadline,
            "the idle trim never ran out of things to do");
        std::this_thread::sleep_for(*delay + 1ms);
        renderer.trimIdleContexts();
    }
}

} // namespace

int main()
{
    // The interval is the production default, whatever the environment says.
    setenv("UML_GPU_IDLE_TRIM_MS", "1000", 1);
    // A budget makes the pool whose reclaim hook the runtime calls.
    uml::gpu::VirglRenderer::setDeviceMemoryLimit(4ULL << 30);
    std::unique_ptr<uml::gpu::VirglRenderer> renderer;
    try {
        renderer = std::make_unique<uml::gpu::VirglRenderer>();
    } catch (const std::exception &error) {
        return skipWithoutRenderer(error);
    }
    renderer->resetFenceState();
    require(renderer->createContext(venusContext,
                uml::gpu::protocol::venusCapsetId, "vulkan-idle") == 0,
        "a Venus context could not be created");

    DrawContext device;
    std::uint64_t cookie = 0;
    /* A frame's end as the guest reports it: a fence on the context, which
     * the service thread polls until it retires. */
    const auto present = [&] {
        require(renderer->createContextFence(venusContext, 0, ++cookie) == 0,
            "a fence could not be created on the Venus context");
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (renderer->contextFenceStatus(venusContext, 0, cookie) != 0) {
            require(std::chrono::steady_clock::now() < deadline,
                "a fence on the Venus context never retired");
            require(renderer->pollContextFences(venusContext) == 0,
                "the Venus context's fences could not be polled");
            std::this_thread::sleep_for(1ms);
        }
    };

    // There is something to release, or nothing below means anything.
    record(device);
    std::this_thread::sleep_for(settle);
    const std::uint64_t kept = virgl_renderer_release_cached_vulkan_memory();
    require(kept > 0, "the device kept no command storage to release");

    // A context that keeps presenting is left alone, though storage a
    // second old is waiting.
    record(device);
    const auto drawingUntil = std::chrono::steady_clock::now() + 3500ms;
    while (std::chrono::steady_clock::now() < drawingUntil) {
        present();
        renderer->trimIdleContexts();
        std::this_thread::sleep_for(50ms);
    }
    const std::uint64_t untouched =
        virgl_renderer_release_cached_vulkan_memory();
    require(untouched > 0,
        "storage was released while the context was still presenting");

    // Quiet: the renderer releases it, and nothing is left for anyone else.
    record(device);
    present();
    serveUntilQuiet(*renderer);
    // The observer too gives back only what is a second old.
    std::this_thread::sleep_for(settle);
    const std::uint64_t leftAfterIdle =
        virgl_renderer_release_cached_vulkan_memory();
    std::fprintf(stderr,
        "Vulkan command storage: %.1f MiB cached after 64 submissions; "
        "%.1f MiB left once the context went quiet\n",
        mib(kept), mib(leftAfterIdle));
    require(leftAfterIdle == 0,
        "a quiet Vulkan context's command storage is still cached after the "
        "idle trim");

    // The device records again after it: nothing is lost but the storage.
    record(device);
    present();
    std::this_thread::sleep_for(settle);

    // Held: the runtime's reclaim leaves the host's GPU alone.
    uml::gpu::VirglRenderer::setBackgroundHeld(true);
    require(uml::gpu::VirglRenderer::reclaimCachedMemory() == 0,
        "a reclaim ran while the request gate held the GPU");
    uml::gpu::VirglRenderer::setBackgroundHeld(false);

    // Critical pressure and a refused reservation run the same reclaim, the
    // first through the pointer the renderer publishes. The GL side's caches
    // are emptied first, so that what a later reclaim reports is the Vulkan
    // side's.
    const auto reclaim = uml::platform::publishedGpuCacheReclaimer();
    require(reclaim != nullptr, "the renderer published no reclaim");
    const auto emptiedBy = std::chrono::steady_clock::now() + idleLimit;
    while (reclaim() != 0) {
        require(std::chrono::steady_clock::now() < emptiedBy,
            "the reclaim never ran out of things to free");
    }

    // It frees the Vulkan side and says so, and does not then wait for the
    // footprint: command storage has left it by the time it is released. The
    // median of several tries is what a loaded host, or a wait that another
    // fall of the footprint cut short, does not move.
    std::array<std::chrono::steady_clock::duration, 5> took {};
    for (auto &time : took) {
        record(device);
        std::this_thread::sleep_for(settle);
        const auto start = std::chrono::steady_clock::now();
        const std::uint64_t reclaimed = reclaim();
        time = std::chrono::steady_clock::now() - start;
        require(reclaimed > 0, "the reclaim reports that it freed nothing");
        require(virgl_renderer_release_cached_vulkan_memory() == 0,
            "the reclaim left the Vulkan side's command storage cached");
    }
    std::ranges::sort(took);
    const auto median = took[took.size() / 2];
    std::fprintf(stderr, "reclaim of command storage alone: %.2f ms\n",
        std::chrono::duration<double, std::milli>(median).count());
    require(median < unwaitedReclaim,
        "a reclaim that freed command storage only waited for the footprint");

    renderer->destroyContext(venusContext);
    record(device);
    std::fputs("Vulkan idle release: ok\n", stderr);
    return 0;
}

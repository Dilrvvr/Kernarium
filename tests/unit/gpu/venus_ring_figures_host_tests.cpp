// SPDX-License-Identifier: GPL-2.0-or-later

// The GPU device lets the runtime's graphics wait figures read where each
// Venus ring thread is in its commands for as long as its renderer is up:
// VirglRenderer's constructor sets the source and its destructor clears it.
// This test makes the renderer as the device does, makes a Venus context of
// the renderer's render server with a command ring in it, and reads the ring
// through the platform's wait figures, which is how the record reads it:
//
//  - before there is a renderer the wait figures have no source and name no
//    ring;
//  - while there is one the source is the renderer's reader, and the figures
//    name the ring, with the context and ring ids it was made with, and a
//    command it has run; and
//  - once the renderer has gone the source is cleared.
//
// A host without a renderer skips the test.

/* The renderer's ring figures are one of its unstable calls. */
#define VIRGL_RENDERER_UNSTABLE_APIS
#include "protocol.hpp"
#include "require.hpp"
#include "venus_ring.hpp"
#include "virgl_renderer.hpp"
#include "platform/graphics_wait_figures.hpp"

#include <virglrenderer.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <thread>

#include <time.h>

namespace {

using namespace std::chrono_literals;
using uml::platform::GraphicsRingFigures;
using uml::testing::require;
using uml::gpu::testing::venus::Ring;
using uml::gpu::testing::venus::Stream;

constexpr int skippedExitCode = 77;
constexpr std::uint32_t contextId = 21;
constexpr std::uint32_t resourceId = 22;
constexpr std::uint64_t ringId = 9;
constexpr std::uint64_t longCommandNs = VIRGL_VENUS_LONG_COMMAND_NS;

std::uint64_t uptimeNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

std::size_t readFigures(GraphicsRingFigures* out, std::size_t max)
{
    return uml::platform::graphicsWaitFigures().readRingFigures(out, max);
}

std::optional<GraphicsRingFigures> findRing()
{
    std::array<GraphicsRingFigures, 72> out {};
    const auto count = readFigures(out.data(), out.size());
    for (std::size_t i = 0; i < count; ++i)
        if (out[i].context == contextId && out[i].ring == ringId)
            return out[i];
    return std::nullopt;
}

template <typename Ready>
GraphicsRingFigures waitFor(Ready ready)
{
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
        const auto figures = findRing();
        if (figures && ready(*figures))
            return *figures;
        require(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(2ms);
    }
}

void submit(uml::gpu::VirglRenderer& renderer, Stream& commands)
{
    require(renderer.submit(contextId, commands.bytes()) == 0);
}

} // namespace

int main()
{
    auto& wait = uml::platform::graphicsWaitFigures();
    std::array<GraphicsRingFigures, 8> none {};
    require(wait.ringFiguresSource() == nullptr);
    require(readFigures(none.data(), none.size()) == 0);

    std::unique_ptr<uml::gpu::VirglRenderer> renderer;
    try {
        renderer = std::make_unique<uml::gpu::VirglRenderer>();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "renderer unavailable: %s; skipping\n", error.what());
        return skippedExitCode;
    }

    require(wait.ringFiguresSource() == &uml::gpu::VirglRenderer::readVenusRingFigures);
    require(renderer->createContext(contextId, uml::gpu::protocol::venusCapsetId, "ring-figures") == 0);
    require(renderer->createResourceBlob({
                .resourceId = resourceId,
                .contextId = contextId,
                .memory = VIRGL_RENDERER_BLOB_MEM_HOST3D,
                .flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE,
                .blobId = 0,
                .size = uml::gpu::testing::venus::ringWindowSize,
            }) == 0);
    void* mapping = nullptr;
    std::uint64_t mapped = 0;
    require(renderer->mapResource(resourceId, mapping, mapped) == 0);
    require(mapping != nullptr && mapped >= uml::gpu::testing::venus::ringWindowSize);
    auto* window = static_cast<std::uint8_t*>(mapping);

    // The ring, as the guest's driver makes it.
    Stream create = Ring::createCommand(ringId, Ring::noPriority, resourceId, 0, 20'000'000);
    submit(*renderer, create);
    const auto idle = waitFor([](const GraphicsRingFigures&) { return true; });
    require(idle.commandSeqno == 0);
    require(idle.commandStartNs == 0);
    require(idle.longCommands == 0);

    // A command in its buffer and a notify, and the ring has run it. The
    // command is short by design, and the ring counts it as long only if the
    // host held its thread in it for the threshold. The window from its
    // buffer to the figures that show it run bounds the time it took, and
    // only under the threshold is the count exact: the threshold itself is
    // the ring figures test's.
    Stream commands;
    Ring::shortCommand(commands);
    const auto began = uptimeNs();
    std::memcpy(window + Ring::bufferOffset, commands.bytes().data(), commands.size());
    std::atomic_ref<std::uint32_t>(*reinterpret_cast<std::uint32_t*>(window + Ring::tailOffset))
        .store(commands.size(), std::memory_order_release);
    Stream notify = Ring::notifyCommand(ringId, commands.size());
    submit(*renderer, notify);
    const auto ran = waitFor([](const GraphicsRingFigures& f) {
        return f.commandSeqno == 1 && f.commandStartNs == 0;
    });
    const auto tookNs = uptimeNs() - began;
    require(ran.longCommands <= 1);
    if (tookNs < longCommandNs) {
        require(ran.longCommands == 0);
    } else {
        std::fprintf(stderr,
            "  the host held the command's window for %llu ms: it may count as long (%llu)\n",
            static_cast<unsigned long long>(tookNs / 1'000'000),
            static_cast<unsigned long long>(ran.longCommands));
    }

    Stream destroy = Ring::destroyCommand(ringId);
    submit(*renderer, destroy);
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (findRing().has_value()) {
        require(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(2ms);
    }

    renderer->unmapResource(resourceId);
    renderer->unrefResource(resourceId);
    renderer->destroyContext(contextId);
    renderer.reset();
    require(wait.ringFiguresSource() == nullptr);
    require(readFigures(none.data(), none.size()) == 0);
    return EXIT_SUCCESS;
}

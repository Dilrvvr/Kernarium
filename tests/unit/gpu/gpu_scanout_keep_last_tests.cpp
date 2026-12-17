// SPDX-License-Identifier: GPL-2.0-or-later
// The scanout while a context's driver thread is busy. The production
// Virtio-GPU device behind the production transport, on a renderer that says
// a resource's texture is not ready (EAGAIN) until the test says it is: a
// flush neither waits for it nor reads the resource back, the display keeps
// the picture it has, and the transport's poll shows the flushed picture
// once the texture is ready, and not after the scanout has changed.
#include "fence_holding_gpu.hpp"
#include "held_gate_support.hpp"

#include <array>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace uml::gpu::testing {
namespace {

constexpr std::uint32_t virglContext = 3;
constexpr std::uint32_t scanoutResource = 0x10;
constexpr std::uint32_t resourceExtent = 16;

[[nodiscard]] std::vector<std::uint8_t> setScanout(std::uint32_t resourceId)
{
    protocol::GpuSetScanout scanout {};
    scanout.header.type = static_cast<std::uint32_t>(GpuCommand::setScanout);
    scanout.rectangle = {
        .x = 0, .y = 0, .width = resourceExtent, .height = resourceExtent};
    scanout.scanoutId = protocol::primaryScanoutId;
    scanout.resourceId = resourceId;
    const auto bytes = bytesOf(scanout);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::vector<std::uint8_t> resourceFlush(
    std::uint32_t resourceId, const protocol::GpuRectangle& rectangle)
{
    protocol::GpuResourceFlush flush {};
    flush.header.type = static_cast<std::uint32_t>(GpuCommand::resourceFlush);
    flush.rectangle = rectangle;
    flush.resourceId = resourceId;
    const auto bytes = bytesOf(flush);
    return {bytes.begin(), bytes.end()};
}

/* Runs `body` with a guest that has a Virgl context and a Virgl resource on
 * its scanout, and a renderer whose texture for it is busy. `answered` counts
 * the commands the device has answered so far. */
void withBusyScanout(
    const std::function<void(FenceHoldingRenderer&, GpuGuest&, std::uint16_t&)>&
        body)
{
    FenceHoldingRenderer renderer;
    renderer.setCreationsSucceed(true);
    renderer.offerMetalTexture(resourceExtent, resourceExtent);
    renderer.setMetalTextureBusy(true);
    auto server = makeGpuVhostUserServerOnDependencies(
        std::make_shared<PlainDisplay>(), renderer);
    std::optional<GpuGuest> guest;
    withServerConnection(*server, [&](int socket) {
        guest.emplace(socket, true);
        std::uint16_t answered = 0;
        const auto run = [&](const std::vector<std::uint8_t>& command) {
            const auto number = guest->post(command);
            guest->kickControl();
            ++answered;
            awaitCondition([&] { return guest->controlUsed() == answered; });
            require(guest->responseType(number) == GpuResponse::okNoData,
                "the device refused a command of the setup");
        };
        run(contextCreate(virglContext));
        run(resourceCreate3d(virglContext, scanoutResource));
        run(setScanout(scanoutResource));
        body(renderer, *guest, answered);
    });
}

/* A flush the renderer cannot show yet is answered at once, shows nothing,
 * and reads nothing back; the transport looks at the texture again on its
 * own, at a pace of fractions of a millisecond and not in a spin, until it is
 * ready, and then shows one picture that holds the damage of every flush that
 * came meanwhile. Nothing is polled afterwards.
 * Mutants: EAGAIN is read back at once; the transport never looks again; it
 * looks only every ten milliseconds, or in a spin; the damage of the first
 * flush is lost; the poll goes on once the picture has been shown. */
void aBusyTextureIsShownOnceItIsReady()
{
    withBusyScanout([](FenceHoldingRenderer& renderer, GpuGuest& guest,
                        std::uint16_t& answered) {
        const auto post = [&](const std::vector<std::uint8_t>& command) {
            const auto number = guest.post(command);
            guest.kickControl();
            ++answered;
            awaitCondition([&] { return guest.controlUsed() == answered; });
            require(guest.responseType(number) == GpuResponse::okNoData,
                "a flush of a texture that was not ready was not answered");
        };
        post(resourceFlush(
            scanoutResource, {.x = 0, .y = 0, .width = 8, .height = 8}));
        require(renderer.presentations().empty(),
            "a texture that was not ready was shown");
        require(renderer.readbacks() == 0,
            "a texture that was not ready was read back");

        /* A flush that comes meanwhile is answered too, and adds its damage. */
        post(resourceFlush(
            scanoutResource, {.x = 8, .y = 8, .width = 8, .height = 8}));
        require(renderer.presentations().empty());
        require(renderer.readbacks() == 0);

        /* It is looked at again by the transport, not in a spin, and never
         * waited for: the transport serves every guest. */
        const auto looksBefore = renderer.metalTextureLooks();
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        const auto looks = renderer.metalTextureLooks() - looksBefore;
        require(looks >= 20,
            "the transport did not look at the busy texture again");
        require(looks <= 600,
            "the transport looked at the busy texture in a spin");
        require(renderer.metalTextureWaits() == 0 && renderer.presentations().empty(),
            "the transport's own look waited for a texture that was not ready");

        /* The texture is ready: one picture, with both damages. */
        renderer.setMetalTextureBusy(false);
        awaitCondition([&] { return !renderer.presentations().empty(); });
        const auto presentations = renderer.presentations();
        require(presentations.size() == 1,
            "a picture was shown more than once");
        require(presentations.front().damageX == 0 &&
                presentations.front().damageY == 0 &&
                presentations.front().damageWidth == resourceExtent &&
                presentations.front().damageHeight == resourceExtent,
            "the picture lost the damage of a flush that was held");
        require(renderer.readbacks() == 0);

        /* And the looking stops. */
        std::this_thread::sleep_for(std::chrono::milliseconds {50});
        const auto settled = renderer.metalTextureLooks();
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(renderer.metalTextureLooks() == settled,
            "the transport went on looking at a texture that was shown");
        require(renderer.presentations().size() == 1);
    });
}

/* A guest that draws into the scanout it shows and flushes it again before the
 * last picture was ready is never found idle by the transport's look. A flush
 * that finds the same picture held for 100 ms asks for the texture in a way
 * that waits for the work on it, and shows it at once; the answer to that flush
 * is success, with nothing read back, and the transport has nothing left to
 * look at.
 * Mutants: the first flush asks for a texture that waits; the transport's look
 * waits; a flush that finds the picture held for long enough holds it again. */
void aPictureHeldForLongIsWaitedFor()
{
    withBusyScanout([](FenceHoldingRenderer& renderer, GpuGuest& guest,
                        std::uint16_t& answered) {
        const auto post = [&](const std::vector<std::uint8_t>& command) {
            const auto number = guest.post(command);
            guest.kickControl();
            ++answered;
            awaitCondition([&] { return guest.controlUsed() == answered; });
            require(guest.responseType(number) == GpuResponse::okNoData,
                "a flush of a picture that was held was not answered");
        };
        post(resourceFlush(
            scanoutResource, {.x = 0, .y = 0, .width = 8, .height = 8}));
        require(renderer.metalTextureWaits() == 0 && renderer.presentations().empty());

        std::this_thread::sleep_for(std::chrono::milliseconds {250});
        require(renderer.metalTextureWaits() == 0 && renderer.presentations().empty(),
            "the transport waited for a picture it was only looking at");

        post(resourceFlush(
            scanoutResource, {.x = 8, .y = 8, .width = 8, .height = 8}));
        require(renderer.metalTextureWaits() == 1,
            "a flush of a picture held for long did not wait for the texture");
        const auto shown = renderer.presentations();
        require(shown.size() == 1 && shown.front().damageWidth == resourceExtent &&
                shown.front().damageHeight == resourceExtent,
            "the picture that was waited for was not shown with the damage held");
        require(renderer.readbacks() == 0,
            "a picture that was waited for was read back");

        /* Nothing is left to look at. */
        std::this_thread::sleep_for(std::chrono::milliseconds {50});
        const auto settled = renderer.metalTextureLooks();
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(renderer.metalTextureLooks() == settled,
            "the transport went on looking at a picture that was shown");
    });
}

/* A flush that is held is not the guest's to see later: a new scanout, or
 * none, drops it, and the texture's readiness shows nothing afterwards. The
 * flush that came after the change is held and shown by itself.
 * Mutants: the held flush survives a SET_SCANOUT to no resource, or to
 * another; the held flush is shown when the resource has been removed. */
void aChangedScanoutDropsTheHeldFlush()
{
    withBusyScanout([](FenceHoldingRenderer& renderer, GpuGuest& guest,
                        std::uint16_t& answered) {
        const auto post = [&](const std::vector<std::uint8_t>& command) {
            const auto number = guest.post(command);
            guest.kickControl();
            ++answered;
            awaitCondition([&] { return guest.controlUsed() == answered; });
            require(guest.responseType(number) == GpuResponse::okNoData);
        };
        const protocol::GpuRectangle damage {
            .x = 0, .y = 0, .width = 8, .height = 8};
        post(resourceFlush(scanoutResource, damage));
        require(renderer.metalTextureLooks() >= 1);

        /* The screen goes off while the flush is held. */
        post(setScanout(protocol::invalidResourceId));
        std::this_thread::sleep_for(std::chrono::milliseconds {20});
        const auto settled = renderer.metalTextureLooks();
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(renderer.metalTextureLooks() == settled,
            "the transport went on looking for a flush that was dropped");
        renderer.setMetalTextureBusy(false);
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(renderer.presentations().empty(),
            "a flush that a scanout change dropped was shown");

        /* The scanout comes back, and a flush on it is shown at once. */
        post(setScanout(scanoutResource));
        post(resourceFlush(scanoutResource, damage));
        require(renderer.presentations().size() == 1,
            "a flush of a texture that was ready was not shown at once");
        require(renderer.presentations().front().damageWidth == 8);
    });
}

/* A flush that is held for a resource that is then removed is dropped with
 * it: nothing is shown, and the transport stops looking.
 * Mutant: the held flush outlives the resource. */
void aRemovedResourceDropsTheHeldFlush()
{
    withBusyScanout([](FenceHoldingRenderer& renderer, GpuGuest& guest,
                        std::uint16_t& answered) {
        const auto post = [&](const std::vector<std::uint8_t>& command) {
            const auto number = guest.post(command);
            guest.kickControl();
            ++answered;
            awaitCondition([&] { return guest.controlUsed() == answered; });
            require(guest.responseType(number) == GpuResponse::okNoData);
        };
        post(resourceFlush(
            scanoutResource, {.x = 0, .y = 0, .width = 8, .height = 8}));
        require(renderer.metalTextureLooks() >= 1);
        post(resourceUnref(scanoutResource));
        std::this_thread::sleep_for(std::chrono::milliseconds {20});
        const auto settled = renderer.metalTextureLooks();
        renderer.setMetalTextureBusy(false);
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(renderer.presentations().empty(),
            "a flush of a resource that was removed was shown");
        require(renderer.metalTextureLooks() == settled,
            "the transport went on looking for a resource that was removed");
    });
}

} // namespace
} // namespace uml::gpu::testing

int main(int argc, char** argv)
{
    using namespace uml::gpu::testing;
    struct Case {
        std::string name;
        std::function<void()> run;
    };
    const std::vector<Case> cases {
        {"busy-texture-shown-once-ready", aBusyTextureIsShownOnceItIsReady},
        {"picture-held-for-long-is-waited-for", aPictureHeldForLongIsWaitedFor},
        {"changed-scanout-drops-held-flush", aChangedScanoutDropsTheHeldFlush},
        {"removed-resource-drops-held-flush", aRemovedResourceDropsTheHeldFlush},
    };
    try {
        for (const auto& test : cases) {
            if (argc > 1 && std::string {argv[1]} != test.name)
                continue;
            test.run();
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("gpu scanout keep-last ok");
    return 0;
}

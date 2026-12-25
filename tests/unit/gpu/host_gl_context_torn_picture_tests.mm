// SPDX-License-Identifier: GPL-2.0-or-later

// A picture a context keeps drawing into is never found idle by the display's
// poll, so the flush that finds it overdue asks for the Metal texture in a
// way that waits (EGL_MESA_gl_interop's export with
// ZINK_INTEROP_METAL_TEXTURE_FLAG_BOUNDED). The display then samples the
// texture on a Metal queue of its own, with nothing that orders it after the
// GPU's write: what the export names is what that queue reads. So it must be a
// picture the GPU has finished: the wait covers the write's completion, for
// about a frame, and a picture that is not done by then is said to be busy.
//
// The writer is a program that always draws into its only buffer, two draws
// deep, each of one shade over the whole of it. The presenter asks for the
// texture until it is named, and then reads it on a queue of its own, as the
// display does: a picture that holds two shades is torn, and one that holds the
// shade of an earlier draw than the last was not finished. Another context's
// writer that is behind a shader compile on its driver thread is the hostile
// one: the thread that asks must not be held for the compile, nor for more
// than a frame of anything.
//
// Mutants: the export names the texture once the work is submitted, as one
// with no flag did; the wait does not cover the GPU's write.

#include "gpu_metal_test_support.hpp"
#include "host_gl_context_rig.hpp"
#include "host_gl_metal_export.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#import <Metal/Metal.h>

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <GL/zink_interop_public.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

namespace {

using namespace uml::gpu::testing::rig;
using uml::gpu::testing::skip;
using uml::testing::require;

constexpr GLsizei extent = 1024;
constexpr std::uint32_t flagBounded = ZINK_INTEROP_METAL_TEXTURE_FLAG_BOUNDED;

struct Picture {
    bool whole {};
    int shade {};
};

/* What a Metal queue of its own reads of the named texture: whether every
 * pixel holds the same shade of red, and the shade of the first. */
[[nodiscard]] Picture read(id<MTLCommandQueue> queue, void* named)
{
    id<MTLTexture> texture = (__bridge id<MTLTexture>)named;
    const std::size_t width = texture.width;
    const std::size_t height = texture.height;
    const std::size_t rowBytes = width * 4;
    const auto bytes = uml::gpu::testing::readTexture(
        queue, texture, static_cast<std::uint32_t>(width),
        static_cast<std::uint32_t>(height), rowBytes);
    const bool bgra = texture.pixelFormat == MTLPixelFormatBGRA8Unorm;
    require(bgra || texture.pixelFormat == MTLPixelFormatRGBA8Unorm,
        "the texture does not store 8-bit RGBA channels");
    const std::size_t red = bgra ? 2 : 0;
    Picture picture {.whole = true, .shade = bytes[red]};
    for (std::size_t pixel = 0; pixel < width * height; ++pixel) {
        if (bytes[pixel * 4 + red] != picture.shade) {
            picture.whole = false;
            break;
        }
    }
    return picture;
}

/* Draws of the rounds that keep the GPU for about `target` each. */
[[nodiscard]] int roundsFor(SlowDraw& draw, Clock::duration target)
{
    int rounds = 0;
    Clock::duration gpu {};
    require(heavyRoundsFor(draw, target, rounds, gpu),
        "the GPU finished the heaviest draw too soon to order anything");
    if (gpu > target * 3 / 2) {
        rounds = std::max(
            1, static_cast<int>(rounds * (milliseconds(target) / milliseconds(gpu))));
    }
    return rounds;
}

/* The writer's two draws are on the GPU or on their way when the presenter
 * asks, and the presenter asks until the texture is named: no picture it reads
 * is torn, and every one holds what the last draw stored. Every look is
 * bounded by a frame. */
void aPictureThatIsAlwaysBeingWrittenIsNeverShownTorn(Rig& rig, id<MTLCommandQueue> queue)
{
    rig.useFirst();
    if (!exportOffered(rig))
        return;
    SlowDraw draw {extent};
    const int rounds = roundsFor(draw, 4ms);
    draw.queueShaded(rounds, 1.0F / 255.0F);
    glFinish();

    constexpr int pairs = 80;
    int torn = 0;
    int unfinished = 0;
    int shown = 0;
    Clock::duration longest {};
    for (int pair = 0; pair < pairs; ++pair) {
        const int first = 2 * pair + 1;
        const int last = first + 1;
        rig.useFirst();
        draw.queueShaded(rounds, static_cast<float>(first) / 255.0F);
        glFlush();
        draw.queueShaded(rounds, static_cast<float>(last) / 255.0F);
        glFlush();

        rig.useSecond();
        Exported named {};
        const auto limit = Clock::now() + 5s;
        do {
            std::this_thread::sleep_for(100us);
            const auto begin = Clock::now();
            named = exportMetalTexture(rig, draw.texture(), flagBounded);
            longest = std::max(longest, Clock::now() - begin);
            if (!named.offered) {
                std::fputs("the driver offers no Metal texture export\n", stderr);
                return;
            }
        } while (named.busy && Clock::now() < limit);
        require(!named.busy && named.texture != nullptr,
            "a texture that the writer kept drawing into was never named");
        const Picture picture = read(queue, named.texture);
        ++shown;
        if (!picture.whole)
            ++torn;
        else if (picture.shade != last)
            ++unfinished;
    }
    std::fprintf(stderr,
        "torn pictures %d of %d, pictures of an earlier draw %d, longest look %.0f ms\n",
        torn, shown, unfinished, milliseconds(longest));
    require(torn == 0, "a torn picture was shown");
    require(unfinished == 0,
        "a picture was shown before the last draw to it was finished");
    require(longest < 60ms, "a look at the texture waited for more than a frame");

    rig.useFirst();
    glFinish();
}

/* The writer's draw is behind a shader compile on its driver thread, over and
 * over: the thread that asks for the texture of every guest is held for none
 * of the compile, and for no more than a frame at any look, and the time it
 * spends in the asking is a small part of the time the writer takes. */
void aWriterBehindACompileDoesNotHoldTheAskingThread(Rig& rig, id<MTLCommandQueue> queue)
{
    (void)queue;
    rig.useFirst();
    if (!exportOffered(rig))
        return;
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    glFinish();

    Clock::duration longest {};
    Clock::duration held {};
    Clock::duration total {};
    for (int round = 0; round < 4; ++round) {
        rig.useFirst();
        draw.queue();
        glFlush();
        rig.useSecond();
        const auto begin = Clock::now();
        Exported named {};
        const auto limit = begin + 30s;
        do {
            std::this_thread::sleep_for(500us);
            const auto lookBegin = Clock::now();
            named = exportMetalTexture(rig, draw.texture(), flagBounded);
            const auto took = Clock::now() - lookBegin;
            longest = std::max(longest, took);
            held += took;
            if (!named.offered) {
                std::fputs("the driver offers no Metal texture export\n", stderr);
                return;
            }
        } while (named.busy && Clock::now() < limit);
        total += Clock::now() - begin;
        require(!named.busy && named.texture != nullptr,
            "the texture stayed busy after the writer's work was done");
    }
    std::fprintf(stderr,
        "the asking thread was held %.0f ms of %.0f ms, longest look %.0f ms, "
        "a compile takes %.0f ms\n",
        milliseconds(held), milliseconds(total), milliseconds(longest),
        milliseconds(compile));
    require(longest < compile / 3 || longest < 20ms,
        "a look at a texture behind a compile waited for it");
    require(held < total / 4,
        "the thread that asks was held for a quarter of the writer's compile");

    rig.useFirst();
    glFinish();
}

} // namespace

int main()
{
    @autoreleasepool {
        Rig rig;
        if (!rig.ready())
            return skip("no host GL contexts that share objects");
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil)
            return skip("no Metal device");
        id<MTLCommandQueue> queue = [device newCommandQueue];
        struct Case {
            const char* name;
            void (*run)(Rig&, id<MTLCommandQueue>);
        };
        const Case cases[] = {
            {"a picture that is always being written is never shown torn",
                aPictureThatIsAlwaysBeingWrittenIsNeverShownTorn},
            {"a writer behind a compile does not hold the asking thread",
                aWriterBehindACompileDoesNotHoldTheAskingThread},
        };
        for (const auto& test : cases) {
            uml::testing::Watchdog watchdog {test.name, caseLimit};
            test.run(rig, queue);
            std::fprintf(stderr, "context torn picture: %s: ok\n", test.name);
        }
    }
    return 0;
}

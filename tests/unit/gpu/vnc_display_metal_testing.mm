// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_metal_test_support.hpp"
#include "metal_readback.hpp"
#include "require.hpp"
#include "ten_bit.hpp"
#include "vnc_display.hpp"
#include "vnc_display_testing.hpp"
#include "wait_until.hpp"

#import <Metal/Metal.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace uml::gpu::testing {
namespace {

using uml::testing::require;
namespace tenbit = uml::gpu::tenbit;

constexpr std::array<std::uint8_t, 4> expectedPixel {
    0x19U, 0x38U, 0x57U, 0xffU};

} // namespace

void verifyPrivateMetalTextureReadback(VncDisplay& display)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Metal device unavailable");

        const auto width = display.width();
        const auto height = display.height();
        id<MTLTexture> texture = uploadPrivateTexture(
            device, solidImage(expectedPixel, width, height), width, height,
            true);

        constexpr std::uint32_t damageX = 7;
        constexpr std::uint32_t damageY = 11;
        constexpr std::uint32_t damageWidth = 13;
        constexpr std::uint32_t damageHeight = 9;
        require(presentAccepted(display.presentMetal(damagedScanout(
                    texture,
                    width,
                    height,
                    Damage {damageX, damageY, damageWidth, damageHeight}))),
                "private Metal texture readback was rejected");

        require(uml::testing::waitUntil(
                    [&] { return display.statistics().presentedFrames != 0; },
                    std::chrono::seconds(2)) &&
                    display.statistics().presentedFrames == 1,
                "private Metal texture readback did not complete");
        require(display.pixelForTesting(damageX, damageY) == expectedPixel,
                "private Metal texture readback pixel mismatch");
        require(display.pixelForTesting(0, 0) ==
                    std::array<std::uint8_t, 4> {},
                "Metal readback exceeded its damage rectangle");
    }
}

/* A 640x360 mode on a 160x90 framebuffer is minified 4:1 on the GPU. A flush
 * damaging one 64x64 block redraws and reads back only that block's
 * footprint, 16x16 pixels and one more on each side, even though the rest of
 * the texture has changed too. */
void verifyScaledReadbackIsDamageBounded(VncDisplay& display)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Metal device unavailable");
        constexpr std::uint32_t width = 640;
        constexpr std::uint32_t height = 360;
        constexpr std::array<std::uint8_t, 4> before {
            0x21U, 0x42U, 0x63U, 0xffU};
        constexpr std::array<std::uint8_t, 4> after {
            0x7aU, 0x15U, 0x3cU, 0xffU};
        require(display.width() == 160 && display.height() == 90,
                "scaled readback test expects a 160x90 display");
        require(display.guestScanoutChanged(width, height),
                "the VNC display refused the scaled mode");

        id<MTLTexture> texture = sharedTexture(device, width, height);
        const auto present = [&](std::uint32_t x,
                                 std::uint32_t y,
                                 std::uint32_t damageWidth,
                                 std::uint32_t damageHeight,
                                 std::uint64_t frames) {
            require(presentAccepted(display.presentMetal(damagedScanout(
                        texture,
                        width,
                        height,
                        Damage {x, y, damageWidth, damageHeight}))),
                    "scaled readback was rejected");
            require(uml::testing::waitUntil(
                        [&] {
                            return display.statistics().presentedFrames >=
                                frames;
                        },
                        std::chrono::seconds(2)) &&
                        display.statistics().presentedFrames == frames,
                    "scaled readback did not complete");
        };

        fillTexture(texture, before);
        present(0, 0, width, height, 1);
        require(display.pixelForTesting(0, 0) == before &&
                    display.pixelForTesting(159, 89) == before,
                "a scaled mode did not fill its placement");

        /* Damage 64x64 at 320,160 reaches pixels 79..96 by 39..56. */
        fillTexture(texture, after);
        present(320, 160, 64, 64, 2);
        require(display.pixelForTesting(80, 40) == after &&
                    display.pixelForTesting(95, 55) == after,
                "scaled damage was not redrawn");
        require(display.pixelForTesting(78, 47) == before &&
                    display.pixelForTesting(97, 47) == before &&
                    display.pixelForTesting(88, 38) == before &&
                    display.pixelForTesting(88, 57) == before &&
                    display.pixelForTesting(0, 0) == before,
                "a scaled readback exceeded its damage footprint");
    }
}

/* clear() blanks the framebuffer, which already holds a complete frame,
 * while one readback is in flight and another waits behind it. Neither may
 * repaint the blank or stand for the complete frame a CPU fallback relies
 * on, and the next scanout, damaged in one corner, is read back whole. A CPU
 * fallback copy made while a readback is in flight is not painted over
 * either. */
void verifyClearDiscardsEarlierReadbacks(VncDisplay& display)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Metal device unavailable");
        const auto width = display.width();
        const auto height = display.height();
        constexpr std::array<std::uint8_t, 4> blank {};
        constexpr std::array<std::uint8_t, 4> stale {
            0x2dU, 0x5eU, 0x8fU, 0xffU};
        constexpr std::array<std::uint8_t, 4> fresh {
            0x91U, 0x0cU, 0x47U, 0xffU};
        constexpr std::array<std::uint8_t, 4> copied {
            0x0bU, 0x6aU, 0xc4U, 0xffU};
        require(display.needsFullCpuFallback(),
                "clear test expects a client with no complete frame");

        id<MTLTexture> texture = sharedTexture(device, width, height);
        const auto present = [&](std::uint32_t x,
                                 std::uint32_t y,
                                 std::uint32_t damageWidth,
                                 std::uint32_t damageHeight) {
            require(presentAccepted(display.presentMetal(damagedScanout(
                        texture,
                        width,
                        height,
                        Damage {x, y, damageWidth, damageHeight}))),
                    "clear test readback was rejected");
        };
        const auto waitUntil = [](auto predicate, const char* message) {
            require(uml::testing::waitUntil(predicate, std::chrono::seconds(5)),
                    message);
        };

        fillTexture(texture, stale);
        present(0, 0, width, height);
        waitUntil([&] { return !display.needsFullCpuFallback(); },
                  "the first readback was not a complete frame");
        waitUntil([&] { return display.readbackIdleForTesting(); },
                  "the first readback did not finish");

        holdReadbackCompletions();
        present(0, 0, width, height);
        waitUntil([] { return heldReadbackCompletions() == 1; },
                  "the first readback did not complete on the GPU");
        present(0, 0, 8, 8);
        display.clear();
        releaseReadbackCompletions();
        waitUntil([&] { return display.readbackIdleForTesting(); },
                  "readbacks from before clear() did not finish");
        require(display.pixelForTesting(0, 0) == blank &&
                    display.pixelForTesting(width - 1U, height - 1U) ==
                        blank,
                "a readback from before clear() repainted the framebuffer");
        require(display.needsFullCpuFallback(),
                "after clear() the CPU fallback may send damage only");

        fillTexture(texture, fresh);
        present(0, 0, 1, 1);
        waitUntil([&] { return display.readbackIdleForTesting(); },
                  "the readback after clear() did not finish");
        require(display.pixelForTesting(0, 0) == fresh &&
                    display.pixelForTesting(width - 1U, height - 1U) ==
                        fresh,
                "the first readback after clear() did not cover its view");
        require(!display.needsFullCpuFallback(),
                "the first readback after clear() was not a complete frame");

        fillTexture(texture, stale);
        holdReadbackCompletions();
        present(0, 0, width, height);
        waitUntil([] { return heldReadbackCompletions() == 1; },
                  "the readback before the CPU copy did not complete");
        const std::size_t rowBytes =
            static_cast<std::size_t>(width) * protocol::gpuBytesPerPixel;
        const auto image = solidImage(copied, width, height);
        display.update(
            image,
            width,
            height,
            rowBytes,
            protocol::GpuFormat::b8g8r8a8Unorm,
            0,
            0,
            0,
            0,
            width,
            height,
            {});
        releaseReadbackCompletions();
        waitUntil([&] { return display.readbackIdleForTesting(); },
                  "the readback before the CPU copy did not finish");
        require(display.pixelForTesting(0, 0) == copied &&
                    display.pixelForTesting(width - 1U, height - 1U) ==
                        copied,
                "a readback from before a CPU copy painted over it");
    }
}

/* A process that ends without unwinding settles the display, and one that
 * unwinds stops its readback, with a GPU that may not answer: neither waits
 * past its bound. A readback held on the GPU (the completion handler has not
 * run) keeps the display unsettled until it lands; a readback stopped while it
 * is still held returns within its bound, and what lands afterwards publishes
 * nothing. */
void verifyReadbackSettleAndShutdownAreBounded(VncDisplay& display)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Metal device unavailable");
        const auto width = display.width();
        const auto height = display.height();
        constexpr std::array<std::uint8_t, 4> pixel {
            0x2dU, 0x5eU, 0x8fU, 0xffU};
        constexpr auto bound = std::chrono::milliseconds(200);
        constexpr auto slack = std::chrono::seconds(3);
        id<MTLTexture> texture = sharedTexture(device, width, height);
        fillTexture(texture, pixel);
        const auto waitUntil = [](auto predicate, const char* message) {
            require(uml::testing::waitUntil(predicate, std::chrono::seconds(5)),
                    message);
        };
        const auto elapsedSince = [](auto begun) {
            return std::chrono::steady_clock::now() - begun;
        };

        require(display.settleFrames(std::chrono::seconds(2)),
                "an idle display did not settle");
        holdReadbackCompletions();
        require(presentAccepted(display.presentMetal(
                    wholeScanout(texture, width, height))),
                "the settle test's readback was rejected");
        waitUntil([] { return heldReadbackCompletions() == 1; },
                  "the readback did not complete on the GPU");
        auto begun = std::chrono::steady_clock::now();
        require(!display.settleFrames(bound),
                "a settle did not wait for a readback on the GPU");
        require(elapsedSince(begun) >= bound / 2 && elapsedSince(begun) < slack,
                "a settle did not end at its bound");
        releaseReadbackCompletions();
        waitUntil([&] { return display.readbackIdleForTesting(); },
                  "the held readback did not finish");
        require(display.settleFrames(std::chrono::seconds(2)),
                "a display with no readback out did not settle");

        std::atomic_int published {0};
        {
            MetalReadback readback {
                [&published](const MetalReadbackFrame&) noexcept {
                    published.fetch_add(1);
                    return true;
                },
                MetalReadback::Options {.name = "Test", .announce = false}};
            holdReadbackCompletions();
            require(presentAccepted(readback.present(
                        wholeScanout(texture, width, height),
                        ReadbackTarget {
                            .placement = {.width = width, .height = height},
                            .epoch = 1},
                        1)),
                    "the stopped readback's request was rejected");
            waitUntil([] { return heldReadbackCompletions() == 1; },
                      "the stopped readback did not complete on the GPU");
            require(!readback.settle(bound),
                    "a readback settle did not wait for the GPU");
            begun = std::chrono::steady_clock::now();
            readback.shutdown(bound);
            require(elapsedSince(begun) >= bound / 2 &&
                        elapsedSince(begun) < slack,
                    "a readback's stop did not end at its bound");
            releaseReadbackCompletions();
            waitUntil([] { return heldReadbackCompletions() == 0; },
                      "the held completion did not return");
            /* The completion ran after the stop: give it time to publish. */
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            require(published.load() == 0,
                    "a readback that landed after its stop published");
        }
        require(published.load() == 0,
                "a readback published as it was destroyed");
    }
}

/* RFB carries 24-bit sRGB and no colour tag, so a Display P3 frame is
 * converted by the gamut map, and every other frame is read back as it
 * always was. The expected codes are derived from the published primaries
 * (tests/tooling/gpu/generate_p3_to_srgb.py), not from the display's
 * code. A frame whose colour differs from the previous frame's reads its
 * whole view, though its damage is smaller, because the rest of the
 * framebuffer is in the other colour; the CPU path asks for a whole frame
 * next instead. */
/* A frame of ten bits a channel is read back as its words and rounded to the
 * display's 8 bits once, by the framebuffer, whichever way it is read (a
 * copy; a draw into a target of ten bits for a bottom-up or a scaled
 * texture), and a Display P3 frame is rounded once by the gamut map. */
void verifyTenBitFramesAreRounded(VncDisplay& display)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Metal device unavailable");
        const auto width = display.width();
        const auto height = display.height();
        constexpr std::uint32_t sourceSide = 128;
        const auto makeTexture = [&](std::uint32_t side) {
            MTLTextureDescriptor* descriptor = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatRGB10A2Unorm
                width:side
                height:side
                mipmapped:NO];
            descriptor.storageMode = MTLStorageModeShared;
            descriptor.usage = MTLTextureUsageShaderRead;
            id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
            require(texture != nil, "a 10-bit texture could not be made");
            return texture;
        };
        const auto write = [](id<MTLTexture> texture,
                              const std::vector<std::uint32_t>& words) {
            [texture replaceRegion:MTLRegionMake2D(0, 0, texture.width, texture.height)
                       mipmapLevel:0
                         withBytes:words.data()
                       bytesPerRow:texture.width * 4U];
        };
        const auto present = [&](id<MTLTexture> texture,
                                 std::uint32_t side,
                                 bool flipped,
                                 const FrameDescription& description) {
            auto scanout = wholeScanout(texture, side, side, flipped);
            scanout.description = description;
            require(presentAccepted(display.presentMetal(scanout)),
                    "a 10-bit scanout was rejected");
            require(uml::testing::waitUntil(
                        [&] { return display.readbackIdleForTesting(); },
                        std::chrono::seconds(5)),
                    "a 10-bit scanout did not finish its readback");
        };
        const auto expectedOf = [](std::uint32_t word) {
            return std::array<std::uint8_t, 4> {
                tenbit::toEight(tenbit::blue(word)),
                tenbit::toEight(tenbit::green(word)),
                tenbit::toEight(tenbit::red(word)), 0xffU};
        };

        /* Every code of the three channels appears: the copy. */
        require(width == 64 && height == 64,
                "the 10-bit readback test expects a 64x64 display");
        auto texture = makeTexture(width);
        std::vector<std::uint32_t> words(width * height);
        for (std::uint32_t index = 0; index < words.size(); ++index) {
            words[index] = tenbit::pack(index % 1024U, (index * 7U) % 1024U,
                (index * 13U + 5U) % 1024U);
        }
        write(texture, words);
        present(texture, width, false, {});
        std::uint32_t different = 0;
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < width; ++x) {
                if (display.pixelForTesting(x, y) !=
                    expectedOf(words[y * width + x])) {
                    ++different;
                }
            }
        }
        require(different == 0, "a 10-bit copy was not rounded by the rule");

        /* A bottom-up texture is drawn into RGB10A2Unorm and read from it,
         * and arrives as the same codes turned. */
        present(texture, width, true, {});
        different = 0;
        for (std::uint32_t y = 0; y < height; ++y) {
            for (std::uint32_t x = 0; x < width; ++x) {
                if (display.pixelForTesting(x, y) !=
                    expectedOf(words[(height - 1U - y) * width + x])) {
                    ++different;
                }
            }
        }
        require(different == 0, "a bottom-up 10-bit frame was not rounded by the rule");

        /* A texture larger than the display is minified in ten bits: a solid
         * frame is the rule's code whatever the scale. */
        auto large = makeTexture(sourceSide);
        for (const std::uint32_t code : {0U, 1U, 2U, 513U, 700U, 1022U, 1023U}) {
            write(large, std::vector<std::uint32_t>(
                      sourceSide * sourceSide, tenbit::pack(code, code, code)));
            require(display.guestScanoutChanged(sourceSide, sourceSide),
                    "the display refused a larger mode");
            present(large, sourceSide, false, {});
            const auto expected = tenbit::toEight(code);
            require(display.pixelForTesting(0, 0) ==
                        std::array<std::uint8_t, 4> {expected, expected, expected, 0xff} &&
                    display.pixelForTesting(width - 1U, height - 1U) ==
                        std::array<std::uint8_t, 4> {expected, expected, expected, 0xff},
                    "a scaled 10-bit frame was not rounded by the rule");
        }
        require(display.guestScanoutChanged(width, height),
                "the display refused its own mode");

        /* Display P3 in ten bits is mapped and rounded once: the codes an
         * 8-bit frame of the same colours reaches. */
        FrameDescription displayP3;
        displayP3.colorimetry = 11;
        struct Case {
            std::array<std::uint8_t, 3> p3; /* R G B */
            std::array<std::uint8_t, 4> srgb; /* B G R A */
        };
        const Case cases[] {
            {{200, 100, 50}, {31, 93, 215, 0xff}},
            {{10, 200, 40}, {0, 204, 0, 0xff}},
            {{30, 60, 90}, {93, 61, 17, 0xff}},
            {{128, 128, 128}, {128, 128, 128, 0xff}},
        };
        for (const auto& item : cases) {
            const auto word = tenbit::pack(tenbit::fromEight(item.p3[0]),
                tenbit::fromEight(item.p3[1]), tenbit::fromEight(item.p3[2]));
            write(texture, std::vector<std::uint32_t>(width * height, word));
            present(texture, width, false, displayP3);
            require(display.pixelForTesting(0, 0) == item.srgb &&
                    display.pixelForTesting(width - 1U, height - 1U) == item.srgb,
                    "a Display P3 frame of ten bits was not mapped and rounded once");
        }
        require(display.statistics().convertedFrames >= 4,
                "a converted 10-bit frame was not counted");
    }
}

/* The frame of a guest's CPU framebuffer in ten bits is also read at another
 * size than the guest's mode (the display minifies it on the GPU, as it does a
 * native scanout), and it is rounded once there too: a solid frame is the
 * rule's code whatever the scale, and a Display P3 colour is the code the
 * exact arithmetic of generate_ten_bit.py gives for its 10-bit input, which
 * is not the one of a frame reduced to 8 bits first (each of the six colours
 * differs from that by 3 to 5 codes in a channel), through a change of depth
 * and back.
 * Mutant: the staged image reduces a ten-bit frame to 8 bits when it takes it. */
void verifyTenBitCpuFramesAreRoundedOnceWhenScaled(VncDisplay& display)
{
    @autoreleasepool {
        constexpr std::uint32_t side = 128;
        require(display.width() == 64 && display.height() == 64,
                "the scaled 10-bit test expects a 64x64 display");
        require(display.guestScanoutChanged(side, side),
                "the VNC display refused the larger mode");
        const auto formatA2 = static_cast<protocol::GpuFormat>(
            protocol::gpuFormatUmlR10G10B10A2);
        const auto formatX2 = static_cast<protocol::GpuFormat>(
            protocol::gpuFormatUmlR10G10B10X2);
        const auto show = [&](protocol::GpuFormat format,
                              const std::vector<std::uint32_t>& words,
                              const FrameDescription& description) {
            display.update(
                {reinterpret_cast<const std::uint8_t*>(words.data()),
                    words.size() * 4U},
                side, side, side * 4U, format, 0, 0, 0, 0, side, side,
                description);
            require(uml::testing::waitUntil(
                        [&] { return display.readbackIdleForTesting(); },
                        std::chrono::seconds(5)),
                    "a scaled CPU frame did not finish its readback");
        };
        const auto solid = [&](std::uint32_t red, std::uint32_t green,
                               std::uint32_t blue, std::uint32_t alpha) {
            return std::vector<std::uint32_t>(
                side * side, tenbit::pack(red, green, blue, alpha));
        };
        const auto requireEverywhere = [&](std::array<std::uint8_t, 4> pixel,
                                           const char* message) {
            require(display.pixelForTesting(0, 0) == pixel &&
                        display.pixelForTesting(31, 40) == pixel &&
                        display.pixelForTesting(63, 63) == pixel,
                    message);
        };

        /* sRGB: the rule's code, for both private formats. */
        for (const std::uint32_t code : {0U, 1U, 2U, 513U, 700U, 1022U, 1023U}) {
            const auto expected = tenbit::toEight(code);
            show(formatA2, solid(code, code, code, tenbit::opaqueAlphaBits), {});
            requireEverywhere({expected, expected, expected, 0xff},
                    "a scaled 10-bit CPU frame was not rounded by the rule");
            show(formatX2, solid(code, code, code, 0), {});
            requireEverywhere({expected, expected, expected, 0xff},
                    "a scaled 10-bit CPU frame with no alpha was not rounded "
                    "by the rule");
        }
        /* A different code in each channel: each is its own. */
        show(formatA2, solid(1000, 500, 3, tenbit::opaqueAlphaBits), {});
        requireEverywhere({tenbit::toEight(3), tenbit::toEight(500),
                              tenbit::toEight(1000), 0xff},
                "the channels of a scaled 10-bit CPU frame were mixed");

        /* An 8-bit frame in between shows as it always did, and the ten bits
         * come back after it. */
        {
            const std::vector<std::uint32_t> eight(
                side * side, 0xff0a1e32U);
            show(protocol::GpuFormat::b8g8r8a8Unorm, eight, {});
            requireEverywhere({0x32, 0x1e, 0x0a, 0xff},
                    "an 8-bit CPU frame after a 10-bit one was changed");
            const auto expected = tenbit::toEight(700);
            show(formatA2, solid(700, 700, 700, tenbit::opaqueAlphaBits), {});
            requireEverywhere({expected, expected, expected, 0xff},
                    "a 10-bit CPU frame after an 8-bit one was not rounded "
                    "by the rule");
        }

        /* Display P3: the code of the 10-bit input, mapped once. */
        FrameDescription displayP3;
        displayP3.colorimetry = 11;
        struct Case {
            std::array<std::uint32_t, 3> p3; /* R G B, 10 bits */
            std::array<std::uint8_t, 4> srgb; /* B G R A */
        };
        const Case cases[] {
            {{379, 801, 439}, {98, 203, 24, 0xff}},
            {{234, 520, 809}, {208, 132, 8, 0xff}},
            {{355, 770, 181}, {0, 195, 8, 0xff}},
            {{424, 900, 47}, {0, 228, 20, 0xff}},
            {{872, 956, 323}, {22, 239, 212, 0xff}},
            {{395, 835, 40}, {0, 211, 24, 0xff}},
        };
        for (const auto& item : cases) {
            show(formatA2,
                solid(item.p3[0], item.p3[1], item.p3[2],
                    tenbit::opaqueAlphaBits),
                displayP3);
            requireEverywhere(item.srgb,
                    "a scaled Display P3 frame of ten bits was not mapped "
                    "and rounded once");
        }
        require(display.statistics().convertedFrames >= 6,
                "a converted scaled 10-bit frame was not counted");
        require(display.guestScanoutChanged(64, 64),
                "the display refused its own mode");
    }
}

void verifyDisplayP3IsConverted(VncDisplay& display)
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        require(device != nil, "Metal device unavailable");
        const auto width = display.width();
        const auto height = display.height();
        /* BGRA, fourth byte opaque. */
        constexpr std::array<std::uint8_t, 4> p3Orange {50, 100, 200, 0xff};
        constexpr std::array<std::uint8_t, 4> srgbOrange {31, 93, 215, 0xff};
        constexpr std::array<std::uint8_t, 4> p3Green {40, 200, 10, 0xff};
        constexpr std::array<std::uint8_t, 4> srgbGreen {0, 204, 0, 0xff};
        constexpr std::array<std::uint8_t, 4> p3Blue {90, 60, 30, 0xff};
        constexpr std::array<std::uint8_t, 4> srgbBlue {93, 61, 17, 0xff};
        constexpr std::array<std::uint8_t, 4> grey {128, 128, 128, 0xff};
        constexpr std::array<std::uint8_t, 4> white {255, 255, 255, 0xff};
        constexpr std::array<std::uint8_t, 4> black {0, 0, 0, 0xff};
        FrameDescription displayP3;
        displayP3.colorimetry = 11;
        FrameDescription bt2020;
        bt2020.colorimetry = 9;
        const auto waitUntil = [](auto predicate, const char* message) {
            require(uml::testing::waitUntil(predicate, std::chrono::seconds(5)),
                    message);
        };
        id<MTLTexture> texture = sharedTexture(device, width, height);
        const auto present = [&](const FrameDescription& description,
                                 std::uint32_t damageWidth,
                                 std::uint32_t damageHeight) {
            auto scanout = damagedScanout(
                texture, width, height, Damage {0, 0, damageWidth, damageHeight});
            scanout.description = description;
            require(presentAccepted(display.presentMetal(scanout)),
                    "a described scanout was rejected");
            waitUntil([&] { return display.readbackIdleForTesting(); },
                      "a described scanout did not finish its readback");
        };
        const auto x = width - 1U;
        const auto y = height - 1U;

        /* A Display P3 frame is converted, whole. */
        fillTexture(texture, p3Orange);
        present(displayP3, width, height);
        require(display.pixelForTesting(0, 0) == srgbOrange &&
                    display.pixelForTesting(x, y) == srgbOrange,
                "a Display P3 frame was not converted to sRGB");
        require(display.statistics().convertedFrames == 1,
                "a converted frame was not counted");

        /* Grey, SDR white and black keep their codes; a frame with no
         * description is not converted, and nor is one that is not Display
         * P3, whatever its codes. */
        fillTexture(texture, grey);
        present(displayP3, width, height);
        require(display.pixelForTesting(0, 0) == grey,
                "mid grey changed in the conversion");
        fillTexture(texture, white);
        present(displayP3, width, height);
        require(display.pixelForTesting(x, y) == white,
                "SDR white changed in the conversion");
        fillTexture(texture, black);
        present(displayP3, width, height);
        require(display.pixelForTesting(x, y) == black,
                "black changed in the conversion");
        fillTexture(texture, p3Blue);
        present(displayP3, width, height);
        require(display.pixelForTesting(0, 0) == srgbBlue &&
                    display.pixelForTesting(x, y) == srgbBlue,
                "a dark Display P3 blue was not converted");
        const auto converted = display.statistics().convertedFrames;
        fillTexture(texture, p3Green);
        present({}, width, height);
        require(display.pixelForTesting(0, 0) == p3Green &&
                    display.pixelForTesting(x, y) == p3Green,
                "a frame with no description was changed");
        fillTexture(texture, p3Blue);
        present(bt2020, width, height);
        require(display.pixelForTesting(0, 0) == p3Blue,
                "a BT.2020 frame was changed");
        require(display.statistics().convertedFrames == converted,
                "an sRGB or other frame was counted as converted");

        /* A change of colour reads the whole view, a frame of the same colour
         * only its damage. */
        fillTexture(texture, p3Green);
        present({}, width, height);
        fillTexture(texture, p3Orange);
        present(displayP3, 4, 4);
        require(display.pixelForTesting(0, 0) == srgbOrange &&
                    display.pixelForTesting(x, y) == srgbOrange,
                "a change to Display P3 did not read the whole view");
        fillTexture(texture, p3Green);
        present(displayP3, 2, 2);
        require(display.pixelForTesting(0, 0) == srgbGreen &&
                    display.pixelForTesting(x, y) == srgbOrange,
                "a Display P3 frame after one read more than its damage");
        fillTexture(texture, p3Blue);
        present({}, 1, 1);
        require(display.pixelForTesting(0, 0) == p3Blue &&
                    display.pixelForTesting(x, y) == p3Blue,
                "a change back to sRGB did not read the whole view");

        /* A request waiting behind a readback in flight is replaced by a
         * newer one, which reads the union of both damages; of another colour
         * it has no common damage with it, and reads its whole view. The
         * readback in flight leaves converted Display P3 codes behind it. */
        fillTexture(texture, p3Orange);
        holdReadbackCompletions();
        auto inFlight = damagedScanout(
            texture, width, height, Damage {0, 0, width, height});
        inFlight.description = displayP3;
        require(presentAccepted(display.presentMetal(inFlight)),
                "the readback in flight was rejected");
        waitUntil([] { return heldReadbackCompletions() == 1; },
                  "the readback in flight did not complete on the GPU");
        fillTexture(texture, p3Green);
        auto waiting = damagedScanout(texture, width, height, Damage {0, 0, 2, 2});
        waiting.description = displayP3;
        require(presentAccepted(display.presentMetal(waiting)),
                "the waiting readback was rejected");
        fillTexture(texture, p3Blue);
        require(presentAccepted(display.presentMetal(
                    damagedScanout(texture, width, height, Damage {0, 0, 1, 1}))),
                "the replacing readback was rejected");
        releaseReadbackCompletions();
        waitUntil([&] { return display.readbackIdleForTesting(); },
                  "the replaced readbacks did not finish");
        require(display.pixelForTesting(0, 0) == p3Blue &&
                    display.pixelForTesting(x, y) == p3Blue,
                "a request of another colour read less than its whole view");

        /* The CPU path converts the rectangle it writes, in the framebuffer's
         * critical section, and asks for the next frame whole when the colour
         * changes under a partial update. */
        const std::size_t rowBytes =
            static_cast<std::size_t>(width) * protocol::gpuBytesPerPixel;
        const auto update = [&](const std::array<std::uint8_t, 4>& pixel,
                                const FrameDescription& description,
                                std::uint32_t updateWidth,
                                std::uint32_t updateHeight) {
            display.update(
                solidImage(pixel, width, height), width, height, rowBytes,
                protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0, updateWidth,
                updateHeight, description);
        };
        update(grey, {}, width, height);
        require(!display.needsFullCpuFallback() &&
                    display.pixelForTesting(x, y) == grey,
                "a full sRGB update was not a complete frame");
        /* The device asks before it reads, with the description of the
         * frame it is about to read: one of another colour is read whole
         * at once, not on the frame after. */
        require(!display.needsFullCpuFallbackFor({}) &&
                    display.needsFullCpuFallbackFor(displayP3) &&
                    display.needsFullCpuFallbackFor(bt2020),
                "a frame of another colour than the image was not asked for "
                "whole");
        update(p3Orange, displayP3, width, height);
        require(display.pixelForTesting(0, 0) == srgbOrange &&
                    display.pixelForTesting(x, y) == srgbOrange,
                "a Display P3 update was not converted");
        require(!display.needsFullCpuFallbackFor(displayP3) &&
                    display.needsFullCpuFallbackFor({}),
                "the image did not take the colour of a complete update");
        /* A readback leaves the image in its own colour, which the CPU
         * path's next update is compared with. */
        fillTexture(texture, grey);
        present({}, width, height);
        require(display.needsFullCpuFallbackFor(displayP3) &&
                    !display.needsFullCpuFallbackFor({}),
                "a complete readback did not give the image its colour");
        update(p3Orange, displayP3, width, height);
        require(display.pixelForTesting(0, 0)[3] == 0xff,
                "the conversion changed the fourth byte");
        update(p3Green, displayP3, 3, 3);
        require(display.pixelForTesting(0, 0) == srgbGreen &&
                    display.pixelForTesting(3, 3) == srgbOrange &&
                    display.pixelForTesting(x, y) == srgbOrange &&
                    !display.needsFullCpuFallback(),
                "a partial Display P3 update was not converted alone");
        update(p3Blue, {}, 3, 3);
        require(display.pixelForTesting(0, 0) == p3Blue &&
                    display.needsFullCpuFallback(),
                "a partial update that changed the colour asked for no whole "
                "frame");
    }
}

} // namespace uml::gpu::testing

// SPDX-License-Identifier: GPL-2.0-or-later

/* What the presentation and the readback make of a scanout texture, on a
 * Metal device.
 *
 *  - A native presentation accepts a scanout whose texture the scanout pass
 *    binds (a format it reads as float, usage a shader may read) and answers
 *    `unsupported`, which selects the CPU path, for any other. Every case
 *    ends at the answer: no view is attached and nothing is drawn, so a
 *    texture that is refused here is never sampled.
 *  - A readback that has to draw a scanout (a bottom-up, scaled or BGR10A2
 *    texture) draws a ten-bit texture at ten bits only where the scanout's
 *    `tenBitAllowed` says the guest declared a 10-bit scanout, and at 8 bits
 *    otherwise. The frame it publishes says which.
 *
 * It skips on a host with no Metal device. */

#include "display.hpp"
#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "metal_readback.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "wait_until.hpp"

#import <Metal/Metal.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

using uml::gpu::MetalPresentation;
using uml::gpu::MetalReadback;
using uml::gpu::MetalReadbackFrame;
using uml::gpu::MetalScanout;
using uml::gpu::PresentOutcome;
using uml::gpu::ReadbackTarget;
using uml::gpu::testing::wholeScanout;
using uml::testing::require;
using uml::testing::waitUntil;
namespace protocol = uml::gpu::protocol;

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t side = 16;

[[nodiscard]] id<MTLTexture> texture(
    id<MTLDevice> device,
    MTLPixelFormat format,
    MTLTextureUsage usage,
    std::uint32_t width = side,
    std::uint32_t height = side)
{
    MTLTextureDescriptor* descriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:format
        width:width
        height:height
        mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.usage = usage;
    id<MTLTexture> made = [device newTextureWithDescriptor:descriptor];
    require(made != nil, "a Metal texture could not be made");
    return made;
}

struct PresentCase {
    MTLPixelFormat format;
    MTLTextureUsage usage;
    PresentOutcome expected;
    const char* what;
};

void thePresentationBindsOnlyWhatThePassReads()
{
    constexpr auto read = MTLTextureUsageShaderRead;
    constexpr auto target = MTLTextureUsageRenderTarget;
    const std::array cases {
        PresentCase {MTLPixelFormatBGRA8Unorm, read,
            PresentOutcome::presented, "a readable BGRA8 texture"},
        PresentCase {MTLPixelFormatBGRA8Unorm_sRGB, read | target,
            PresentOutcome::presented, "a readable BGRA8 sRGB render target"},
        PresentCase {MTLPixelFormatRGBA8Unorm, read,
            PresentOutcome::presented, "a readable RGBA8 texture"},
        PresentCase {MTLPixelFormatBGRA8Unorm, target,
            PresentOutcome::unsupported, "a BGRA8 texture no shader reads"},
        PresentCase {MTLPixelFormatRGB10A2Unorm, target,
            PresentOutcome::unsupported, "an RGB10A2 texture no shader reads"},
        PresentCase {MTLPixelFormatBGR10A2Unorm, target,
            PresentOutcome::unsupported, "a BGR10A2 texture no shader reads"},
        PresentCase {MTLPixelFormatRGB10A2Uint, read,
            PresentOutcome::unsupported, "an integer 10-bit texture"},
        PresentCase {MTLPixelFormatRGBA8Uint, read,
            PresentOutcome::unsupported, "an integer 8-bit texture"},
        PresentCase {MTLPixelFormatRGBA16Float, read,
            PresentOutcome::unsupported, "a half-float texture"},
        PresentCase {MTLPixelFormatR8Unorm, read,
            PresentOutcome::unsupported, "a one-channel texture"},
    };
    for (const auto& item : cases) {
        /* One presentation a case: the first accepted frame of one is
         * `presented`, a second would be `dropped`. */
        MetalPresentation presentation(side, side);
        id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
        require(device != nil, "the presentation has no Metal device");
        /* The scanout names the texture by pointer: this reference keeps it
         * alive. */
        id<MTLTexture> source = texture(device, item.format, item.usage);
        auto scanout = wholeScanout(source, side, side);
        /* The ten-bit pass is built for a ten-bit texture of a declared
         * scanout; this test is about what is accepted. */
        scanout.tenBitAllowed = false;
        const auto outcome = presentation.present(scanout);
        if (outcome != item.expected) {
            std::fprintf(stderr, "scanout-pass-device: %s: answer %d, not %d\n",
                item.what, static_cast<int>(outcome),
                static_cast<int>(item.expected));
            std::_Exit(1);
        }
        presentation.shutdown();
    }
}

/* What a readback published: its format, as the display reads it. */
struct Published {
    std::mutex mutex;
    std::vector<std::uint32_t> formats;
};

[[nodiscard]] std::uint32_t readBack(
    id<MTLDevice> device,
    MTLPixelFormat format,
    std::uint32_t placement,
    bool tenBitAllowed,
    bool flipped)
{
    Published published;
    MetalReadback readback([&published](const MetalReadbackFrame& frame) {
        std::lock_guard lock(published.mutex);
        published.formats.push_back(static_cast<std::uint32_t>(frame.format));
        return true;
    });
    /* The scanout names the texture by pointer: this reference keeps it
     * alive. */
    id<MTLTexture> source = texture(device, format, MTLTextureUsageShaderRead);
    auto scanout = wholeScanout(source, side, side, flipped);
    scanout.tenBitAllowed = tenBitAllowed;
    const auto outcome = readback.present(
        scanout,
        ReadbackTarget {
            .placement = {.width = placement, .height = placement},
            .epoch = 1},
        1);
    require(uml::gpu::presentAccepted(outcome),
        "the readback did not take a scanout");
    require(waitUntil(
                [&] {
                    std::lock_guard lock(published.mutex);
                    return !published.formats.empty();
                },
                std::chrono::seconds(10)),
        "the readback published no frame");
    require(readback.settle(std::chrono::seconds(5)),
        "the readback did not settle");
    std::lock_guard lock(published.mutex);
    return published.formats.front();
}

void aDrawnScanoutIsTenBitsOnlyWhereTheGuestDeclaredIt(id<MTLDevice> device)
{
    constexpr auto tenBit = static_cast<std::uint32_t>(
        protocol::gpuFormatUmlR10G10B10A2);
    constexpr auto eightBit = static_cast<std::uint32_t>(
        protocol::GpuFormat::b8g8r8a8Unorm);
    /* BGR10A2 has no copy that keeps its words, so it is always drawn; a
     * flipped or scaled RGB10A2 texture is drawn too. */
    struct DrawnCase {
        MTLPixelFormat format;
        std::uint32_t placement;
        bool flipped;
        const char* what;
    };
    const std::array cases {
        DrawnCase {MTLPixelFormatBGR10A2Unorm, side, false, "BGR10A2"},
        DrawnCase {MTLPixelFormatRGB10A2Unorm, side / 2, false,
            "a scaled RGB10A2"},
        DrawnCase {MTLPixelFormatRGB10A2Unorm, side, true,
            "a bottom-up RGB10A2"},
    };
    for (const auto& item : cases) {
        const auto declared = readBack(
            device, item.format, item.placement, true, item.flipped);
        const auto undeclared = readBack(
            device, item.format, item.placement, false, item.flipped);
        if (declared != tenBit || undeclared != eightBit) {
            std::fprintf(stderr,
                "scanout-pass-device: %s: declared %#x (want %#x), "
                "undeclared %#x (want %#x)\n",
                item.what, declared, tenBit, undeclared, eightBit);
            std::_Exit(1);
        }
    }
}

} // namespace

int main()
{
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil) {
            std::fputs("scanout-pass-device: no Metal device\n", stderr);
            return skipped;
        }
        thePresentationBindsOnlyWhatThePassReads();
        aDrawnScanoutIsTenBitsOnlyWhereTheGuestDeclaredIt(device);
    }
    std::puts("scanout-pass-device: ok");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later

/* What the presentation makes of a scanout texture, on a Metal device.
 *
 *  - A native presentation accepts a scanout whose texture the scanout pass
 *    binds (a format it reads as float, usage a shader may read) and answers
 *    `unsupported`, which selects the CPU path, for any other. Every case
 *    ends at the answer: no view is attached and nothing is drawn, so a
 *    texture that is refused here is never sampled.
 *
 * It skips on a host with no Metal device. */

#include "display.hpp"
#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "require.hpp"

#import <Metal/Metal.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using uml::gpu::MetalPresentation;
using uml::gpu::MetalScanout;
using uml::gpu::PresentOutcome;
using uml::gpu::testing::wholeScanout;
using uml::testing::require;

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
        auto scanout = wholeScanout(
            texture(device, item.format, item.usage), side, side);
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
    }
    std::puts("scanout-pass-device: ok");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later

// A guest's 3D resource in virgl's R10G10B10A2_UNORM (DRM ABGR2101010) reaches
// the display as a Metal texture of ten bits a channel. The real renderer
// stores what the guest sends, so the texture it names must be a ten-bit
// format, must hold every one of the 1024 codes of each channel unchanged
// (the presentation samples it without rounding), and must be reported in the
// resource's own format (8), which is how the device tells it from an 8-bit
// frame.
//
// The pattern gives each channel its own bijection of the 1024 texels onto the
// 1024 codes, so a lost level, a swapped channel or a rounding to 8 bits shows
// as a code that is missing or different. The expected words are written here
// from the layout (red in the low ten bits, then green, blue and two bits of
// alpha), not taken from the code under test.

#include "gpu_metal_test_support.hpp"
#include "host_gl_test_support.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "virgl_renderer.hpp"

#import <Metal/Metal.h>

#include <sys/uio.h>

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <vector>

namespace {

using uml::gpu::testing::pipeTexture2d;
using uml::gpu::testing::skip;
using uml::gpu::testing::skipWithoutRenderer;
using uml::gpu::testing::virglBindRenderTarget;
using uml::gpu::testing::virglBindSamplerView;
using uml::testing::require;

constexpr std::uint32_t width = 32;
constexpr std::uint32_t height = 32;
constexpr std::uint32_t texels = width * height;
constexpr std::size_t rowBytes = width * 4U;
constexpr std::uint32_t codes = 1024;

// The codes of texel i in each channel: three bijections of 0..1023, none of
// them the identity on more than one channel.
[[nodiscard]] constexpr std::uint32_t redOf(std::uint32_t i) noexcept
{
    return i;
}
[[nodiscard]] constexpr std::uint32_t greenOf(std::uint32_t i) noexcept
{
    return codes - 1U - i;
}
[[nodiscard]] constexpr std::uint32_t blueOf(std::uint32_t i) noexcept
{
    return (i * 7U) % codes;
}
[[nodiscard]] constexpr std::uint32_t alphaOf(std::uint32_t i) noexcept
{
    return i & 3U;
}

// The word the guest stores: ABGR2101010, red in the low ten bits.
[[nodiscard]] constexpr std::uint32_t guestWord(std::uint32_t i) noexcept
{
    return redOf(i) | greenOf(i) << 10U | blueOf(i) << 20U |
        alphaOf(i) << 30U;
}

// The word Metal's RGB10A2Unorm holds: the same layout. BGR10A2Unorm holds
// blue in the low ten bits and red in bits 20 to 29.
[[nodiscard]] constexpr std::uint32_t metalWord(
    MTLPixelFormat format,
    std::uint32_t i) noexcept
{
    return format == MTLPixelFormatBGR10A2Unorm
        ? blueOf(i) | greenOf(i) << 10U | redOf(i) << 20U | alphaOf(i) << 30U
        : guestWord(i);
}

void checkResource(
    uml::gpu::VirglRenderer& renderer,
    id<MTLDevice> device,
    std::uint32_t resourceId,
    std::uint64_t fenceId)
{
    require(renderer.createResource3d(uml::gpu::VirglRenderer::Resource3d {
                .resourceId = resourceId,
                .target = pipeTexture2d,
                .format = uml::gpu::protocol::virglFormatR10G10B10A2,
                .bind = virglBindRenderTarget | virglBindSamplerView,
                .width = width,
                .height = height,
                .depth = 1,
                .arraySize = 1,
                .flags = 0,
            }) == 0,
        "the 10-bit texture resource could not be created");
    std::vector<std::uint8_t> backing(rowBytes * height);
    for (std::uint32_t i = 0; i < texels; ++i) {
        const std::uint32_t word = guestWord(i);
        std::memcpy(backing.data() + i * 4U, &word, sizeof(word));
    }
    std::array<iovec, 1> vectors {
        iovec {.iov_base = backing.data(), .iov_len = backing.size()},
    };
    require(renderer.attachBacking(resourceId, vectors) == 0,
        "the guest backing could not be attached");
    require(renderer.transferResource(
                true,
                resourceId,
                0,
                0,
                0,
                0,
                uml::gpu::VirglRenderer::Box {
                    .width = width,
                    .height = height,
                    .depth = 1,
                },
                0) == 0,
        "the guest pixels could not be stored");
    require(renderer.createFenceAndWait(0, 0, fenceId, nullptr) == 0,
        "the fence after the store did not retire");

    uml::gpu::VirglRenderer::NativeTexture native;
    require(renderer.resourceMetalTexture(resourceId, native) == 0,
        "the renderer named no Metal texture for a 10-bit resource");
    require(native.texture != nullptr, "the named texture is null");
    require(native.format == uml::gpu::protocol::virglFormatR10G10B10A2,
        "the named texture does not carry the resource's 10-bit format");
    require(native.width == width && native.height == height,
        "the named texture does not have the resource's size");

    id<MTLTexture> texture = (__bridge id<MTLTexture>)native.texture;
    require(texture.device == device,
        "the texture is not on the device the display renders with");
    require(texture.pixelFormat == MTLPixelFormatRGB10A2Unorm ||
            texture.pixelFormat == MTLPixelFormatBGR10A2Unorm,
        "the texture does not store ten bits a channel");
    require((texture.textureType == MTLTextureType2D ||
             (texture.textureType == MTLTextureType2DArray &&
              texture.arrayLength == 1)) &&
            texture.sampleCount == 1,
        "the texture is not a single-sample, single-layer 2D texture");

    const auto copy = uml::gpu::testing::readTexture(
        [device newCommandQueue], texture, width, height, rowBytes);
    std::vector<bool> seenRed(codes), seenGreen(codes), seenBlue(codes);
    std::uint32_t different = 0;
    const bool blueFirst = texture.pixelFormat == MTLPixelFormatBGR10A2Unorm;
    for (std::uint32_t i = 0; i < texels; ++i) {
        std::uint32_t word = 0;
        std::memcpy(&word, copy.data() + i * 4U, sizeof(word));
        if (word != metalWord(texture.pixelFormat, i))
            ++different;
        const std::uint32_t low = word & 0x3ffU;
        const std::uint32_t high = (word >> 20U) & 0x3ffU;
        seenRed[blueFirst ? high : low] = true;
        seenGreen[(word >> 10U) & 0x3ffU] = true;
        seenBlue[blueFirst ? low : high] = true;
    }
    std::uint32_t kept[3] = {0, 0, 0};
    for (std::uint32_t code = 0; code < codes; ++code) {
        kept[0] += seenRed[code] ? 1U : 0U;
        kept[1] += seenGreen[code] ? 1U : 0U;
        kept[2] += seenBlue[code] ? 1U : 0U;
    }
    std::fprintf(
        stderr,
        "ten-bit-renderer: %s, levels kept red %u green %u blue %u of 1024, "
        "words that differ %u of %u\n",
        blueFirst ? "BGR10A2" : "RGB10A2",
        kept[0],
        kept[1],
        kept[2],
        different,
        texels);
    require(different == 0 && kept[0] == codes && kept[1] == codes &&
            kept[2] == codes,
        "the renderer's texture does not hold the guest's ten-bit codes");

    renderer.detachBacking(resourceId);
    renderer.unrefResource(resourceId);
}

} // namespace

int main()
{
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil)
            return skip("no Metal device");
        std::unique_ptr<uml::gpu::VirglRenderer> renderer;
        try {
            renderer = std::make_unique<uml::gpu::VirglRenderer>();
        } catch (const std::exception& error) {
            return skipWithoutRenderer(error);
        }
        checkResource(*renderer, device, 1, 1);
        std::fputs("Ten-bit renderer texture: ok\n", stderr);
    }
    return 0;
}

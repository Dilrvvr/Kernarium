// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "display.hpp"
#include "display_geometry.hpp"

#import <Metal/Metal.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>

namespace uml::gpu {

/* The Metal pass that draws a guest scanout: its vertex stage covers the
 * viewport with the guest's top-left-origin unit square, and its fragment
 * stage samples the scanout rectangle through a ScanoutSampling, turned by a
 * presentation rotation. Magnification is nearest and minification bilinear.
 * Every presenter of a scanout texture draws it with this pass, so they all
 * sample it alike. */

/* The shader's ScanoutSampling: float2 members are 8-byte aligned, and the
 * trailing uint pads the struct to a multiple of that alignment. */
struct ShaderScanoutSampling final {
    float origin[2];
    float extent[2];
    float minimum[2];
    float maximum[2];
    std::uint32_t rotation;
    std::uint32_t padding;
};
static_assert(sizeof(ShaderScanoutSampling) == 40);

[[nodiscard]] ShaderScanoutSampling shaderSampling(
    const ScanoutSampling& sampling,
    DisplayRotation rotation) noexcept;

/* Whether the pass can sample this texture: a 2D texture, or a 2D array of
 * one layer. */
[[nodiscard]] bool scanoutPassSamples(id<MTLTexture> texture) noexcept;

/* Whether the pass reads a texture of this pixel format as float: the 8-bit
 * and the ten-bit unsigned-normalised formats a scanout is shown in, which
 * MetalReadback names too. Any other format (an integer one, say) is not
 * bound to the pass's float texture. */
[[nodiscard]] constexpr bool scanoutPassFormat(MTLPixelFormat format) noexcept
{
    switch (format) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Unorm:
    case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm:
        return true;
    default:
        return false;
    }
}

/* Whether the pass can bind this texture as the float texture its fragment
 * stage reads: one it samples (scanoutPassSamples), that shaders may read
 * (MTLTextureUsageShaderRead) and of a scanoutPassFormat. A scanout whose
 * texture is not is read on the CPU: a Virgl scanout is read back from the
 * renderer, a Venus Metal heap image has no pixels there and shows black. */
[[nodiscard]] bool scanoutPassBinds(id<MTLTexture> texture) noexcept;

/* How the pass samples a scanout stored in this texture, or nothing when the
 * scanout's rectangle cannot be sampled from it. */
[[nodiscard]] std::optional<ScanoutSampling> scanoutPassSampling(
    id<MTLTexture> texture,
    const MetalScanout& scanout) noexcept;

/* Waits until the system has scheduled a committed command buffer, has
 * finished with it, or `limit` has passed. A capture holds the request gate's
 * entry until then: what iOS takes from a backgrounded app is the GPU work it
 * has scheduled, not what is merely committed. The wait polls, since
 * waitUntilScheduled has no bound, and a buffer the system turns away ends
 * in an error without ever being scheduled. */
inline void awaitScheduled(
    id<MTLCommandBuffer> commands, std::chrono::milliseconds limit) noexcept
{
    const auto end = std::chrono::steady_clock::now() + limit;
    while (commands.status < MTLCommandBufferStatusScheduled &&
           std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

/* Waits until the GPU has finished a committed command buffer (or the system
 * has turned it away) or `limit` has passed; whether it has. waitUntilCompleted
 * has no bound, and a buffer that never completes keeps a process's exit from
 * finishing, so a caller that ends polls. */
inline bool awaitCompleted(
    id<MTLCommandBuffer> commands, std::chrono::milliseconds limit) noexcept
{
    const auto end = std::chrono::steady_clock::now() + limit;
    while (commands.status < MTLCommandBufferStatusCompleted &&
           std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return commands.status >= MTLCommandBufferStatusCompleted;
}

/* Draws a scanout in the pass: its pipeline for the texture's kind, the
 * viewport the guest's unit square covers, the texture, how it is sampled and
 * turned, and the covering triangle. Any scissor is set beforehand. The
 * objects are borrowed, which keeps ARC from retaining each around the pass. */
[[gnu::always_inline]] inline void encodeScanoutPass(
    __unsafe_unretained id<MTLRenderCommandEncoder> encoder,
    __unsafe_unretained id<MTLRenderPipelineState> pipeline,
    __unsafe_unretained id<MTLTexture> texture,
    const ScanoutSampling& sampling,
    DisplayRotation rotation,
    const MTLViewport& viewport) noexcept
{
    [encoder setRenderPipelineState:pipeline];
    [encoder setViewport:viewport];
    [encoder setFragmentTexture:texture atIndex:0];
    const auto shader = shaderSampling(sampling, rotation);
    [encoder setFragmentBytes:&shader length:sizeof(shader) atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle
                vertexStart:0
                vertexCount:3];
}

/* Whether a texture of this format holds a frame of ten bits a channel (the
 * private A2 layout: red in the low bits, which is RGB10A2Unorm, or the
 * renderer's BGR10A2Unorm). Everything the pass samples from such a texture
 * is a ten-bit frame; the drawable it is shown in is BGR10A2Unorm. */
[[nodiscard]] inline bool isTenBitPixelFormat(MTLPixelFormat format) noexcept
{
    return format == MTLPixelFormatRGB10A2Unorm ||
        format == MTLPixelFormatBGR10A2Unorm;
}

/* The format a scanout is drawn in when it cannot be copied as it is: the
 * source's own encoding, so an sRGB texture stays comparable to a copied one.
 * A ten-bit source is drawn at ten bits (RGB10A2Unorm, which keeps them for
 * the one rounding) only where the guest declared a 10-bit scanout
 * (MetalScanout::tenBitAllowed); any other scanout is drawn at 8 bits. */
[[nodiscard]] inline MTLPixelFormat scanoutDrawnFormat(
    MTLPixelFormat source, bool tenBitAllowed) noexcept
{
    if (tenBitAllowed && isTenBitPixelFormat(source))
        return MTLPixelFormatRGB10A2Unorm;
    return source == MTLPixelFormatBGRA8Unorm_sRGB ||
            source == MTLPixelFormatRGBA8Unorm_sRGB ?
        MTLPixelFormatBGRA8Unorm_sRGB :
        MTLPixelFormatBGRA8Unorm;
}

/* The pass for one colour attachment format. A one-layer 2D-array texture
 * needs its own fragment stage; forTexture() picks the one that reads it. */
struct ScanoutPipelines final {
    id<MTLRenderPipelineState> texture2D;
    id<MTLRenderPipelineState> textureArray;

    [[nodiscard]] id<MTLRenderPipelineState> forTexture(
        id<MTLTexture> texture) const noexcept;
};

/* Throws std::runtime_error when Metal cannot build the pass. */
[[nodiscard]] ScanoutPipelines makeScanoutPipelines(
    id<MTLDevice> device,
    MTLPixelFormat pixelFormat);

} // namespace uml::gpu

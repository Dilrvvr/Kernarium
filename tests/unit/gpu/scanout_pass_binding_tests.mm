// SPDX-License-Identifier: GPL-2.0-or-later

/* Which textures the scanout pass binds, and the format it draws a scanout
 * in. The pass reads a scanout as a float 2D texture, so a texture it cannot
 * bind (an integer format, or one a shader may not read) is not presented
 * and the device reads the scanout on the CPU (a Virgl scanout has pixels
 * there, a Venus Metal heap image has none). The textures here are
 * stand-ins that answer the three properties the rule reads: no Metal
 * device is opened. A drawn scanout keeps the ten bits of its source only
 * where the guest declared a 10-bit scanout. */

#include "metal_scanout_shader.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <array>
#include <cstdio>
#include <cstdlib>

using uml::gpu::scanoutDrawnFormat;
using uml::gpu::scanoutPassBinds;
using uml::gpu::scanoutPassFormat;

/* The properties of a texture the rule reads, as a texture states them. */
@interface StandInTexture : NSObject
@property(nonatomic) MTLTextureType textureType;
@property(nonatomic) NSUInteger arrayLength;
@property(nonatomic) MTLPixelFormat pixelFormat;
@property(nonatomic) MTLTextureUsage usage;
@end

@implementation StandInTexture
@end

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "scanout-pass-binding: %s\n", message);
        std::_Exit(1);
    }
}

constexpr std::array<MTLPixelFormat, 6> sampledFormats {
    MTLPixelFormatBGRA8Unorm,
    MTLPixelFormatBGRA8Unorm_sRGB,
    MTLPixelFormatRGBA8Unorm,
    MTLPixelFormatRGBA8Unorm_sRGB,
    MTLPixelFormatRGB10A2Unorm,
    MTLPixelFormatBGR10A2Unorm,
};

/* Formats the pass cannot read as float: integer, floating-point wider than
 * the scanout's, one channel and two, packed and extended range. */
constexpr std::array<MTLPixelFormat, 9> unsampledFormats {
    MTLPixelFormatInvalid,
    MTLPixelFormatRGB10A2Uint,
    MTLPixelFormatRGBA8Uint,
    MTLPixelFormatRGBA16Float,
    MTLPixelFormatRGBA32Float,
    MTLPixelFormatR8Unorm,
    MTLPixelFormatRG8Unorm,
    MTLPixelFormatRG11B10Float,
    MTLPixelFormatBGR10_XR,
};

/* Held as `id`, since the stand-in does not declare the protocol: the rule
 * sends it the messages of an MTLTexture. */
[[nodiscard]] bool binds(
    MTLTextureType type,
    NSUInteger arrayLength,
    MTLPixelFormat format,
    MTLTextureUsage usage)
{
    StandInTexture* stand = [[StandInTexture alloc] init];
    stand.textureType = type;
    stand.arrayLength = arrayLength;
    stand.pixelFormat = format;
    stand.usage = usage;
    id object = stand;
    return scanoutPassBinds(static_cast<id<MTLTexture>>(object));
}

[[nodiscard]] bool binds(MTLPixelFormat format, MTLTextureUsage usage)
{
    return binds(MTLTextureType2D, 1, format, usage);
}

void theFormatsThePassReads()
{
    for (const auto format : sampledFormats)
        require(scanoutPassFormat(format), "a scanout format was refused");
    for (const auto format : unsampledFormats) {
        require(!scanoutPassFormat(format),
            "a format the pass cannot read as float was accepted");
    }
}

void aTextureIsBoundOnlyWithShaderReadAndASampledFormat()
{
    for (const auto format : sampledFormats) {
        require(binds(format, MTLTextureUsageShaderRead),
            "a readable scanout texture was refused");
        require(binds(format,
                    MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget),
            "a readable render target was refused");
        require(!binds(format, MTLTextureUsageRenderTarget),
            "a texture a shader may not read was bound");
        require(!binds(format, MTLTextureUsageUnknown),
            "a texture with no declared usage was bound");
        require(!binds(format, MTLTextureUsageShaderWrite),
            "a write-only texture was bound");
    }
    for (const auto format : unsampledFormats) {
        require(!binds(format, MTLTextureUsageShaderRead),
            "a readable texture of a format the pass cannot read was bound");
        require(!binds(format,
                    MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget),
            "a render target of a format the pass cannot read was bound");
    }
}

void aTextureMustAlsoBeOfASampledShape()
{
    const auto format = MTLPixelFormatBGRA8Unorm;
    const auto usage = MTLTextureUsageShaderRead;
    require(binds(MTLTextureType2DArray, 1, format, usage),
        "a one-layer array was refused");
    require(!binds(MTLTextureType2DArray, 2, format, usage),
        "a two-layer array was bound");
    require(!binds(MTLTextureType3D, 1, format, usage),
        "a 3D texture was bound");
    require(!binds(MTLTextureTypeCube, 1, format, usage),
        "a cube texture was bound");
    require(!scanoutPassBinds(nil), "no texture was bound");
}

void aDrawnScanoutIsTenBitsOnlyWhereTheGuestDeclaredIt()
{
    /* A ten-bit source keeps its ten bits when the guest declared them. */
    require(scanoutDrawnFormat(MTLPixelFormatBGR10A2Unorm, true) ==
            MTLPixelFormatRGB10A2Unorm,
        "a declared BGR10A2 scanout was not drawn at ten bits");
    require(scanoutDrawnFormat(MTLPixelFormatRGB10A2Unorm, true) ==
            MTLPixelFormatRGB10A2Unorm,
        "a declared RGB10A2 scanout was not drawn at ten bits");
    /* Any other scanout is drawn at eight, whatever its texture holds. */
    require(scanoutDrawnFormat(MTLPixelFormatBGR10A2Unorm, false) ==
            MTLPixelFormatBGRA8Unorm,
        "an undeclared BGR10A2 scanout was drawn at ten bits");
    require(scanoutDrawnFormat(MTLPixelFormatRGB10A2Unorm, false) ==
            MTLPixelFormatBGRA8Unorm,
        "an undeclared RGB10A2 scanout was drawn at ten bits");
    /* An 8-bit source keeps its encoding, declared or not. */
    for (const bool declared : {false, true}) {
        require(scanoutDrawnFormat(MTLPixelFormatBGRA8Unorm, declared) ==
                MTLPixelFormatBGRA8Unorm,
            "a BGRA8 scanout changed its drawn format");
        require(scanoutDrawnFormat(MTLPixelFormatRGBA8Unorm, declared) ==
                MTLPixelFormatBGRA8Unorm,
            "an RGBA8 scanout changed its drawn format");
        require(scanoutDrawnFormat(MTLPixelFormatBGRA8Unorm_sRGB, declared) ==
                MTLPixelFormatBGRA8Unorm_sRGB,
            "a BGRA8 sRGB scanout lost its encoding");
        require(scanoutDrawnFormat(MTLPixelFormatRGBA8Unorm_sRGB, declared) ==
                MTLPixelFormatBGRA8Unorm_sRGB,
            "an RGBA8 sRGB scanout lost its encoding");
    }
}

} // namespace

int main()
{
    @autoreleasepool {
        theFormatsThePassReads();
        aTextureIsBoundOnlyWithShaderReadAndASampledFormat();
        aTextureMustAlsoBeOfASampledShape();
        aDrawnScanoutIsTenBitsOnlyWhereTheGuestDeclaredIt();
    }
    std::puts("scanout-pass-binding: ok");
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later

/* A frame of ten bits a channel reaches the glass with its ten bits, and an
 * 8-bit frame is shown as it always was. Every case draws four ramps of 1024
 * levels (red, green, blue and grey, one row each, at the display's own size
 * so that nothing is scaled) into a view or a layer and counts, in the
 * drawable's own words, the levels that survive and the neighbouring pixels
 * that came out identical: a ramp at ten bits keeps all of its 1024 levels
 * and has none, whereas the same ramp at eight bits has three in four.
 *
 *  - the paths: a renderer's texture (the classic, blob and Venus scanouts
 *    all arrive as one), the CPU framebuffer, in the sRGB and the Display P3
 *    colour, through a view and through a layer that belongs to no window;
 *  - what is rounded, once and by the one rule of ten_bit.hpp: the frame
 *    mirror's and a presented capture's 8-bit pixels (the GPU's store, for
 *    all 1024 codes), a scanout capture's words and the PNG's bytes;
 *  - what an 8-bit frame costs: not one changed code, no format write, one
 *    pass a frame, and a drawable of the same size in memory;
 *  - the layer's format follows the depth, once a change, and goes back when
 *    the presentation stops. */

#include "capture_writer.hpp"
#include "frame_tap.hpp"
#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "metal_scanout_shader.hpp"
#include "ten_bit.hpp"
#include "wait_until.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using uml::gpu::CaptureFrame;
using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureStatus;
using uml::gpu::DisplayRotation;
using uml::gpu::FrameDepth;
using uml::gpu::FrameDescription;
using uml::gpu::MetalPresentation;
using uml::gpu::MetalScanout;
using uml::gpu::PresentOutcome;
using uml::gpu::ScanoutFramebuffer;
namespace tenbit = uml::gpu::tenbit;
namespace protocol = uml::gpu::protocol;

@interface CapturingLayer : CAMetalLayer
@property(nonatomic, strong) id<CAMetalDrawable> lastDrawable;
@end

@implementation CapturingLayer
- (id<CAMetalDrawable>)nextDrawable
{
    id<CAMetalDrawable> drawable = [super nextDrawable];
    self.lastDrawable = drawable;
    return drawable;
}
@end

@interface TenBitDelegate : NSObject <MTKViewDelegate>
@property(nonatomic) MetalPresentation* presentation;
@property(nonatomic, strong) id<CAMetalDrawable> drawable;
@end

@implementation TenBitDelegate
- (void)mtkView:(MTKView*)view drawableSizeWillChange:(CGSize)size
{
    (void)view;
    (void)size;
}

- (void)drawInMTKView:(MTKView*)view
{
    self.presentation->draw((__bridge void*)view);
    self.drawable = view.currentDrawable;
}
@end

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t levels = 1024;
constexpr std::uint32_t ramps = 4;
constexpr std::uint32_t colourDisplayP3 = 11;

void require(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "ten-bit-presentation: %s\n", message);
        std::_Exit(1);
    }
}

using Words = std::vector<std::uint32_t>;

/* The four ramps as the guest writes them (red in the low bits): row 0 red,
 * 1 green, 2 blue, 3 grey, code `x` at column `x`. `alpha` is the top two
 * bits. */
[[nodiscard]] Words rampWords(std::uint32_t alpha = tenbit::opaqueAlphaBits)
{
    Words words(static_cast<std::size_t>(levels) * ramps);
    for (std::uint32_t x = 0; x < levels; ++x) {
        words[x] = tenbit::pack(x, 0, 0, alpha);
        words[levels + x] = tenbit::pack(0, x, 0, alpha);
        words[2U * levels + x] = tenbit::pack(0, 0, x, alpha);
        words[3U * levels + x] = tenbit::pack(x, x, x, alpha);
    }
    return words;
}

/* The same ramps at eight bits: 256 steps across the width, BGRA bytes. */
[[nodiscard]] std::vector<std::uint8_t> eightBitRamps()
{
    std::vector<std::uint8_t> pixels(
        static_cast<std::size_t>(levels) * ramps * 4U);
    for (std::uint32_t row = 0; row < ramps; ++row) {
        for (std::uint32_t x = 0; x < levels; ++x) {
            const auto code = static_cast<std::uint8_t>(x / 4U);
            auto* pixel = &pixels[(static_cast<std::size_t>(row) * levels + x) * 4U];
            pixel[0] = row == 2 || row == 3 ? code : 0;
            pixel[1] = row == 1 || row == 3 ? code : 0;
            pixel[2] = row == 0 || row == 3 ? code : 0;
            pixel[3] = 255;
        }
    }
    return pixels;
}

/* The texture a renderer gives: 2D, or a 2D array of one layer, which is what
 * Zink asks KosmicKrisp for when a GL texture might gain layers. */
[[nodiscard]] id<MTLTexture> tenBitTexture(id<MTLDevice> device,
    const Words& words, MTLPixelFormat format, bool oneLayerArray = false)
{
    MTLTextureDescriptor* descriptor = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:format
        width:levels
        height:ramps
        mipmapped:NO];
    if (oneLayerArray) {
        descriptor.textureType = MTLTextureType2DArray;
        descriptor.arrayLength = 1;
    }
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    require(texture != nil, "a 10-bit texture could not be made");
    [texture replaceRegion:MTLRegionMake2D(0, 0, levels, ramps)
               mipmapLevel:0
                     slice:0
                 withBytes:words.data()
               bytesPerRow:levels * 4U
             bytesPerImage:0];
    return texture;
}

/* The channels of one drawable word, by the drawable's own format. */
struct Channels {
    std::uint32_t red {};
    std::uint32_t green {};
    std::uint32_t blue {};
    std::uint32_t alpha {};
};

[[nodiscard]] Channels decode(std::uint32_t word, MTLPixelFormat format)
{
    if (format == MTLPixelFormatBGR10A2Unorm) {
        return {.red = (word >> 20U) & 0x3ffU,
            .green = (word >> 10U) & 0x3ffU,
            .blue = word & 0x3ffU,
            .alpha = word >> 30U};
    }
    require(format == MTLPixelFormatRGB10A2Unorm, "a drawable is not 10-bit");
    return {.red = tenbit::red(word),
        .green = tenbit::green(word),
        .blue = tenbit::blue(word),
        .alpha = word >> 30U};
}

/* What a row of the drawable shows of its ramp: the distinct levels of the
 * ramp's channel, the pixels that equal their right-hand neighbour, whether
 * every pixel is the code it was given, and whether the other channels stayed
 * dark. */
struct RampResult {
    std::uint32_t distinct {};
    std::uint32_t identicalNeighbours {};
    bool exact {true};
    bool othersDark {true};
    bool opaque {true};
};

[[nodiscard]] std::array<RampResult, ramps> measure(
    const std::vector<std::uint8_t>& drawn, MTLPixelFormat format)
{
    std::array<RampResult, ramps> results {};
    require(drawn.size() == static_cast<std::size_t>(levels) * ramps * 4U,
        "the drawable has another size");
    for (std::uint32_t row = 0; row < ramps; ++row) {
        std::set<std::uint32_t> seen;
        std::uint32_t previous = ~0U;
        for (std::uint32_t x = 0; x < levels; ++x) {
            std::uint32_t word = 0;
            std::memcpy(&word,
                &drawn[(static_cast<std::size_t>(row) * levels + x) * 4U], 4);
            const auto channels = decode(word, format);
            const std::uint32_t value = row == 0 ? channels.red :
                row == 1 ? channels.green : row == 2 ? channels.blue :
                channels.red;
            auto& result = results[row];
            seen.insert(value);
            if (value == previous)
                ++result.identicalNeighbours;
            previous = value;
            if (value != x)
                result.exact = false;
            if (row == 0 && (channels.green != 0 || channels.blue != 0))
                result.othersDark = false;
            if (row == 1 && (channels.red != 0 || channels.blue != 0))
                result.othersDark = false;
            if (row == 2 && (channels.red != 0 || channels.green != 0))
                result.othersDark = false;
            if (row == 3 && (channels.green != x || channels.blue != x))
                result.othersDark = false;
            if (channels.alpha != 3U)
                result.opaque = false;
        }
        results[row].distinct = static_cast<std::uint32_t>(seen.size());
    }
    return results;
}

void requireTenBitRamps(
    const std::vector<std::uint8_t>& drawn,
    MTLPixelFormat format,
    const char* path)
{
    require(tenbit::maximumCode == 1023 && uml::gpu::isTenBitPixelFormat(format),
        "the drawable is not a 10-bit format");
    const auto results = measure(drawn, format);
    std::uint32_t kept = levels;
    std::uint32_t identical = 0;
    for (const auto& result : results) {
        kept = std::min(kept, result.distinct);
        identical += result.identicalNeighbours;
        require(result.exact && result.othersDark && result.opaque,
            "a 10-bit ramp did not reach the drawable with its codes");
    }
    std::printf("ten-bit-presentation: %s: levels kept %u of %u, identical "
                "neighbours %u\n",
        path, kept, levels, identical);
    require(kept >= 1000 && identical == 0,
        "a 10-bit ramp lost levels on the way to the drawable");
}

/* The drawable of an 8-bit frame: BGRA bytes, each pixel the code it was
 * given. */
void requireEightBitRamps(
    const std::vector<std::uint8_t>& drawn, const char* path)
{
    const auto expected = eightBitRamps();
    require(drawn == expected, "an 8-bit frame changed on its way to the glass");
    (void)path;
}

[[nodiscard]] std::uint64_t surfaceBytes(id<MTLTexture> texture)
{
    IOSurfaceRef surface = texture.iosurface;
    return surface == nullptr ? 0 : IOSurfaceGetAllocSize(surface);
}

[[nodiscard]] int surfaceColourSpace(id<MTLTexture> texture)
{
    IOSurfaceRef surface = texture.iosurface;
    if (surface == nullptr)
        return -1;
    int number = -1;
    CFTypeRef value = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceColorSpace"));
    if (value != nullptr) {
        if (CFGetTypeID(value) == CFNumberGetTypeID()) {
            CFNumberGetValue(
                static_cast<CFNumberRef>(value), kCFNumberIntType, &number);
        }
        CFRelease(value);
    }
    return number;
}

/* What a drawable of a layer of `format` in `space` carries. */
[[nodiscard]] int surfaceColourSpaceOf(
    id<MTLDevice> device, MTLPixelFormat format, CGColorSpaceRef space)
{
    CAMetalLayer* scratch = [CAMetalLayer layer];
    scratch.device = device;
    scratch.pixelFormat = format;
    scratch.framebufferOnly = NO;
    scratch.drawableSize = CGSizeMake(8, 8);
    if (space != nullptr)
        scratch.colorspace = space;
    id<CAMetalDrawable> drawable = [scratch nextDrawable];
    return drawable == nil ? -1 : surfaceColourSpace(drawable.texture);
}

/* Where the frames are drawn: a view (a window's), or a layer of no window
 * (the offscreen display's, and the second screen's own). */
class Glass final {
public:
    Glass(MetalPresentation& presentation, bool layerOnly)
        : presentation_(&presentation)
    {
        device_ = (__bridge id<MTLDevice>)presentation.device();
        queue_ = [device_ newCommandQueue];
        if (layerOnly) {
            layer_ = [CapturingLayer layer];
            layer_.device = device_;
            layer_.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer_.framebufferOnly = NO;
            layer_.maximumDrawableCount = 3;
            layer_.drawableSize = CGSizeMake(levels, ramps);
            layer_.opaque = YES;
            return;
        }
        view_ = [[MTKView alloc]
            initWithFrame:NSMakeRect(0, 0, levels, ramps)
            device:device_];
        view_.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        view_.framebufferOnly = NO;
        view_.paused = YES;
        view_.enableSetNeedsDisplay = NO;
        view_.autoResizeDrawable = NO;
        view_.drawableSize = CGSizeMake(levels, ramps);
        view_.clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        delegate_ = [[TenBitDelegate alloc] init];
        delegate_.presentation = &presentation;
        view_.delegate = delegate_;
    }

    [[nodiscard]] CAMetalLayer* layer() const
    {
        if (layer_ != nil)
            return layer_;
        require([view_.layer isKindOfClass:[CAMetalLayer class]],
            "the view has no Metal layer");
        return (CAMetalLayer*)view_.layer;
    }

    [[nodiscard]] MTLPixelFormat format() const
    {
        return view_ != nil ? view_.colorPixelFormat : layer_.pixelFormat;
    }

    /* The drawable of the last draw, or nothing when the host gave the
     * layer none. */
    [[nodiscard]] id<MTLTexture> lastTexture() const
    {
        id<CAMetalDrawable> drawable =
            view_ != nil ? delegate_.drawable : layer_.lastDrawable;
        return drawable == nil ? nil : drawable.texture;
    }

    /* Draws the newest frame and returns the drawable's words; false when the
     * host gives no drawables. The draw is retried until a new frame
     * completes. */
    [[nodiscard]] bool draw(std::vector<std::uint8_t>& words)
    {
        const auto target = presentation_->statistics().presentedFrames + 1;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            if (view_ != nil) {
                delegate_.drawable = nil;
                [view_ draw];
            } else {
                layer_.lastDrawable = nil;
                presentation_->drawLayer((__bridge void*)layer_);
            }
            if (lastTexture() == nil)
                return false;
            const auto frameDeadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (presentation_->statistics().presentedFrames < target &&
                   std::chrono::steady_clock::now() < frameDeadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (presentation_->statistics().presentedFrames >= target) {
                id<MTLTexture> texture = lastTexture();
                words = uml::gpu::testing::readTexture(
                    queue_, texture, levels, ramps, levels * 4U);
                return true;
            }
        }
        require(false, "the presenter never completed a frame");
        return false;
    }

    [[nodiscard]] PresentOutcome present(
        id<MTLTexture> texture,
        const FrameDescription& description = {},
        bool tenBitAllowed = true)
    {
        auto scanout = uml::gpu::testing::wholeScanout(texture, levels, ramps);
        scanout.description = description;
        scanout.tenBitAllowed = tenBitAllowed;
        return presentation_->present(scanout);
    }

private:
    MetalPresentation* presentation_;
    id<MTLDevice> device_;
    id<MTLCommandQueue> queue_;
    MTKView* view_ {};
    TenBitDelegate* delegate_ {};
    CapturingLayer* layer_ {};
};

[[nodiscard]] FrameDescription displayP3()
{
    FrameDescription description;
    description.colorimetry = colourDisplayP3;
    return description;
}

/* The CPU framebuffer takes ramps in a 10-bit format, as the device hands
 * them over. */
void writeCpuRamps(
    MetalPresentation& presentation,
    const Words& words,
    protocol::GpuFormat format,
    const FrameDescription& description = {})
{
    const auto published = presentation.updateCpuFrame(
        description, [&](ScanoutFramebuffer& framebuffer) {
            const auto rectangle = framebuffer.update(
                {reinterpret_cast<const std::uint8_t*>(words.data()),
                    words.size() * 4U},
                levels, ramps, levels * 4U, format, 0, 0, 0, 0, levels, ramps);
            return rectangle.width != 0;
        });
    require(published, "the CPU frame was not published");
}

[[nodiscard]] protocol::GpuFormat privateFormat(std::uint32_t code)
{
    return static_cast<protocol::GpuFormat>(code);
}

/* Each path to the glass, once through a view and once through a layer. */
void glassPaths(id<MTLDevice> device, bool& hostGaveDrawables)
{
    for (const bool layerOnly : {false, true}) {
        for (const bool wide : {false, true}) {
            const char* where = layerOnly ?
                (wide ? "layer, Display P3" : "layer, sRGB") :
                (wide ? "view, Display P3" : "view, sRGB");
            const auto description = wide ? displayP3() : FrameDescription {};

            /* A renderer's texture, 2D or a one-layer array. */
            for (const bool array : {false, true}) {
                MetalPresentation presentation(levels, ramps);
                Glass glass(presentation, layerOnly);
                std::vector<std::uint8_t> drawn;
                for (const auto format :
                    {MTLPixelFormatRGB10A2Unorm, MTLPixelFormatBGR10A2Unorm}) {
                    /* BGR10A2 holds blue in the low bits: its texels are
                     * the same colours with the words swapped. */
                    Words words = rampWords();
                    if (format == MTLPixelFormatBGR10A2Unorm) {
                        for (auto& word : words) {
                            word = tenbit::pack(tenbit::blue(word),
                                tenbit::green(word), tenbit::red(word));
                        }
                    }
                    require(glass.present(
                                tenBitTexture(device, words, format, array),
                                description) != PresentOutcome::unsupported,
                        "a 10-bit texture was refused");
                    if (!glass.draw(drawn)) {
                        std::fputs("ten-bit-presentation: no drawables on "
                                   "this host; the glass cases are skipped\n",
                            stderr);
                        hostGaveDrawables = false;
                        return;
                    }
                    require(glass.format() == MTLPixelFormatBGR10A2Unorm,
                        "the glass was not given a drawable of ten bits");
                    const auto drawableFormat = glass.lastTexture().pixelFormat;
                    require(drawableFormat == MTLPixelFormatBGR10A2Unorm,
                        "the drawable is not BGR10A2Unorm");
                    char path[96];
                    std::snprintf(path, sizeof(path), "%s, %s %s", where,
                        array ? "one-layer array" : "texture",
                        format == MTLPixelFormatRGB10A2Unorm ? "RGB10A2" :
                                                               "BGR10A2");
                    requireTenBitRamps(drawn, drawableFormat, path);
                }
                const auto statistics = presentation.statistics();
                require(statistics.drawableFormatWrites == 1,
                    "the layer's format was written more than once for a "
                    "run of 10-bit frames");
                require(statistics.tenBitFrames == 2 &&
                        statistics.scanoutPasses == statistics.presentedFrames,
                    "the 10-bit frames were not drawn in one pass each");
                if (wide) {
                    /* The tag of the layer survives the format. */
                    CGColorSpaceRef p3 =
                        CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
                    const int expected = surfaceColourSpaceOf(
                        device, MTLPixelFormatBGR10A2Unorm, p3);
                    CFRelease(p3);
                    const int plain = surfaceColourSpaceOf(
                        device, MTLPixelFormatBGR10A2Unorm, nullptr);
                    if (expected != -1 && plain != -1 && expected != plain) {
                        require(surfaceColourSpace(glass.lastTexture()) ==
                                expected,
                            "the 10-bit drawable did not carry Display P3");
                    }
                }
            }

            /* The CPU framebuffer, with both private formats (the X2 words
             * carry no alpha, and the drawable is opaque all the same). */
            for (const auto format : {protocol::gpuFormatUmlR10G10B10A2,
                     protocol::gpuFormatUmlR10G10B10X2}) {
                MetalPresentation presentation(levels, ramps);
                Glass glass(presentation, layerOnly);
                std::vector<std::uint8_t> drawn;
                const bool x2 = format == protocol::gpuFormatUmlR10G10B10X2;
                writeCpuRamps(presentation, rampWords(x2 ? 0U : tenbit::opaqueAlphaBits),
                    privateFormat(format), description);
                require(presentation.framebuffer().depth() == FrameDepth::ten,
                    "the framebuffer did not keep ten bits");
                /* The pass of ten bits is built by the frame that needs it,
                 * on the thread that wrote it, not by the draw. */
                require(presentation.statistics().tenBitPassBuilds == 1,
                    "the CPU frame of ten bits did not build its pass");
                if (!glass.draw(drawn)) {
                    hostGaveDrawables = false;
                    return;
                }
                char path[96];
                std::snprintf(path, sizeof(path), "%s, CPU fallback %s", where,
                    x2 ? "XBGR2101010" : "ABGR2101010");
                requireTenBitRamps(drawn, glass.lastTexture().pixelFormat, path);

                /* An 8-bit frame after it is drawn at 8 bits, and every
                 * code is the one it was given. */
                const auto eight = eightBitRamps();
                const auto published = presentation.updateCpuFrame(
                    description, [&](ScanoutFramebuffer& framebuffer) {
                        const auto rectangle = framebuffer.update(
                            eight, levels, ramps, levels * 4U,
                            protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0,
                            levels, ramps);
                        return rectangle.width != 0;
                    });
                require(published, "the 8-bit frame was not published");
                require(presentation.framebuffer().depth() == FrameDepth::eight,
                    "the framebuffer stayed at ten bits");
                require(glass.draw(drawn), "no drawable for the 8-bit frame");
                require(glass.format() == MTLPixelFormatBGRA8Unorm &&
                        glass.lastTexture().pixelFormat ==
                            MTLPixelFormatBGRA8Unorm,
                    "the drawable did not turn back to 8 bits");
                requireEightBitRamps(drawn, where);
                const auto statistics = presentation.statistics();
                require(statistics.drawableFormatWrites == 2 &&
                        statistics.tenBitFrames == 1 &&
                        statistics.scanoutPasses == 2,
                    "a change of depth wrote the format more than once");
            }
        }
    }
}

/* A run of 8-bit frames: not one changed code, not one write of the layer's
 * format, one pass a frame, and no pass of ten bits ever built. */
void eightBitFramesAreUnchanged(id<MTLDevice> device, bool& hostGaveDrawables)
{
    for (const bool layerOnly : {false, true}) {
        for (const bool cpu : {false, true}) {
            MetalPresentation presentation(levels, ramps);
            Glass glass(presentation, layerOnly);
            std::vector<std::uint8_t> drawn;
            const auto eight = eightBitRamps();
            for (int frame = 0; frame < 3; ++frame) {
                if (cpu) {
                    const auto published = presentation.updateCpuFrame(
                        {}, [&](ScanoutFramebuffer& framebuffer) {
                            const auto rectangle = framebuffer.update(
                                eight, levels, ramps, levels * 4U,
                                protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0,
                                levels, ramps);
                            return rectangle.width != 0;
                        });
                    require(published, "the 8-bit frame was not published");
                } else {
                    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(
                        device, levels, ramps);
                    uml::gpu::testing::writeTexture(texture, eight);
                    require(glass.present(texture) != PresentOutcome::unsupported,
                        "an 8-bit texture was refused");
                }
                if (!glass.draw(drawn)) {
                    hostGaveDrawables = false;
                    return;
                }
                requireEightBitRamps(drawn, "8-bit");
                require(glass.format() == MTLPixelFormatBGRA8Unorm &&
                        glass.lastTexture().pixelFormat ==
                            MTLPixelFormatBGRA8Unorm,
                    "an 8-bit frame changed the drawable's format");
            }
            const auto statistics = presentation.statistics();
            require(statistics.tenBitFrames == 0 &&
                    statistics.drawableFormatWrites == 0 &&
                    statistics.tenBitPassBuilds == 0 &&
                    statistics.scanoutPasses == statistics.presentedFrames &&
                    statistics.presentedFrames == 3,
                "an 8-bit run counted ten-bit work or an extra pass");
            std::printf("ten-bit-presentation: 8-bit %s/%s: ten-bit frames %llu, "
                        "format writes %llu, passes %llu of %llu frames\n",
                layerOnly ? "layer" : "view", cpu ? "CPU" : "texture",
                static_cast<unsigned long long>(statistics.tenBitFrames),
                static_cast<unsigned long long>(statistics.drawableFormatWrites),
                static_cast<unsigned long long>(statistics.scanoutPasses),
                static_cast<unsigned long long>(statistics.presentedFrames));
        }
    }
}

/* What the drawable costs at ten bits against eight, in memory: the same
 * surface, whichever the format. */
void aTenBitDrawableCostsNoMoreMemory(id<MTLDevice> device, bool& hostGaveDrawables)
{
    MetalPresentation presentation(levels, ramps);
    Glass glass(presentation, false);
    std::vector<std::uint8_t> drawn;
    id<MTLTexture> eight =
        uml::gpu::testing::sharedTexture(device, levels, ramps);
    uml::gpu::testing::writeTexture(eight, eightBitRamps());
    require(glass.present(eight) != PresentOutcome::unsupported,
        "an 8-bit texture was refused");
    if (!glass.draw(drawn)) {
        hostGaveDrawables = false;
        return;
    }
    const auto eightBytes = surfaceBytes(glass.lastTexture());
    require(glass.present(tenBitTexture(device, rampWords(),
                MTLPixelFormatRGB10A2Unorm)) != PresentOutcome::unsupported,
        "a 10-bit texture was refused");
    require(glass.draw(drawn), "no drawable for the 10-bit frame");
    const auto tenBytes = surfaceBytes(glass.lastTexture());
    std::printf("ten-bit-presentation: drawable surface %llu bytes at 8 bits, "
                "%llu at 10 bits\n",
        static_cast<unsigned long long>(eightBytes),
        static_cast<unsigned long long>(tenBytes));
    require(eightBytes != 0 && tenBytes <= eightBytes,
        "a 10-bit drawable's surface is larger than an 8-bit one's");
    require(glass.lastTexture().width == levels &&
            glass.lastTexture().height == ramps,
        "the drawable has another size");
}

/* The layer is given back as it was when the presentation stops. */
void theLayerIsGivenBackAtStop(id<MTLDevice> device, bool& hostGaveDrawables)
{
    for (const bool layerOnly : {false, true}) {
        MetalPresentation presentation(levels, ramps);
        Glass glass(presentation, layerOnly);
        std::vector<std::uint8_t> drawn;
        require(glass.present(tenBitTexture(device, rampWords(),
                    MTLPixelFormatRGB10A2Unorm)) != PresentOutcome::unsupported,
            "a 10-bit texture was refused");
        if (!glass.draw(drawn)) {
            hostGaveDrawables = false;
            return;
        }
        require(glass.format() == MTLPixelFormatBGR10A2Unorm,
            "the glass was not turned to ten bits");
        presentation.shutdown();
        require(glass.format() == MTLPixelFormatBGRA8Unorm,
            "the glass was not given back at stop");
    }
}

/* One MTKView drawable is not asked for before the format is written: a frame
 * that turns the layer to ten bits is drawn into a drawable of ten bits. A
 * blank frame has no depth and leaves the layer as it is. */
void aBlankFrameLeavesTheFormat(id<MTLDevice> device, bool& hostGaveDrawables)
{
    MetalPresentation presentation(levels, ramps);
    Glass glass(presentation, false);
    std::vector<std::uint8_t> drawn;
    require(glass.present(tenBitTexture(device, rampWords(),
                MTLPixelFormatRGB10A2Unorm)) != PresentOutcome::unsupported,
        "a 10-bit texture was refused");
    if (!glass.draw(drawn)) {
        hostGaveDrawables = false;
        return;
    }
    /* A resize makes a blank CPU frame. */
    require(presentation.resize(levels, ramps + 2U),
        "the presentation was not resized");
    const auto writes = presentation.statistics().drawableFormatWrites;
    (void)glass.draw(drawn);
    require(presentation.statistics().drawableFormatWrites == writes &&
            glass.format() == MTLPixelFormatBGR10A2Unorm,
        "a blank frame wrote the layer's format");
}

[[nodiscard]] bool equalsRule(const std::uint8_t* bgra, std::uint32_t row,
    std::uint32_t x);

/* A texture that holds ten bits behind a scanout the guest declared in an 8-bit
 * format (a Venus guest names the format it likes, whatever its image holds)
 * is shown as it was before the 10-bit scanout: at 8 bits, in a drawable that
 * stays BGRA8Unorm with no write of the layer's format, no pass of ten bits
 * built and not a ten-bit frame counted, and the pixels are the ones the
 * rule gives. The next frame the guest declared at ten bits has the drawable
 * of ten bits, and one that was not turns it back.
 * Mutant: the scanout's permission is not looked at. */
void aTextureOfAnEightBitScanoutIsShownAtEightBits(
    id<MTLDevice> device, bool& hostGaveDrawables)
{
    for (const bool layerOnly : {false, true}) {
        MetalPresentation presentation(levels, ramps);
        Glass glass(presentation, layerOnly);
        std::vector<std::uint8_t> drawn;
        for (int frame = 0; frame < 2; ++frame) {
            require(glass.present(tenBitTexture(device, rampWords(),
                        MTLPixelFormatRGB10A2Unorm), {}, false) !=
                    PresentOutcome::unsupported,
                "a 10-bit texture of an 8-bit scanout was refused");
            if (!glass.draw(drawn)) {
                hostGaveDrawables = false;
                return;
            }
            require(glass.format() == MTLPixelFormatBGRA8Unorm &&
                    glass.lastTexture().pixelFormat == MTLPixelFormatBGRA8Unorm,
                "a texture of an 8-bit scanout changed the drawable's format");
            for (std::uint32_t row = 0; row < ramps; ++row) {
                for (std::uint32_t x = 0; x < levels; ++x) {
                    require(equalsRule(&drawn[(row * levels + x) * 4U], row, x),
                        "a texture of an 8-bit scanout was not rounded once");
                }
            }
        }
        auto statistics = presentation.statistics();
        require(statistics.tenBitFrames == 0 &&
                statistics.drawableFormatWrites == 0 &&
                statistics.tenBitPassBuilds == 0,
            "a texture of an 8-bit scanout counted ten-bit work");
        /* The same texture behind a scanout declared at ten bits, and back. */
        require(glass.present(tenBitTexture(device, rampWords(),
                    MTLPixelFormatRGB10A2Unorm)) != PresentOutcome::unsupported,
            "a texture of a 10-bit scanout was refused");
        require(glass.draw(drawn) &&
                glass.lastTexture().pixelFormat == MTLPixelFormatBGR10A2Unorm,
            "a texture of a 10-bit scanout was not drawn at ten bits");
        require(glass.present(tenBitTexture(device, rampWords(),
                    MTLPixelFormatRGB10A2Unorm), {}, false) !=
                PresentOutcome::unsupported,
            "a 10-bit texture of an 8-bit scanout was refused again");
        require(glass.draw(drawn) &&
                glass.lastTexture().pixelFormat == MTLPixelFormatBGRA8Unorm,
            "the drawable did not turn back to 8 bits");
        statistics = presentation.statistics();
        require(statistics.tenBitFrames == 1 &&
                statistics.drawableFormatWrites == 2 &&
                statistics.tenBitPassBuilds == 1,
            "the change of the scanout's depth was counted wrongly");
    }
}

/* The rounding of the pixels that stay at 8 bits: the mirror's frames and a
 * presented capture are the GPU's store of the sampled code into an 8-bit
 * target, which must be the rule's code for all 1024 codes of every ramp. */
[[nodiscard]] bool equalsRule(const std::uint8_t* bgra, std::uint32_t row,
    std::uint32_t x)
{
    const std::uint8_t expected = tenbit::toEight(x);
    const std::uint8_t b = bgra[0], g = bgra[1], r = bgra[2];
    switch (row) {
    case 0: return r == expected && g == 0 && b == 0;
    case 1: return g == expected && r == 0 && b == 0;
    case 2: return b == expected && r == 0 && g == 0;
    default: return r == expected && g == expected && b == expected;
    }
}

struct MirrorFrames {
    std::mutex mutex;
    std::vector<std::uint8_t> pixels;
    std::uint32_t width {};
    std::uint32_t height {};
    std::uint64_t count {};

    static void sink(void* context, void* pixelBuffer) noexcept
    {
        auto& frames = *static_cast<MirrorFrames*>(context);
        const auto buffer = static_cast<CVPixelBufferRef>(pixelBuffer);
        if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) !=
            kCVReturnSuccess) {
            return;
        }
        const auto width = static_cast<std::uint32_t>(CVPixelBufferGetWidth(buffer));
        const auto height = static_cast<std::uint32_t>(CVPixelBufferGetHeight(buffer));
        const auto stride = CVPixelBufferGetBytesPerRow(buffer);
        const auto* base =
            static_cast<const std::uint8_t*>(CVPixelBufferGetBaseAddress(buffer));
        std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4U);
        for (std::uint32_t row = 0; row < height; ++row) {
            std::memcpy(&pixels[static_cast<std::size_t>(row) * width * 4U],
                base + static_cast<std::size_t>(row) * stride,
                static_cast<std::size_t>(width) * 4U);
        }
        CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        std::lock_guard lock(frames.mutex);
        frames.pixels = std::move(pixels);
        frames.width = width;
        frames.height = height;
        ++frames.count;
    }
};

void requireRoundedRamps(const std::vector<std::uint8_t>& bgra, const char* path)
{
    require(bgra.size() == static_cast<std::size_t>(levels) * ramps * 4U,
        "a rounded frame has another size");
    std::uint32_t wrong = 0;
    for (std::uint32_t row = 0; row < ramps; ++row) {
        for (std::uint32_t x = 0; x < levels; ++x) {
            if (!equalsRule(
                    &bgra[(static_cast<std::size_t>(row) * levels + x) * 4U],
                    row, x)) {
                ++wrong;
            }
        }
    }
    std::printf("ten-bit-presentation: %s: %u of %u codes differ from the rule\n",
        path, wrong, levels * ramps);
    require(wrong == 0, "the 8-bit pixels differ from the one rounding rule");
}

void theMirrorRoundsOnce(id<MTLDevice> device)
{
    for (const bool cpu : {false, true}) {
        MetalPresentation presentation(levels, ramps);
        MirrorFrames frames;
        uml::gpu::setFrameTap(&MirrorFrames::sink, &frames,
            {.maximumWidth = levels, .framesPerSecond = 60});
        if (cpu) {
            writeCpuRamps(presentation, rampWords(),
                privateFormat(protocol::gpuFormatUmlR10G10B10A2));
        } else {
            /* The scanout names the texture by pointer: this keeps it. */
            const auto texture =
                tenBitTexture(device, rampWords(), MTLPixelFormatRGB10A2Unorm);
            auto scanout = uml::gpu::testing::wholeScanout(texture, levels, ramps);
            require(presentation.present(scanout) != PresentOutcome::unsupported,
                "a 10-bit texture was refused");
        }
        const bool arrived = uml::testing::waitUntil(
            [&] {
                std::lock_guard lock(frames.mutex);
                return frames.count != 0 && frames.width == levels &&
                    frames.height == ramps;
            },
            std::chrono::seconds(30), std::chrono::milliseconds(5));
        require(arrived, "the mirror delivered no frame of the ramps");
        std::vector<std::uint8_t> pixels;
        {
            std::lock_guard lock(frames.mutex);
            pixels = frames.pixels;
        }
        requireRoundedRamps(pixels, cpu ? "mirror, CPU frame" : "mirror, texture");
        uml::gpu::setFrameTap(nullptr, nullptr, {});
        presentation.shutdown();
    }
}

struct Captured {
    CaptureStatus status {CaptureStatus::failed};
    CaptureFrame frame;
};

[[nodiscard]] Captured capture(
    MetalPresentation& presentation,
    CaptureGeometry geometry,
    uml::gpu::DisplaySize drawable = {})
{
    auto done = std::make_shared<std::atomic_bool>(false);
    auto result = std::make_shared<Captured>();
    presentation.captureFrame(geometry, drawable, {},
        [done, result](CaptureStatus status, CaptureFrame frame) {
            result->status = status;
            result->frame = std::move(frame);
            done->store(true, std::memory_order_release);
        });
    require(uml::testing::waitUntil(
                [&] { return done->load(std::memory_order_acquire); },
                std::chrono::seconds(30), std::chrono::milliseconds(2)),
        "a capture never completed");
    return std::move(*result);
}

/* The PNG a capture is written as, decoded: BGRA bytes of the sRGB image. */
[[nodiscard]] std::vector<std::uint8_t> decodePng(
    const std::vector<std::uint8_t>& png)
{
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, png.data(),
        static_cast<CFIndex>(png.size()));
    CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
    CGImageRef image = source == nullptr ? nullptr :
        CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    require(image != nullptr, "the PNG could not be decoded");
    require(CGImageGetWidth(image) == levels && CGImageGetHeight(image) == ramps,
        "the PNG has another size");
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(levels) * ramps * 4U);
    CGContextRef context = CGBitmapContextCreate(bytes.data(), levels, ramps, 8,
        levels * 4U, space,
        static_cast<CGBitmapInfo>(kCGBitmapByteOrder32Little) |
            static_cast<CGBitmapInfo>(kCGImageAlphaNoneSkipFirst));
    CGContextDrawImage(context, CGRectMake(0, 0, levels, ramps), image);
    CGContextRelease(context);
    CGColorSpaceRelease(space);
    CGImageRelease(image);
    CFRelease(source);
    CFRelease(data);
    return bytes;
}

void capturesRoundOnce(id<MTLDevice> device)
{
    for (const bool cpu : {false, true}) {
        MetalPresentation presentation(levels, ramps);
        const char* source = cpu ? "CPU frame" : "texture";
        if (cpu) {
            writeCpuRamps(presentation, rampWords(),
                privateFormat(protocol::gpuFormatUmlR10G10B10A2));
        } else {
            /* The scanout names the texture by pointer: this keeps it. */
            const auto texture =
                tenBitTexture(device, rampWords(), MTLPixelFormatRGB10A2Unorm);
            auto scanout = uml::gpu::testing::wholeScanout(texture, levels, ramps);
            require(presentation.present(scanout) != PresentOutcome::unsupported,
                "a 10-bit texture was refused");
        }

        /* The guest's own pixels: the words, unrounded, for the one place
         * that rounds them (the writer). */
        auto scanoutCapture = capture(presentation, CaptureGeometry::scanout);
        require(scanoutCapture.status == CaptureStatus::captured,
            "a scanout capture of a 10-bit frame failed");
        const auto& frame = scanoutCapture.frame;
        require(uml::gpu::frameDepthOf(frame.format) == FrameDepth::ten &&
                frame.width == levels && frame.height == ramps,
            "a scanout capture of a 10-bit frame is not words");
        const auto expected = rampWords();
        std::uint32_t different = 0;
        for (std::uint32_t row = 0; row < ramps; ++row) {
            for (std::uint32_t x = 0; x < levels; ++x) {
                std::uint32_t word = 0;
                std::memcpy(&word,
                    &frame.pixels[row * frame.rowBytes + 4U * x], 4);
                if ((word & 0x3fffffffU) !=
                    (expected[row * levels + x] & 0x3fffffffU)) {
                    ++different;
                }
            }
        }
        std::printf("ten-bit-presentation: scanout capture, %s: %u of %u words "
                    "differ\n", source, different, levels * ramps);
        require(different == 0, "a scanout capture changed a 10-bit code");

        /* The file: 8 bits, by the one rule. */
        const auto written = uml::gpu::encodeCapture(
            frame.image(), frame.encoding, CaptureGeometry::scanout);
        require(written.status == CaptureStatus::captured,
            "the PNG of a 10-bit frame was not written");
        requireRoundedRamps(decodePng(written.png),
            cpu ? "PNG, CPU frame" : "PNG, texture");

        /* As the view shows it: the pass into an 8-bit target. */
        auto presented = capture(presentation, CaptureGeometry::presented,
            {levels, ramps});
        require(presented.status == CaptureStatus::captured,
            "a presented capture of a 10-bit frame failed");
        require(uml::gpu::frameDepthOf(presented.frame.format) == FrameDepth::eight,
            "a presented capture is not 8-bit");
        requireRoundedRamps(presented.frame.pixels,
            cpu ? "presented capture, CPU frame" : "presented capture, texture");
        presentation.shutdown();
    }
}

} // namespace

int main()
{
    /* A failure that kills the process still shows how far it got. */
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (device == nil) {
            std::fputs("ten-bit-presentation: no Metal device\n", stderr);
            return skipped;
        }
        try {
            bool hostGaveDrawables = true;
            glassPaths(device, hostGaveDrawables);
            if (hostGaveDrawables)
                eightBitFramesAreUnchanged(device, hostGaveDrawables);
            if (hostGaveDrawables)
                aTenBitDrawableCostsNoMoreMemory(device, hostGaveDrawables);
            if (hostGaveDrawables)
                theLayerIsGivenBackAtStop(device, hostGaveDrawables);
            if (hostGaveDrawables)
                aBlankFrameLeavesTheFormat(device, hostGaveDrawables);
            if (hostGaveDrawables)
                aTextureOfAnEightBitScanoutIsShownAtEightBits(
                    device, hostGaveDrawables);
            theMirrorRoundsOnce(device);
            capturesRoundOnce(device);
            if (!hostGaveDrawables)
                return skipped;
        } catch (const std::exception& error) {
            std::fprintf(stderr, "ten-bit-presentation: %s\n", error.what());
            return 1;
        }
    }
    std::puts("ten-bit-presentation: ok");
    return 0;
}

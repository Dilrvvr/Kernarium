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
 *    mirror's 8-bit pixels (the GPU's store, for all 1024 codes), and the
 *    pixels and the PNG of a capture of a texture that the guest declared
 *    in an 8-bit scanout;
 *  - what a capture keeps: the ten bits of a frame the glass shows at ten,
 *    as words (scanout) or as the view draws them (presented, at several
 *    aspects and turns), and a 16-bit PNG whose samples are the codes scaled
 *    by 65535 / 1023, read from the file's own bytes;
 *  - what an 8-bit frame costs: not one changed code, no format write, one
 *    pass a frame, and a drawable of the same size in memory;
 *  - the layer's format follows the depth, once a change, and goes back when
 *    the presentation stops. */

#include "capture_writer.hpp"
#include "frame_tap.hpp"
#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "metal_scanout_shader.hpp"
#include "png_samples.hpp"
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
[[nodiscard]] id<MTLTexture> tenBitTexture(id<MTLDevice> device, const Words& words,
    MTLPixelFormat format, bool oneLayerArray = false, std::uint32_t width = levels,
    std::uint32_t height = ramps) {
    MTLTextureDescriptor* descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                           width:width
                                                          height:height
                                                       mipmapped:NO];
    if (oneLayerArray) {
        descriptor.textureType = MTLTextureType2DArray;
        descriptor.arrayLength = 1;
    }
    descriptor.storageMode = MTLStorageModeShared;
    descriptor.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor];
    require(texture != nil, "a 10-bit texture could not be made");
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, height)
               mipmapLevel:0
                     slice:0
                 withBytes:words.data()
               bytesPerRow:width * 4U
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

/* The drawable of an 8-bit frame drawn on a drawable that kept its ten bits
 * (the glass of a run that has had a frame of ten): each pixel's ten-bit code
 * is the one its 8-bit code gives, and one rounding brings every one of the
 * 256 codes of every channel back. The codes on the glass are the codes the
 * guest wrote. */
void requireEightBitCodesOnATenBitDrawable(
    const std::vector<std::uint8_t>& drawn, const char* path)
{
    require(drawn.size() == static_cast<std::size_t>(levels) * ramps * 4U,
        "the drawable has another size");
    const auto expected = eightBitRamps();
    std::array<bool, 256> seen {};
    for (std::size_t pixel = 0; pixel < static_cast<std::size_t>(levels) * ramps;
         ++pixel) {
        std::uint32_t word = 0;
        std::memcpy(&word, &drawn[pixel * 4U], 4);
        const auto channels = decode(word, MTLPixelFormatBGR10A2Unorm);
        const std::uint32_t ten[3] = {channels.blue, channels.green, channels.red};
        for (std::size_t channel = 0; channel < 3; ++channel) {
            const std::uint32_t code = expected[pixel * 4U + channel];
            /* The code the store gives an 8-bit value is the nearest of the
             * ten-bit ones, and it rounds back to the value it was. */
            const std::uint32_t nearest = (code * 1023U + 127U) / 255U;
            require(ten[channel] == nearest,
                "an 8-bit code did not reach a ten-bit drawable as its nearest ten-bit code");
            require((ten[channel] * 255U + 511U) / 1023U == code,
                "an 8-bit code did not come back from a ten-bit drawable");
            if (pixel / levels == 3 && channel == 2)
                seen[code] = true;
        }
        require(channels.alpha == 3U, "an 8-bit frame is not opaque on a ten-bit drawable");
    }
    for (const bool code : seen)
        require(code, "an 8-bit code of the grey ramp did not reach the drawable");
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
    Glass(MetalPresentation& presentation, bool layerOnly,
        uml::gpu::DisplaySize size = {levels, ramps})
        : presentation_(&presentation), size_(size) {
        device_ = (__bridge id<MTLDevice>)presentation.device();
        queue_ = [device_ newCommandQueue];
        if (layerOnly) {
            layer_ = [CapturingLayer layer];
            layer_.device = device_;
            layer_.pixelFormat = MTLPixelFormatBGRA8Unorm;
            layer_.framebufferOnly = NO;
            layer_.maximumDrawableCount = 3;
            layer_.drawableSize = CGSizeMake(size.width, size.height);
            layer_.opaque = YES;
            return;
        }
        view_ = [[MTKView alloc] initWithFrame:NSMakeRect(0, 0, size.width, size.height)
                                        device:device_];
        view_.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        view_.framebufferOnly = NO;
        view_.paused = YES;
        view_.enableSetNeedsDisplay = NO;
        view_.autoResizeDrawable = NO;
        view_.drawableSize = CGSizeMake(size.width, size.height);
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
                    queue_, texture, size_.width, size_.height, size_.width * 4U);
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
        auto scanout = uml::gpu::testing::wholeScanout(texture,
            static_cast<std::uint32_t>(texture.width), static_cast<std::uint32_t>(texture.height));
        scanout.description = description;
        scanout.tenBitAllowed = tenBitAllowed;
        return presentation_->present(scanout);
    }

private:
    MetalPresentation* presentation_;
    uml::gpu::DisplaySize size_;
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

/* The CPU framebuffer takes words of a 10-bit format, as the device hands
 * them over. */
void writeCpuWords(MetalPresentation& presentation, const Words& words, std::uint32_t width,
    std::uint32_t height, protocol::GpuFormat format, const FrameDescription& description = {}) {
    const auto published =
        presentation.updateCpuFrame(description, [&](ScanoutFramebuffer& framebuffer) {
            const auto rectangle = framebuffer.update(
                {reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4U}, width,
                height, width * 4U, format, 0, 0, 0, 0, width, height);
            return rectangle.width != 0;
        });
    require(published, "the CPU frame was not published");
}

void writeCpuRamps(MetalPresentation& presentation, const Words& words, protocol::GpuFormat format,
    const FrameDescription& description = {}) {
    writeCpuWords(presentation, words, levels, ramps, format, description);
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
                /* The drawable took ten bits once and keeps them: the 8-bit
                 * frame is drawn on it with the codes it was given. */
                require(glass.format() == MTLPixelFormatBGR10A2Unorm &&
                        glass.lastTexture().pixelFormat ==
                            MTLPixelFormatBGR10A2Unorm,
                    "an 8-bit frame turned the drawable back to 8 bits");
                requireEightBitCodesOnATenBitDrawable(drawn, where);
                const auto statistics = presentation.statistics();
                require(statistics.drawableFormatWrites == 1 &&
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

/* The 16-bit code of a 10-bit code, as exact rational rounding (round half
 * up of 65535 code / 1023: there is no tie), not the writer's expression. */
[[nodiscard]] std::uint32_t sixteenOf(std::uint32_t code) {
    return (2U * 65535U * code + 1023U) / 2046U;
}

/* The words of a capture (private order, rows of its own stride) as pairs
 * of codes: the code of `channel` (0 red, 1 green, 2 blue) at x, y. */
[[nodiscard]] std::uint32_t codeOf(
    const CaptureFrame& frame, std::uint32_t x, std::uint32_t y, unsigned channel) {
    std::uint32_t word = 0;
    std::memcpy(&word, &frame.pixels[y * frame.rowBytes + 4U * x], 4);
    return channel == 0 ? tenbit::red(word)
        : channel == 1  ? tenbit::green(word)
                        : tenbit::blue(word);
}

/* The red, green and blue values at x, y of a capture of either depth: the
 * 10-bit codes of a frame of words, the bytes of an 8-bit BGRA frame. */
[[nodiscard]] std::array<std::uint32_t, 3> pixelOf(
    const CaptureFrame& frame, std::uint32_t x, std::uint32_t y) {
    if (uml::gpu::frameDepthOf(frame.format) == FrameDepth::ten)
        return {codeOf(frame, x, y, 0), codeOf(frame, x, y, 1), codeOf(frame, x, y, 2)};
    require(frame.format == protocol::GpuFormat::b8g8r8a8Unorm, "an 8-bit capture is not BGRA");
    const std::uint8_t* bytes = &frame.pixels[y * frame.rowBytes + 4U * x];
    return {bytes[2], bytes[1], bytes[0]};
}

/* The four ramps in a frame of words: every code of every ramp is the one it
 * was given, none is merged with its neighbour. */
void requireRampWords(const CaptureFrame& frame, const char* path) {
    require(uml::gpu::frameDepthOf(frame.format) == FrameDepth::ten && frame.width == levels &&
            frame.height == ramps,
        "a capture of a 10-bit frame is not words of the frame's size");
    const auto expected = rampWords();
    std::uint32_t different = 0;
    for (std::uint32_t row = 0; row < ramps; ++row) {
        for (std::uint32_t x = 0; x < levels; ++x) {
            std::uint32_t word = 0;
            std::memcpy(&word, &frame.pixels[row * frame.rowBytes + 4U * x], 4);
            if ((word & 0x3fffffffU) != (expected[row * levels + x] & 0x3fffffffU))
                ++different;
        }
    }
    std::printf(
        "ten-bit-presentation: %s: %u of %u words differ\n", path, different, levels * ramps);
    require(different == 0, "a capture changed a 10-bit code");
}

/* The 16-bit file of the four ramps: all 1024 codes of each, scaled, with no
 * two of a ramp sharing a sample. */
void requireSixteenBitRamps(const CaptureFrame& frame, CaptureGeometry geometry, const char* path) {
    const auto written = uml::gpu::encodeCapture(frame.image(), frame.encoding, geometry);
    require(written.status == CaptureStatus::captured, "the ramps were not written");
    const auto raw = uml::testing::decodeRawPng(written.png);
    require(raw.error == nullptr && raw.depth == 16 && raw.width == levels && raw.height == ramps,
        "the PNG of the ramps is not 16 bits at the ramps' size");
    std::uint32_t kept = levels;
    for (std::uint32_t row = 0; row < ramps; ++row) {
        std::set<std::uint32_t> seen;
        for (std::uint32_t x = 0; x < levels; ++x) {
            const unsigned channel = row == 3 ? 0U : row;
            for (unsigned other = 0; other < 3; ++other) {
                const bool lit = row == 3 || other == channel;
                require(raw.sample(x, row, other) == (lit ? sixteenOf(x) : 0U),
                    "a sample of a ramp is not the code's scaled value");
            }
            seen.insert(raw.sample(x, row, channel));
        }
        kept = std::min<std::uint32_t>(kept, static_cast<std::uint32_t>(seen.size()));
    }
    std::printf("ten-bit-presentation: %s: PNG samples kept %u of %u levels\n", path, kept, levels);
    require(kept == levels, "the 16-bit file lost a level of a ramp");
}

/* The words of Metal's BGR10A2Unorm texture (red in bits 20-29, blue in 0-9)
 * that show the same colours as the private words (red in 0-9, blue in
 * 20-29): red and blue exchanged, green and alpha where they are. */
[[nodiscard]] Words bgrWords(const Words& words) {
    Words swapped(words.size());
    for (std::size_t i = 0; i < words.size(); ++i) {
        const std::uint32_t word = words[i];
        swapped[i] = (word & 0xc00ffc00U) | ((word >> 20U) & 0x3ffU) | ((word & 0x3ffU) << 20U);
    }
    return swapped;
}

/* A scanout capture keeps the guest's words, whatever holds them (a CPU frame,
 * an RGB10A2 or a BGR10A2 texture, which is read in the private order of
 * channels), and the file of it is 16 bits with every code of every ramp. */
void scanoutCapturesKeepTenBits(id<MTLDevice> device) {
    struct Source {
        const char* name;
        bool cpu;
        MTLPixelFormat format;
    };
    const std::array<Source, 3> sources{{
        {"CPU frame", true, MTLPixelFormatInvalid},
        {"RGB10A2 texture", false, MTLPixelFormatRGB10A2Unorm},
        {"BGR10A2 texture", false, MTLPixelFormatBGR10A2Unorm},
    }};
    for (const auto& source : sources) {
        MetalPresentation presentation(levels, ramps);
        if (source.cpu) {
            writeCpuRamps(presentation, rampWords(),
                privateFormat(protocol::gpuFormatUmlR10G10B10A2));
        } else {
            /* The scanout names the texture by pointer: this keeps it. */
            const auto texture = tenBitTexture(device,
                source.format == MTLPixelFormatBGR10A2Unorm ? bgrWords(rampWords()) : rampWords(),
                source.format);
            auto scanout = uml::gpu::testing::wholeScanout(texture, levels, ramps);
            require(presentation.present(scanout) != PresentOutcome::unsupported,
                "a 10-bit texture was refused");
        }
        auto taken = capture(presentation, CaptureGeometry::scanout);
        require(taken.status == CaptureStatus::captured, "a capture of a 10-bit frame failed");
        char path[96];
        std::snprintf(path, sizeof(path), "scanout capture, %s", source.name);
        requireRampWords(taken.frame, path);
        require(taken.frame.encoding.bitDepth == 10 &&
                taken.frame.encoding.primaries == uml::gpu::CapturePrimaries::srgb,
            "a capture of a 10-bit sRGB frame is not a ten-bit sRGB encoding");
        requireSixteenBitRamps(taken.frame, CaptureGeometry::scanout, path);
        presentation.shutdown();
    }
}

/* A presented capture is the view's picture at 8 bits: a frame of ten bits is
 * rounded once, as the glass of 8 bits shows it (at the frame's own size, one
 * rule for each channel), whatever holds the frame, and so is the file. */
void presentedCapturesRoundOnce(id<MTLDevice> device) {
    struct Source {
        const char* name;
        bool cpu;
        bool array;
    };
    const std::array<Source, 3> sources{{
        {"CPU frame", true, false},
        {"texture", false, false},
        /* What Zink asks KosmicKrisp for when a GL texture might gain layers. */
        {"one-layer array texture", false, true},
    }};
    for (const auto& source : sources) {
        MetalPresentation presentation(levels, ramps);
        if (source.cpu) {
            writeCpuRamps(
                presentation, rampWords(), privateFormat(protocol::gpuFormatUmlR10G10B10A2));
        } else {
            const auto texture =
                tenBitTexture(device, rampWords(), MTLPixelFormatRGB10A2Unorm, source.array);
            auto scanout = uml::gpu::testing::wholeScanout(texture, levels, ramps);
            require(presentation.present(scanout) != PresentOutcome::unsupported,
                "a 10-bit texture was refused");
        }
        auto taken = capture(presentation, CaptureGeometry::presented, {levels, ramps});
        require(taken.status == CaptureStatus::captured,
            "a presented capture of a 10-bit frame failed");
        require(uml::gpu::frameDepthOf(taken.frame.format) == FrameDepth::eight &&
                taken.frame.encoding.bitDepth == 8 && taken.frame.width == levels &&
                taken.frame.height == ramps,
            "a presented capture is not 8 bits at the drawable's size");
        char path[96];
        std::snprintf(path, sizeof(path), "presented capture, %s", source.name);
        requireRoundedRamps(taken.frame.pixels, path);
        const auto written = uml::gpu::encodeCapture(
            taken.frame.image(), taken.frame.encoding, CaptureGeometry::presented);
        require(written.status == CaptureStatus::captured, "the PNG was not written");
        const auto raw = uml::testing::decodeRawPng(written.png);
        require(
            raw.error == nullptr && raw.depth == 8, "the PNG of a presented capture is not 8 bits");
        requireRoundedRamps(decodePng(written.png), "PNG, presented of ten bits");
        presentation.shutdown();
    }
}

/* A capture the gate refuses, and one asked for a drawable that is none, do
 * no GPU work: nothing is allocated on the device and no pass is built, for a
 * frame of ten bits as for any other. */
void refusedCapturesDoNoGpuWork(id<MTLDevice> device) {
    MetalPresentation presentation(levels, ramps);
    const auto texture = tenBitTexture(device, rampWords(), MTLPixelFormatRGB10A2Unorm);
    auto scanout = uml::gpu::testing::wholeScanout(texture, levels, ramps);
    require(presentation.present(scanout) != PresentOutcome::unsupported,
        "a 10-bit texture was refused");
    const auto passes = presentation.statistics().tenBitPassBuilds;
    const auto allocated = static_cast<std::uint64_t>(device.currentAllocatedSize);

    std::atomic_int asked{0};
    const auto held = [&asked]() -> std::shared_ptr<void> {
        asked.fetch_add(1);
        return nullptr;
    };
    for (const auto geometry : {CaptureGeometry::scanout, CaptureGeometry::presented}) {
        auto done = std::make_shared<std::atomic_bool>(false);
        auto result = std::make_shared<Captured>();
        presentation.captureFrame(geometry, {levels, ramps}, held,
            [done, result](CaptureStatus status, CaptureFrame frame) {
                result->status = status;
                result->frame = std::move(frame);
                done->store(true, std::memory_order_release);
            });
        require(uml::testing::waitUntil([&] { return done->load(std::memory_order_acquire); },
                    std::chrono::seconds(30), std::chrono::milliseconds(2)),
            "a held capture never completed");
        require(result->status == CaptureStatus::gpuHeld, "a held capture was not refused");
        require(result->frame.pixels.empty(), "a refused capture holds pixels");
    }
    require(asked.load() == 2, "a held capture did not ask the gate");
    for (const uml::gpu::DisplaySize size : {uml::gpu::DisplaySize{0, 0},
             uml::gpu::DisplaySize{levels, 0}, uml::gpu::DisplaySize{1U << 20U, 1U << 20U}}) {
        require(capture(presentation, CaptureGeometry::presented, size).status ==
                CaptureStatus::notOnScreen,
            "a drawable that is none was not refused");
    }
    require(presentation.statistics().tenBitPassBuilds == passes,
        "a refused capture built a ten-bit pass");
    require(static_cast<std::uint64_t>(device.currentAllocatedSize) <= allocated + 65536U,
        "a refused capture allocated GPU memory");
    presentation.shutdown();
}

/* A texture that holds ten bits behind a scanout the guest declared at 8 bits
 * is shown at 8 bits, and so is captured: as the glass shows it, by the one
 * rule, whatever the geometry. */
void capturesOfAnEightBitScanoutRoundOnce(id<MTLDevice> device) {
    MetalPresentation presentation(levels, ramps);
    const auto texture = tenBitTexture(device, rampWords(), MTLPixelFormatRGB10A2Unorm);
    auto scanout = uml::gpu::testing::wholeScanout(texture, levels, ramps);
    scanout.tenBitAllowed = false;
    require(presentation.present(scanout) != PresentOutcome::unsupported,
        "a 10-bit texture of an 8-bit scanout was refused");
    for (const auto geometry : {CaptureGeometry::scanout, CaptureGeometry::presented}) {
        const bool whole = geometry == CaptureGeometry::scanout;
        auto taken = capture(presentation, geometry, {levels, ramps});
        require(taken.status == CaptureStatus::captured,
            "a capture of a texture of an 8-bit scanout failed");
        require(taken.frame.encoding.bitDepth == 8,
            "a capture of a texture of an 8-bit scanout says more than 8 bits");
        const auto written =
            uml::gpu::encodeCapture(taken.frame.image(), taken.frame.encoding, geometry);
        require(written.status == CaptureStatus::captured, "the PNG was not written");
        const auto raw = uml::testing::decodeRawPng(written.png);
        require(
            raw.error == nullptr && raw.depth == 8, "the PNG of an 8-bit scanout is not 8 bits");
        requireRoundedRamps(
            decodePng(written.png), whole ? "PNG, scanout of 8 bits" : "PNG, presented of 8 bits");
        if (!whole) {
            require(uml::gpu::frameDepthOf(taken.frame.format) == FrameDepth::eight,
                "a presented capture of an 8-bit scanout is not 8-bit");
            requireRoundedRamps(taken.frame.pixels, "presented capture of an 8-bit scanout");
        }
    }
    presentation.shutdown();
}

/* A frame with a different, asymmetric colour in each quadrant, in codes one
 * apart (which the 8-bit rule would merge), so that a flip, a turn or a wrong
 * fit shows, and so does a lost bit. */
constexpr std::array<std::array<std::uint32_t, 3>, 4> quadrantCodes{{
    {510, 100, 900},
    {511, 101, 901},
    {512, 102, 902},
    {513, 103, 903},
}};

/* The word of a quadrant of a frame; `other` is the second frame of a change,
 * whose codes are all different from the first's and in another order. */
[[nodiscard]] std::uint32_t quadrantWord(std::size_t quadrant, bool other = false) {
    const auto& code = quadrantCodes[other ? 3U - quadrant : quadrant];
    const std::uint32_t shift = other ? 40U : 0U;
    return tenbit::pack(code[0] + shift, code[1] + shift, code[2] - shift);
}

[[nodiscard]] Words quadrantWords(std::uint32_t width, std::uint32_t height, bool other = false) {
    Words words(static_cast<std::size_t>(width) * height);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            words[static_cast<std::size_t>(y) * width + x] =
                quadrantWord((y >= height / 2 ? 2U : 0U) + (x >= width / 2 ? 1U : 0U), other);
        }
    }
    return words;
}

/* The picture of the view at 8 bits, taken as the view draws it: a presented
 * capture of a ten-bit frame is the view's own drawable at ten bits rounded
 * once, at every aspect of the drawable and for a turned display, with the
 * pillarbox bars the clear colour. */
void presentedCaptureIsTheGlassRoundedOnce(id<MTLDevice> device, bool& hostGaveDrawables) {
    constexpr std::uint32_t width = 128;
    constexpr std::uint32_t height = 72;
    struct Case {
        uml::gpu::DisplaySize size;
        DisplayRotation rotation;
        const char* name;
    };
    const std::array<Case, 6> cases{{
        {{128, 72}, DisplayRotation::upright, "the frame's aspect"},
        {{200, 72}, DisplayRotation::upright, "wider"},
        {{128, 128}, DisplayRotation::upright, "square"},
        {{40, 180}, DisplayRotation::upright, "far taller"},
        {{72, 128}, DisplayRotation::clockwise90, "turned, taller"},
        {{128, 128}, DisplayRotation::clockwise90, "turned, square"},
    }};
    const auto words = quadrantWords(width, height);
    for (const bool cpu : {false, true}) {
        for (const bool wide : {false, true}) {
            const auto description = wide ? displayP3() : FrameDescription{};
            /* One view a presentation: the layer's format is written once. */
            for (const auto& item : cases) {
                MetalPresentation presentation(width, height);
                id<MTLTexture> texture;
                if (cpu) {
                    writeCpuWords(presentation, words, width, height,
                        privateFormat(protocol::gpuFormatUmlR10G10B10A2), description);
                } else {
                    texture = tenBitTexture(
                        device, words, MTLPixelFormatRGB10A2Unorm, false, width, height);
                    auto scanout = uml::gpu::testing::wholeScanout(texture, width, height);
                    scanout.description = description;
                    require(presentation.present(scanout) != PresentOutcome::unsupported,
                        "a 10-bit texture was refused");
                }
                if (item.rotation != DisplayRotation::upright) {
                    require(presentation.setRotation(item.rotation), "the rotation did not change");
                    if (!cpu) {
                        /* A turn is a new thing to show. */
                        auto scanout = uml::gpu::testing::wholeScanout(texture, width, height);
                        scanout.description = description;
                        require(presentation.present(scanout) != PresentOutcome::unsupported,
                            "the texture was refused again");
                    }
                }
                auto taken = capture(presentation, CaptureGeometry::presented, item.size);
                require(taken.status == CaptureStatus::captured, "a presented capture failed");
                const auto& frame = taken.frame;
                require(uml::gpu::frameDepthOf(frame.format) == FrameDepth::eight &&
                        frame.width == item.size.width && frame.height == item.size.height &&
                        frame.encoding.bitDepth == 8 &&
                        frame.encoding.primaries ==
                            (wide ? uml::gpu::CapturePrimaries::displayP3
                                  : uml::gpu::CapturePrimaries::srgb),
                    "a presented capture of a 10-bit frame is not 8 bits of the drawable's size, "
                    "or not in the frame's colour");
                char path[128];
                std::snprintf(path, sizeof(path), "%s, %s, %s", cpu ? "CPU frame" : "texture",
                    wide ? "Display P3" : "sRGB", item.name);

                /* The codes in the places the aspect fit and the turn put them. */
                const auto codeIs = [&](std::uint32_t x, std::uint32_t y, std::size_t quadrant) {
                    const auto word = quadrantWord(quadrant);
                    const auto at = pixelOf(frame, x, y);
                    return at[0] == tenbit::toEight(tenbit::red(word)) &&
                        at[1] == tenbit::toEight(tenbit::green(word)) &&
                        at[2] == tenbit::toEight(tenbit::blue(word));
                };
                const bool turned = item.rotation == DisplayRotation::clockwise90;
                /* The centre of each quarter of the drawable, inside the fit. */
                const std::uint32_t w = item.size.width;
                const std::uint32_t h = item.size.height;
                const double contentAspect =
                    turned ? double(height) / width : double(width) / height;
                const double viewAspect = double(w) / h;
                const double fitWidth = viewAspect <= contentAspect ? w : h * contentAspect;
                const double fitHeight = viewAspect <= contentAspect ? w / contentAspect : h;
                const auto at = [&](double fx, double fy) {
                    return std::pair<std::uint32_t, std::uint32_t>{
                        static_cast<std::uint32_t>(w / 2.0 + (fx - 0.5) * fitWidth),
                        static_cast<std::uint32_t>(h / 2.0 + (fy - 0.5) * fitHeight)};
                };
                /* Upright: TL, TR, BL, BR as drawn. Turned clockwise: the old
                 * bottom-left is at the top left, the old top-left at the top
                 * right, the old bottom-right at the bottom left. */
                const std::array<std::size_t, 4> order = turned
                    ? std::array<std::size_t, 4>{2, 0, 3, 1}
                    : std::array<std::size_t, 4>{0, 1, 2, 3};
                const std::array<std::pair<double, double>, 4> centres{
                    {{0.25, 0.25}, {0.75, 0.25}, {0.25, 0.75}, {0.75, 0.75}}};
                for (std::size_t i = 0; i < 4; ++i) {
                    const auto [x, y] = at(centres[i].first, centres[i].second);
                    require(codeIs(x, y, order[i]),
                        "a quadrant is not where the view puts it, or not the rounded code");
                }
                /* The bars of the aspect fit are the clear colour. */
                const bool barAtCorner = fitWidth < w - 1 || fitHeight < h - 1;
                const auto corner = pixelOf(frame, 0, 0);
                require(!barAtCorner || (corner[0] == 0 && corner[1] == 0 && corner[2] == 0),
                    "a bar of the aspect fit is not black");

                /* And the view's own drawable at ten bits, rounded once. */
                Glass glass(presentation, false, item.size);
                std::vector<std::uint8_t> drawn;
                if (!glass.draw(drawn)) {
                    hostGaveDrawables = false;
                    return;
                }
                require(glass.lastTexture().pixelFormat == MTLPixelFormatBGR10A2Unorm,
                    "the view did not draw at ten bits");
                require(drawn.size() == static_cast<std::size_t>(w) * h * 4U,
                    "the drawable has another size");
                std::uint32_t differ = 0;
                for (std::uint32_t y = 0; y < h; ++y) {
                    for (std::uint32_t x = 0; x < w; ++x) {
                        std::uint32_t viewWord = 0;
                        std::memcpy(
                            &viewWord, &drawn[(static_cast<std::size_t>(y) * w + x) * 4U], 4);
                        const auto view = decode(viewWord, MTLPixelFormatBGR10A2Unorm);
                        const auto captured = pixelOf(frame, x, y);
                        if (captured[0] != tenbit::toEight(view.red) ||
                            captured[1] != tenbit::toEight(view.green) ||
                            captured[2] != tenbit::toEight(view.blue)) {
                            ++differ;
                        }
                    }
                }
                std::printf("ten-bit-presentation: presented capture, %s: %u of %u pixels differ "
                            "from the view's, rounded once\n",
                    path, differ, w * h);
                require(differ == 0, "a presented capture is not the view's picture rounded once");
                presentation.shutdown();
            }
        }
    }
}

/* A capture that a change of the frame's aspect meets completes once, and what
 * it holds is one of the two frames, whole: the words of one pattern in the
 * size and the places of that pattern (at the frame's own size, or fitted
 * into the drawable), never a mix of the two. The frames are 16:9 and 9:16,
 * asymmetric, and a code apart from each other's. */
struct AspectChange {
    bool cpu;
    CaptureGeometry geometry;
};

/* Which frame `frame` holds, by size or by where its bars are (nothing when
 * it is neither); the quadrant colours must be those of that frame only, as
 * codes in a capture of words and rounded once in a presented 8-bit one. */
[[nodiscard]] bool isWholeFrame(
    const CaptureFrame& frame, CaptureGeometry geometry, std::uint32_t& which) {
    const bool eight = uml::gpu::frameDepthOf(frame.format) == FrameDepth::eight;
    const auto black = [&](std::uint32_t x, std::uint32_t y) {
        const auto pixel = pixelOf(frame, x, y);
        return pixel[0] == 0 && pixel[1] == 0 && pixel[2] == 0;
    };
    bool other;
    if (geometry == CaptureGeometry::scanout) {
        if (frame.width == 128 && frame.height == 72)
            other = false;
        else if (frame.width == 72 && frame.height == 128)
            other = true;
        else
            return false;
    } else {
        /* A 200 x 200 drawable: bars above and below a 16:9 frame, to the
         * left and right of a 9:16 one. */
        if (frame.width != 200 || frame.height != 200)
            return false;
        const bool barsAbove = black(100, 2);
        const bool barsBeside = black(2, 100);
        if (barsAbove == barsBeside)
            return false;
        other = barsBeside;
    }
    std::array<std::array<std::uint32_t, 3>, 4> expected;
    for (std::size_t quadrant = 0; quadrant < 4; ++quadrant) {
        const auto word = quadrantWord(quadrant, other);
        expected[quadrant] = {tenbit::red(word), tenbit::green(word), tenbit::blue(word)};
        if (eight) {
            for (auto& value : expected[quadrant])
                value = tenbit::toEight(value);
        }
    }
    for (std::uint32_t y = 0; y < frame.height; ++y) {
        for (std::uint32_t x = 0; x < frame.width; ++x) {
            const auto pixel = pixelOf(frame, x, y);
            if ((pixel[0] != 0 || pixel[1] != 0 || pixel[2] != 0) &&
                std::find(expected.begin(), expected.end(), pixel) == expected.end())
                return false;
        }
    }
    /* The quadrants in their places: the centre of each quarter of the
     * content (the whole frame, or the fit in the drawable). */
    const double contentWidth = geometry == CaptureGeometry::scanout ? frame.width
        : other                                                      ? 200.0 * 72.0 / 128.0
                                                                     : 200.0;
    const double contentHeight = geometry == CaptureGeometry::scanout ? frame.height
        : other                                                       ? 200.0
                                                                      : 200.0 * 72.0 / 128.0;
    for (std::size_t quadrant = 0; quadrant < 4; ++quadrant) {
        const double fx = quadrant % 2 == 0 ? 0.25 : 0.75;
        const double fy = quadrant < 2 ? 0.25 : 0.75;
        const auto x = static_cast<std::uint32_t>(frame.width / 2.0 + (fx - 0.5) * contentWidth);
        const auto y = static_cast<std::uint32_t>(frame.height / 2.0 + (fy - 0.5) * contentHeight);
        if (pixelOf(frame, x, y) != expected[quadrant])
            return false;
    }
    which = other ? 1U : 0U;
    return true;
}

void capturesAcrossAnAspectChange(id<MTLDevice> device) {
    /* The drawable of a presented capture holds either frame magnified, so
     * the view's own sampling adds no code of its own. */
    const std::array<AspectChange, 4> changes{{
        {false, CaptureGeometry::scanout},
        {false, CaptureGeometry::presented},
        {true, CaptureGeometry::scanout},
        {true, CaptureGeometry::presented},
    }};
    for (const auto& change : changes) {
        MetalPresentation presentation(128, 72);
        const auto landscape = quadrantWords(128, 72);
        const auto portrait = quadrantWords(72, 128, true);
        id<MTLTexture> landscapeTexture;
        id<MTLTexture> portraitTexture;
        const auto show = [&](bool other) {
            if (change.cpu) {
                if (presentation.framebuffer().width() != (other ? 72U : 128U)) {
                    require(presentation.resize(other ? 72 : 128, other ? 128 : 72, false),
                        "the framebuffer did not change size");
                }
                writeCpuWords(presentation, other ? portrait : landscape, other ? 72 : 128,
                    other ? 128 : 72, privateFormat(protocol::gpuFormatUmlR10G10B10A2));
            } else {
                auto& texture = other ? portraitTexture : landscapeTexture;
                if (texture == nil) {
                    texture = tenBitTexture(device, other ? portrait : landscape,
                        MTLPixelFormatRGB10A2Unorm, false, other ? 72 : 128, other ? 128 : 72);
                }
                auto scanout =
                    uml::gpu::testing::wholeScanout(texture, other ? 72 : 128, other ? 128 : 72);
                require(presentation.present(scanout) != PresentOutcome::unsupported,
                    "a 10-bit texture was refused");
            }
        };
        show(false);
        std::array<std::uint32_t, 2> seen{};
        for (int round = 0; round < 24; ++round) {
            /* The capture is asked for, and the frame changes before it
             * reads: it is the one frame or the other. */
            const bool toOther = round % 2 == 0;
            auto done = std::make_shared<std::atomic_int>(0);
            auto result = std::make_shared<Captured>();
            presentation.captureFrame(change.geometry, {200, 200}, {},
                [done, result](CaptureStatus status, CaptureFrame frame) {
                    result->status = status;
                    result->frame = std::move(frame);
                    done->fetch_add(1, std::memory_order_release);
                });
            show(toOther);
            require(
                uml::testing::waitUntil([&] { return done->load(std::memory_order_acquire) > 0; },
                    std::chrono::seconds(30), std::chrono::milliseconds(2)),
                "a capture across an aspect change never completed");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            require(done->load() == 1, "a capture across an aspect change completed twice");
            if (result->status == CaptureStatus::captured) {
                std::uint32_t which = 0;
                require(result->frame.encoding.bitDepth ==
                            (change.geometry == CaptureGeometry::scanout ? 10 : 8) &&
                        isWholeFrame(result->frame, change.geometry, which),
                    "a capture across an aspect change is neither frame, whole, at its depth");
                ++seen[which];
            } else {
                require(result->status == CaptureStatus::noFrame,
                    "a capture across an aspect change failed");
            }
            /* The next capture is the new frame. */
            auto after = capture(presentation, change.geometry, {200, 200});
            std::uint32_t which = 0;
            require(after.status == CaptureStatus::captured &&
                    isWholeFrame(after.frame, change.geometry, which) &&
                    which == (toOther ? 1U : 0U),
                "a capture after an aspect change is not the new frame");
        }
        std::printf("ten-bit-presentation: aspect change, %s %s: %u of the old frame, %u of the "
                    "new, whole\n",
            change.cpu ? "CPU frame" : "texture",
            change.geometry == CaptureGeometry::scanout ? "scanout" : "presented", seen[0],
            seen[1]);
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
            scanoutCapturesKeepTenBits(device);
            presentedCapturesRoundOnce(device);
            refusedCapturesDoNoGpuWork(device);
            capturesOfAnEightBitScanoutRoundOnce(device);
            capturesAcrossAnAspectChange(device);
            if (hostGaveDrawables)
                presentedCaptureIsTheGlassRoundedOnce(device, hostGaveDrawables);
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

// SPDX-License-Identifier: GPL-2.0-or-later

/* A guest mode need not match the display's framebuffer: glmark2 sets
 * 4096x2160 on a 1280x720 display, and a scanout can show a rectangle of a
 * larger source. The native presenter scales such a scanout in its own Metal
 * pass instead of refusing it into the CPU fallback. Each case presents a
 * texture with one colour per quadrant and reads back the drawable that the
 * presenter drew into. The CPU path's framebuffer and texture exist only once
 * it is written, so its frames before that present the clear alone. The
 * frame mirror for Picture in Picture is checked the same way, from the
 * pixels it delivers, and so is a layer that belongs to no window, which the
 * offscreen display draws into. */

#include "frame_tap.hpp"
#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "wait_until.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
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
#include <thread>
#include <vector>

using uml::gpu::DisplayRotation;
using uml::gpu::FrameDescription;
using uml::gpu::MetalPresentation;
using uml::gpu::MetalScanout;
using uml::gpu::PresentOutcome;
using uml::gpu::ScanoutFramebuffer;

/* A layer that belongs to no window, which keeps the drawable it hands out so
 * that a test can read back what was drawn into it. */
@interface CapturingMetalLayer : CAMetalLayer
@property(nonatomic, strong) id<CAMetalDrawable> lastDrawable;
@end

@implementation CapturingMetalLayer
- (id<CAMetalDrawable>)nextDrawable
{
    id<CAMetalDrawable> drawable = [super nextDrawable];
    self.lastDrawable = drawable;
    return drawable;
}
@end

/* A layer that holds the draw that reads its colour space, once, at the
 * point where a draw has the presentation's layer lock: `reached` says the
 * draw is there, and it goes on when `resume` is signalled or `waitSeconds`
 * have passed. */
@interface StallingMetalLayer : CapturingMetalLayer
@property(atomic) BOOL stallOnColourspace;
@property(nonatomic) dispatch_semaphore_t reached;
@property(nonatomic) dispatch_semaphore_t resume;
@property(nonatomic) double waitSeconds;
@end

@implementation StallingMetalLayer
- (CGColorSpaceRef)colorspace
{
    if (self.stallOnColourspace) {
        self.stallOnColourspace = NO;
        dispatch_semaphore_signal(self.reached);
        (void)dispatch_semaphore_wait(
            self.resume,
            dispatch_time(
                DISPATCH_TIME_NOW,
                static_cast<int64_t>(self.waitSeconds * NSEC_PER_SEC)));
    }
    return [super colorspace];
}
@end

/* A view whose layer can be held at the first read a draw of the presentation
 * makes of it, which is before the draw takes the lock under which it tags
 * the layer. The delegate arms it for the draw it runs, so that only the
 * presentation's own read stops: `reached` says the draw is there, and it
 * goes on when `resume` is signalled. */
@interface StallingMTKView : MTKView
@property(atomic) BOOL armOnNextDraw;
@property(atomic) BOOL stallOnLayer;
@property(nonatomic) dispatch_semaphore_t reached;
@property(nonatomic) dispatch_semaphore_t resume;
@end

@implementation StallingMTKView
- (CALayer*)layer
{
    if (self.stallOnLayer) {
        self.stallOnLayer = NO;
        dispatch_semaphore_signal(self.reached);
        /* The limit only fails a test that never resumes the draw. */
        if (dispatch_semaphore_wait(
                self.resume,
                dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0) {
            std::fputs("metal-presentation: a held draw was never resumed\n",
                stderr);
            std::_Exit(1);
        }
    }
    return [super layer];
}
@end

@interface PresentationTestDelegate : NSObject <MTKViewDelegate>
@property(nonatomic) MetalPresentation* presentation;
@property(nonatomic, strong) id<CAMetalDrawable> drawable;
@end

@implementation PresentationTestDelegate
- (void)mtkView:(MTKView*)view drawableSizeWillChange:(CGSize)size
{
    (void)view;
    (void)size;
}

- (void)drawInMTKView:(MTKView*)view
{
    /* The presentation asks the view for its drawable itself, and this is
     * the one it drew into (a view hands out the same drawable for the whole
     * draw). Asking first would bind the drawable's colour space before the
     * presentation could set the layer's. */
    if ([view isKindOfClass:[StallingMTKView class]]) {
        StallingMTKView* stalling = (StallingMTKView*)view;
        if (stalling.armOnNextDraw) {
            stalling.armOnNextDraw = NO;
            stalling.stallOnLayer = YES;
        }
    }
    self.presentation->draw((__bridge void*)view);
    self.drawable = view.currentDrawable;
}
@end

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t framebufferWidth = 64;
constexpr std::uint32_t framebufferHeight = 36;
constexpr std::uint32_t sourceWidth = 128;
constexpr std::uint32_t sourceHeight = 72;

using Pixel = std::array<std::uint8_t, 4>;
/* BGRA, one colour per quadrant of the source. */
constexpr Pixel red {0, 0, 255, 255};
constexpr Pixel green {0, 255, 0, 255};
constexpr Pixel blue {255, 0, 0, 255};
constexpr Pixel white {255, 255, 255, 255};
constexpr Pixel black {0, 0, 0, 255};

void require(bool condition, const char* message)
{
    if (!condition) {
        std::fprintf(stderr, "metal-presentation: %s\n", message);
        std::_Exit(1);
    }
}

/* The codes of a frame of Display P3 (BGRA): colours in no sRGB code, mid
 * grey, and the codes that a gamut map would change by 15 or more. A pass
 * that converted them would move orange to 215,93,31 and green to 0,204,0
 * (as RGB), which the pure primaries above cannot show, for those are the
 * same in both spaces. */
constexpr Pixel wideOrange {50, 100, 200, 255};
constexpr Pixel wideGreen {40, 200, 10, 255};
constexpr Pixel wideBlue {90, 60, 30, 255};
constexpr Pixel wideGrey {128, 128, 128, 255};

struct Quadrants {
    Pixel topLeft;
    Pixel topRight;
    Pixel bottomLeft;
    Pixel bottomRight;
};

id<MTLTexture> makeQuadrantTexture(
    id<MTLDevice> device,
    const Quadrants& quadrants = {red, green, blue, white})
{
    id<MTLTexture> texture =
        uml::gpu::testing::sharedTexture(device, sourceWidth, sourceHeight);
    std::vector<std::uint8_t> pixels(sourceWidth * sourceHeight * 4);
    for (std::uint32_t y = 0; y < sourceHeight; ++y) {
        for (std::uint32_t x = 0; x < sourceWidth; ++x) {
            const bool right = x >= sourceWidth / 2;
            const bool bottom = y >= sourceHeight / 2;
            const Pixel& colour = bottom ?
                (right ? quadrants.bottomRight : quadrants.bottomLeft) :
                (right ? quadrants.topRight : quadrants.topLeft);
            std::memcpy(&pixels[(y * sourceWidth + x) * 4], colour.data(), 4);
        }
    }
    uml::gpu::testing::writeTexture(texture, pixels);
    return texture;
}

/* The colour space the system recorded on a drawable's surface when it
 * handed the drawable out, as the number of its own property (-1: the
 * surface says none). The number is never compared with a constant: the
 * tests compare it with what a drawable of a layer of a known colour space
 * carries (drawableTags), so they state nothing about how it is numbered. */
[[nodiscard]] int surfaceColourSpace(id<MTLTexture> texture)
{
    IOSurfaceRef surface = texture.iosurface;
    if (surface == nullptr)
        return -1;
    int number = -1;
    CFTypeRef value =
        IOSurfaceCopyValue(surface, CFSTR("IOSurfaceColorSpace"));
    if (value != nullptr) {
        if (CFGetTypeID(value) == CFNumberGetTypeID()) {
            CFNumberGetValue(
                static_cast<CFNumberRef>(value), kCFNumberIntType, &number);
        }
        CFRelease(value);
    }
    return number;
}

/* What a drawable of a layer in `space` carries: one handed out by a layer
 * of its own, set before the drawable is asked for. */
[[nodiscard]] int surfaceColourSpaceOf(
    id<MTLDevice> device, CGColorSpaceRef space)
{
    CAMetalLayer* scratch = [CAMetalLayer layer];
    scratch.device = device;
    scratch.pixelFormat = MTLPixelFormatBGRA8Unorm;
    scratch.framebufferOnly = NO;
    scratch.drawableSize = CGSizeMake(8, 8);
    scratch.colorspace = space;
    id<CAMetalDrawable> drawable = [scratch nextDrawable];
    return drawable == nil ? -1 : surfaceColourSpace(drawable.texture);
}

/* The two tags a frame's drawable can carry here: the layer's own colour
 * space (`base`) and Display P3. A host whose surfaces say nothing, or the
 * same for both, cannot show which frame a drawable was drawn for, and the
 * checks that read the tags are skipped with a note. */
struct DrawableTags {
    int base {-1};
    int displayP3 {-1};

    [[nodiscard]] bool distinguishes() const
    {
        return base != -1 && displayP3 != -1 && base != displayP3;
    }
};

[[nodiscard]] DrawableTags drawableTags(
    id<MTLDevice> device, CGColorSpaceRef base)
{
    CGColorSpaceRef displayP3 =
        CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    require(displayP3 != nullptr, "the system has no Display P3");
    const DrawableTags tags {
        .base = surfaceColourSpaceOf(device, base),
        .displayP3 = surfaceColourSpaceOf(device, displayP3)};
    CFRelease(displayP3);
    if (!tags.distinguishes()) {
        std::fputs(
            "metal-presentation: no drawable tag distinguishes Display P3 "
            "here; the tag checks are skipped\n",
            stderr);
    }
    return tags;
}

class Harness final {
public:
    Harness(MetalPresentation& presentation, id<MTLTexture> source)
        : presentation_(&presentation)
        , source_(source)
    {
        id<MTLDevice> device =
            (__bridge id<MTLDevice>)presentation.device();
        queue_ = [device newCommandQueue];
        view_ = [[StallingMTKView alloc]
            initWithFrame:NSMakeRect(0, 0, framebufferWidth, framebufferHeight)
            device:device];
        view_.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        view_.framebufferOnly = NO;
        view_.paused = YES;
        view_.enableSetNeedsDisplay = NO;
        view_.autoResizeDrawable = NO;
        view_.drawableSize = CGSizeMake(framebufferWidth, framebufferHeight);
        view_.clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        delegate_ = [[PresentationTestDelegate alloc] init];
        delegate_.presentation = &presentation;
        view_.delegate = delegate_;
    }

    /* The layer the view draws into, whose colour space is the view's. */
    [[nodiscard]] CAMetalLayer* layer() const
    {
        require([view_.layer isKindOfClass:[CAMetalLayer class]],
            "the view has no Metal layer");
        return (CAMetalLayer*)view_.layer;
    }

    void useSource(id<MTLTexture> source) { source_ = source; }

    /* The next draw of the view stops where it first reads the view's layer
     * (see StallingMTKView). */
    void holdNextDrawAtTheLayer(
        dispatch_semaphore_t reached, dispatch_semaphore_t resume)
    {
        view_.reached = reached;
        view_.resume = resume;
        view_.armOnNextDraw = YES;
    }

    /* The same view for another presentation, as a window's view is for the
     * next run. */
    void rebind(MetalPresentation& presentation)
    {
        presentation_ = &presentation;
        delegate_.presentation = &presentation;
        id<MTLDevice> device =
            (__bridge id<MTLDevice>)presentation.device();
        queue_ = [device newCommandQueue];
    }

    /* One draw of the view, with no wait for the frame to complete. */
    void drawOnce()
    {
        delegate_.drawable = nil;
        [view_ draw];
    }

    /* Whether the last draw had a drawable to draw into. */
    [[nodiscard]] bool drewIntoADrawable() const
    {
        return delegate_.drawable != nil;
    }

    /* The drawable the last draw drew into, whose surface carries the colour
     * space the layer had when it was handed out (-1: it says none). */
    [[nodiscard]] int drawableSpace() const
    {
        return delegate_.drawable == nil ?
            -1 : surfaceColourSpace(delegate_.drawable.texture);
    }

    [[nodiscard]] PresentOutcome present(MetalScanout scanout)
    {
        scanout.texture = (__bridge void*)source_;
        scanout.sourceWidth = scanout.sourceWidth == 0 ?
            sourceWidth : scanout.sourceWidth;
        scanout.sourceHeight = scanout.sourceHeight == 0 ?
            sourceHeight : scanout.sourceHeight;
        scanout.damageWidth = scanout.width;
        scanout.damageHeight = scanout.height;
        return presentation_->present(scanout);
    }

    /* Draws the newest frame and returns the drawable's pixels, or nothing
     * when this host gives an offscreen view no drawables. A draw can find
     * the previous frame still retiring, so it is retried until a new frame
     * completes. */
    [[nodiscard]] bool draw(std::vector<std::uint8_t>& pixels)
    {
        const auto target = presentation_->statistics().presentedFrames + 1;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            delegate_.drawable = nil;
            [view_ draw];
            if (delegate_.drawable == nil)
                return false;
            const auto frameDeadline = std::chrono::steady_clock::now() +
                std::chrono::seconds(1);
            while (presentation_->statistics().presentedFrames < target &&
                   std::chrono::steady_clock::now() < frameDeadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (presentation_->statistics().presentedFrames >= target) {
                readBack(delegate_.drawable.texture, pixels);
                return true;
            }
        }
        require(false, "the presenter never completed a frame");
        return false;
    }

private:
    void readBack(id<MTLTexture> texture, std::vector<std::uint8_t>& pixels)
    {
        require(texture.width == framebufferWidth &&
                texture.height == framebufferHeight,
            "the drawable is not the requested size");
        pixels = uml::gpu::testing::readTexture(
            queue_, texture, framebufferWidth, framebufferHeight,
            framebufferWidth * 4U);
    }

    MetalPresentation* presentation_;
    id<MTLTexture> source_;
    id<MTLCommandQueue> queue_;
    StallingMTKView* view_;
    PresentationTestDelegate* delegate_;
};

[[nodiscard]] bool pixelIs(
    const std::vector<std::uint8_t>& pixels,
    std::uint32_t x,
    std::uint32_t y,
    const Pixel& expected)
{
    const auto* pixel = &pixels[(y * framebufferWidth + x) * 4];
    for (std::size_t channel = 0; channel < expected.size(); ++channel) {
        const int difference = static_cast<int>(pixel[channel]) -
            static_cast<int>(expected[channel]);
        if (difference < -2 || difference > 2) {
            std::fprintf(stderr,
                "metal-presentation: pixel %u,%u is %u,%u,%u,%u, expected "
                "%u,%u,%u,%u\n",
                x, y, pixel[0], pixel[1], pixel[2], pixel[3],
                expected[0], expected[1], expected[2], expected[3]);
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool accepted(PresentOutcome outcome)
{
    return outcome != PresentOutcome::unsupported;
}

[[nodiscard]] bool hasCpuPixels(MetalPresentation& presentation)
{
    auto& framebuffer = presentation.framebuffer();
    std::lock_guard lock(framebuffer);
    return framebuffer.hasStorage();
}

/* Writes one colour over the CPU framebuffer's whole mode, as a readback
 * does, and publishes it. */
void writeCpuFrame(
    MetalPresentation& presentation,
    const Pixel& colour,
    const FrameDescription* description = nullptr)
{
    auto& framebuffer = presentation.framebuffer();
    const auto width = framebuffer.width();
    const auto height = framebuffer.height();
    const auto source = uml::gpu::testing::solidImage(colour, width, height);
    const auto written = framebuffer.update(
        source,
        width,
        height,
        static_cast<std::size_t>(width) * colour.size(),
        uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm,
        0,
        0,
        0,
        0,
        width,
        height);
    require(written.width == width && written.height == height,
        "the CPU framebuffer refused a whole-mode write");
    if (description != nullptr)
        presentation.publishCpuFrame(*description);
    else
        presentation.publishCpuFrame();
}

[[nodiscard]] bool allOf(
    const std::vector<std::uint8_t>& pixels,
    const Pixel& expected)
{
    return pixelIs(pixels, 0, 0, expected) &&
        pixelIs(pixels, framebufferWidth - 1, 0, expected) &&
        pixelIs(pixels, framebufferWidth / 2, framebufferHeight / 2,
            expected) &&
        pixelIs(pixels, 0, framebufferHeight - 1, expected) &&
        pixelIs(pixels, framebufferWidth - 1, framebufferHeight - 1,
            expected);
}

void checkCpuFrames(
    MetalPresentation& presentation,
    Harness& harness,
    std::vector<std::uint8_t>& pixels)
{
    /* A display that has only shown Metal textures holds no CPU pixels, and
     * a CPU frame without them presents the clear. It must still retire, or
     * the next draw could never complete. */
    require(!hasCpuPixels(presentation),
        "the direct path allocated the CPU framebuffer");
    presentation.publishCpuFrame();
    require(harness.draw(pixels), "a CPU frame without pixels was not drawn");
    require(allOf(pixels, black), "a CPU frame without pixels was not black");

    writeCpuFrame(presentation, green);
    require(hasCpuPixels(presentation),
        "a CPU write did not allocate the framebuffer");
    require(harness.draw(pixels), "the first CPU frame was not drawn");
    require(allOf(pixels, green), "the first CPU frame was not shown");

    /* A new mode gives up the old one's pixels and starts black. */
    require(presentation.resize(framebufferWidth / 2, framebufferHeight / 2),
        "the CPU framebuffer did not take a new mode");
    require(!hasCpuPixels(presentation),
        "a new mode kept the previous mode's pixels");
    require(harness.draw(pixels), "the first frame of a new mode was not drawn");
    require(allOf(pixels, black), "the first frame of a new mode was not black");
    writeCpuFrame(presentation, blue);
    require(harness.draw(pixels), "a CPU frame of a new mode was not drawn");
    require(allOf(pixels, blue),
        "a CPU frame of a new mode was not scaled into the view");

    /* So does a cleared display. */
    presentation.framebuffer().clear();
    presentation.publishCpuFrame();
    require(!hasCpuPixels(presentation), "clearing kept the CPU pixels");
    require(harness.draw(pixels), "a cleared CPU frame was not drawn");
    require(allOf(pixels, black), "a cleared CPU frame was not black");
    writeCpuFrame(presentation, red);
    require(harness.draw(pixels), "a CPU frame after a clear was not drawn");
    require(allOf(pixels, red), "a CPU frame after a clear was not shown");
}

void checkClearSupersededByNativeFrame(
    MetalPresentation& presentation, Harness& harness,
    std::vector<std::uint8_t>& pixels)
{
    // Keep the drawable tiny while making the obsolete fallback allocation
    // large enough to distinguish it from command and pipeline bookkeeping.
    require(presentation.resize(2048, 1152), "fallback mode did not change");
    writeCpuFrame(presentation, green);
    require(harness.draw(pixels), "fallback frame did not finish");
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
    const auto allocated = device.currentAllocatedSize;

    presentation.framebuffer().clear();
    presentation.publishCpuFrame();
    require(accepted(harness.present({.width = sourceWidth, .height = sourceHeight})),
        "native frame after a clear was refused");
    // Do not draw the clear: the next native frame superseded it. Releasing
    // the empty framebuffer's texture must not depend on drawing that clear.
    require(uml::testing::waitUntil([&] {
        return device.currentAllocatedSize + (8U << 20) < allocated;
    }, std::chrono::seconds(5)), "a superseded clear retained the CPU fallback texture");
    require(harness.draw(pixels), "native frame after a clear did not finish");
    require(pixelIs(pixels, 16, 9, red) && pixelIs(pixels, 48, 27, white),
        "clearing the fallback changed native presentation");

    // A later partial CPU write starts on the cleared black image and still
    // creates a usable fallback texture, without reviving the old pixels.
    const auto written = presentation.framebuffer().update(red, 1, 1, 4,
        uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0, 1, 1);
    require(written.width == 1 && written.height == 1, "partial CPU write was refused");
    presentation.publishCpuFrame();
    require(harness.draw(pixels), "partial CPU frame after native did not finish");
    require(pixelIs(pixels, 32, 18, black),
        "a partial CPU update revived cleared fallback pixels");
    writeCpuFrame(presentation, blue);
    require(harness.draw(pixels) && allOf(pixels, blue),
        "fallback texture could not be recreated after native presentation");
    require(presentation.resize(framebufferWidth, framebufferHeight),
        "fallback mode did not return");
}

/* A native frame replaces a CPU one, as a guest's GPU scanout replaces the
 * console it drew first. The CPU frame's texture is then a copy nothing
 * shows, while the framebuffer keeps its pixels for the next CPU frame. */
void checkNativeFrameReleasesFallback(
    MetalPresentation& presentation, Harness& harness,
    std::vector<std::uint8_t>& pixels)
{
    require(presentation.resize(2048, 1152), "fallback mode did not change");
    writeCpuFrame(presentation, green);
    require(harness.draw(pixels) && allOf(pixels, green),
        "the console frame was not shown");
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
    const auto allocated = device.currentAllocatedSize;

    require(accepted(harness.present({.width = sourceWidth, .height = sourceHeight})),
        "native frame after a CPU frame was refused");
    require(uml::testing::waitUntil([&] {
        return device.currentAllocatedSize + (8U << 20) < allocated;
    }, std::chrono::seconds(5)), "a native frame retained the CPU fallback texture");
    require(harness.draw(pixels), "native frame after a CPU frame did not finish");
    require(pixelIs(pixels, 16, 9, red) && pixelIs(pixels, 48, 27, white),
        "releasing the fallback changed native presentation");
    require(hasCpuPixels(presentation), "a native frame dropped the CPU pixels");

    // Back on the CPU path, the kept pixels return in a new texture.
    presentation.publishCpuFrame();
    require(harness.draw(pixels) && allOf(pixels, green),
        "the CPU pixels did not return after native presentation");
    require(presentation.resize(framebufferWidth, framebufferHeight),
        "fallback mode did not return");
}

/* What the mirror delivered: the newest frame, and how many arrived. */
struct TapRecorder final {
    /* The colour attachments of a delivered buffer. */
    enum class Tag { none, displayP3, other };

    struct Frame final {
        std::uint32_t width {};
        std::uint32_t height {};
        std::vector<std::uint8_t> pixels;
        Tag tag {Tag::none};

        [[nodiscard]] bool is(
            double x, double y, const Pixel& expected) const
        {
            const auto column = static_cast<std::uint32_t>(x * width);
            const auto row = static_cast<std::uint32_t>(y * height);
            const auto* pixel = &pixels[(row * width + column) * 4];
            for (std::size_t channel = 0; channel < expected.size();
                 ++channel) {
                const int difference = static_cast<int>(pixel[channel]) -
                    static_cast<int>(expected[channel]);
                if (difference < -3 || difference > 3)
                    return false;
            }
            return true;
        }
    };

    std::mutex mutex;
    Frame latest;
    std::uint64_t count {};
    std::uint64_t tagged {};
    /* Every frame's tag against what its pixels say it is. */
    std::uint64_t inconsistent {};
    bool tagsExpected {};

    /* Display P3 as the system names it, with the primaries and transfer
     * function a consumer converts by: all three, or none of them. */
    [[nodiscard]] static Tag tagOf(CVPixelBufferRef buffer)
    {
        static CGColorSpaceRef displayP3 =
            CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        CFTypeRef space = CVBufferCopyAttachment(
            buffer, kCVImageBufferCGColorSpaceKey, nullptr);
        CFTypeRef primaries = CVBufferCopyAttachment(
            buffer, kCVImageBufferColorPrimariesKey, nullptr);
        CFTypeRef transfer = CVBufferCopyAttachment(
            buffer, kCVImageBufferTransferFunctionKey, nullptr);
        Tag tag = Tag::other;
        if (space == nullptr && primaries == nullptr && transfer == nullptr) {
            tag = Tag::none;
        } else if (space != nullptr && primaries != nullptr &&
                   transfer != nullptr && CFEqual(space, displayP3) &&
                   CFEqual(primaries, kCVImageBufferColorPrimaries_P3_D65) &&
                   CFEqual(transfer, kCVImageBufferTransferFunction_sRGB)) {
            tag = Tag::displayP3;
        }
        for (const CFTypeRef attachment : {space, primaries, transfer}) {
            if (attachment != nullptr)
                CFRelease(attachment);
        }
        return tag;
    }

    static void sink(void* context, void* pixelBuffer) noexcept
    {
        auto& recorder = *static_cast<TapRecorder*>(context);
        const auto buffer = static_cast<CVPixelBufferRef>(pixelBuffer);
        if (CVPixelBufferLockBaseAddress(
                buffer, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
            return;
        }
        Frame frame;
        frame.tag = tagOf(buffer);
        frame.width = static_cast<std::uint32_t>(
            CVPixelBufferGetWidth(buffer));
        frame.height = static_cast<std::uint32_t>(
            CVPixelBufferGetHeight(buffer));
        const auto stride = CVPixelBufferGetBytesPerRow(buffer);
        const auto* base = static_cast<const std::uint8_t*>(
            CVPixelBufferGetBaseAddress(buffer));
        frame.pixels.resize(
            static_cast<std::size_t>(frame.width) * frame.height * 4U);
        for (std::uint32_t row = 0; row < frame.height; ++row) {
            std::memcpy(
                &frame.pixels[static_cast<std::size_t>(row) * frame.width * 4U],
                base + static_cast<std::size_t>(row) * stride,
                static_cast<std::size_t>(frame.width) * 4U);
        }
        CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
        std::lock_guard lock(recorder.mutex);
        if (frame.tag != Tag::none)
            ++recorder.tagged;
        if (recorder.tagsExpected) {
            /* The corner says which description the frame was drawn for:
             * orange and green are Display P3's, dark blue is sRGB's. */
            const bool wide = frame.is(0.25, 0.25, wideOrange) ||
                frame.is(0.25, 0.25, wideGreen);
            const bool plain = frame.is(0.25, 0.25, wideBlue);
            if (!(wide && frame.tag == Tag::displayP3) &&
                !(plain && frame.tag == Tag::none)) {
                ++recorder.inconsistent;
            }
        }
        recorder.latest = std::move(frame);
        ++recorder.count;
    }

    [[nodiscard]] std::uint64_t taggedFrames()
    {
        std::lock_guard lock(mutex);
        return tagged;
    }

    [[nodiscard]] std::uint64_t delivered()
    {
        std::lock_guard lock(mutex);
        return count;
    }

    [[nodiscard]] bool awaitCount(
        std::uint64_t wanted,
        std::chrono::seconds limit = std::chrono::seconds(60))
    {
        return uml::testing::waitUntil(
            [&] { return delivered() >= wanted; },
            limit,
            std::chrono::milliseconds(5));
    }

    /* Waits for a delivered frame that satisfies `accept`. The limit only
     * fails a mirror that never delivers; a frame arrives in tens of
     * milliseconds. */
    [[nodiscard]] bool await(
        const std::function<bool(const Frame&)>& accept,
        std::chrono::seconds limit = std::chrono::seconds(60))
    {
        return uml::testing::waitUntil(
            [&] {
                std::lock_guard lock(mutex);
                return count != 0 && accept(latest);
            },
            limit,
            std::chrono::milliseconds(5));
    }
};

/* The mirror delivers the guest's display, upright and aspect-preserved,
 * for the same frames the window shows, and nothing once it is stopped. */
void checkFrameTap(MetalPresentation& presentation, Harness& harness)
{
    TapRecorder recorder;
    uml::gpu::setFrameTap(
        &TapRecorder::sink,
        &recorder,
        {.maximumWidth = 64, .framesPerSecond = 60});

    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a scanout larger than the framebuffer was refused");
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.width == 64 && frame.height == 36 &&
            frame.is(0.25, 0.25, red) && frame.is(0.75, 0.25, green) &&
            frame.is(0.25, 0.75, blue) && frame.is(0.75, 0.75, white);
    }), "the mirror did not deliver the scanout, scaled to its size");

    /* A display that stops changing is sent again, so that a consumer of the
     * stream sees it live. */
    require(recorder.awaitCount(recorder.delivered() + 2),
        "the mirror did not repeat a static display");

    require(accepted(harness.present({
                .width = sourceWidth,
                .height = sourceHeight,
                .flipped = true})),
        "a bottom-up scanout was refused");
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.is(0.25, 0.25, blue) && frame.is(0.75, 0.25, white) &&
            frame.is(0.25, 0.75, red) && frame.is(0.75, 0.75, green);
    }), "the mirror did not turn a bottom-up scanout the right way up");

    /* A rectangle keeps its aspect: the top half is 128 by 36. */
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight / 2})),
        "a scanout rectangle was refused");
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.width == 64 && frame.height == 18 &&
            frame.is(0.25, 0.5, red) && frame.is(0.75, 0.5, green);
    }), "the mirror did not take the rectangle's own aspect");

    /* The user's rotation turns the mirror as it turns the window. */
    require(presentation.setRotation(DisplayRotation::clockwise90),
        "rotation did not change");
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a rotated scanout was refused");
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.width < frame.height &&
            frame.is(0.25, 0.25, blue) && frame.is(0.75, 0.25, red) &&
            frame.is(0.25, 0.75, white) && frame.is(0.75, 0.75, green);
    }), "the mirror did not follow the display's rotation");
    require(presentation.setRotation(DisplayRotation::upright),
        "rotation did not return");
    require(recorder.taggedFrames() == 0,
        "the mirror tagged a frame no description called Display P3");

    /* Stopping returns only once no delivery is running or will start, so
     * the receiver may go away: nothing arrives afterwards, whatever the
     * guest shows. */
    uml::gpu::setFrameTap(nullptr, nullptr);
    const auto stopped = recorder.delivered();
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a scanout was refused after the mirror stopped");
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    require(recorder.delivered() == stopped,
        "the mirror delivered a frame after it was stopped");
}

/* The windowless display draws into a layer of its own instead of an
 * MTKView: the drawable's pixels must be the view path's, and the layer must
 * keep recycling its three drawables, because a layer outside any window that
 * stopped handing them out would stall each draw for the drawable timeout. */
void checkLayerDraw(MetalPresentation& presentation, Harness& harness)
{
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    CapturingMetalLayer* layer = [CapturingMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.maximumDrawableCount = 3;
    layer.drawableSize = CGSizeMake(framebufferWidth, framebufferHeight);

    /* One draw, with the previous frame still retiring retried, as the
     * view's draw is. Returns the time it took. */
    const auto drawOnce = [&]() -> std::chrono::steady_clock::duration {
        const auto begin = std::chrono::steady_clock::now();
        const auto target = presentation.statistics().presentedFrames + 1;
        const auto deadline = begin + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < deadline) {
            layer.lastDrawable = nil;
            presentation.drawLayer((__bridge void*)layer);
            if (uml::testing::waitUntil(
                    [&] {
                        return presentation.statistics().presentedFrames >=
                            target;
                    },
                    std::chrono::seconds(1))) {
                return std::chrono::steady_clock::now() - begin;
            }
        }
        require(false, "the layer never completed a frame");
        return {};
    };

    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a scanout larger than the framebuffer was refused");
    drawOnce();
    require(layer.lastDrawable != nil, "the layer handed out no drawable");
    const auto pixels = uml::gpu::testing::readTexture(
        queue, layer.lastDrawable.texture, framebufferWidth, framebufferHeight,
        framebufferWidth * 4U);
    require(pixelIs(pixels, 16, 9, red) && pixelIs(pixels, 48, 9, green) &&
            pixelIs(pixels, 16, 27, blue) && pixelIs(pixels, 48, 27, white),
        "a scanout drawn into a windowless layer was not scaled into it");

    /* Many more frames than the layer has drawables, each shown before the
     * next is offered, as a guest at the display's pace does. */
    constexpr int frames = 300;
    std::chrono::steady_clock::duration slowest {};
    for (int frame = 0; frame < frames; ++frame) {
        require(accepted(harness.present({
                    .width = sourceWidth, .height = sourceHeight})),
            "a scanout was refused while the layer recycled its drawables");
        slowest = std::max(slowest, drawOnce());
    }
    require(slowest < std::chrono::milliseconds(500),
        "a windowless layer stopped recycling its drawables");
}

/* A CPU-rendered display, which is what a guest without a direct scanout
 * shows, is mirrored too. */
void checkFrameTapCpu(MetalPresentation& presentation)
{
    TapRecorder recorder;
    uml::gpu::setFrameTap(
        &TapRecorder::sink,
        &recorder,
        {.maximumWidth = 64, .framesPerSecond = 60});
    writeCpuFrame(presentation, green);
    const auto width = presentation.framebuffer().width();
    const auto height = presentation.framebuffer().height();
    require(recorder.await([&](const TapRecorder::Frame& frame) {
        return frame.width == width && frame.height == height &&
            frame.is(0.1, 0.1, green) && frame.is(0.9, 0.9, green);
    }), "the mirror did not deliver the CPU framebuffer");
    writeCpuFrame(presentation, red);
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.is(0.5, 0.5, red);
    }), "the mirror did not follow a new CPU frame");
    require(recorder.taggedFrames() == 0,
        "the mirror tagged a CPU frame no description called Display P3");
    uml::gpu::setFrameTap(nullptr, nullptr);
}

/* The mirror holds a display-sized texture of the CPU image while it takes
 * frames from it, and not a byte longer: a guest's GPU scanout replaces the
 * image, a new mode gives it another size, and the mirror's stop ends its
 * use of it. Each is shown by the device's allocation, with no window
 * drawing the image, so only the mirror's own copy is in it. */
void checkMirrorReleasesItsCpuTextures(
    MetalPresentation& presentation, Harness& harness)
{
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
    constexpr std::uint32_t bigWidth = 2048;
    constexpr std::uint32_t bigHeight = 1152;
    constexpr std::size_t oneTexture = 8U << 20;
    TapRecorder recorder;
    uml::gpu::setFrameTap(
        &TapRecorder::sink,
        &recorder,
        {.maximumWidth = 64, .framesPerSecond = 60});
    /* A CPU image the mirror has sent a frame of, in the colour given. */
    const auto mirrored = [&](const Pixel& colour) {
        if (presentation.framebuffer().width() != bigWidth) {
            require(presentation.resize(bigWidth, bigHeight),
                "the CPU mode did not change");
        }
        writeCpuFrame(presentation, colour);
        require(recorder.await([&](const TapRecorder::Frame& frame) {
            return frame.is(0.5, 0.5, colour);
        }), "the mirror did not deliver the CPU framebuffer");
        return device.currentAllocatedSize;
    };
    const auto gaveBack = [&](std::uint64_t held) {
        return uml::testing::waitUntil([&] {
            return device.currentAllocatedSize + oneTexture < held;
        }, std::chrono::seconds(5));
    };

    auto held = mirrored(green);
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a native frame after a CPU frame was refused");
    require(gaveBack(held),
        "a native frame left the mirror's texture of the CPU image");
    presentation.publishCpuFrame();

    held = mirrored(blue);
    require(presentation.resize(framebufferWidth, framebufferHeight),
        "the CPU mode did not return");
    /* At once: the mirror's next frame would replace a texture of the wrong
     * size, but the mode's change itself owes the memory back. */
    require(device.currentAllocatedSize + oneTexture < held,
        "a new mode left the mirror's texture of the old CPU image");

    held = mirrored(white);
    uml::gpu::setFrameTap(nullptr, nullptr);
    require(gaveBack(held),
        "a mirror that stopped kept its texture of the CPU image");
    require(presentation.resize(framebufferWidth, framebufferHeight),
        "the CPU mode did not return");

    /* A mirror that stops while the thread waits out the frame interval:
     * the thread takes one more frame for the sink it holds, and then has
     * nothing to wait for, so the textures go when it comes round, not
     * only when a wake finds no sink. The second frame lands inside one
     * interval of the first, which puts the thread in that wait; the
     * settle is the thread's way there, and a late thread only makes the
     * check weaker, never wrong. */
    uml::gpu::setFrameTap(
        &TapRecorder::sink,
        &recorder,
        {.maximumWidth = 64, .framesPerSecond = 2});
    held = mirrored(blue);
    writeCpuFrame(presentation, red);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uml::gpu::setFrameTap(nullptr, nullptr);
    require(gaveBack(held),
        "a mirror that stopped during the frame interval kept its textures");
    require(presentation.resize(framebufferWidth, framebufferHeight),
        "the CPU mode did not return");
}

constexpr std::uint32_t displayP3Colorimetry = 11;
constexpr std::uint32_t bt2020RgbColorimetry = 9;
constexpr std::uint32_t theatreP3Colorimetry = 12;

[[nodiscard]] FrameDescription describedAs(
    std::uint32_t colorimetry, bool hdr = false)
{
    FrameDescription description;
    description.colorimetry = colorimetry;
    if (hdr) {
        description.hasMetadata = true;
        description.eotf = 2;
    }
    return description;
}

[[nodiscard]] MetalScanout scanoutDescribed(
    const FrameDescription& description, bool flipped = false)
{
    MetalScanout scanout {
        .width = sourceWidth, .height = sourceHeight, .flipped = flipped};
    scanout.description = description;
    return scanout;
}

/* The wide texture's quadrants as drawn into a framebuffer-sized target. */
[[nodiscard]] bool showsWideCodes(const std::vector<std::uint8_t>& pixels)
{
    return pixelIs(pixels, 16, 9, wideOrange) &&
        pixelIs(pixels, 48, 9, wideGreen) &&
        pixelIs(pixels, 16, 27, wideBlue) &&
        pixelIs(pixels, 48, 27, wideGrey);
}

[[nodiscard]] bool layerHolds(CAMetalLayer* layer, CGColorSpaceRef expected)
{
    CGColorSpaceRef current = layer.colorspace;
    if (expected == nullptr)
        return current == nullptr;
    return current != nullptr && CFEqual(current, expected);
}

/* The glass: a frame of Display P3 turns the layer's colour space to Display
 * P3 (the system converts for the screen it is on, so there is no pass of
 * ours: the drawable holds the frame's codes), and a frame of sRGB, of no
 * description, or of anything else leaves the layer untagged, as it always
 * was. A layer that no Display P3 frame has touched is neither read nor
 * written, which the write counter shows. The window's view and the
 * windowless layer follow the same rule. */
void checkColourGlass(
    MetalPresentation& presentation,
    Harness& harness,
    std::vector<std::uint8_t>& pixels)
{
    CGColorSpaceRef displayP3 =
        CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    require(displayP3 != nullptr, "the system has no Display P3");
    CAMetalLayer* layer = harness.layer();
    /* A view's layer comes with sRGB; a frame that is not Display P3 is shown
     * in whatever the layer came with. */
    CGColorSpaceRef original = layer.colorspace;
    require(original != nullptr, "the view's layer came with no colour space");
    CFRetain(original);
    const auto tags = drawableTags(
        (__bridge id<MTLDevice>)presentation.device(), original);
    const auto writes = [&] {
        return presentation.statistics().colourLayerWrites;
    };
    const auto show = [&](const FrameDescription& description) {
        require(accepted(harness.present(scanoutDescribed(description))),
            "a described scanout was refused");
        require(harness.draw(pixels), "a described frame was not drawn");
        require(showsWideCodes(pixels),
            "a described frame's codes changed on the way to the drawable");
    };
    /* The layer, and the drawable the frame was drawn into: the colour space
     * is the one of the frame itself, also on the frame that changes it (a
     * drawable takes the layer's colour space as it is handed out). */
    const auto expect = [&](bool tagged, std::uint64_t written,
                            const char* message) {
        require(layerHolds(layer, tagged ? displayP3 : original) &&
                writes() == written,
            message);
        if (tags.distinguishes()) {
            require(harness.drawableSpace() ==
                    (tagged ? tags.displayP3 : tags.base),
                "a frame was drawn into a drawable of another frame's "
                "colour space");
        }
    };

    show({});
    expect(false, 0, "a frame with no description tagged the layer");
    show(describedAs(0));
    expect(false, 0, "an sRGB frame tagged the layer");
    show(describedAs(displayP3Colorimetry));
    expect(true, 1, "a Display P3 frame did not tag the layer once");
    show(describedAs(displayP3Colorimetry));
    show(describedAs(displayP3Colorimetry));
    expect(true, 1, "Display P3 frames tagged the layer again");
    show({});
    expect(false, 2, "an sRGB frame after Display P3 did not clear the tag");
    show({});
    show(describedAs(0));
    expect(false, 2, "sRGB frames wrote the layer again");
    show(describedAs(bt2020RgbColorimetry));
    expect(false, 2, "a BT.2020 frame tagged the layer");
    show(describedAs(displayP3Colorimetry));
    expect(true, 3, "Display P3 after sRGB did not tag the layer");
    show(describedAs(bt2020RgbColorimetry));
    expect(false, 4, "a BT.2020 frame after Display P3 kept the tag");
    show(describedAs(displayP3Colorimetry));
    expect(true, 5, "Display P3 after BT.2020 did not tag the layer");
    /* HDR is not wide colour, whatever its primaries; nor is the theatre
     * white point's P3. */
    show(describedAs(displayP3Colorimetry, true));
    expect(false, 6, "an HDR frame was tagged Display P3");
    show(describedAs(displayP3Colorimetry));
    expect(true, 7, "Display P3 after HDR did not tag the layer");
    show(describedAs(theatreP3Colorimetry));
    expect(false, 8, "a theatre-white P3 frame was tagged Display P3");

    /* A CPU frame is the same, and a resize shows the same frame again. */
    const auto allWide = [&](const Pixel& colour, const char* message) {
        require(harness.draw(pixels) && allOf(pixels, colour), message);
    };
    const auto p3 = describedAs(displayP3Colorimetry);
    writeCpuFrame(presentation, wideOrange, &p3);
    allWide(wideOrange, "a Display P3 CPU frame's codes changed");
    expect(true, 9, "a Display P3 CPU frame did not tag the layer");
    presentation.publishCpuFrame();
    allWide(wideOrange, "a CPU frame shown again changed");
    expect(true, 9, "a CPU frame shown again lost its colour");
    writeCpuFrame(presentation, wideGreen, nullptr);
    allWide(wideGreen, "a CPU frame's codes changed");
    expect(true, 9, "a CPU frame with no description changed the colour");
    const FrameDescription none {};
    writeCpuFrame(presentation, wideGreen, &none);
    allWide(wideGreen, "an sRGB CPU frame's codes changed");
    expect(false, 10, "an sRGB CPU frame did not clear the tag");

    CFRelease(original);
    CFRelease(displayP3);
}

/* One draw into a layer that belongs to no window. */
void drawIntoLayer(
    MetalPresentation& presentation,
    CapturingMetalLayer* layer,
    id<MTLCommandQueue> queue,
    std::vector<std::uint8_t>& pixels)
{
    const auto target = presentation.statistics().presentedFrames + 1;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        layer.lastDrawable = nil;
        presentation.drawLayer((__bridge void*)layer);
        if (uml::testing::waitUntil(
                [&] {
                    return presentation.statistics().presentedFrames >=
                        target;
                },
                std::chrono::seconds(1))) {
            require(layer.lastDrawable != nil, "the layer had no drawable");
            pixels = uml::gpu::testing::readTexture(
                queue, layer.lastDrawable.texture, framebufferWidth,
                framebufferHeight, framebufferWidth * 4U);
            return;
        }
    }
    require(false, "the layer never completed a frame");
}

void checkColourLayer(MetalPresentation& presentation, Harness& harness)
{
    CGColorSpaceRef displayP3 =
        CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    CapturingMetalLayer* layer = [CapturingMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.maximumDrawableCount = 3;
    layer.drawableSize = CGSizeMake(framebufferWidth, framebufferHeight);
    std::vector<std::uint8_t> pixels;
    /* What a layer of a given pixel format comes with, which an sRGB or other
     * frame leaves as it was. */
    CGColorSpaceRef original = layer.colorspace;
    require(original != nullptr, "a new layer came with no colour space");
    CFRetain(original);
    const auto tags = drawableTags(device, original);
    /* The drawable the layer handed out for the last frame. */
    const auto drawnAs = [&](bool wide) {
        return !tags.distinguishes() ||
            surfaceColourSpace(layer.lastDrawable.texture) ==
            (wide ? tags.displayP3 : tags.base);
    };
    const auto written = presentation.statistics().colourLayerWrites;
    const auto show = [&](const FrameDescription& description) {
        require(accepted(harness.present(scanoutDescribed(description))),
            "a described scanout was refused");
        drawIntoLayer(presentation, layer, queue, pixels);
        require(showsWideCodes(pixels),
            "a frame's codes changed on the way into a windowless layer");
    };
        show({});
    require(layerHolds(layer, original) &&
            presentation.statistics().colourLayerWrites == written &&
            drawnAs(false),
        "an sRGB frame wrote a windowless layer");
    show(describedAs(displayP3Colorimetry));
    require(layerHolds(layer, displayP3) &&
            presentation.statistics().colourLayerWrites == written + 1,
        "a Display P3 frame did not tag a windowless layer");
    require(drawnAs(true),
        "a Display P3 frame was drawn into a drawable of the frame before's "
        "colour space");
    show(describedAs(displayP3Colorimetry));
    require(presentation.statistics().colourLayerWrites == written + 1 &&
            drawnAs(true),
        "a Display P3 frame tagged a windowless layer twice");
    show(describedAs(bt2020RgbColorimetry));
    require(layerHolds(layer, original) &&
            presentation.statistics().colourLayerWrites == written + 2,
        "a BT.2020 frame left a windowless layer tagged");
    require(drawnAs(false),
        "a BT.2020 frame was drawn into a Display P3 drawable");
    CFRelease(original);
    CFRelease(displayP3);
}

/* The mirror's buffers carry what a consumer needs to convert a frame of
 * Display P3 for its own screen: the colour space, the P3 primaries and the
 * sRGB transfer, together. A buffer that held a Display P3 frame and is
 * handed out again for an sRGB one must not keep its tags (the pool clears
 * them, which this checks rather than assumes): each frame's corner says
 * which description it was drawn for, and the recorder counts the frames that
 * disagree with their tag. The pixels are the frame's codes, unconverted. */
void checkColourTap(MetalPresentation& presentation, Harness& harness)
{
    TapRecorder recorder;
    recorder.tagsExpected = true;
    const auto p3 = describedAs(displayP3Colorimetry);
    const FrameDescription none {};
    const auto written = presentation.statistics().colourTapWrites;
    require(accepted(harness.present(scanoutDescribed(p3))),
        "a Display P3 scanout was refused");
    uml::gpu::setFrameTap(
        &TapRecorder::sink,
        &recorder,
        {.maximumWidth = 64, .framesPerSecond = 60});
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.tag == TapRecorder::Tag::displayP3 &&
            frame.is(0.25, 0.25, wideOrange) &&
            frame.is(0.75, 0.25, wideGreen) &&
            frame.is(0.25, 0.75, wideBlue) &&
            frame.is(0.75, 0.75, wideGrey);
    }), "the mirror did not deliver a Display P3 frame tagged, with its codes");
    require(presentation.statistics().colourTapWrites > written,
        "the mirror's tags were not counted");

    /* More frames than the pool has buffers (it keeps three), so each buffer
     * is handed out again for the new description; the mirror sends a
     * static display only once a second, so each is a new frame. A bottom-up
     * scanout puts the dark blue in the corner. */
    constexpr int churn = 30;
    const auto next = [&](const MetalScanout& scanout, const char* message,
                          const std::function<bool(
                              const TapRecorder::Frame&)>& accept) {
        require(accepted(harness.present(scanout)), "a scanout was refused");
        require(recorder.await(accept), message);
        for (int frame = 0; frame < churn; ++frame) {
            require(accepted(harness.present(scanout)),
                "a scanout was refused");
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    };
    next(scanoutDescribed(none, true),
        "the mirror did not deliver an sRGB frame untagged",
        [](const TapRecorder::Frame& frame) {
            return frame.tag == TapRecorder::Tag::none &&
                frame.is(0.25, 0.25, wideBlue) &&
                frame.is(0.75, 0.75, wideGreen);
        });
    next(scanoutDescribed(p3),
        "the mirror did not tag a Display P3 frame again",
        [](const TapRecorder::Frame& frame) {
            return frame.tag == TapRecorder::Tag::displayP3 &&
                frame.is(0.25, 0.25, wideOrange);
        });
    next(scanoutDescribed(describedAs(bt2020RgbColorimetry), true),
        "the mirror did not deliver a BT.2020 frame untagged",
        [](const TapRecorder::Frame& frame) {
            return frame.tag == TapRecorder::Tag::none &&
                frame.is(0.25, 0.25, wideBlue);
        });

    /* The same for the CPU framebuffer. */
    writeCpuFrame(presentation, wideGreen, &p3);
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.tag == TapRecorder::Tag::displayP3 &&
            frame.is(0.5, 0.5, wideGreen);
    }), "the mirror did not tag a Display P3 CPU frame");
    writeCpuFrame(presentation, wideBlue, &none);
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.tag == TapRecorder::Tag::none &&
            frame.is(0.5, 0.5, wideBlue);
    }), "the mirror did not deliver an sRGB CPU frame untagged");
    for (int frame = 0; frame < churn; ++frame) {
        writeCpuFrame(presentation, wideBlue, &none);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    /* A new mode's first frame has no pixels and no description: it is not
     * the Display P3 frame before it, so it is delivered untagged. (A black
     * frame is neither of the colours the check below reads.) */
    writeCpuFrame(presentation, wideGreen, &p3);
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.tag == TapRecorder::Tag::displayP3 &&
            frame.is(0.5, 0.5, wideGreen);
    }), "the mirror did not tag a Display P3 CPU frame before a resize");
    {
        std::lock_guard lock(recorder.mutex);
        recorder.tagsExpected = false;
    }
    require(presentation.resize(framebufferWidth / 2, framebufferHeight / 2),
        "the CPU framebuffer did not take a new mode");
    presentation.publishCpuFrame();
    require(recorder.await([](const TapRecorder::Frame& frame) {
        return frame.tag == TapRecorder::Tag::none &&
            frame.is(0.5, 0.5, black);
    }, std::chrono::seconds(20)),
        "the mirror's blank frame of a new mode carried the colour of the "
        "frame before");
    require(presentation.resize(framebufferWidth, framebufferHeight),
        "the CPU framebuffer did not return to its mode");

    uml::gpu::setFrameTap(nullptr, nullptr);
    std::lock_guard lock(recorder.mutex);
    require(recorder.tagged != 0, "the mirror tagged no frame");
    require(recorder.inconsistent == 0,
        "a mirrored frame carried the tags of another description");
}

/* A frame with no pixels (the first of a new mode, or of a cleared display)
 * is no colour: it leaves a layer that a Display P3 frame turned as it is, so
 * that a wide display is not turned twice around a frame that shows only the
 * clear, and the next frame of Display P3 finds the layer ready. */
void checkBlankFrames(
    MetalPresentation& presentation,
    Harness& harness,
    std::vector<std::uint8_t>& pixels)
{
    CGColorSpaceRef displayP3 =
        CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    CAMetalLayer* layer = harness.layer();
    const auto p3 = describedAs(displayP3Colorimetry);
    const auto showP3 = [&] {
        require(accepted(harness.present(scanoutDescribed(p3))),
            "a Display P3 scanout was refused");
        require(harness.draw(pixels) && showsWideCodes(pixels),
            "a Display P3 frame was not drawn");
    };
    showP3();
    require(layerHolds(layer, displayP3),
        "a Display P3 frame did not tag the layer");
    const auto written = presentation.statistics().colourLayerWrites;

    require(presentation.resize(framebufferWidth / 2, framebufferHeight / 2),
        "the CPU framebuffer did not take a new mode");
    presentation.publishCpuFrame();
    require(harness.draw(pixels) && allOf(pixels, black),
        "the first frame of a new mode was not black");
    require(layerHolds(layer, displayP3) &&
            presentation.statistics().colourLayerWrites == written,
        "a blank frame turned a Display P3 layer back");
    showP3();
    require(layerHolds(layer, displayP3) &&
            presentation.statistics().colourLayerWrites == written,
        "a Display P3 frame after a blank frame wrote the layer again");

    /* A clear is the same, and the description of a cleared display is
     * sRGB's: the frame after it, a Display P3 one, tags the layer again. */
    presentation.framebuffer().clear();
    presentation.publishCpuFrame();
    require(harness.draw(pixels) && allOf(pixels, black),
        "a cleared display was not black");
    require(layerHolds(layer, displayP3) &&
            presentation.statistics().colourLayerWrites == written,
        "a blank frame after a clear turned a Display P3 layer back");

    /* An sRGB layer is not turned by a blank frame either. */
    require(accepted(harness.present(scanoutDescribed({}))),
        "an sRGB scanout was refused");
    require(harness.draw(pixels) && showsWideCodes(pixels),
        "an sRGB frame was not drawn");
    require(!layerHolds(layer, displayP3) &&
            presentation.statistics().colourLayerWrites == written + 1,
        "an sRGB frame did not give the layer back");
    require(presentation.resize(framebufferWidth, framebufferHeight),
        "the CPU framebuffer did not return to its mode");
    presentation.publishCpuFrame();
    require(harness.draw(pixels) && allOf(pixels, black),
        "the first frame of the old mode was not black");
    require(!layerHolds(layer, displayP3) &&
            presentation.statistics().colourLayerWrites == written + 1,
        "a blank frame turned an sRGB layer");
    CFRelease(displayP3);
}

/* Runs the main thread's loop, which a block booked there needs, until
 * `done` holds. */
[[nodiscard]] bool pumpMainUntil(const std::function<bool()>& done)
{
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    }
    return true;
}

/* A window's view outlives the presentation that drew into it: the next run
 * (the same app's next guest) draws into the same layer. A presentation that
 * stops gives the layer back what it had, from whatever thread stops it, so
 * that the next run starts from the view's own colour space and takes the one
 * it finds for its own base. */
void checkShutdownGivesTheLayerBack()
{
    auto first = std::make_unique<MetalPresentation>(
        framebufferWidth, framebufferHeight);
    id<MTLDevice> device = (__bridge id<MTLDevice>)first->device();
    const Quadrants wide {wideOrange, wideGreen, wideBlue, wideGrey};
    Harness harness {*first, makeQuadrantTexture(device, wide)};
    CAMetalLayer* layer = harness.layer();
    CGColorSpaceRef original = layer.colorspace;
    require(original != nullptr, "the view's layer came with no colour space");
    CFRetain(original);
    CGColorSpaceRef displayP3 =
        CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
    const auto tags = drawableTags(device, original);
    std::vector<std::uint8_t> pixels;
    const auto show = [&](const FrameDescription& description) {
        require(accepted(harness.present(scanoutDescribed(description))),
            "a described scanout was refused");
        if (!harness.draw(pixels)) {
            std::fputs(
                "metal-presentation: skipped the view reuse checks: no "
                "offscreen drawable\n",
                stderr);
            std::_Exit(skipped);
        }
        require(showsWideCodes(pixels),
            "a described frame's codes changed on the way to the drawable");
    };

    show(describedAs(displayP3Colorimetry));
    require(layerHolds(layer, displayP3),
        "a Display P3 frame did not tag the view's layer");
    first->shutdown();
    require(layerHolds(layer, original),
        "a presentation that stopped left the view's layer Display P3");

    /* The same view for the next run, which starts from what it came with:
     * an sRGB frame writes nothing and its drawable is sRGB. */
    auto second = std::make_unique<MetalPresentation>(
        framebufferWidth, framebufferHeight);
    harness.rebind(*second);
    harness.useSource(makeQuadrantTexture(
        (__bridge id<MTLDevice>)second->device(), wide));
    show(describedAs(0));
    require(layerHolds(layer, original) &&
            second->statistics().colourLayerWrites == 0,
        "an sRGB frame of the next run found the layer Display P3");
    require(!tags.distinguishes() || harness.drawableSpace() == tags.base,
        "an sRGB frame of the next run was drawn into a Display P3 drawable");

    /* And stopped from another thread: the layer is restored where it
     * belongs, the main thread, whose loop this test runs. */
    show(describedAs(displayP3Colorimetry));
    require(layerHolds(layer, displayP3),
        "a Display P3 frame of the next run did not tag the layer");
    std::thread([&] { second->shutdown(); }).join();
    require(pumpMainUntil([&] { return layerHolds(layer, original); }),
        "a presentation stopped from another thread left the layer Display P3");
    CFRelease(original);
    CFRelease(displayP3);
}

/* A presentation that stops does not leave its frame on the GPU: the process
 * may end soon after, and a command buffer still queued then is work the
 * host's kernel has to finish. The frame is drawn and the presentation stopped
 * at once, with nothing in between that waits for the GPU; the frame's own
 * completion has been counted by the time the stop returns. A stop that does
 * not wait finds the frame in flight in most rounds, which is what the rounds
 * are for. A draw after the stop starts no frame. */
void checkShutdownWaitsForTheFrameOnTheGpu()
{
    constexpr int rounds = 40;
    for (int round = 0; round < rounds; ++round) {
        MetalPresentation presentation(framebufferWidth, framebufferHeight);
        id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
        const Quadrants wide {wideOrange, wideGreen, wideBlue, wideGrey};
        Harness harness {presentation, makeQuadrantTexture(device, wide)};
        require(accepted(harness.present({
                    .width = sourceWidth, .height = sourceHeight})),
            "a scanout was refused");
        harness.drawOnce();
        if (!harness.drewIntoADrawable()) {
            std::fputs(
                "metal-presentation: skipped the shutdown wait check: no "
                "offscreen drawable\n",
                stderr);
            return;
        }
        presentation.shutdown();
        require(presentation.statistics().presentedFrames == 1,
            "a presentation that stopped left its frame on the GPU");

        /* Nothing is drawn after the stop, and a settle finds nothing out. */
        harness.drawOnce();
        require(presentation.statistics().presentedFrames == 1,
            "a presentation that stopped drew a frame");
        require(presentation.settle(std::chrono::milliseconds {100}),
            "a presentation that stopped has a frame on the GPU");
    }
}

/* A presentation that stops while a draw is turning the layer to Display P3
 * does not leave it so: on iOS the draw runs on the main thread and the stop
 * on the runtime's. The draw is held at the one point where a stop can do
 * harm, where it has found the presentation running and has not yet taken the
 * lock under which it tags, and the stop runs to its end there. The draw then
 * finds the presentation stopped and writes nothing. The held draw has the
 * frame, so the stop waits for it for the whole of its bound (shutdownFrameWait)
 * and says so on stderr: that line, and the two seconds, belong to this case. */
void checkStopBetweenTheCheckAndTheTag()
{
    auto presentation = std::make_unique<MetalPresentation>(
        framebufferWidth, framebufferHeight);
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation->device();
    const Quadrants wide {wideOrange, wideGreen, wideBlue, wideGrey};
    Harness harness {*presentation, makeQuadrantTexture(device, wide)};
    CAMetalLayer* layer = harness.layer();
    CGColorSpaceRef original = layer.colorspace;
    require(original != nullptr, "the view's layer came with no colour space");
    CFRetain(original);
    require(accepted(harness.present(
                scanoutDescribed(describedAs(displayP3Colorimetry)))),
        "a Display P3 scanout was refused");

    const dispatch_semaphore_t reached = dispatch_semaphore_create(0);
    const dispatch_semaphore_t resume = dispatch_semaphore_create(0);
    harness.holdNextDrawAtTheLayer(reached, resume);
    std::thread stopper([&] {
        require(dispatch_semaphore_wait(
                    reached,
                    dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
            "the draw never reached the layer");
        presentation->shutdown();
        dispatch_semaphore_signal(resume);
    });
    harness.drawOnce();
    stopper.join();
    require(layerHolds(layer, original),
        "a draw that found the presentation running tagged the layer Display "
        "P3 after the presentation stopped");
    require(presentation->statistics().colourLayerWrites == 0,
        "a draw wrote the layer's colour space after the presentation stopped");
    /* The stop gave up on the held frame at its bound and returned; the draw
     * that went on after it commits nothing (a frame that was committed would
     * be counted when the GPU finishes it, which a short wait lets it do). */
    std::this_thread::sleep_for(std::chrono::milliseconds {300});
    require(presentation->statistics().presentedFrames == 0,
        "a draw committed a frame after the presentation stopped");
    CFRelease(original);
}

/* The other order of the same two: the stop arrives while the draw is
 * tagging, with the lock held. The stop waits for that lock, and so finds the
 * tag and gives it back. The draw is held in its read of the layer's colour
 * space for a short bound, which the stop outlasts only because it is
 * waiting: the result does not depend on the bound, which only ends the hold
 * when the stop is not waiting (a stop that did not take the lock finishes
 * inside it and the draw tags afterwards). */
void checkStopDuringTheTag()
{
    auto presentation = std::make_unique<MetalPresentation>(
        framebufferWidth, framebufferHeight);
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation->device();
    const Quadrants wide {wideOrange, wideGreen, wideBlue, wideGrey};
    Harness harness {*presentation, makeQuadrantTexture(device, wide)};
    StallingMetalLayer* layer = [StallingMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.maximumDrawableCount = 3;
    layer.drawableSize = CGSizeMake(framebufferWidth, framebufferHeight);
    CGColorSpaceRef original = layer.colorspace;
    require(original != nullptr, "the layer came with no colour space");
    CFRetain(original);
    require(accepted(harness.present(
                scanoutDescribed(describedAs(displayP3Colorimetry)))),
        "a Display P3 scanout was refused");

    const dispatch_semaphore_t reached = dispatch_semaphore_create(0);
    const dispatch_semaphore_t resume = dispatch_semaphore_create(0);
    layer.reached = reached;
    layer.resume = resume;
    layer.waitSeconds = 0.1;
    layer.stallOnColourspace = YES;
    std::thread stopper([&] {
        require(dispatch_semaphore_wait(
                    reached,
                    dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0,
            "the draw never reached the layer's colour space");
        presentation->shutdown();
        dispatch_semaphore_signal(resume);
    });
    presentation->drawLayer((__bridge void*)layer);
    stopper.join();
    /* The stop saw the tag the draw made, and booked its return on the main
     * thread, whose loop this test runs. */
    require(pumpMainUntil([&] { return layerHolds(layer, original); }),
        "a presentation that stopped during a tag left the layer Display P3");
    CFRelease(original);
}

/* A guest that repaints its framebuffer while the window draws it and the
 * mirror copies it: each of the frames the two show is one frame of the
 * guest, its pixels with its own description, never the pixels of one and
 * the colour of the next. The frames alternate between Display P3 orange and
 * sRGB blue, each in its own description, on a framebuffer big enough for a
 * copy to take a while; the window's drawable and the mirror's buffer each say
 * which they were drawn for (the colour space of the surface, the tags of
 * the buffer) and the corner says which frame they hold. */
void checkConcurrentCpuFrames()
{
    constexpr std::uint32_t bigWidth = 1920;
    constexpr std::uint32_t bigHeight = 1080;
    MetalPresentation presentation(bigWidth, bigHeight);
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
    Harness harness {presentation, makeQuadrantTexture(device)};
    const auto tags = drawableTags(device, harness.layer().colorspace);
    const auto orange =
        uml::gpu::testing::solidImage(wideOrange, bigWidth, bigHeight);
    const auto blue =
        uml::gpu::testing::solidImage(wideBlue, bigWidth, bigHeight);
    const auto p3 = describedAs(displayP3Colorimetry);
    const FrameDescription none {};
    const auto update = [&](bool wide) {
        const auto& image = wide ? orange : blue;
        require(presentation.updateCpuFrame(
                    wide ? p3 : none,
                    [&](ScanoutFramebuffer& framebuffer) {
                        const auto written = framebuffer.update(
                            image,
                            bigWidth,
                            bigHeight,
                            static_cast<std::size_t>(bigWidth) * 4U,
                            uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm,
                            0,
                            0,
                            0,
                            0,
                            bigWidth,
                            bigHeight);
                        return written.width != 0 && written.height != 0;
                    }),
            "the CPU framebuffer refused a whole-mode update");
    };
    update(false);

    TapRecorder recorder;
    recorder.tagsExpected = true;
    uml::gpu::setFrameTap(
        &TapRecorder::sink,
        &recorder,
        {.maximumWidth = 64, .framesPerSecond = 60});
    std::atomic_bool stop {false};
    std::thread writer([&] {
        bool wide = false;
        while (!stop.load(std::memory_order_acquire)) {
            wide = !wide;
            update(wide);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });

    std::vector<std::uint8_t> pixels;
    std::uint64_t drawn = 0;
    std::uint64_t drawnWide = 0;
    std::uint64_t drawnPlain = 0;
    std::uint64_t inconsistent = 0;
    const auto nearTo = [&](const Pixel& expected) {
        const auto* pixel = &pixels[(9 * framebufferWidth + 16) * 4];
        for (std::size_t channel = 0; channel < expected.size(); ++channel) {
            const int difference = static_cast<int>(pixel[channel]) -
                static_cast<int>(expected[channel]);
            if (difference < -3 || difference > 3)
                return false;
        }
        return true;
    };
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!harness.draw(pixels))
            break;
        ++drawn;
        const bool wide = nearTo(wideOrange);
        const bool plain = nearTo(wideBlue);
        drawnWide += wide ? 1U : 0U;
        drawnPlain += plain ? 1U : 0U;
        if (tags.distinguishes()) {
            const int space = harness.drawableSpace();
            if (!(wide && space == tags.displayP3) &&
                !(plain && space == tags.base)) {
                ++inconsistent;
            }
        }
    }
    stop.store(true, std::memory_order_release);
    writer.join();
    uml::gpu::setFrameTap(nullptr, nullptr);

    require(drawn >= 20 && drawnWide != 0 && drawnPlain != 0,
        "the window drew too few frames of the guest's alternating colours");
    require(inconsistent == 0,
        "a frame of the window was drawn for another description than its "
        "pixels");
    std::lock_guard lock(recorder.mutex);
    require(recorder.count >= 20 && recorder.tagged != 0 &&
            recorder.tagged < recorder.count,
        "the mirror delivered too few frames of the guest's alternating "
        "colours");
    require(recorder.inconsistent == 0,
        "a mirrored frame carried the tags of another description than its "
        "pixels");
    presentation.shutdown();
}

int run()
{
    std::unique_ptr<MetalPresentation> presentation;
    try {
        presentation = std::make_unique<MetalPresentation>(
            framebufferWidth, framebufferHeight);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "metal-presentation: skipped: %s\n", error.what());
        return skipped;
    }
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation->device();
    Harness harness {*presentation, makeQuadrantTexture(device)};

    /* Rejected before any pixel check so a host without offscreen drawables
     * still answers whether the presenter takes the frame. */
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a scanout larger than the framebuffer was refused");
    require(!accepted(harness.present({
                .sourceX = 100, .width = 64, .height = 36})),
        "a scanout reaching past its source was accepted");
    require(!accepted(harness.present({
                .sourceWidth = sourceWidth * 2,
                .sourceHeight = sourceHeight * 2,
                .width = sourceWidth * 2,
                .height = sourceHeight * 2})),
        "a texture smaller than its source was accepted");

    /* The mirror renders into its own surfaces, so it needs no drawable. */
    checkFrameTap(*presentation, harness);

    std::vector<std::uint8_t> pixels;
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a scanout larger than the framebuffer was refused");
    if (!harness.draw(pixels)) {
        std::fputs(
            "metal-presentation: skipped pixel checks: no offscreen drawable\n",
            stderr);
        return skipped;
    }
    require(pixelIs(pixels, 16, 9, red) && pixelIs(pixels, 48, 9, green) &&
            pixelIs(pixels, 16, 27, blue) && pixelIs(pixels, 48, 27, white),
        "a scanout larger than the framebuffer was not scaled into it");
    checkLayerDraw(*presentation, harness);

    /* Columns 16-79 of the top half: the red-green boundary at column 64
     * lands three quarters of the way across. */
    require(accepted(harness.present({
                .sourceX = 16,
                .width = sourceWidth / 2,
                .height = sourceHeight / 2})),
        "a scanout rectangle inside its source was refused");
    require(harness.draw(pixels), "the sub-rectangle frame was not drawn");
    require(pixelIs(pixels, 0, 0, red) && pixelIs(pixels, 38, 18, red) &&
            pixelIs(pixels, 56, 18, green) && pixelIs(pixels, 63, 35, green),
        "a scanout rectangle did not show only its own pixels");

    require(accepted(harness.present({
                .width = sourceWidth,
                .height = sourceHeight,
                .flipped = true})),
        "a bottom-up scanout larger than the framebuffer was refused");
    require(harness.draw(pixels), "the bottom-up frame was not drawn");
    require(pixelIs(pixels, 16, 9, blue) && pixelIs(pixels, 48, 9, white) &&
            pixelIs(pixels, 16, 27, red) && pixelIs(pixels, 48, 27, green),
        "a bottom-up scanout was not turned the right way up");

    /* The guest's top-left quadrant of a bottom-up source is stored in the
     * texture's bottom half. */
    require(accepted(harness.present({
                .width = sourceWidth / 2,
                .height = sourceHeight / 2,
                .flipped = true})),
        "a bottom-up scanout rectangle was refused");
    require(harness.draw(pixels), "the bottom-up rectangle was not drawn");
    require(pixelIs(pixels, 0, 0, blue) && pixelIs(pixels, 63, 35, blue),
        "a bottom-up scanout rectangle showed the wrong texels");

    /* A rectangle keeps its own aspect: the source's top half letterboxes
     * into the framebuffer's 16:9 drawable rather than stretching over it. */
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight / 2})),
        "a scanout with the framebuffer's width and half its aspect was "
        "refused");
    require(harness.draw(pixels), "the letterboxed frame was not drawn");
    require(pixelIs(pixels, 16, 4, black) && pixelIs(pixels, 16, 31, black) &&
            pixelIs(pixels, 16, 18, red) && pixelIs(pixels, 48, 18, green),
        "a scanout rectangle was not aspect-fitted at its own aspect");

    checkCpuFrames(*presentation, harness, pixels);
    checkClearSupersededByNativeFrame(*presentation, harness, pixels);
    checkNativeFrameReleasesFallback(*presentation, harness, pixels);

    /* A clockwise quarter-turn shows the guest's top-left at the display's
     * top-right, pillarboxed at the rotated aspect. */
    require(presentation->setRotation(DisplayRotation::clockwise90),
        "rotation did not change");
    require(accepted(harness.present({
                .width = sourceWidth, .height = sourceHeight})),
        "a rotated scanout was refused");
    require(harness.draw(pixels), "the rotated frame was not drawn");
    require(pixelIs(pixels, 2, 18, black) && pixelIs(pixels, 61, 18, black) &&
            pixelIs(pixels, 24, 2, blue) && pixelIs(pixels, 40, 2, red) &&
            pixelIs(pixels, 24, 33, white) && pixelIs(pixels, 40, 33, green),
        "a rotated scanout was not scaled at its rotated aspect");

    require(presentation->setRotation(DisplayRotation::upright),
        "rotation did not return");
    checkFrameTapCpu(*presentation);
    checkMirrorReleasesItsCpuTextures(*presentation, harness);

    /* Everything above was sRGB: the run has written no colour state, on the
     * glass or the mirror. */
    const auto plain = presentation->statistics();
    require(plain.colourLayerWrites == 0 && plain.colourTapWrites == 0,
        "frames of sRGB wrote a layer or a buffer's colour");

    harness.useSource(makeQuadrantTexture(
        device, {wideOrange, wideGreen, wideBlue, wideGrey}));
    checkColourGlass(*presentation, harness, pixels);
    checkBlankFrames(*presentation, harness, pixels);
    checkColourLayer(*presentation, harness);
    checkColourTap(*presentation, harness);

    /* The presentations below are each the only one with a mirror to
     * feed. */
    presentation->shutdown();
    presentation.reset();
    checkShutdownGivesTheLayerBack();
    checkShutdownWaitsForTheFrameOnTheGpu();
    checkStopBetweenTheCheckAndTheTag();
    checkStopDuringTheTag();
    checkConcurrentCpuFrames();
    return EXIT_SUCCESS;
}

} // namespace

int main()
{
    @autoreleasepool {
        return run();
    }
}

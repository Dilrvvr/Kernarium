// SPDX-License-Identifier: GPL-2.0-or-later

/* The presentation's one-shot capture (metal_presentation.hpp). The scanout
 * geometry is the guest's own frame: its view's size and way up, with the
 * texture's codes, whatever the display's rotation or window. The presented
 * geometry is the view's picture, so the test draws the same frame into an
 * offscreen MTKView and requires the capture to hold every byte of that
 * drawable: the pillarbox bars, the turn and the aspect fit come from the
 * presentation's own pass and are never recomputed. A frame has one colour
 * per quadrant so that a flip, a turn or a wrong fit shows. */

#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "require.hpp"
#include "wait_until.hpp"

#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

using uml::gpu::CaptureFrame;
using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureStatus;
using uml::gpu::DisplayRotation;
using uml::gpu::DisplaySize;
using uml::gpu::FrameCaptureCompletion;
using uml::gpu::MetalPresentation;
using uml::gpu::MetalScanout;
using uml::testing::require;

@interface CaptureTestDelegate : NSObject <MTKViewDelegate>
@property(nonatomic) MetalPresentation* presentation;
@property(nonatomic, strong) id<CAMetalDrawable> drawable;
@end

@implementation CaptureTestDelegate
- (void)mtkView:(MTKView*)view drawableSizeWillChange:(CGSize)size {
    (void)view;
    (void)size;
}

- (void)drawInMTKView:(MTKView*)view {
    self.drawable = view.currentDrawable;
    self.presentation->draw((__bridge void*)view);
}
@end

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t framebufferWidth = 64;
constexpr std::uint32_t framebufferHeight = 36;
constexpr std::uint32_t sourceWidth = 128;
constexpr std::uint32_t sourceHeight = 72;
constexpr auto limit = std::chrono::seconds(10);

using Pixel = std::array<std::uint8_t, 4>;
/* BGRA, one colour per quadrant of the source. */
constexpr Pixel red{0, 0, 255, 255};
constexpr Pixel green{0, 255, 0, 255};
constexpr Pixel blue{255, 0, 0, 255};
constexpr Pixel white{255, 255, 255, 255};
constexpr Pixel black{0, 0, 0, 255};

id<MTLTexture> makeQuadrantTexture(id<MTLDevice> device) {
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, sourceWidth, sourceHeight);
    std::vector<std::uint8_t> pixels(sourceWidth * sourceHeight * 4);
    for (std::uint32_t y = 0; y < sourceHeight; ++y) {
        for (std::uint32_t x = 0; x < sourceWidth; ++x) {
            const bool right = x >= sourceWidth / 2;
            const bool bottom = y >= sourceHeight / 2;
            const Pixel& colour = bottom ? (right ? white : blue) : (right ? green : red);
            std::memcpy(&pixels[(y * sourceWidth + x) * 4], colour.data(), 4);
        }
    }
    uml::gpu::testing::writeTexture(texture, pixels);
    return texture;
}

/* One capture's completion: how often it ran, and what it was given. */
class Pending final {
public:
    [[nodiscard]] FrameCaptureCompletion completion() {
        return [this](CaptureStatus status, CaptureFrame frame) {
            {
                std::lock_guard lock(mutex_);
                ++calls_;
                status_ = status;
                frame_ = std::move(frame);
            }
            changed_.notify_all();
        };
    }

    /* Waits for the completion, and then a little longer, so that a second
     * call would be seen. */
    void wait(const char* what) {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, limit, [this] { return calls_ > 0; })) {
            std::fprintf(stderr, "metal-capture: no completion: %s\n", what);
            std::_Exit(1);
        }
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        lock.lock();
        if (calls_ != 1) {
            std::fprintf(stderr, "metal-capture: %d completions: %s\n", calls_, what);
            std::_Exit(1);
        }
    }

    [[nodiscard]] CaptureStatus status() const {
        std::lock_guard lock(mutex_);
        return status_;
    }

    [[nodiscard]] const CaptureFrame& frame() const {
        return frame_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    int calls_{};
    CaptureStatus status_{CaptureStatus::failed};
    CaptureFrame frame_;
};

/* The capture of `geometry` in a drawable of this size, waited for. */
[[nodiscard]] std::unique_ptr<Pending> capture(MetalPresentation& presentation,
    CaptureGeometry geometry, DisplaySize drawable, const char* what) {
    auto pending = std::make_unique<Pending>();
    presentation.captureFrame(geometry, drawable, pending->completion());
    pending->wait(what);
    return pending;
}

/* The frame's pixel at x, y as BGRA, whatever the byte order of its rows. */
[[nodiscard]] Pixel pixelOf(const CaptureFrame& frame, std::uint32_t x, std::uint32_t y) {
    require(x < frame.width && y < frame.height, "a pixel outside the capture");
    const auto* in = &frame.pixels[y * frame.rowBytes + x * 4U];
    if (frame.format == uml::gpu::protocol::GpuFormat::r8g8b8a8Unorm)
        return {in[2], in[1], in[0], in[3]};
    return {in[0], in[1], in[2], in[3]};
}

[[nodiscard]] bool pixelIs(
    const CaptureFrame& frame, std::uint32_t x, std::uint32_t y, const Pixel& expected) {
    const auto pixel = pixelOf(frame, x, y);
    /* The fourth byte of a frame is ignored. */
    if (std::equal(pixel.begin(), pixel.begin() + 3, expected.begin()))
        return true;
    std::fprintf(stderr, "metal-capture: pixel %u,%u is %u,%u,%u, expected %u,%u,%u\n", x, y,
        pixel[0], pixel[1], pixel[2], expected[0], expected[1], expected[2]);
    return false;
}

[[nodiscard]] bool isOnlyBlack(const CaptureFrame& frame, std::uint32_t x, std::uint32_t y,
    std::uint32_t width, std::uint32_t height) {
    for (std::uint32_t row = y; row < y + height; ++row) {
        for (std::uint32_t column = x; column < x + width; ++column) {
            if (!pixelIs(frame, column, row, black))
                return false;
        }
    }
    return true;
}

/* An offscreen MTKView of a given drawable size that the presentation draws
 * into, and what it drew, as the glass shows it. */
class Glass final {
public:
    Glass(MetalPresentation& presentation, DisplaySize size)
        : presentation_(presentation), size_(size) {
        id<MTLDevice> device = (__bridge id<MTLDevice>)presentation.device();
        queue_ = [device newCommandQueue];
        view_ = [[MTKView alloc] initWithFrame:NSMakeRect(0, 0, size.width, size.height)
                                        device:device];
        view_.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        view_.framebufferOnly = NO;
        view_.paused = YES;
        view_.enableSetNeedsDisplay = NO;
        view_.autoResizeDrawable = NO;
        view_.drawableSize = CGSizeMake(size.width, size.height);
        view_.clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        delegate_ = [[CaptureTestDelegate alloc] init];
        delegate_.presentation = &presentation;
        view_.delegate = delegate_;
    }

    /* The newest frame drawn into this view: tightly packed BGRA rows, or
     * nothing when the host gives an offscreen view no drawables. */
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> draw() {
        /* The same frame again at another size, which is a new thing to show. */
        presentation_.drawableSizeChanged();
        const auto target = presentation_.statistics().presentedFrames + 1;
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < deadline) {
            delegate_.drawable = nil;
            [view_ draw];
            if (delegate_.drawable == nil)
                return std::nullopt;
            if (uml::testing::waitUntil(
                    [&] { return presentation_.statistics().presentedFrames >= target; },
                    std::chrono::seconds(1))) {
                return uml::gpu::testing::readTexture(queue_, delegate_.drawable.texture,
                    size_.width, size_.height, size_.width * 4U);
            }
        }
        require(false, "the presenter never completed a frame");
        return std::nullopt;
    }

private:
    MetalPresentation& presentation_;
    DisplaySize size_;
    id<MTLCommandQueue> queue_;
    MTKView* view_;
    CaptureTestDelegate* delegate_;
};

[[nodiscard]] bool sameBytes(
    const CaptureFrame& frame, const std::vector<std::uint8_t>& drawn, DisplaySize size) {
    if (frame.width != size.width || frame.height != size.height ||
        frame.rowBytes != static_cast<std::size_t>(size.width) * 4U ||
        frame.pixels.size() != drawn.size()) {
        return false;
    }
    for (std::size_t offset = 0; offset < drawn.size(); ++offset) {
        if (frame.pixels[offset] != drawn[offset]) {
            std::fprintf(stderr,
                "metal-capture: byte %zu is %u on the glass, %u in the "
                "capture\n",
                offset, drawn[offset], frame.pixels[offset]);
            return false;
        }
    }
    return true;
}

[[nodiscard]] MetalScanout scanoutOf(id<MTLTexture> texture, MetalScanout scanout = {}) {
    scanout.texture = (__bridge void*)texture;
    scanout.sourceWidth = sourceWidth;
    scanout.sourceHeight = sourceHeight;
    if (scanout.width == 0) {
        scanout.width = sourceWidth;
        scanout.height = sourceHeight;
    }
    scanout.damageX = scanout.sourceX;
    scanout.damageY = scanout.sourceY;
    scanout.damageWidth = scanout.width;
    scanout.damageHeight = scanout.height;
    return scanout;
}

void present(MetalPresentation& presentation, MetalScanout scanout) {
    require(uml::gpu::presentAccepted(presentation.present(scanout)), "a scanout was refused");
}

void writeCpuFrame(MetalPresentation& presentation, const Pixel& colour) {
    auto& framebuffer = presentation.framebuffer();
    const auto width = framebuffer.width();
    const auto height = framebuffer.height();
    const auto source = uml::gpu::testing::solidImage(colour, width, height);
    const auto written =
        framebuffer.update(source, width, height, static_cast<std::size_t>(width) * 4U,
            uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0, width, height);
    require(written.width == width && written.height == height,
        "the CPU framebuffer refused a whole-mode write");
    presentation.publishCpuFrame();
}

/* What a display that has shown nothing has: no pixels. The guest's own frame
 * is not there to read; the view shows black. */
void checkNothingShown(MetalPresentation& presentation, bool glassWorks) {
    require(capture(presentation, CaptureGeometry::scanout, {}, "scanout of nothing")->status() ==
            CaptureStatus::noFrame,
        "a display with no frame had a scanout capture");
    const DisplaySize size{64, 36};
    auto shown = capture(presentation, CaptureGeometry::presented, size, "nothing shown");
    require(shown->status() == CaptureStatus::captured && isOnlyBlack(shown->frame(), 0, 0, 64, 36),
        "a display with no frame did not capture the black it shows");
    if (glassWorks) {
        Glass glass{presentation, size};
        const auto drawn = glass.draw();
        require(drawn && sameBytes(shown->frame(), *drawn, size),
            "the capture of an empty display is not the glass");
    }
}

void checkScanoutGeometry(MetalPresentation& presentation, id<MTLTexture> texture) {
    present(presentation, scanoutOf(texture));
    auto whole = capture(presentation, CaptureGeometry::scanout, {}, "whole scanout");
    require(whole->status() == CaptureStatus::captured, "the scanout was not captured");
    const auto& frame = whole->frame();
    require(frame.width == sourceWidth && frame.height == sourceHeight,
        "the scanout capture is not the guest's own size");
    require(pixelIs(frame, 10, 10, red) && pixelIs(frame, 100, 10, green) &&
            pixelIs(frame, 10, 60, blue) && pixelIs(frame, 100, 60, white) &&
            pixelIs(frame, 0, 0, red) && pixelIs(frame, 127, 71, white) &&
            pixelIs(frame, 63, 35, red) && pixelIs(frame, 64, 35, green) &&
            pixelIs(frame, 63, 36, blue) && pixelIs(frame, 64, 36, white),
        "the scanout capture does not hold the guest's pixels");

    /* Its way up is the guest's, not the texture's. */
    present(presentation, scanoutOf(texture, {.flipped = true}));
    auto flipped = capture(presentation, CaptureGeometry::scanout, {}, "flipped scanout");
    require(flipped->status() == CaptureStatus::captured && flipped->frame().width == sourceWidth &&
            flipped->frame().height == sourceHeight,
        "a bottom-up scanout was not captured");
    require(pixelIs(flipped->frame(), 10, 10, blue) && pixelIs(flipped->frame(), 100, 10, white) &&
            pixelIs(flipped->frame(), 10, 60, red) && pixelIs(flipped->frame(), 100, 60, green),
        "a bottom-up scanout was captured bottom-up");

    /* Columns 16-79 of the top half: the red-green boundary lands at 48. */
    present(presentation,
        scanoutOf(texture, {.sourceX = 16, .width = sourceWidth / 2, .height = sourceHeight / 2}));
    auto part = capture(presentation, CaptureGeometry::scanout, {}, "rectangle");
    require(part->status() == CaptureStatus::captured && part->frame().width == sourceWidth / 2 &&
            part->frame().height == sourceHeight / 2,
        "a scanout rectangle was not captured at its own size");
    require(pixelIs(part->frame(), 0, 0, red) && pixelIs(part->frame(), 47, 35, red) &&
            pixelIs(part->frame(), 48, 0, green) && pixelIs(part->frame(), 63, 35, green),
        "a scanout rectangle did not hold only its own pixels");

    /* The user's turn is the presentation's, not the guest's. */
    require(presentation.setRotation(DisplayRotation::clockwise90), "rotation did not change");
    present(presentation, scanoutOf(texture));
    auto turned = capture(presentation, CaptureGeometry::scanout, {}, "rotated scanout");
    require(turned->status() == CaptureStatus::captured && turned->frame().width == sourceWidth &&
            turned->frame().height == sourceHeight && pixelIs(turned->frame(), 10, 10, red) &&
            pixelIs(turned->frame(), 100, 60, white),
        "the display's rotation changed the scanout capture");
    require(presentation.setRotation(DisplayRotation::upright), "rotation did not return");
}

/* The capture of the presented geometry holds the very bytes the view
 * draws, in the drawable's own size. */
void checkPresentedIsTheGlass(MetalPresentation& presentation, id<MTLTexture> texture) {
    present(presentation, scanoutOf(texture));
    /* The aspect fit at the frame's own, a wider, a taller drawable and a
     * drawable far from any aspect, then the frame turned. */
    const std::array<DisplaySize, 4> sizes{{{64, 36}, {100, 36}, {64, 64}, {20, 90}}};
    for (const auto size : sizes) {
        auto shot = capture(presentation, CaptureGeometry::presented, size, "presented");
        require(
            shot->status() == CaptureStatus::captured, "the presented picture was not captured");
        Glass glass{presentation, size};
        const auto drawn = glass.draw();
        require(drawn.has_value(), "the glass drew nothing");
        require(sameBytes(shot->frame(), *drawn, size),
            "the presented capture is not what the view draws");
    }

    /* 64x64 holds the 16:9 frame in rows 14-49 and bars above and below. */
    auto square = capture(presentation, CaptureGeometry::presented, {64, 64}, "square");
    const auto& frame = square->frame();
    require(frame.width == 64 && frame.height == 64,
        "the presented capture is not the drawable's size");
    require(isOnlyBlack(frame, 0, 0, 64, 13) && isOnlyBlack(frame, 0, 51, 64, 13),
        "the bars of the aspect fit are not the clear colour");
    require(pixelIs(frame, 16, 22, red) && pixelIs(frame, 48, 22, green) &&
            pixelIs(frame, 16, 42, blue) && pixelIs(frame, 48, 42, white),
        "the aspect fit does not frame the display");

    /* A turned display: 36x64 content, turned from 64x36 clockwise, in a
     * drawable of that aspect. */
    require(presentation.setRotation(DisplayRotation::clockwise90), "rotation did not change");
    const DisplaySize tall{36, 64};
    auto turned = capture(presentation, CaptureGeometry::presented, tall, "turned");
    require(turned->status() == CaptureStatus::captured, "the turned picture was not captured");
    require(pixelIs(turned->frame(), 9, 16, blue) && pixelIs(turned->frame(), 27, 16, red) &&
            pixelIs(turned->frame(), 9, 48, white) && pixelIs(turned->frame(), 27, 48, green),
        "the presented capture is not turned as the view turns");
    Glass glass{presentation, tall};
    const auto drawn = glass.draw();
    require(drawn.has_value() && sameBytes(turned->frame(), *drawn, tall),
        "the turned capture is not what the view draws");
    require(presentation.setRotation(DisplayRotation::upright), "rotation did not return");

    /* The geometry accessor places a frame the way the capture did. */
    const auto placed = presentation.presentedGeometry({64, 64});
    require(placed && placed->content.width == sourceWidth &&
            placed->content.height == sourceHeight && placed->viewport.x == 0.0 &&
            placed->viewport.y == 14.0 && placed->viewport.width == 64.0 &&
            placed->viewport.height == 36.0,
        "the presented geometry is not the aspect fit");
}

/* A frame that comes from the CPU framebuffer is captured as the display
 * shows it. */
void checkCpuFrames(MetalPresentation& presentation, bool glassWorks) {
    writeCpuFrame(presentation, green);
    auto scanned = capture(presentation, CaptureGeometry::scanout, {}, "CPU scanout");
    require(scanned->status() == CaptureStatus::captured &&
            scanned->frame().width == framebufferWidth &&
            scanned->frame().height == framebufferHeight &&
            pixelIs(scanned->frame(), 0, 0, green) && pixelIs(scanned->frame(), 63, 35, green),
        "a CPU frame was not captured as it is");
    const DisplaySize size{96, 36};
    auto shown = capture(presentation, CaptureGeometry::presented, size, "CPU presented");
    require(shown->status() == CaptureStatus::captured &&
            isOnlyBlack(shown->frame(), 0, 0, 16, 36) && pixelIs(shown->frame(), 48, 18, green),
        "a CPU frame was not captured as the view shows it");
    if (glassWorks) {
        Glass glass{presentation, size};
        const auto drawn = glass.draw();
        require(drawn && sameBytes(shown->frame(), *drawn, size),
            "the capture of a CPU frame is not the glass");
    }

    /* A cleared display has no pixels to read and shows black. */
    presentation.framebuffer().clear();
    presentation.publishCpuFrame();
    require(capture(presentation, CaptureGeometry::scanout, {}, "cleared scanout")->status() ==
            CaptureStatus::noFrame,
        "a cleared display had a scanout capture");
    auto cleared = capture(presentation, CaptureGeometry::presented, size, "cleared presented");
    require(
        cleared->status() == CaptureStatus::captured && isOnlyBlack(cleared->frame(), 0, 0, 96, 36),
        "a cleared display did not capture the black it shows");
}

void checkRefusals(MetalPresentation& presentation, id<MTLTexture> texture) {
    present(presentation, scanoutOf(texture));
    /* A drawable with no area, or none a display could have, is not a view
     * that shows. */
    require(capture(presentation, CaptureGeometry::presented, {0, 36}, "no width")->status() ==
            CaptureStatus::notOnScreen,
        "a drawable without width was captured");
    require(capture(presentation, CaptureGeometry::presented, {64, 0}, "no height")->status() ==
            CaptureStatus::notOnScreen,
        "a drawable without height was captured");
    require(capture(presentation, CaptureGeometry::presented, {1U << 20, 36}, "huge")->status() ==
            CaptureStatus::notOnScreen,
        "a drawable of a million pixels was captured");
    require(!presentation.presentedGeometry({0, 0}).has_value(),
        "a drawable without area has a geometry");

    /* One capture runs at a time: the next, made while it runs, is turned
     * away, and the one running still completes once. Whether the first is
     * still running when the second asks is the GPU's, so it is asked for
     * until it was. */
    bool turnedAway = false;
    for (int attempt = 0; attempt < 400 && !turnedAway; ++attempt) {
        Pending first;
        Pending second;
        presentation.captureFrame(CaptureGeometry::scanout, {}, first.completion());
        presentation.captureFrame(CaptureGeometry::scanout, {}, second.completion());
        first.wait("the first of two captures");
        second.wait("the second of two captures");
        require(first.status() == CaptureStatus::captured,
            "the capture that was running did not complete");
        if (second.status() == CaptureStatus::busy)
            turnedAway = true;
        else
            require(second.status() == CaptureStatus::captured,
                "a capture after another was neither taken nor turned away");
    }
    require(turnedAway, "a capture made while another ran was not turned away");
    /* A capture that was turned away leaves the next one free. */
    require(capture(presentation, CaptureGeometry::scanout, {}, "after busy")->status() ==
            CaptureStatus::captured,
        "a capture after a busy one was not taken");
}

/* A presentation that stops while a capture runs still completes it once, and
 * one that has stopped completes it as failed. */
void checkShutdown(MetalPresentation& presentation, id<MTLTexture> texture) {
    present(presentation, scanoutOf(texture));
    for (int attempt = 0; attempt < 20; ++attempt) {
        Pending running;
        presentation.captureFrame(CaptureGeometry::presented, {64, 36}, running.completion());
        if (attempt == 19)
            presentation.shutdown();
        running.wait("a capture while shutting down");
    }
    auto stopped = capture(presentation, CaptureGeometry::scanout, {}, "after shutdown");
    require(stopped->status() == CaptureStatus::failed, "a stopped presentation took a capture");
}

int run() {
    std::unique_ptr<MetalPresentation> presentation;
    try {
        presentation = std::make_unique<MetalPresentation>(framebufferWidth, framebufferHeight);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "metal-capture: skipped: %s\n", error.what());
        return skipped;
    }
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation->device();
    id<MTLTexture> texture = makeQuadrantTexture(device);

    /* The glass reference needs drawables for an offscreen view. */
    bool glassWorks = false;
    {
        Glass probe{*presentation, {framebufferWidth, framebufferHeight}};
        glassWorks = probe.draw().has_value();
    }
    if (!glassWorks) {
        std::fputs("metal-capture: skipped: no offscreen drawable\n", stderr);
        return skipped;
    }

    checkNothingShown(*presentation, glassWorks);
    checkScanoutGeometry(*presentation, texture);
    checkPresentedIsTheGlass(*presentation, texture);
    checkCpuFrames(*presentation, glassWorks);
    checkRefusals(*presentation, texture);
    checkShutdown(*presentation, texture);
    return 0;
}

} // namespace

int main() {
    @autoreleasepool {
        return run();
    }
}

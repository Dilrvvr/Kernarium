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
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <thread>
#include <vector>

using uml::gpu::CaptureAdmission;
using uml::gpu::CaptureEncoding;
using uml::gpu::CaptureFrame;
using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureStatus;
using uml::gpu::DisplayRotation;
using uml::gpu::DisplaySize;
using uml::gpu::CapturePrimaries;
using uml::gpu::FrameCaptureCompletion;
using uml::gpu::FrameDescription;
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

/* The codes of a frame of Display P3 (BGRA): a green outside sRGB (it is
 * 0,204,0 there), mid grey, SDR white, and an orange a gamut map would move to
 * 215,93,31 as RGB. */
constexpr Pixel wideGreen{40, 200, 10, 255};
constexpr Pixel wideGrey{128, 128, 128, 255};
constexpr Pixel wideOrange{50, 100, 200, 255};

struct Quadrants {
    Pixel topLeft;
    Pixel topRight;
    Pixel bottomLeft;
    Pixel bottomRight;
};

id<MTLTexture> makeQuadrantTexture(id<MTLDevice> device, std::uint32_t width = sourceWidth,
    std::uint32_t height = sourceHeight, const Quadrants& quadrants = {red, green, blue, white}) {
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const bool right = x >= width / 2;
            const bool bottom = y >= height / 2;
            const Pixel& colour = bottom ? (right ? quadrants.bottomRight : quadrants.bottomLeft)
                                         : (right ? quadrants.topRight : quadrants.topLeft);
            std::memcpy(&pixels[(static_cast<std::size_t>(y) * width + x) * 4], colour.data(), 4);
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
    presentation.captureFrame(geometry, drawable, {}, pending->completion());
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
    scanout.sourceWidth = static_cast<std::uint32_t>(texture.width);
    scanout.sourceHeight = static_cast<std::uint32_t>(texture.height);
    if (scanout.width == 0) {
        scanout.width = scanout.sourceWidth;
        scanout.height = scanout.sourceHeight;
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

void writeCpuFrame(MetalPresentation& presentation, const Pixel& colour,
    const FrameDescription* description = nullptr) {
    auto& framebuffer = presentation.framebuffer();
    const auto width = framebuffer.width();
    const auto height = framebuffer.height();
    const auto source = uml::gpu::testing::solidImage(colour, width, height);
    const auto written =
        framebuffer.update(source, width, height, static_cast<std::size_t>(width) * 4U,
            uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0, width, height);
    require(written.width == width && written.height == height,
        "the CPU framebuffer refused a whole-mode write");
    if (description != nullptr)
        presentation.publishCpuFrame(*description);
    else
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
        presentation.captureFrame(CaptureGeometry::scanout, {}, {}, first.completion());
        presentation.captureFrame(CaptureGeometry::scanout, {}, {}, second.completion());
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
        presentation.captureFrame(CaptureGeometry::presented, {64, 36}, {}, running.completion());
        if (attempt == 19)
            presentation.shutdown();
        running.wait("a capture while shutting down");
    }
    auto stopped = capture(presentation, CaptureGeometry::scanout, {}, "after shutdown");
    require(stopped->status() == CaptureStatus::failed, "a stopped presentation took a capture");
}

/* The permission a capture asks for, as a test states it: who was asked, the
 * answer, and whether the token it gave is still held. */
class Permit final {
public:
    [[nodiscard]] CaptureAdmission admission() {
        return [this]() -> std::shared_ptr<void> {
            asked_.fetch_add(1);
            if (before_)
                before_();
            if (refuse_.load())
                return nullptr;
            auto token = std::make_shared<int>(1);
            given_ = token;
            return token;
        };
    }
    void refuse(bool refused) {
        refuse_ = refused;
    }
    /* Runs on the capture's thread, when it asks, before the answer. */
    void beforeAnswering(std::function<void()> work) {
        before_ = std::move(work);
    }
    [[nodiscard]] int asked() const {
        return asked_.load();
    }
    [[nodiscard]] bool tokenHeld() const {
        return !given_.expired();
    }

private:
    std::atomic<int> asked_{};
    std::atomic<bool> refuse_{};
    std::function<void()> before_;
    std::weak_ptr<void> given_;
};

[[nodiscard]] std::uint64_t allocatedBytes(id<MTLDevice> device) {
    return static_cast<std::uint64_t>(device.currentAllocatedSize);
}

[[nodiscard]] std::unique_ptr<Pending> captureWith(MetalPresentation& presentation,
    CaptureGeometry geometry, DisplaySize drawable, Permit& permit, const char* what) {
    auto pending = std::make_unique<Pending>();
    presentation.captureFrame(geometry, drawable, permit.admission(), pending->completion());
    pending->wait(what);
    return pending;
}

/* A capture while the GPU is held begins no GPU work, whichever order the
 * hold and the request come in: the capture is asked for the permission right
 * before its first GPU work, a refusal ends it as `gpuHeld` with nothing
 * allocated or committed, and a capture that is let in gives its token back. */
void checkHeldGpu(MetalPresentation& presentation, id<MTLTexture> texture, id<MTLDevice> device) {
    present(presentation, scanoutOf(texture));
    Permit permit;

    /* The hold comes first: the capture asks and is refused. */
    permit.refuse(true);
    const auto before = allocatedBytes(device);
    const std::array<CaptureGeometry, 2> geometries{
        CaptureGeometry::scanout, CaptureGeometry::presented};
    for (const auto geometry : geometries) {
        const int asked = permit.asked();
        auto held = captureWith(presentation, geometry, {64, 36}, permit, "a refused capture");
        require(held->status() == CaptureStatus::gpuHeld, "a held GPU did not refuse the capture");
        require(permit.asked() == asked + 1, "the capture did not ask for the permission");
        require(held->frame().pixels.empty(), "a refused capture holds pixels");
    }
    require(allocatedBytes(device) <= before + 65536, "a refused capture allocated GPU memory");

    /* A CPU frame's picture is drawn on the GPU too. */
    writeCpuFrame(presentation, green);
    auto cpu =
        captureWith(presentation, CaptureGeometry::presented, {64, 36}, permit, "a CPU frame");
    require(
        cpu->status() == CaptureStatus::gpuHeld, "a held GPU did not refuse a CPU frame's picture");
    require(allocatedBytes(device) <= before + 65536, "a refused CPU capture allocated GPU memory");
    present(presentation, scanoutOf(texture));

    /* The request comes first and the hold lands before the GPU work: the
     * capture is booked, then the application leaves. */
    permit.refuse(false);
    std::binary_semaphore leaving{0};
    std::binary_semaphore left{0};
    permit.beforeAnswering([&] {
        leaving.release();
        require(left.try_acquire_for(limit), "the test never held the GPU");
    });
    Pending booked;
    presentation.captureFrame(
        CaptureGeometry::scanout, {}, permit.admission(), booked.completion());
    require(leaving.try_acquire_for(limit), "the capture never asked for the permission");
    permit.refuse(true);
    left.release();
    booked.wait("a capture the hold overtook");
    require(
        booked.status() == CaptureStatus::gpuHeld, "a capture the hold overtook began GPU work");
    permit.beforeAnswering({});

    /* Let in, a capture gives the token back once it is done. */
    permit.refuse(false);
    auto let =
        captureWith(presentation, CaptureGeometry::scanout, {}, permit, "a permitted capture");
    require(let->status() == CaptureStatus::captured, "a permitted capture was not taken");
    require(!permit.tokenHeld(), "a finished capture kept its permission");
    auto shown = captureWith(
        presentation, CaptureGeometry::presented, {64, 36}, permit, "a permitted picture");
    require(shown->status() == CaptureStatus::captured, "a permitted picture was not taken");
    require(!permit.tokenHeld(), "a finished picture kept its permission");
}

/* A capture only books itself on the caller's thread: what it reads or copies
 * is the capture thread's, so a caller never waits for the framebuffer's lock
 * (or any lock the capture's work needs) and a capture waits without
 * a caller. */
void checkCallerIsNotHeld(MetalPresentation& presentation) {
    writeCpuFrame(presentation, red);
    std::binary_semaphore locked{0};
    std::binary_semaphore release{0};
    std::thread holder([&] {
        auto& framebuffer = presentation.framebuffer();
        framebuffer.lock();
        locked.release();
        /* Gives up by itself, so a capture that does wait for the lock fails
         * the check below and does not hang the run. */
        (void)release.try_acquire_for(std::chrono::milliseconds(1500));
        framebuffer.unlock();
    });
    require(locked.try_acquire_for(limit), "the lock was never taken");
    Pending pending;
    const auto began = std::chrono::steady_clock::now();
    presentation.captureFrame(CaptureGeometry::scanout, {}, {}, pending.completion());
    const auto booking = std::chrono::steady_clock::now() - began;
    release.release();
    holder.join();
    require(booking < std::chrono::milliseconds(750),
        "a caller waited for the lock the capture's copy needs");
    pending.wait("a capture behind a held lock");
    require(pending.status() == CaptureStatus::captured, "the capture behind the lock failed");
    require(pixelIs(pending.frame(), 0, 0, red), "the capture behind the lock is not the frame");
}

/* After captures of every kind the process holds the GPU memory it held
 * before them: the readback's buffer, its draw target and the picture's target
 * are the capture's and go with it. A frame the size of a phone's screen makes
 * a leak larger than anything else the GPU holds. */
void checkMemoryReturns(MetalPresentation& presentation, id<MTLDevice> device) {
    constexpr std::uint32_t width = 1320;
    constexpr std::uint32_t height = 2868;
    id<MTLTexture> big = makeQuadrantTexture(device, width, height);
    const auto round = [&] {
        present(presentation, scanoutOf(big));
        require(capture(presentation, CaptureGeometry::scanout, {}, "large scanout")->status() ==
                CaptureStatus::captured,
            "a large scanout was not captured");
        present(presentation, scanoutOf(big, {.flipped = true}));
        require(capture(presentation, CaptureGeometry::scanout, {}, "large flipped scanout")
                    ->status() == CaptureStatus::captured,
            "a large bottom-up scanout was not captured");
        require(capture(presentation, CaptureGeometry::presented, {width, height}, "large picture")
                    ->status() == CaptureStatus::captured,
            "a large picture was not captured");
    };
    const auto settled = [&](std::uint64_t level) {
        return uml::testing::waitUntil(
            [&] { return allocatedBytes(device) <= level; }, std::chrono::seconds(5));
    };
    /* What the process holds with the large frame shown and nothing captured
     * yet. A capture's own buffers are 14 MiB and more each; what the host
     * keeps for reuse is far less than the slack. */
    present(presentation, scanoutOf(big));
    const auto level = allocatedBytes(device);
    constexpr std::uint64_t slack = 4U << 20;
    for (int index = 0; index < 3; ++index)
        round();
    if (!settled(level + slack)) {
        std::fprintf(stderr,
            "metal-capture: %llu bytes held after the captures, %llu before them\n",
            static_cast<unsigned long long>(allocatedBytes(device)),
            static_cast<unsigned long long>(level));
        require(false, "the captures kept GPU memory");
    }
}

/* A source of an odd size has pixels at its last odd row and column, and an
 * odd drawable is exactly what the view draws. */
void checkOddSizes(MetalPresentation& presentation, id<MTLDevice> device, bool glassWorks) {
    constexpr std::uint32_t oddWidth = 127;
    constexpr std::uint32_t oddHeight = 71;
    id<MTLTexture> texture = makeQuadrantTexture(device, oddWidth, oddHeight);
    present(presentation, scanoutOf(texture));
    auto whole = capture(presentation, CaptureGeometry::scanout, {}, "odd scanout");
    require(whole->status() == CaptureStatus::captured && whole->frame().width == oddWidth &&
            whole->frame().height == oddHeight,
        "an odd scanout was not captured at its own size");
    require(pixelIs(whole->frame(), 0, 0, red) && pixelIs(whole->frame(), oddWidth - 1, 0, green) &&
            pixelIs(whole->frame(), 0, oddHeight - 1, blue) &&
            pixelIs(whole->frame(), oddWidth - 1, oddHeight - 1, white),
        "an odd scanout lost its last row or column");
    const std::array<DisplaySize, 3> drawables{{{65, 37}, {33, 61}, {127, 71}}};
    for (const auto size : drawables) {
        auto shot = capture(presentation, CaptureGeometry::presented, size, "odd picture");
        require(shot->status() == CaptureStatus::captured && shot->frame().width == size.width &&
                shot->frame().height == size.height,
            "an odd picture was not captured at the drawable's size");
        if (glassWorks) {
            Glass glass{presentation, size};
            const auto drawn = glass.draw();
            require(drawn && sameBytes(shot->frame(), *drawn, size),
                "an odd picture is not what the view draws");
        }
    }
}

/* A bottom-up scanout is shown the right way up in the picture too. */
void checkFlippedPicture(MetalPresentation& presentation, id<MTLTexture> texture, bool glassWorks) {
    present(presentation, scanoutOf(texture, {.flipped = true}));
    const std::array<DisplaySize, 2> sizes{{{64, 36}, {100, 64}}};
    for (const auto size : sizes) {
        auto shot = capture(presentation, CaptureGeometry::presented, size, "flipped picture");
        require(shot->status() == CaptureStatus::captured, "a bottom-up picture was not captured");
        if (size.width == 64U) {
            require(pixelIs(shot->frame(), 16, 9, blue) && pixelIs(shot->frame(), 48, 9, white) &&
                    pixelIs(shot->frame(), 16, 27, red) && pixelIs(shot->frame(), 48, 27, green),
                "a bottom-up picture is not the right way up");
        }
        if (glassWorks) {
            Glass glass{presentation, size};
            const auto drawn = glass.draw();
            require(drawn && sameBytes(shot->frame(), *drawn, size),
                "a bottom-up picture is not what the view draws");
        }
    }
}

constexpr std::uint32_t displayP3Colorimetry = 11;
constexpr std::uint32_t bt2020RgbColorimetry = 9;
constexpr std::uint32_t theatreP3Colorimetry = 12;

[[nodiscard]] FrameDescription describedAs(std::uint32_t colorimetry, std::uint8_t eotf = 0) {
    FrameDescription description;
    description.colorimetry = colorimetry;
    description.hasMetadata = eotf != 0;
    description.eotf = eotf;
    return description;
}

constexpr CaptureEncoding srgbEncoding{};
constexpr CaptureEncoding displayP3Encoding{.primaries = CapturePrimaries::displayP3};

/* A capture says what its codes mean, from the description that came with the
 * frame it read: Display P3 for a frame of Display P3, sRGB for one of sRGB or
 * of no description, and no frame at all for one whose colour a file cannot
 * state. The codes are the frame's own either way, and are not converted. */
void checkEncodings(MetalPresentation& presentation, id<MTLDevice> device, bool glassWorks) {
    /* Four distinct colours, none of them symmetric with another. */
    id<MTLTexture> texture =
        makeQuadrantTexture(device, sourceWidth, sourceHeight,
            {wideGreen, white, wideGrey, wideOrange});
    const auto showWide = [&](const FrameDescription& description, bool flipped = false) {
        MetalScanout scanout{.flipped = flipped};
        scanout.description = description;
        present(presentation, scanoutOf(texture, scanout));
    };
    const auto wideCodes = [](const CaptureFrame& frame) {
        return pixelIs(frame, 0, 0, wideGreen) && pixelIs(frame, 127, 0, white) &&
            pixelIs(frame, 0, 71, wideGrey) && pixelIs(frame, 127, 71, wideOrange) &&
            pixelIs(frame, 63, 35, wideGreen) && pixelIs(frame, 64, 36, wideOrange);
    };

    /* Host screenshot: the guest's own frame. */
    showWide(describedAs(displayP3Colorimetry));
    auto scanned = capture(presentation, CaptureGeometry::scanout, {}, "P3 scanout");
    require(scanned->status() == CaptureStatus::captured &&
            scanned->frame().encoding == displayP3Encoding && wideCodes(scanned->frame()),
        "a Display P3 scanout was not captured as Display P3, with its codes");
    showWide({});
    scanned = capture(presentation, CaptureGeometry::scanout, {}, "sRGB scanout");
    require(scanned->status() == CaptureStatus::captured &&
            scanned->frame().encoding == srgbEncoding && wideCodes(scanned->frame()),
        "a scanout with no description was not captured as sRGB, with its codes");
    showWide(describedAs(0));
    scanned = capture(presentation, CaptureGeometry::scanout, {}, "sRGB described scanout");
    require(scanned->status() == CaptureStatus::captured &&
            scanned->frame().encoding == srgbEncoding,
        "an sRGB scanout was not captured as sRGB");
    /* And back, the encoding following the frame. */
    showWide(describedAs(displayP3Colorimetry));
    scanned = capture(presentation, CaptureGeometry::scanout, {}, "P3 scanout again");
    require(scanned->status() == CaptureStatus::captured &&
            scanned->frame().encoding == displayP3Encoding && wideCodes(scanned->frame()),
        "a Display P3 scanout after sRGB was not captured as Display P3");

    /* A colour a file cannot state is refused, by name, with no picture. */
    const std::array<FrameDescription, 5> unstated{{describedAs(bt2020RgbColorimetry),
        describedAs(displayP3Colorimetry, 2), describedAs(0, 3), describedAs(theatreP3Colorimetry),
        describedAs(10)}};
    for (const auto& description : unstated) {
        showWide(description);
        for (const auto geometry : {CaptureGeometry::scanout, CaptureGeometry::presented}) {
            auto refused = capture(presentation, geometry, {64, 36}, "unsupported colour");
            require(refused->status() == CaptureStatus::unsupportedEncoding &&
                    refused->frame().pixels.empty(),
                "a frame whose colour a file cannot state was captured");
        }
    }

    /* Feedback picture: the view's own picture of the frame, whose codes are
     * the glass's, at drawables of the frame's own aspect and others, and the
     * frame turned. The glass draws the same bytes whatever the encoding. */
    showWide(describedAs(displayP3Colorimetry));
    const std::array<DisplaySize, 4> sizes{{{64, 36}, {100, 36}, {64, 64}, {20, 90}}};
    for (const auto size : sizes) {
        auto shot = capture(presentation, CaptureGeometry::presented, size, "P3 picture");
        require(shot->status() == CaptureStatus::captured &&
                shot->frame().encoding == displayP3Encoding,
            "a Display P3 picture was not captured as Display P3");
        if (glassWorks) {
            Glass glass{presentation, size};
            const auto drawn = glass.draw();
            require(drawn && sameBytes(shot->frame(), *drawn, size),
                "a Display P3 picture is not what the view draws");
        }
    }
    auto square = capture(presentation, CaptureGeometry::presented, {64, 64}, "P3 square");
    require(square->status() == CaptureStatus::captured &&
            pixelIs(square->frame(), 16, 22, wideGreen) &&
            pixelIs(square->frame(), 48, 22, white) &&
            pixelIs(square->frame(), 16, 42, wideGrey) &&
            pixelIs(square->frame(), 48, 42, wideOrange) &&
            isOnlyBlack(square->frame(), 0, 0, 64, 13),
        "a Display P3 picture's codes changed on the way into its aspect fit");
    require(presentation.setRotation(DisplayRotation::clockwise90), "rotation did not change");
    auto turned = capture(presentation, CaptureGeometry::presented, {36, 64}, "P3 turned");
    require(turned->status() == CaptureStatus::captured &&
            turned->frame().encoding == displayP3Encoding &&
            pixelIs(turned->frame(), 9, 16, wideGrey) &&
            pixelIs(turned->frame(), 27, 16, wideGreen) &&
            pixelIs(turned->frame(), 9, 48, wideOrange) &&
            pixelIs(turned->frame(), 27, 48, white),
        "a turned Display P3 picture's codes or encoding are wrong");
    require(presentation.setRotation(DisplayRotation::upright), "rotation did not return");
    showWide({});
    auto plain = capture(presentation, CaptureGeometry::presented, {100, 36}, "sRGB picture");
    require(plain->status() == CaptureStatus::captured && plain->frame().encoding == srgbEncoding,
        "an sRGB picture was not captured as sRGB");

    /* A CPU frame carries its description from the call that published it, and
     * a frame shown again, as a resize does, keeps it. */
    const auto p3 = describedAs(displayP3Colorimetry);
    writeCpuFrame(presentation, wideGreen, &p3);
    auto cpu = capture(presentation, CaptureGeometry::scanout, {}, "P3 CPU scanout");
    require(cpu->status() == CaptureStatus::captured && cpu->frame().encoding == displayP3Encoding &&
            pixelIs(cpu->frame(), 0, 0, wideGreen) && pixelIs(cpu->frame(), 63, 35, wideGreen),
        "a Display P3 CPU frame was not captured as Display P3, with its codes");
    presentation.publishCpuFrame();
    auto shown = capture(presentation, CaptureGeometry::presented, {96, 36}, "P3 CPU picture");
    require(shown->status() == CaptureStatus::captured &&
            shown->frame().encoding == displayP3Encoding &&
            isOnlyBlack(shown->frame(), 0, 0, 16, 36) && pixelIs(shown->frame(), 48, 18, wideGreen),
        "a Display P3 CPU frame shown again was not captured as Display P3");
    if (glassWorks) {
        Glass glass{presentation, {96, 36}};
        const auto drawn = glass.draw();
        require(drawn && sameBytes(shown->frame(), *drawn, {96, 36}),
            "the capture of a Display P3 CPU frame is not the glass");
    }
    const FrameDescription none;
    writeCpuFrame(presentation, wideGrey, &none);
    cpu = capture(presentation, CaptureGeometry::scanout, {}, "sRGB CPU scanout");
    require(cpu->status() == CaptureStatus::captured && cpu->frame().encoding == srgbEncoding &&
            pixelIs(cpu->frame(), 0, 0, wideGrey),
        "an sRGB CPU frame was not captured as sRGB");
    const auto bt2020 = describedAs(bt2020RgbColorimetry);
    writeCpuFrame(presentation, wideGrey, &bt2020);
    for (const auto geometry : {CaptureGeometry::scanout, CaptureGeometry::presented}) {
        auto refused = capture(presentation, geometry, {64, 36}, "unsupported CPU colour");
        require(refused->status() == CaptureStatus::unsupportedEncoding &&
                refused->frame().pixels.empty(),
            "a CPU frame whose colour a file cannot state was captured");
    }
    /* A new mode is blank: no pixels, and so no colour of its own. Its
     * picture is the black the view shows, in sRGB, not the colour a file
     * cannot state that the frame before it described. */
    require(presentation.resize(80, 45, false), "no resize");
    presentation.publishCpuFrame();
    auto blank = capture(presentation, CaptureGeometry::presented, {64, 36}, "blank picture");
    require(blank->status() == CaptureStatus::captured &&
            blank->frame().encoding == srgbEncoding && isOnlyBlack(blank->frame(), 0, 0, 64, 36),
        "the blank frame of a new mode kept the colour of the frame before it");
    require(presentation.resize(framebufferWidth, framebufferHeight, false), "no resize back");
    /* A frame of a new mode with a description of its own is that. */
    writeCpuFrame(presentation, wideGrey, &p3);
    cpu = capture(presentation, CaptureGeometry::scanout, {}, "P3 CPU scanout after a resize");
    require(cpu->status() == CaptureStatus::captured && cpu->frame().encoding == displayP3Encoding,
        "a Display P3 CPU frame after a resize was not captured as Display P3");
    /* Clearing is a frame of no description. */
    presentation.framebuffer().clear();
    presentation.publishCpuFrame(none);
    auto cleared = capture(presentation, CaptureGeometry::presented, {64, 36}, "cleared picture");
    require(cleared->status() == CaptureStatus::captured &&
            cleared->frame().encoding == srgbEncoding,
        "a cleared display was not captured as sRGB");
}

/* A resize while a capture of the CPU frame runs completes it once, as the
 * old picture or as nothing, and the next capture is the new frame. */
void checkResizeInTheMiddle(MetalPresentation& presentation) {
    writeCpuFrame(presentation, green);
    for (int round = 0; round < 20; ++round) {
        Pending running;
        presentation.captureFrame(
            round % 2 == 0 ? CaptureGeometry::scanout : CaptureGeometry::presented, {96, 36}, {},
            running.completion());
        const bool larger = round % 2 == 0;
        require(presentation.resize(larger ? 80 : 64, larger ? 45 : 36, false), "no resize");
        running.wait("a capture across a resize");
        if (running.status() == CaptureStatus::captured) {
            const auto& frame = running.frame();
            const bool scanout = round % 2 == 0;
            require(frame.width == (scanout ? 64U : 96U) || frame.width == 80U,
                "a capture across a resize has neither frame's size");
        }
        writeCpuFrame(presentation, green);
    }
    require(presentation.resize(80, 45, false), "no resize");
    writeCpuFrame(presentation, blue);
    auto after = capture(presentation, CaptureGeometry::scanout, {}, "after the resize");
    require(after->status() == CaptureStatus::captured && after->frame().width == 80U &&
            after->frame().height == 45U && pixelIs(after->frame(), 40, 22, blue),
        "a capture after a resize is not the new frame");
    require(presentation.resize(framebufferWidth, framebufferHeight, false), "no resize back");
}

/* A scanout capture that the display's stop meets completes once, as the
 * frame or as a failure, and a stopped display captures nothing. */
void checkStopInTheMiddle(id<MTLTexture> texture) {
    for (int round = 0; round < 10; ++round) {
        MetalPresentation stopping{framebufferWidth, framebufferHeight};
        id<MTLTexture> own = makeQuadrantTexture((__bridge id<MTLDevice>)stopping.device());
        present(stopping, scanoutOf(own));
        Pending running;
        stopping.captureFrame(CaptureGeometry::scanout, {}, {}, running.completion());
        if (round % 2 == 1)
            std::this_thread::sleep_for(std::chrono::milliseconds(round));
        const auto stopped = std::chrono::steady_clock::now();
        stopping.shutdown();
        running.wait("a scanout capture while stopping");
        require(std::chrono::steady_clock::now() - stopped < std::chrono::seconds(3),
            "a capture the stop met waited for its deadline");
        require(running.status() == CaptureStatus::captured ||
                running.status() == CaptureStatus::failed,
            "a scanout capture that the stop met has an unexpected status");
        require(capture(stopping, CaptureGeometry::scanout, {}, "after stopping")->status() ==
                CaptureStatus::failed,
            "a stopped presentation took a scanout capture");
    }
    (void)texture;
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
    checkOddSizes(*presentation, device, glassWorks);
    checkFlippedPicture(*presentation, texture, glassWorks);
    checkEncodings(*presentation, device, glassWorks);
    checkHeldGpu(*presentation, texture, device);
    checkMemoryReturns(*presentation, device);
    checkCallerIsNotHeld(*presentation);
    checkResizeInTheMiddle(*presentation);
    checkStopInTheMiddle(texture);
    checkShutdown(*presentation, texture);
    return 0;
}

} // namespace

int main() {
    @autoreleasepool {
        return run();
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later

/* DisplayMode::offscreen presents the guest into a Metal layer that belongs to
 * no window, on a host with no screen to pace it and no input to take, and
 * keeps the frame mirror that Picture in Picture runs when asked to. The
 * drawable size follows the options, the display presents every frame the
 * guest offers without a display link, a burst of frames keeps being shown
 * (the layer's three drawables keep recycling), and the display and its mirror
 * go away with the display, and its capture (Display::captureFrame) is the
 * guest's frame as a PNG tagged with the colour its description names (sRGB,
 * or Display P3 with its profile; nothing for a colour a file cannot state),
 * with no presented picture because there is no view to show it. The pixels it draws are checked in
 * metal_presentation_tests.mm, which drives the same presentation into a
 * layer. A host without a Metal device, or one that gives a windowless layer
 * no drawables, skips. */

#include "display.hpp"
#include "frame_tap_registry.hpp"
#include "gpu_metal_test_support.hpp"
#include "offscreen_display.hpp"
#include "require.hpp"
#include "wait_until.hpp"
#include "watchdog.hpp"

#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using uml::gpu::Display;
using uml::gpu::FrameDescription;
using uml::gpu::DisplayMode;
using uml::gpu::DisplaySize;
using uml::gpu::OffscreenDisplayOptions;
using uml::testing::require;

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t width = 320;
constexpr std::uint32_t height = 180;
constexpr auto frameTimeout = std::chrono::seconds(10);

std::unique_ptr<Display> makeOffscreen(
    const OffscreenDisplayOptions& options = {})
{
    return uml::gpu::makeDisplay(
        DisplayMode::offscreen,
        "",
        0,
        {},
        width,
        height,
        {},
        nullptr,
        uml::input::vnc::PointerMode::mouse,
        uml::gpu::protocol::maximumDisplayDimension,
        true,
        options);
}

/* Offers the texture's content as the whole scanout. */
[[nodiscard]] bool offer(Display& display, id<MTLTexture> texture)
{
    return uml::gpu::presentAccepted(display.presentMetal(
        uml::gpu::testing::wholeScanout(texture, width, height)));
}

[[nodiscard]] bool framesPresented(
    Display& display,
    std::uint64_t count,
    std::chrono::steady_clock::duration timeout = frameTimeout)
{
    return uml::testing::waitUntil(
        [&] { return display.statistics().presentedFrames >= count; },
        timeout);
}

/* The drawables follow the option where it names both dimensions, and the
 * guest mode otherwise, and are clamped as a window's size is. */
void checkDrawableSize()
{
    constexpr DisplaySize mode {width, height};
    constexpr auto maximum = uml::gpu::protocol::maximumDisplayDimension;

    require(uml::gpu::offscreenDrawableSize({}, mode, maximum) == mode,
        "the drawables did not default to the guest mode");
    require(uml::gpu::offscreenDrawableSize(
                {.drawableWidth = 2266, .drawableHeight = 1374},
                mode,
                maximum) == DisplaySize {2266, 1374},
        "the drawables did not take the size option");
    require(uml::gpu::offscreenDrawableSize(
                {.drawableWidth = 2266}, mode, maximum) == mode,
        "half a size option was not ignored");
    require(uml::gpu::offscreenDrawableSize(
                {.drawableWidth = 1}, mode, maximum) == mode,
        "an option naming one dimension was not ignored");
    const auto clamped = uml::gpu::offscreenDrawableSize(
        {.drawableWidth = maximum * 2, .drawableHeight = 8}, mode, maximum);
    require(clamped.width == maximum &&
            clamped.height ==
                uml::gpu::DisplayResizeNotifier::minimumDimension,
        "the drawables were not clamped to the display's limits");
}

/* The result of one Display::captureFrame, and how often it was given. */
struct DisplayCapture {
    std::mutex mutex;
    std::condition_variable changed;
    int calls {};
    uml::gpu::CaptureResult result;
};

[[nodiscard]] const uml::gpu::CaptureResult& captureOf(
    Display& display, uml::gpu::CaptureGeometry geometry, DisplayCapture& out)
{
    display.captureFrame(geometry, {}, [&out](uml::gpu::CaptureResult result) {
        {
            std::lock_guard lock(out.mutex);
            ++out.calls;
            out.result = std::move(result);
        }
        out.changed.notify_all();
    });
    std::unique_lock lock(out.mutex);
    require(out.changed.wait_for(
                lock, std::chrono::seconds(10), [&] { return out.calls > 0; }),
        "a capture never completed");
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    lock.lock();
    require(out.calls == 1, "a capture completed more than once");
    return out.result;
}

/* The display's capture is the guest's frame as a PNG tagged sRGB, and a
 * display with no view to show it in has no presented picture. */
void checkCapture(Display& display, id<MTLTexture> texture)
{
    require(offer(display, texture), "a scanout was refused");
    DisplayCapture scanned;
    const auto& scanout =
        captureOf(display, uml::gpu::CaptureGeometry::scanout, scanned);
    require(scanout.status == uml::gpu::CaptureStatus::captured &&
            scanout.geometry == uml::gpu::CaptureGeometry::scanout &&
            scanout.width == width && scanout.height == height &&
            scanout.encoding == uml::gpu::CaptureEncoding {},
        "the display's scanout was not captured as 8-bit sRGB");
    CFDataRef data = CFDataCreate(
        kCFAllocatorDefault, scanout.png.data(),
        static_cast<CFIndex>(scanout.png.size()));
    CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
    CGImageRef image = source == nullptr ?
        nullptr :
        CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    require(image != nullptr && CGImageGetWidth(image) == width &&
            CGImageGetHeight(image) == height,
        "the display's capture is not a PNG of the guest's size");
    CGColorSpaceRef space = CGImageGetColorSpace(image);
    CFStringRef name = space == nullptr ? nullptr : CGColorSpaceCopyName(space);
    require(name != nullptr && CFEqual(name, kCGColorSpaceSRGB),
        "the display's capture is not tagged sRGB");
    CFRelease(name);
    CFRelease(image);
    CFRelease(source);
    CFRelease(data);

    DisplayCapture shown;
    require(captureOf(display, uml::gpu::CaptureGeometry::presented, shown)
                    .status == uml::gpu::CaptureStatus::notOnScreen,
        "a display with no view had a presented capture");
}

using Rgb = std::array<std::uint8_t, 3>;

/* The codes of a frame of Display P3 as RGB: a green outside sRGB (it is
 * 0,204,0 there), SDR white, mid grey, and an orange a gamut map would move
 * to 215,93,31. No two quadrants share a colour. */
constexpr Rgb wideGreen {10, 200, 40};
constexpr Rgb white {255, 255, 255};
constexpr Rgb grey {128, 128, 128};
constexpr Rgb orange {200, 100, 50};

[[nodiscard]] id<MTLTexture> wideTexture(id<MTLDevice> device)
{
    id<MTLTexture> texture =
        uml::gpu::testing::sharedTexture(device, width, height);
    std::vector<std::uint8_t> pixels(
        static_cast<std::size_t>(width) * height * 4U);
    for (std::uint32_t y = 0; y < height; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const Rgb& colour = y >= height / 2 ?
                (x >= width / 2 ? orange : grey) :
                (x >= width / 2 ? white : wideGreen);
            auto* pixel = &pixels[(static_cast<std::size_t>(y) * width + x) * 4U];
            pixel[0] = colour[2];
            pixel[1] = colour[1];
            pixel[2] = colour[0];
            pixel[3] = 255;
        }
    }
    uml::gpu::testing::writeTexture(texture, pixels);
    return texture;
}

/* Whether a PNG file has a chunk of this type, read from the file's own
 * chunk list. */
[[nodiscard]] bool hasChunk(const std::vector<std::uint8_t>& png, const char* type)
{
    std::size_t offset = 8;
    while (offset + 12 <= png.size()) {
        const std::size_t length = (static_cast<std::size_t>(png[offset]) << 24U) |
            (static_cast<std::size_t>(png[offset + 1]) << 16U) |
            (static_cast<std::size_t>(png[offset + 2]) << 8U) |
            static_cast<std::size_t>(png[offset + 3]);
        if (std::memcmp(&png[offset + 4], type, 4) == 0)
            return true;
        offset += 12 + length;
    }
    return false;
}

/* The file as a decoded image: its colour space is checked first, by name and
 * by the chunk that carries it, and the codes are then read in that same
 * colour space, so that a code the file holds is a code returned. */
struct Decoded {
    std::uint32_t width {};
    std::uint32_t height {};
    std::vector<std::uint8_t> rgba;

    [[nodiscard]] Rgb at(std::uint32_t x, std::uint32_t y) const
    {
        const auto* pixel = &rgba[(static_cast<std::size_t>(y) * width + x) * 4U];
        return {pixel[0], pixel[1], pixel[2]};
    }
};

[[nodiscard]] Decoded decodeFile(
    const std::vector<std::uint8_t>& png, CFStringRef colourSpaceName)
{
    CFDataRef data = CFDataCreate(
        kCFAllocatorDefault, png.data(), static_cast<CFIndex>(png.size()));
    CGImageSourceRef source = CGImageSourceCreateWithData(data, nullptr);
    CGImageRef image = source == nullptr ?
        nullptr :
        CGImageSourceCreateImageAtIndex(source, 0, nullptr);
    require(image != nullptr, "the capture is not a PNG");
    CGColorSpaceRef space = CGImageGetColorSpace(image);
    CFStringRef name = space == nullptr ? nullptr : CGColorSpaceCopyName(space);
    require(name != nullptr && CFEqual(name, colourSpaceName),
        "the capture's colour space is not the one its encoding names");
    CFRelease(name);
    Decoded decoded;
    decoded.width = static_cast<std::uint32_t>(CGImageGetWidth(image));
    decoded.height = static_cast<std::uint32_t>(CGImageGetHeight(image));
    decoded.rgba.assign(
        static_cast<std::size_t>(decoded.width) * decoded.height * 4U, 0);
    CGContextRef context = CGBitmapContextCreate(
        decoded.rgba.data(),
        decoded.width,
        decoded.height,
        8,
        static_cast<std::size_t>(decoded.width) * 4U,
        space,
        static_cast<CGBitmapInfo>(kCGImageAlphaPremultipliedLast));
    require(context != nullptr, "no bitmap context for the capture's colour space");
    CGContextSetBlendMode(context, kCGBlendModeCopy);
    CGContextDrawImage(
        context,
        CGRectMake(0, 0, decoded.width, decoded.height),
        image);
    CGContextRelease(context);
    CFRelease(image);
    CFRelease(source);
    CFRelease(data);
    return decoded;
}

[[nodiscard]] bool holdsWideCodes(const Decoded& decoded)
{
    /* Quadrant interiors: the row order of a CGContext does not matter
     * here, the picture is read top row first as it was written. */
    return decoded.width == width && decoded.height == height &&
        decoded.at(10, 10) == wideGreen && decoded.at(width - 10, 10) == white &&
        decoded.at(10, height - 10) == grey &&
        decoded.at(width - 10, height - 10) == orange &&
        decoded.at(width / 2 - 1, height / 2 - 1) == wideGreen &&
        decoded.at(width / 2, height / 2) == orange;
}

/* A frame of Display P3 is a Display P3 PNG, whose decoded codes are the
 * frame's, from a direct scanout and from a CPU frame; a frame of sRGB is an
 * sRGB PNG; a colour a file cannot state has no PNG. The display's own state
 * for sRGB frames was written by none of this. */
void checkDisplayP3Capture(Display& display, id<MTLDevice> device)
{
    const auto before = display.statistics();
    require(before.colourLayerWrites == 0 && before.colourTapWrites == 0 &&
            before.convertedFrames == 0,
        "the sRGB frames of this display wrote colour state");

    id<MTLTexture> texture = wideTexture(device);
    const auto offerDescribed = [&](const FrameDescription& description) {
        auto scanout = uml::gpu::testing::wholeScanout(texture, width, height);
        scanout.description = description;
        require(uml::gpu::presentAccepted(display.presentMetal(scanout)),
            "a described scanout was refused");
    };
    const auto capture = [&](DisplayCapture& out) -> const uml::gpu::CaptureResult& {
        return captureOf(display, uml::gpu::CaptureGeometry::scanout, out);
    };
    FrameDescription displayP3;
    displayP3.colorimetry = 11;

    offerDescribed(displayP3);
    DisplayCapture p3Capture;
    const auto& p3 = capture(p3Capture);
    require(p3.status == uml::gpu::CaptureStatus::captured &&
            p3.encoding ==
                uml::gpu::CaptureEncoding {.primaries = uml::gpu::CapturePrimaries::displayP3},
        "a Display P3 scanout was not captured as Display P3");
    require(hasChunk(p3.png, "iCCP") && !hasChunk(p3.png, "sRGB"),
        "a Display P3 file does not carry its profile");
    require(holdsWideCodes(decodeFile(p3.png, kCGColorSpaceDisplayP3)),
        "a Display P3 file does not hold the frame's codes");
    /* The glass draws it tagged: the layer's colour space turns to Display P3
     * with this frame, once, and back with the next sRGB one. */
    const auto layerWrites = [&](std::uint64_t count) {
        return uml::testing::waitUntil(
            [&] { return display.statistics().colourLayerWrites == count; },
            frameTimeout);
    };
    require(layerWrites(1),
        "the windowless layer was not tagged once for a Display P3 frame");

    offerDescribed({});
    DisplayCapture srgbCapture;
    const auto& srgb = capture(srgbCapture);
    require(srgb.status == uml::gpu::CaptureStatus::captured &&
            srgb.encoding == uml::gpu::CaptureEncoding {} &&
            !hasChunk(srgb.png, "iCCP") && hasChunk(srgb.png, "sRGB"),
        "an sRGB scanout was not captured as sRGB");
    require(holdsWideCodes(decodeFile(srgb.png, kCGColorSpaceSRGB)),
        "an sRGB file does not hold the frame's codes");
    require(layerWrites(2),
        "the windowless layer was not given back for an sRGB frame");

    FrameDescription bt2020;
    bt2020.colorimetry = 9;
    offerDescribed(bt2020);
    DisplayCapture refusedCapture;
    const auto& refused = capture(refusedCapture);
    require(refused.status == uml::gpu::CaptureStatus::unsupportedEncoding &&
            refused.png.empty(),
        "a BT.2020 scanout was written as a file");

    /* A CPU frame, with its own description. */
    const auto image =
        uml::gpu::testing::solidImage({40, 200, 10, 255}, width, height);
    const auto update = [&](const FrameDescription& description) {
        display.update(
            image,
            width,
            height,
            static_cast<std::size_t>(width) * 4U,
            uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm,
            0,
            0,
            0,
            0,
            width,
            height,
            description);
    };
    update(displayP3);
    DisplayCapture cpuCapture;
    const auto& cpu = capture(cpuCapture);
    require(cpu.status == uml::gpu::CaptureStatus::captured &&
            cpu.encoding ==
                uml::gpu::CaptureEncoding {.primaries = uml::gpu::CapturePrimaries::displayP3} &&
            hasChunk(cpu.png, "iCCP"),
        "a Display P3 CPU frame was not captured as Display P3");
    const auto decoded = decodeFile(cpu.png, kCGColorSpaceDisplayP3);
    require(decoded.width == width && decoded.height == height &&
            decoded.at(0, 0) == wideGreen &&
            decoded.at(width - 1, height - 1) == wideGreen,
        "a Display P3 CPU file does not hold the frame's codes");

    require(layerWrites(3),
        "the windowless layer was not tagged for a Display P3 CPU frame");

    /* The self-test pattern is an sRGB picture, whatever frame came before
     * it. */
    display.fillSelfTestPattern();
    DisplayCapture patternCapture;
    const auto& pattern = capture(patternCapture);
    require(pattern.status == uml::gpu::CaptureStatus::captured &&
            pattern.encoding == uml::gpu::CaptureEncoding {} &&
            !hasChunk(pattern.png, "iCCP") && hasChunk(pattern.png, "sRGB"),
        "the self-test pattern after a Display P3 frame was not an sRGB "
        "picture");
    require(layerWrites(4),
        "the windowless layer was not given back for the self-test pattern");
}

/* The mode produces a display of the guest's size that takes no input, opens
 * no VNC server, and never asks the guest to resize. */
void checkMode()
{
    auto display = makeOffscreen();
    require(display != nullptr, "the offscreen mode made no display");
    require(display->width() == width && display->height() == height,
        "the offscreen display is not the guest's size");
    require(!display->vncPort().has_value(),
        "the offscreen display opened a VNC server");
    require(!display->drainResizeEvent(),
        "the offscreen display reported a host resize");

    /* A mode this build has no meaning for stays refused. */
    bool refused = false;
    try {
        (void)uml::gpu::makeDisplay(
            static_cast<DisplayMode>(0x7f), "", 0, {}, width, height);
    } catch (const std::exception&) {
        refused = true;
    }
    require(refused, "an unknown display mode made a display");
}

/* The first frame is the one that proves the host gives a windowless layer
 * drawables. */
[[nodiscard]] bool checkFirstFrame(Display& display, id<MTLTexture> texture)
{
    require(offer(display, texture),
        "the offscreen display refused a scanout on its Metal device");
    if (!framesPresented(display, 1)) {
        std::fputs(
            "offscreen-display: skipped: no drawable for a windowless layer\n",
            stderr);
        return false;
    }
    const auto statistics = display.statistics();
    require(statistics.guestFrames >= 1 && statistics.cpuFallbackFrames == 0,
        "the first scanout was counted wrongly");
    return true;
}

/* A guest frame is shown as it arrives, with no display link: a long run of
 * frames at the pace of a 144 Hz guest keeps completing, and the display ends
 * up showing the last of them. */
void checkBurst(Display& display, id<MTLTexture> texture)
{
    constexpr int frames = 600;
    const auto begin = display.statistics().presentedFrames;
    for (int frame = 0; frame < frames; ++frame) {
        uml::gpu::testing::fillTexture(
            texture,
            {static_cast<std::uint8_t>(frame),
             static_cast<std::uint8_t>(frame >> 1),
             static_cast<std::uint8_t>(frame >> 2),
             255});
        require(offer(display, texture),
            "the display refused a scanout during a burst");
        std::this_thread::sleep_for(std::chrono::microseconds(6900));
    }
    require(display.statistics().guestFrames >= frames,
        "the display did not count the frames the guest offered");
    require(framesPresented(display, begin + frames / 8),
        "the display stopped presenting during a burst");

    /* After the burst, one more frame is still shown: a draw that found no
     * drawable or an unfinished frame must have been asked for again. */
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const auto settled = display.statistics().presentedFrames;
    require(offer(display, texture), "the display refused a scanout");
    require(framesPresented(display, settled + 1),
        "the display never showed the frame that followed a burst");
}

/* A CPU-rendered scanout, which is what a guest without a direct one shows,
 * reaches the layer too. */
void checkCpuFrame(Display& display)
{
    const auto before = display.statistics().presentedFrames;
    const auto image = uml::gpu::testing::solidImage({0, 0, 255, 255}, width, height);
    display.update(
        image,
        width,
        height,
        static_cast<std::size_t>(width) * 4U,
        uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm,
        0,
        0,
        0,
        0,
        width,
        height,
        {});
    require(framesPresented(display, before + 1),
        "a CPU frame was not presented into the windowless layer");
}

/* Every accepted guest update counts once as an offered frame, however it is
 * shown: the 120 Hz display link paces by this count, and a path it missed
 * would be paced as an idle guest. A direct Metal texture, a CPU update of a
 * 2-D resource and a readback each add one; an update that touches no pixel
 * and a scanout that was refused add none, and a scanout refused for the
 * direct path that is then read back counts once, not for the attempt as
 * well (the guest's frames and the CPU fallback's together would say two). */
void checkOfferedFrames(id<MTLTexture> texture)
{
    auto display = makeOffscreen(
        {.drawableWidth = 640, .drawableHeight = 360});
    const auto offered = [&] { return display->statistics().offeredFrames; };
    require(offered() == 0, "a new display has offered frames");

    /* Direct. */
    require(offer(*display, texture), "the display refused a scanout");
    require(offered() == 1, "a direct scanout did not count once");

    /* A scanout with no texture is refused and is no frame. */
    uml::gpu::MetalScanout refusedScanout =
        uml::gpu::testing::wholeScanout(texture, width, height);
    refusedScanout.texture = nullptr;
    require(!uml::gpu::presentAccepted(display->presentMetal(refusedScanout)),
        "a scanout with no texture was accepted");
    require(offered() == 1, "a refused scanout counted");

    /* A 2-D resource flushed to the CPU path. */
    const auto image =
        uml::gpu::testing::solidImage({0, 255, 0, 255}, width, height);
    const auto update = [&](std::uint32_t updatedWidth) {
        display->update(
            image, width, height, static_cast<std::size_t>(width) * 4U,
            uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0,
            updatedWidth, height, {});
    };
    update(width);
    require(offered() == 2, "a 2-D update did not count once");
    update(0);
    require(offered() == 2, "an update that touched no pixel counted");

    /* A readback: the direct attempt is refused, the fallback is recorded and
     * the pixels are updated, which is one frame. */
    const auto before = display->statistics();
    (void)display->presentMetal(refusedScanout);
    display->recordCpuFallbackFrame();
    update(width);
    const auto after = display->statistics();
    require(after.offeredFrames == before.offeredFrames + 1,
        "a readback did not count once");
    require(after.guestFrames + after.cpuFallbackFrames ==
                before.guestFrames + before.cpuFallbackFrames + 2,
        "the guest and fallback counters no longer count a readback twice");
}

/* The mirror runs while the display lives and stops with it, and is off
 * unless it was asked for. */
void checkMirror(id<MTLTexture> texture)
{
    auto& registry = uml::gpu::FrameTapRegistry::instance();
    require(!registry.armed(), "a frame mirror was armed before any display");
    {
        auto display = makeOffscreen();
        require(!registry.armed(),
            "the frame mirror was armed without being asked for");
    }
    {
        auto display = makeOffscreen(
            {.mirrorWidth = 400, .mirrorFramesPerSecond = 15});
        const auto armed = registry.snapshot();
        require(armed.has_value() && registry.armed(),
            "the frame mirror was not armed");
        require(armed->options.maximumWidth == 400 &&
                armed->options.framesPerSecond == 15,
            "the frame mirror did not take its options");
        /* Frames reach the mirror's pool and its receiver holds the last two. */
        require(offer(*display, texture), "the display refused a scanout");
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
    }
    require(!registry.armed(), "the frame mirror outlived its display");
    {
        auto display = makeOffscreen({.mirrorWidth = 400});
        require(!registry.armed(),
            "half a mirror option armed the frame mirror");
    }
}

/* The display goes away while frames are still being drawn, with the mirror
 * on, again and again, without a hang or a use of the freed layer. */
void checkTeardownUnderLoad(id<MTLTexture> texture)
{
    uml::testing::Watchdog watchdog(
        "tearing offscreen displays down under load",
        std::chrono::seconds(120));
    for (int round = 0; round < 25; ++round) {
        auto display = makeOffscreen(
            {.drawableWidth = 1133,
             .drawableHeight = 687,
             .mirrorWidth = 400,
             .mirrorFramesPerSecond = 30});
        for (int frame = 0; frame < 6 + round; ++frame)
            require(offer(*display, texture), "a scanout was refused");
        std::this_thread::sleep_for(std::chrono::milliseconds(round % 4));
    }
    require(!uml::gpu::FrameTapRegistry::instance().armed(),
        "the frame mirror outlived the displays");
}

int run()
{
    checkDrawableSize();

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device == nil) {
        std::fputs("offscreen-display: skipped: no Metal device\n", stderr);
        return skipped;
    }
    uml::testing::Watchdog watchdog(
        "the offscreen display test", std::chrono::seconds(80));
    checkMode();

    id<MTLTexture> texture =
        uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {255, 0, 0, 255});
    {
        auto display = makeOffscreen(
            {.drawableWidth = 640, .drawableHeight = 360});
        if (!checkFirstFrame(*display, texture))
            return skipped;
        checkBurst(*display, texture);
        checkCpuFrame(*display);
        checkCapture(*display, texture);
        checkDisplayP3Capture(*display, device);
    }
    checkOfferedFrames(texture);
    checkMirror(texture);
    checkTeardownUnderLoad(texture);
    return EXIT_SUCCESS;
}

} // namespace

int main()
{
    @autoreleasepool {
        return run();
    }
}

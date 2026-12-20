// SPDX-License-Identifier: GPL-2.0-or-later

#include "metal_presentation.hpp"

#include "display_geometry.hpp"
#include "frame_colour.hpp"
#include "frame_flight.hpp"
#include "frame_tap_registry.hpp"
#include "metal_readback.hpp"
#include "metal_scanout_shader.hpp"
#include "platform/apple/dispatch_queue_wait.hpp"

#if UML_GPU_VNC_STARTUP_TESTING
#include "vnc_display_testing.hpp"
#endif

#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#import <QuartzCore/CAMetalLayer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dispatch/dispatch.h>
#include <memory>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace uml::gpu {
namespace {

/* The CPU fallback texture holds exactly the framebuffer, top row first. */
[[nodiscard]] std::optional<ScanoutSampling> framebufferSampling(
    std::uint32_t width,
    std::uint32_t height) noexcept
{
    return scanoutSampling({
        .texture = {.width = width, .height = height},
        .source = {.width = width, .height = height},
        .width = width,
        .height = height,
    });
}

/* Where draw() puts a frame of this sampling in a drawable of this size: the
 * turned display fitted into it, the way draw() fits it. */
[[nodiscard]] std::optional<PresentedGeometry> presentedGeometryFor(
    const ScanoutSampling& sampling,
    DisplayRotation rotation,
    DisplaySize drawable) noexcept
{
    if (drawable.width == 0 || drawable.height == 0)
        return std::nullopt;
    const auto presented = presentedDisplaySize(sampling.content, rotation);
    const auto fitted = aspectFitRectangle(
        static_cast<double>(drawable.width),
        static_cast<double>(drawable.height),
        static_cast<double>(presented.width),
        static_cast<double>(presented.height));
    if (fitted.width <= 0.0 || fitted.height <= 0.0)
        return std::nullopt;
    return PresentedGeometry {
        .content = presented, .rotation = rotation, .viewport = fitted};
}

/* The most a capture's drawable may be on a side, which is far past any
 * display and keeps the target's allocation bounded. */
constexpr std::uint32_t maximumCaptureDimension = 16384;
constexpr std::int64_t captureDeadlineSeconds = 10;
/* How long a capture holds the request gate's entry for the system to
 * schedule what it committed. */
constexpr std::chrono::milliseconds captureScheduleLimit {1000};
/* How long a stop waits for the capture's work in all: the readback of a
 * scanout capture, the capture's queue, and a picture on the GPU. */
constexpr std::chrono::milliseconds captureShutdownWait {2000};
/* What an idle capture queue is given to answer beyond that bound. */
constexpr std::chrono::milliseconds captureShutdownGrace {50};

[[nodiscard]] double frameStatisticsInterval() noexcept
{
    static const double interval = [] {
        const char* value = std::getenv("UML_GPU_FRAME_STATS");
        if (value == nullptr)
            return 0.0;
        char* end = nullptr;
        const double seconds = std::strtod(value, &end);
        if (end == value || !(seconds > 0.0))
            return 0.0;
        return seconds;
    }();
    return interval;
}

} // namespace

struct MetalPresentationState final :
    public std::enable_shared_from_this<MetalPresentationState> {
    MetalPresentationState(std::uint32_t width, std::uint32_t height)
        : framebuffer(width, height, FramebufferStorage::lazy, true)
        , contentWidth(width)
        , contentHeight(height)
    {
        device = MTLCreateSystemDefaultDevice();
        if (device == nil)
            throw std::runtime_error("Metal has no default GPU device");
        commandQueue = [device newCommandQueue];
        if (commandQueue == nil)
            throw std::runtime_error("Metal command queue creation failed");
        /* The capture's GPU work goes through its own queue, so a capture
         * never waits behind (or in front of) the draws of the view, and its
         * own thread, so that nothing a capture copies or waits for is done
         * by the thread that draws. */
        captureCommandQueue = [device newCommandQueue];
        if (captureCommandQueue == nil)
            throw std::runtime_error("Metal command queue creation failed");
        captureWork = dispatch_queue_create(
            "uml.gpu.capture",
            dispatch_queue_attr_make_with_qos_class(
                DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
        dispatch_queue_set_specific(captureWork, &captureQueueTag, this, nullptr);

        pipelines = makeScanoutPipelines(device, MTLPixelFormatBGRA8Unorm);
    }

    ~MetalPresentationState() { CGColorSpaceRelease(layerBaseSpace); }

    MetalPresentationState(const MetalPresentationState&) = delete;
    MetalPresentationState& operator=(const MetalPresentationState&) = delete;

    /* The texture of the framebuffer's pixels in the depth they have: the
     * words of a 10-bit frame (the private A2 layout) are RGB10A2Unorm, a
     * texture the pass samples as it does the 8-bit one. */
    [[nodiscard]] id<MTLTexture> makeFallbackTexture(
        std::uint32_t width,
        std::uint32_t height,
        FrameDepth depth = FrameDepth::eight) const noexcept
    {
        MTLTextureDescriptor* descriptor =
            [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:
                    depth == FrameDepth::ten ? MTLPixelFormatRGB10A2Unorm :
                                               MTLPixelFormatBGRA8Unorm
                width:width
                height:height
                mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageShaderRead;
        return [device newTextureWithDescriptor:descriptor];
    }

    void requestRedraw() noexcept
    {
        std::function<void()> callback;
        try {
            std::lock_guard lock(callbackMutex);
            callback = redrawCallback;
        } catch (...) {
            return;
        }
        if (callback) {
            try {
                callback();
            } catch (...) {
            }
        }
    }

    /* A new CPU frame, or the same one shown again (a resize, a clear). The
     * frame's description is the colour of the whole framebuffer from here
     * on: the display holds one image, so a guest that changes a scanout's
     * description is taken to repaint the whole frame with it (a partial
     * update would leave the rest of the image in the old encoding). */
    void publishCpuFrame(const FrameDescription* description = nullptr) noexcept
    {
        {
            std::lock_guard lock(presentationMutex);
            publishCpuFrameLocked(description);
        }
        markTapDirty();
        requestRedraw();
    }

    /* The framebuffer's pixels and their description are one frame: `write`
     * changes the pixels, and answers whether it did, with the presentation's
     * lock held, so that no draw, mirror frame or capture reads the new
     * pixels under the old description or the old pixels under the new one.
     * (The framebuffer's own lock is taken inside, as every reader does after
     * this one.) */
    [[nodiscard]] bool updateCpuFrame(
        const FrameDescription& description,
        const std::function<bool(ScanoutFramebuffer&)>& write)
    {
        bool tenBit = false;
        {
            /* An exception of `write` (a malformed guest update) leaves the
             * frame as it was and goes to the caller. */
            std::lock_guard lock(presentationMutex);
            if (!write(framebuffer))
                return false;
            publishCpuFrameLocked(&description);
            tenBit = framebuffer.depth() == FrameDepth::ten;
        }
        /* As for a texture (present): the first frame of ten bits builds the
         * pass that draws it here, on the guest's thread, and not in the
         * draw that has the user interface's. */
        if (tenBit)
            (void)tenBitPipelines();
        markTapDirty();
        requestRedraw();
        return true;
    }

    /* With presentationMutex held. */
    void publishCpuFrameLocked(const FrameDescription* description) noexcept
    {
        if (description != nullptr)
            latestCpuColour = frameColour(*description);
        if (fallbackTexture != nil) {
            std::lock_guard framebufferLock(framebuffer);
            if (!framebuffer.hasStorage()) {
                // A clear may be superseded by a native frame before
                // draw() sees it. Its obsolete texture goes now; Metal
                // retains any resource an in-flight draw still uses.
                fallbackTexture = nil;
            }
        }
        latestTexture = nil;
        latestIsCpu = true;
        ++latestContentGeneration;
        ++latestPresentationGeneration;
    }

    /* With presentationMutex held. The mirror's textures of the CPU
     * framebuffer (tapCpuTexture) are display-sized and exist only for the
     * frames the mirror takes from the CPU image. They go when nothing takes
     * frames from it: a native frame replaces the image, a resize gives it
     * another size, or the mirror stops. A frame still on the GPU keeps what
     * it reads (Metal retains it), and the slot's next frame makes a new
     * texture. */
    void releaseTapCpuTexturesLocked() noexcept
    {
        for (auto& texture : tapCpuTexture)
            texture = nil;
    }

    /* The mirror (frame_tap.hpp): a second render of the latest guest
     * content into pool-backed IOSurface buffers, on its own thread, so that
     * it runs when there is no window to draw into. Nothing here runs while
     * no sink is set, beyond the thread's wait. */

    void startTap()
    {
        tapThread = std::thread([this] { tapLoop(); });
    }

    void stopTap() noexcept
    {
        if (!tapThread.joinable())
            return;
        FrameTapRegistry::instance().wake();
        tapThread.join();
        {
            std::lock_guard lock(presentationMutex);
            releaseTapCpuTexturesLocked();
        }
        /* A frame still on the GPU releases its texture into the cache and
         * its buffer into the pool from its completion handler, so neither
         * may go while one is in flight. A GPU that does not finish in five
         * seconds keeps them: leaking a cache is better than a handler that
         * releases into a freed one. */
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (tapInFlight.load(std::memory_order_acquire) > 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (tapInFlight.load(std::memory_order_acquire) > 0)
            return;
        if (tapPool != nullptr) {
            CVPixelBufferPoolRelease(tapPool);
            tapPool = nullptr;
        }
        if (tapTextureCache != nullptr) {
            CFRelease(tapTextureCache);
            tapTextureCache = nullptr;
        }
    }

    void markTapDirty() noexcept
    {
        auto& registry = FrameTapRegistry::instance();
        if (!registry.armed())
            return;
        tapDirty.store(true, std::memory_order_release);
        registry.wake();
    }

    void tapLoop() noexcept
    {
        (void)::pthread_setname_np("uml-frame-tap");
        using clock = std::chrono::steady_clock;
        auto& registry = FrameTapRegistry::instance();
        auto lastFrame = clock::time_point {};
        while (running.load(std::memory_order_acquire)) {
            /* The mirror is off: its textures of the CPU image go, whichever
             * wait the loop was in when the sink was taken away. */
            if (!registry.armed()) {
                std::lock_guard lock(presentationMutex);
                releaseTapCpuTexturesLocked();
            }
            registry.waitArmed([this] {
                return !running.load(std::memory_order_relaxed);
            });
            if (!running.load(std::memory_order_acquire))
                break;
            /* A new guest frame, or a second without one: a static display
             * is sent again so that its consumer sees a live stream. */
            registry.wait(std::chrono::milliseconds(1000), [this, &registry] {
                return tapDirty.load(std::memory_order_relaxed) ||
                    !running.load(std::memory_order_relaxed) ||
                    !registry.armed();
            });
            if (!running.load(std::memory_order_acquire))
                break;
            const auto armed = registry.snapshot();
            if (!armed)
                continue;
            const auto interval = std::chrono::milliseconds(
                1000 / armed->options.framesPerSecond);
            const auto elapsed = clock::now() - lastFrame;
            if (elapsed < interval)
                std::this_thread::sleep_for(interval - elapsed);
            tapDirty.store(false, std::memory_order_release);
            renderTapFrame(*armed);
            lastFrame = clock::now();
        }
    }

    [[nodiscard]] bool prepareTapSurfaces(
        std::uint32_t width, std::uint32_t height) noexcept
    {
        if (tapTextureCache == nullptr &&
            CVMetalTextureCacheCreate(
                kCFAllocatorDefault, nil, device, nil, &tapTextureCache) !=
                kCVReturnSuccess) {
            tapTextureCache = nullptr;
            return false;
        }
        if (tapPool != nullptr && tapPoolWidth == width &&
            tapPoolHeight == height) {
            return true;
        }
        if (tapPool != nullptr) {
            CVPixelBufferPoolRelease(tapPool);
            tapPool = nullptr;
        }
        NSDictionary* poolAttributes = @{
            (__bridge NSString*)kCVPixelBufferPoolMinimumBufferCountKey: @3,
        };
        NSDictionary* bufferAttributes = @{
            (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey:
                @(kCVPixelFormatType_32BGRA),
            (__bridge NSString*)kCVPixelBufferWidthKey: @(width),
            (__bridge NSString*)kCVPixelBufferHeightKey: @(height),
            (__bridge NSString*)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (__bridge NSString*)kCVPixelBufferMetalCompatibilityKey: @YES,
        };
        if (CVPixelBufferPoolCreate(
                kCFAllocatorDefault,
                (__bridge CFDictionaryRef)poolAttributes,
                (__bridge CFDictionaryRef)bufferAttributes,
                &tapPool) != kCVReturnSuccess) {
            tapPool = nullptr;
            return false;
        }
        tapPoolWidth = width;
        tapPoolHeight = height;
        return true;
    }

    /* The mirror's buffers carry no colour attachments, as they never did,
     * except a Display P3 frame's: the Display P3 colour space, the P3
     * primaries and the sRGB transfer, together, which a consumer reads to
     * convert the frame for its own screen. The pool hands a buffer out again
     * with no attachments, so a frame of any other colour needs no write.
     * Runs on the mirror's thread. */
    void tagTapBuffer(CVPixelBufferRef buffer, FrameColour colour) noexcept
    {
        if (colour != FrameColour::displayP3 || displayP3Space() == nullptr)
            return;
        CVBufferSetAttachment(
            buffer, kCVImageBufferCGColorSpaceKey, displayP3Space(),
            kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(
            buffer, kCVImageBufferColorPrimariesKey,
            kCVImageBufferColorPrimaries_P3_D65,
            kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(
            buffer, kCVImageBufferTransferFunctionKey,
            kCVImageBufferTransferFunction_sRGB,
            kCVAttachmentMode_ShouldPropagate);
        colourTapWrites.fetch_add(1, std::memory_order_relaxed);
    }

    /* One of the two textures a mirror frame of the CPU framebuffer samples
     * (tapCpuTexture): busy from the frame's upload until the GPU has
     * finished it, so no other upload (another frame of the mirror) can
     * change the pixels a frame was tagged for. At most two frames are in
     * flight, so one is free. Freed when the frame is given up, or by the
     * completion that took it over (handOver). */
    struct TapSlot final {
        explicit TapSlot(MetalPresentationState& owner) noexcept
            : state(owner)
        {
        }
        ~TapSlot()
        {
            if (index >= 0) {
                state.tapCpuBusy[static_cast<std::size_t>(index)].store(
                    false, std::memory_order_release);
            }
        }
        TapSlot(const TapSlot&) = delete;
        TapSlot& operator=(const TapSlot&) = delete;

        [[nodiscard]] bool reserve() noexcept
        {
            for (std::size_t candidate = 0; candidate < state.tapCpuBusy.size();
                 ++candidate) {
                if (!state.tapCpuBusy[candidate].load(
                        std::memory_order_acquire)) {
                    state.tapCpuBusy[candidate].store(
                        true, std::memory_order_relaxed);
                    index = static_cast<int>(candidate);
                    return true;
                }
            }
            return false;
        }

        /* The slot is the GPU's now; the completion frees it. */
        [[nodiscard]] int handOver() noexcept
        {
            const int taken = index;
            index = -1;
            return taken;
        }

        MetalPresentationState& state;
        int index {-1};
    };

    void renderTapFrame(const FrameTapRegistry::Armed& armed) noexcept
    {
        /* The GPU finishes a copy long before the next is due; a backlog
         * means it is busy, and the mirror yields. */
        if (tapInFlight.load(std::memory_order_acquire) >= 2)
            return;
        @autoreleasepool {
            try {
                std::optional<ScanoutSampling> sampling;
                id<MTLTexture> source;
                DisplaySize content {};
                DisplayRotation rotation = DisplayRotation::upright;
                FrameColour colour = FrameColour::srgb;
                /* The slot of the framebuffer's pixels for this frame, kept
                 * until the GPU is done with them. */
                TapSlot slot {*this};
                {
                    std::lock_guard lock(presentationMutex);
                    rotation = displayRotation;
                    if (latestIsCpu) {
                        sampling = framebufferSampling(
                            contentWidth, contentHeight);
                        if (!slot.reserve())
                            return;
                        source = uploadFramebufferLocked(
                            tapCpuTexture[slot.index]);
                        colour = latestCpuColour;
                    } else {
                        sampling = latestSampling;
                        source = latestTexture;
                        colour = frameColour(latestScanout.description);
                    }
                    /* The display as the window shows it, turned the way
                     * the user turned it. */
                    content = presentedDisplaySize(
                        sampling ?
                            sampling->content :
                            DisplaySize {contentWidth, contentHeight},
                        rotation);
                }
                if (content.width == 0 || content.height == 0)
                    return;
                /* Even dimensions: a video consumer rejects odd ones. */
                const std::uint32_t width = std::max<std::uint32_t>(
                    2U,
                    std::min(armed.options.maximumWidth, content.width) &
                        ~1U);
                const std::uint32_t height = std::max<std::uint32_t>(
                    2U,
                    static_cast<std::uint32_t>(std::llround(
                        static_cast<double>(width) * content.height /
                        content.width)) & ~1U);
                if (!prepareTapSurfaces(width, height))
                    return;
                CVPixelBufferRef pixelBuffer = nullptr;
                if (CVPixelBufferPoolCreatePixelBuffer(
                        kCFAllocatorDefault, tapPool, &pixelBuffer) !=
                        kCVReturnSuccess) {
                    return;
                }
                tagTapBuffer(pixelBuffer, colour);
                CVMetalTextureRef cvTexture = nullptr;
                if (CVMetalTextureCacheCreateTextureFromImage(
                        kCFAllocatorDefault,
                        tapTextureCache,
                        pixelBuffer,
                        nil,
                        MTLPixelFormatBGRA8Unorm,
                        width,
                        height,
                        0,
                        &cvTexture) != kCVReturnSuccess) {
                    CVPixelBufferRelease(pixelBuffer);
                    return;
                }
                id<MTLTexture> target = CVMetalTextureGetTexture(cvTexture);
                id<MTLCommandBuffer> buffer = [commandQueue commandBuffer];
                MTLRenderPassDescriptor* pass =
                    [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = target;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor =
                    MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                id<MTLRenderCommandEncoder> encoder = buffer == nil ? nil :
                    [buffer renderCommandEncoderWithDescriptor:pass];
                if (encoder == nil) {
                    CVPixelBufferRelease(pixelBuffer);
                    CFRelease(cvTexture);
                    return;
                }
                if (source != nil && sampling && scanoutPassBinds(source)) {
                    encodeScanoutPass(
                        encoder,
                        pipelines.forTexture(source),
                        source,
                        *sampling,
                        rotation,
                        MTLViewport {
                            .originX = 0.0,
                            .originY = 0.0,
                            .width = static_cast<double>(width),
                            .height = static_cast<double>(height),
                            .znear = 0.0,
                            .zfar = 1.0,
                        });
                }
                [encoder endEncoding];
                tapInFlight.fetch_add(1, std::memory_order_acq_rel);
                const auto generation = armed.generation;
                auto state = shared_from_this();
                const int heldSlot = slot.handOver();
                [buffer addCompletedHandler:^(id<MTLCommandBuffer> finished) {
                    if (finished.status == MTLCommandBufferStatusCompleted) {
                        (void)FrameTapRegistry::instance().deliver(
                            generation, pixelBuffer);
                    }
                    CVPixelBufferRelease(pixelBuffer);
                    CFRelease(cvTexture);
                    if (heldSlot >= 0) {
                        state->tapCpuBusy[static_cast<std::size_t>(heldSlot)]
                            .store(false, std::memory_order_release);
                    }
                    state->tapInFlight.fetch_sub(
                        1, std::memory_order_acq_rel);
                }];
                [buffer commit];
                if (++tapFrames % 64 == 0)
                    CVMetalTextureCacheFlush(tapTextureCache, 0);
            } catch (...) {
            }
        }
    }

    /* The one-shot capture (metal_presentation.hpp). It reads what the
     * presentation holds and shows, and touches none of it: the CPU frame is
     * copied under the same locks the draw takes, and the render target and
     * the texture of a CPU frame are its own. */

    /* The readback of a scanout capture, in a heap box made when the capture
     * began (see releaseReadback). */
    using ReadbackBox = std::unique_ptr<std::shared_ptr<MetalReadback>>;

    [[nodiscard]] std::optional<PresentedGeometry> presentedGeometry(
        DisplaySize drawable) const noexcept
    {
        std::lock_guard lock(presentationMutex);
        const auto sampling = latestIsCpu ?
            framebufferSampling(contentWidth, contentHeight) :
            std::optional<ScanoutSampling> {latestSampling};
        if (!sampling)
            return std::nullopt;
        return presentedGeometryFor(*sampling, displayRotation, drawable);
    }

    void captureFrame(
        CaptureGeometry geometry,
        DisplaySize drawable,
        CaptureAdmission admit,
        FrameCaptureCompletion done) noexcept
    {
        std::uint32_t serial = 0;
        CaptureStatus refused = CaptureStatus::captured;
        {
            std::lock_guard lock(captureMutex);
            if (!running.load(std::memory_order_acquire)) {
                refused = CaptureStatus::failed;
            } else if (captureDone) {
                refused = CaptureStatus::busy;
            } else {
                serial = ++captureSerial;
                captureDone = std::move(done);
            }
        }
        if (refused != CaptureStatus::captured) {
            done(refused, {});
            return;
        }
        armCaptureDeadline(serial);
        /* Everything the capture reads, copies or waits for happens on the
         * capture's own thread: this call only books the capture, whoever
         * makes it. */
        try {
            auto state = shared_from_this();
            dispatch_async(captureWork, ^{
                try {
                    state->startCapture(serial, geometry, drawable, admit);
                } catch (...) {
                    state->finishCapture(serial, CaptureStatus::failed, {});
                }
            });
        } catch (...) {
            finishCapture(serial, CaptureStatus::failed, {});
        }
    }

    /* One capture, to its file: the capture of the frame, then its encoding
     * on a host queue, with `done` given the PNG. A capture is busy until its
     * file is written, so a second is refused without a frame being read, a
     * pass built or memory taken. */
    void captureFile(CaptureGeometry geometry, DisplaySize drawable, CaptureAdmission admit,
        CaptureCompletion done) noexcept {
        const CaptureStatus claimed = captureFiles.claim(done);
        if (claimed != CaptureStatus::captured) {
            completeCaptureLater(claimed, {}, geometry, std::move(done));
            return;
        }
        /* The frame's encoding is the one its description named when the
         * presentation took the frame (frame_colour.hpp); a capture that made
         * no frame states the sRGB default. */
        captureFrame(geometry, drawable, std::move(admit),
            [geometry, done = std::move(done)](CaptureStatus status, CaptureFrame frame) mutable {
                const CaptureEncoding encoding = frame.encoding;
                if (status == CaptureStatus::captured) {
                    encodeCaptureLater(std::move(frame), encoding, geometry, std::move(done));
                } else {
                    completeCaptureLater(status, encoding, geometry, std::move(done));
                }
            });
    }

    /* Whether `serial` is still the capture that waits for a result, on a
     * display that has not been shut down. A capture that finds this false
     * begins nothing more: no allocation, no encoding, no commit. */
    [[nodiscard]] bool captureCurrent(std::uint32_t serial) noexcept
    {
        std::lock_guard lock(captureMutex);
        return serial == captureSerial && captureDone != nullptr &&
            running.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool onCaptureQueue() const noexcept
    {
        return dispatch_get_specific(&captureQueueTag) == this;
    }

    /* The permission to begin GPU work (CaptureAdmission): true with the
     * token in `permission` when it is given or none is asked for. */
    [[nodiscard]] static bool admitted(
        const CaptureAdmission& admit, std::shared_ptr<void>& permission) noexcept
    {
        if (!admit)
            return true;
        try {
            permission = admit();
        } catch (...) {
            permission = nullptr;
        }
        return permission != nullptr;
    }

    /* Completes the capture of `serial` once; a later call, or the call of a
     * capture that has been replaced, does nothing. Runs the completion
     * without a lock, so it may start the next capture. */
    void finishCapture(
        std::uint32_t serial, CaptureStatus status, CaptureFrame frame) noexcept
    {
        FrameCaptureCompletion done;
        ReadbackBox readback;
        {
            std::lock_guard lock(captureMutex);
            if (serial != captureSerial || !captureDone)
                return;
            done = std::move(captureDone);
            captureDone = nullptr;
            readback = std::move(captureReadback);
            /* The encoding of the frame this capture read, decided with it
             * under the presentation's lock (startCapture). */
            if (status == CaptureStatus::captured)
                frame.encoding = captureEncoding;
        }
        try {
            done(status, std::move(frame));
        } catch (...) {
        }
        releaseReadback(std::move(readback));
    }

    /* Lets go of a capture's readback, and with it the buffer and the draw
     * target it holds, on a host queue: a readback waits for its own callback
     * to return when it goes, which this thread may be inside of. The box was
     * made when the capture began, so that nothing here can fail and leave
     * the readback to be destroyed on this thread. */
    static void releaseReadback(ReadbackBox readback) noexcept
    {
        if (!readback)
            return;
        dispatch_async_f(
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), readback.release(),
            [](void* context) {
                delete static_cast<std::shared_ptr<MetalReadback>*>(context);
            });
    }

    void armCaptureDeadline(std::uint32_t serial) noexcept
    {
        std::weak_ptr<MetalPresentationState> weak = weak_from_this();
        dispatch_after(
            dispatch_time(
                DISPATCH_TIME_NOW, captureDeadlineSeconds * NSEC_PER_SEC),
            dispatch_get_global_queue(QOS_CLASS_UTILITY, 0),
            ^{
                if (auto state = weak.lock())
                    state->finishCapture(serial, CaptureStatus::failed, {});
            });
    }

    void startCapture(
        std::uint32_t serial,
        CaptureGeometry geometry,
        DisplaySize drawable,
        const CaptureAdmission& admit)
    {
        if (!captureCurrent(serial))
            return;
        @autoreleasepool {
            CaptureStatus refused = CaptureStatus::captured;
            id<MTLTexture> texture;
            std::optional<ScanoutSampling> sampling;
            MetalScanout scanout;
            DisplayRotation rotation = DisplayRotation::upright;
            bool cpu = false;
            CaptureFrame cpuFrame;
            FrameColour colour = FrameColour::srgb;
            {
                std::lock_guard lock(presentationMutex);
                rotation = displayRotation;
                cpu = latestIsCpu;
                colour = cpu ? latestCpuColour :
                               frameColour(latestScanout.description);
                if (cpu) {
                    sampling = framebufferSampling(contentWidth, contentHeight);
                    std::lock_guard framebufferLock(framebuffer);
                    const auto pixels = framebuffer.pixels();
                    if (!sampling) {
                        refused = CaptureStatus::noFrame;
                    } else if (!framebuffer.hasStorage()) {
                        /* Cleared: the picture on the glass is black, and
                         * there are no pixels to read. */
                        if (geometry == CaptureGeometry::scanout)
                            refused = CaptureStatus::noFrame;
                    } else if (
                        pixels.size() < framebuffer.rowBytes() *
                            static_cast<std::size_t>(framebuffer.height())) {
                        refused = CaptureStatus::noFrame;
                    } else {
                        cpuFrame.pixels.assign(pixels.begin(), pixels.end());
                        cpuFrame.rowBytes = framebuffer.rowBytes();
                        cpuFrame.width = framebuffer.width();
                        cpuFrame.height = framebuffer.height();
                        cpuFrame.format =
                            framebuffer.depth() == FrameDepth::ten ?
                            static_cast<protocol::GpuFormat>(
                                protocol::gpuFormatUmlR10G10B10A2) :
                            protocol::GpuFormat::b8g8r8a8Unorm;
                    }
                } else {
                    texture = latestTexture;
                    sampling = latestSampling;
                    scanout = latestScanout;
                    if (texture == nil)
                        refused = CaptureStatus::noFrame;
                }
            }
            /* The file says what the frame's codes mean, from the description
             * that came with the frame; a frame it cannot say anything true
             * about is refused by name, before any GPU work. A scanout
             * capture keeps the frame's ten bits when the glass shows them (a
             * CPU frame's depth is its own; a texture's is shown only when
             * the guest declared a 10-bit scanout, MetalScanout::tenBitAllowed)
             * and rounds a frame the glass shows at 8 bits once, as it always
             * did. A presented picture is drawn at 8 bits, which is one
             * rounding of a frame of ten. */
            auto encoding = captureEncodingOf(colour);
            if (refused == CaptureStatus::captured && !encoding)
                refused = CaptureStatus::unsupportedEncoding;
            if (encoding && geometry == CaptureGeometry::scanout &&
                (cpu ? frameDepthOf(cpuFrame.format) == FrameDepth::ten
                     : texture != nil && scanout.tenBitAllowed &&
                            isTenBitPixelFormat(texture.pixelFormat))) {
                encoding->bitDepth = 10;
            }
            if (refused != CaptureStatus::captured) {
                finishCapture(serial, refused, {});
                return;
            }
            {
                std::lock_guard lock(captureMutex);
                if (serial != captureSerial)
                    return;
                captureEncoding = *encoding;
            }
            if (geometry == CaptureGeometry::scanout && cpu) {
                finishCapture(
                    serial, CaptureStatus::captured, std::move(cpuFrame));
                return;
            }
            /* From here on the capture begins GPU work, which a held GPU
             * does not allow: the permission is kept until the work is
             * committed. */
            std::shared_ptr<void> permission;
            if (!admitted(admit, permission)) {
                finishCapture(serial, CaptureStatus::gpuHeld, {});
                return;
            }
            if (geometry == CaptureGeometry::scanout) {
                readScanout(serial, scanout, texture);
                return;
            }
            capturePresented(
                serial, drawable, rotation, *sampling, texture, std::move(cpuFrame), cpu);
        }
    }

    /* The scanout's whole view at its own size, upright, by the readback the
     * VNC display uses: a copy where the texture allows one, a draw into a
     * target that keeps the source's encoding where it does not. The
     * readback is this capture's own and goes with it, so the buffer and the
     * draw target it holds are released when the capture ends. */
    void readScanout(
        std::uint32_t serial, MetalScanout scanout, id<MTLTexture> texture)
    {
        scanout.damageX = scanout.sourceX;
        scanout.damageY = scanout.sourceY;
        scanout.damageWidth = scanout.width;
        scanout.damageHeight = scanout.height;
        /* The scanout names the texture by pointer; `texture` keeps it alive
         * until the readback holds it. */
        scanout.texture = (__bridge void*)texture;
        std::weak_ptr<MetalPresentationState> weak = weak_from_this();
        auto readback = std::make_shared<MetalReadback>(
            [weak](const MetalReadbackFrame& frame) noexcept {
                auto state = weak.lock();
                return state && state->scanoutRead(frame);
            },
            MetalReadback::Options {
                .name = "Capture",
                .announce = false,
                .failed =
                    [weak](std::uint32_t generation) {
                        if (auto state = weak.lock()) {
                            state->finishCapture(
                                generation, CaptureStatus::failed, {});
                        }
                    }});
        auto box = std::make_unique<std::shared_ptr<MetalReadback>>(readback);
        {
            std::lock_guard lock(captureMutex);
            if (serial != captureSerial || !captureDone ||
                !running.load(std::memory_order_acquire)) {
                return;
            }
            captureReadback = std::move(box);
        }
#if UML_GPU_VNC_STARTUP_TESTING
        testing::captureStep(testing::CaptureStep::beginning);
#endif
        /* Not under captureMutex: the readback may publish before it
         * returns. A shutdown that has taken the box in the meantime has shut
         * the readback down, and it refuses the request. */
        const auto outcome = readback->present(
            scanout,
            ReadbackTarget {
                .placement = {.width = scanout.width, .height = scanout.height},
                .epoch = serial},
            serial);
        if (!presentAccepted(outcome)) {
            finishCapture(serial, CaptureStatus::failed, {});
            return;
        }
        /* The permission ends with this call: see capturePresented(). */
        readback->awaitScheduled(captureScheduleLimit);
    }

    /* The readback's frame, on a GPU completion thread: its pixels are the
     * readback's buffer, borrowed for this call. */
    [[nodiscard]] bool scanoutRead(const MetalReadbackFrame& frame) noexcept
    {
        CaptureFrame owned;
        try {
            owned.pixels.assign(frame.pixels.begin(), frame.pixels.end());
        } catch (...) {
            finishCapture(frame.generation, CaptureStatus::failed, {});
            return false;
        }
        owned.rowBytes = frame.rowBytes;
        owned.width = frame.width;
        owned.height = frame.height;
        owned.format = frame.format;
        finishCapture(
            frame.generation,
            frame.complete ? CaptureStatus::captured : CaptureStatus::failed,
            std::move(owned));
        return true;
    }

    /* The frame as draw() puts it into a drawable: the same pass, rotation
     * and viewport, into a shared BGRA8 target of the drawable's size cleared
     * to the view's black. */
    void capturePresented(std::uint32_t serial, DisplaySize drawable, DisplayRotation rotation,
        const ScanoutSampling& sampling, id<MTLTexture> texture, CaptureFrame cpuFrame, bool cpu) {
#if UML_GPU_VNC_STARTUP_TESTING
        testing::captureStep(testing::CaptureStep::beginning);
#endif
        /* A display that was shut down while this waited for its turn on the
         * capture's queue allocates and commits nothing. */
        if (!captureCurrent(serial))
            return;
        if (drawable.width == 0 || drawable.height == 0 ||
            drawable.width > maximumCaptureDimension ||
            drawable.height > maximumCaptureDimension) {
            finishCapture(serial, CaptureStatus::notOnScreen, {});
            return;
        }
        const auto placed = presentedGeometryFor(sampling, rotation, drawable);
        if (!placed) {
            finishCapture(serial, CaptureStatus::notOnScreen, {});
            return;
        }
        /* A cleared CPU display has no pixels: its picture is the clear. */
        const bool blank = cpu && cpuFrame.pixels.empty();
        id<MTLTexture> source = texture;
        if (cpu && !blank) {
            source = makeFallbackTexture(
                cpuFrame.width, cpuFrame.height,
                frameDepthOf(cpuFrame.format));
            if (source != nil) {
                [source
                    replaceRegion:MTLRegionMake2D(
                        0, 0, cpuFrame.width, cpuFrame.height)
                    mipmapLevel:0
                    withBytes:cpuFrame.pixels.data()
                    bytesPerRow:cpuFrame.rowBytes];
            }
            /* The texture holds the frame now: the copy is not kept next to
             * the target and the file. */
            std::vector<std::uint8_t>().swap(cpuFrame.pixels);
        }
        if (!blank && (source == nil || !scanoutPassBinds(source))) {
            finishCapture(serial, CaptureStatus::failed, {});
            return;
        }
        MTLTextureDescriptor* descriptor =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:drawable.width
                                                              height:drawable.height
                                                           mipmapped:NO];
        descriptor.storageMode = MTLStorageModeShared;
        descriptor.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:descriptor];
        id<MTLCommandBuffer> buffer =
            target == nil ? nil : [captureCommandQueue commandBuffer];
        MTLRenderPassDescriptor* pass =
            [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor =
            MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
        id<MTLRenderCommandEncoder> encoder = buffer == nil ? nil :
            [buffer renderCommandEncoderWithDescriptor:pass];
        if (encoder == nil) {
            finishCapture(serial, CaptureStatus::failed, {});
            return;
        }
        if (!blank) {
            encodeScanoutPass(encoder, pipelines.forTexture(source), source, sampling, rotation,
                MTLViewport{
                    .originX = placed->viewport.x,
                    .originY = placed->viewport.y,
                    .width = placed->viewport.width,
                    .height = placed->viewport.height,
                    .znear = 0.0,
                    .zfar = 1.0,
                });
        }
        [encoder endEncoding];
        auto state = shared_from_this();
        [buffer addCompletedHandler:^(id<MTLCommandBuffer> finished) {
            /* Whatever the handler does after this, the GPU is done with the
             * capture's buffer. */
            const struct Landed {
                std::atomic_int& count;
                explicit Landed(std::atomic_int& inFlight) : count(inFlight)
                {
                    insidePictureHandler() = true;
                }
                ~Landed()
                {
                    insidePictureHandler() = false;
                    count.fetch_sub(1, std::memory_order_acq_rel);
                }
            } landed {state->capturePicturesInFlight};
#if UML_GPU_VNC_STARTUP_TESTING
            testing::captureStep(testing::CaptureStep::completed);
#endif
            if (finished.status != MTLCommandBufferStatusCompleted) {
                state->finishCapture(serial, CaptureStatus::failed, {});
                return;
            }
            /* The display may have stopped, or the capture ended, while the
             * GPU worked: there is nothing left to copy the picture for. */
            if (!state->captureCurrent(serial))
                return;
            /* This runs on a thread the GPU's other completions share: the
             * copy of the picture is the capture's own thread's. */
            dispatch_async(state->captureWork, ^{
                if (!state->captureCurrent(serial))
                    return;
#if UML_GPU_VNC_STARTUP_TESTING
                testing::captureStep(testing::CaptureStep::copying);
#endif
                CaptureFrame frame;
                try {
                    frame.rowBytes = static_cast<std::size_t>(target.width) *
                        protocol::gpuBytesPerPixel;
                    frame.width = static_cast<std::uint32_t>(target.width);
                    frame.height = static_cast<std::uint32_t>(target.height);
                    frame.format = protocol::GpuFormat::b8g8r8a8Unorm;
                    frame.pixels.resize(frame.rowBytes * frame.height);
                    [target getBytes:frame.pixels.data()
                         bytesPerRow:frame.rowBytes
                          fromRegion:MTLRegionMake2D(
                              0, 0, frame.width, frame.height)
                         mipmapLevel:0];
                } catch (...) {
                    state->finishCapture(serial, CaptureStatus::failed, {});
                    return;
                }
                state->finishCapture(
                    serial, CaptureStatus::captured, std::move(frame));
            });
        }];
        if (!captureCurrent(serial))
            return;
#if UML_GPU_VNC_STARTUP_TESTING
        testing::captureStep(testing::CaptureStep::committing);
#endif
        capturePicturesInFlight.fetch_add(1, std::memory_order_acq_rel);
        [buffer commit];
        /* The permission ends with this call, and what iOS takes from an app
         * that leaves the screen is the work it has scheduled: until then the
         * GPU work is still the capture's. The wait is on the capture's own
         * queue, which nothing else runs on. */
        awaitScheduled(buffer, captureScheduleLimit);
#if UML_GPU_VNC_STARTUP_TESTING
        if (buffer.status >= MTLCommandBufferStatusScheduled)
            testing::captureStep(testing::CaptureStep::scheduled);
#endif
    }

    /* Waits until the mirror's frames are off the GPU, within `limit`;
     * whether they are. */
    [[nodiscard]] bool settleTap(std::chrono::milliseconds limit) noexcept
    {
        return pollUntilZero(tapInFlight, limit);
    }

    /* Waits until the capture's GPU work is done, within `limit`: the work
     * the capture's queue holds is let run first (a block that is about to
     * commit has committed), then the readback of a scanout capture and the
     * command buffer of a picture are waited for. Whether all are done. */
    [[nodiscard]] bool settleCapture(std::chrono::milliseconds limit) noexcept
    {
        const auto end = std::chrono::steady_clock::now() + limit;
        const auto left = [&] {
            return std::max(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    end - std::chrono::steady_clock::now()),
                std::chrono::milliseconds::zero());
        };
        bool settled = true;
        if (!onCaptureQueue()) {
            const dispatch_semaphore_t reached = dispatch_semaphore_create(0);
            dispatch_async(captureWork, ^{
                dispatch_semaphore_signal(reached);
            });
            settled = dispatch_semaphore_wait(
                reached,
                dispatch_time(
                    DISPATCH_TIME_NOW,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        left()).count())) == 0;
        }
        std::shared_ptr<MetalReadback> readback;
        {
            std::lock_guard lock(captureMutex);
            if (captureReadback)
                readback = *captureReadback;
        }
        if (readback && !readback->settle(left()))
            settled = false;
        return pollUntilZero(capturePicturesInFlight, left()) && settled;
    }

    [[nodiscard]] static bool pollUntilZero(
        const std::atomic_int& count, std::chrono::milliseconds limit) noexcept
    {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (count.load(std::memory_order_acquire) > 0 &&
               std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return count.load(std::memory_order_acquire) <= 0;
    }

    /* True on a thread that runs a picture's completion handler, which a stop
     * it makes cannot wait for (shutdownCapture). */
    [[nodiscard]] static bool& insidePictureHandler() noexcept
    {
        static thread_local bool inside = false;
        return inside;
    }

    /* Ends the capture a shutdown finds in flight, and keeps every capture of
     * this display from allocating, encoding or committing anything once this
     * returns, unless the bound passed first:
     *  - the readback of a scanout capture is shut down, so a request that
     *    has not reached it yet is refused, and one in flight is waited for;
     *  - the capture is completed, so that the checks of what runs on the
     *    capture's queue (captureCurrent) find nothing to do;
     *  - the capture's queue is drained, which waits for the block that runs
     *    on it at the moment (a capture that had passed those checks), and
     *    makes every later block find the display stopped;
     *  - the picture that is on the GPU is waited for.
     * All of it ends by captureShutdownWait: a block that does not return
     * (a driver call that does not) or a picture the GPU never completes ends
     * the wait, with a line on stderr, and the work that runs on later finds
     * the capture over and does nothing.
     * The caller holds none of the locks the queue's blocks take
     * (captureMutex, presentationMutex and the framebuffer's lock in that
     * order, the readback's mutex, and the request gate's mutex while the
     * capture enters it), and no block waits for the caller's thread, the
     * main thread among them: the drawable's size is read before the capture
     * is booked. A shutdown made on the capture's own queue (a completion that
     * stops the display) does not drain it, and one made in a picture's
     * completion handler does not wait for that picture. */
    void shutdownCapture() noexcept
    {
        const auto end = std::chrono::steady_clock::now() + captureShutdownWait;
        const auto left = [&] {
            return std::max(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    end - std::chrono::steady_clock::now()),
                std::chrono::milliseconds::zero());
        };
        ReadbackBox readback;
        std::uint32_t serial = 0;
        {
            std::lock_guard lock(captureMutex);
            readback = std::move(captureReadback);
            serial = captureSerial;
        }
        if (readback)
            (*readback)->shutdown(left());
        finishCapture(serial, CaptureStatus::failed, {});
        /* The queue's marker needs the queue to run it: when the readback has
         * used the bound up, an idle queue is still given the grace to say so
         * (the stop ends at the bound and the grace, not at the bound). */
        const bool drained = onCaptureQueue() ||
            uml::platform::apple::wait_for_queue(
                captureWork, std::max(left(), captureShutdownGrace));
        const bool landed = insidePictureHandler() ||
            pollUntilZero(capturePicturesInFlight, left());
        if (!drained || !landed) {
            std::fprintf(
                stderr,
                "Native Metal display: a capture was still %s at shutdown\n",
                !drained ? "running" : "on the GPU");
        }
    }

    void drawableSizeChanged() noexcept
    {
        {
            std::lock_guard lock(presentationMutex);
            ++latestPresentationGeneration;
        }
        requestRedraw();
    }

    [[nodiscard]] DisplayRotation currentRotation() const noexcept
    {
        std::lock_guard lock(presentationMutex);
        return displayRotation;
    }

    [[nodiscard]] bool setRotation(DisplayRotation rotation) noexcept
    {
        {
            std::lock_guard lock(presentationMutex);
            if (displayRotation == rotation)
                return false;
            displayRotation = rotation;
            ++latestPresentationGeneration;
        }
        requestRedraw();
        return true;
    }

    [[nodiscard]] bool resize(
        std::uint32_t width,
        std::uint32_t height,
        bool shouldRequestRedraw) noexcept
    {
        @autoreleasepool {
            try {
                if (width == framebuffer.width() &&
                    height == framebuffer.height()) {
                    return false;
                }
                {
                    /* A CPU draw makes, verifies and uploads its fallback
                     * texture under this same lock, so framebuffer storage
                     * and the matching Metal allocation change as one
                     * snapshot. A new mode has neither until the CPU path
                     * writes to it. */
                    std::lock_guard lock(presentationMutex);
                    framebuffer.resize(width, height);
                    fallbackTexture = nil;
                    releaseTapCpuTexturesLocked();
                    contentWidth = width;
                    contentHeight = height;
                    latestTexture = nil;
                    latestIsCpu = true;
                    /* The new mode has no pixels and so no colour of its
                     * own: the description of the frame before is not its,
                     * and a reader of the blank frame sees sRGB. */
                    latestCpuColour = FrameColour::srgb;
                    ++latestContentGeneration;
                    ++latestPresentationGeneration;
                }
                if (shouldRequestRedraw)
                    requestRedraw();
                return true;
            } catch (...) {
                if (!resizeFailureReported.exchange(
                        true, std::memory_order_relaxed)) {
                    std::fputs("Native Metal display resize failed\n", stderr);
                }
                return false;
            }
        }
    }

    PresentOutcome present(const MetalScanout& scanout) noexcept
    {
        guestFrames.fetch_add(1, std::memory_order_relaxed);
        try {
            if (!running.load(std::memory_order_acquire) ||
                scanout.texture == nullptr) {
                return PresentOutcome::unsupported;
            }
            id<MTLTexture> texture = (__bridge id<MTLTexture>)scanout.texture;
            /* Every draw of the newest frame (the view's, the mirror's, a
             * presented capture's) takes its texture from here: for one the
             * pass cannot bind the device reads the scanout on the CPU
             * (a Venus Metal heap image has no pixels there: it shows
             * black). */
            if (!scanoutPassBinds(texture) || texture.device != device ||
                texture.width < scanout.sourceWidth ||
                texture.height < scanout.sourceHeight) {
                return PresentOutcome::unsupported;
            }
            /* The pass scales the scanout rectangle into the drawable at the
             * rectangle's own aspect, whatever size the framebuffer has. */
            const auto sampling = scanoutPassSampling(texture, scanout);
            if (!sampling) {
                return PresentOutcome::unsupported;
            }
            /* The first frame of ten bits builds the pass that draws into
             * its drawable here, on the guest's thread, and not in the draw
             * that has the user interface's. A run of 8-bit frames never
             * builds it. */
            if (scanout.tenBitAllowed &&
                isTenBitPixelFormat(texture.pixelFormat))
                (void)tenBitPipelines();
            bool superseded = false;
            {
                std::lock_guard lock(presentationMutex);
                superseded = latestContentGeneration >
                    presentedContentGeneration;
                latestTexture = texture;
                latestSampling = *sampling;
                latestScanout = scanout;
                latestIsCpu = false;
                /* A display-sized copy of pixels nothing shows any more,
                 * typically the console the guest drew before its GPU
                 * scanout. The framebuffer keeps them, and every CPU draw
                 * uploads all of it, so the next one makes a new texture. */
                fallbackTexture = nil;
                releaseTapCpuTexturesLocked();
                ++latestContentGeneration;
                ++latestPresentationGeneration;
            }
            if (superseded)
                droppedFrames.fetch_add(1, std::memory_order_relaxed);
            if (!directPathReported.exchange(true, std::memory_order_relaxed)) {
                std::fputs(
                    "Native display: direct Metal texture presentation\n",
                    stderr);
            }
            markTapDirty();
            /* An accepted scanout is one offered frame, counted before the
             * redraw that shows it can look. */
            offeredFrames.fetch_add(1, std::memory_order_release);
            requestRedraw();
            maybeReport();
            return superseded ? PresentOutcome::dropped
                              : PresentOutcome::presented;
        } catch (...) {
            return PresentOutcome::unsupported;
        }
    }

    void finishPresentation(
        std::uint64_t contentGeneration,
        std::uint64_t presentationGeneration) noexcept
    {
        bool pending = false;
        {
            std::lock_guard lock(presentationMutex);
            presentedContentGeneration = std::max(
                presentedContentGeneration, contentGeneration);
            presentedPresentationGeneration = std::max(
                presentedPresentationGeneration, presentationGeneration);
            flight.release();
            pending = latestPresentationGeneration >
                presentedPresentationGeneration;
        }
        if (pending)
            requestRedraw();
    }

    /* The texture showing the framebuffer, freshly uploaded, or nil when
     * there is nothing to upload. Called with presentationMutex held, which
     * keeps the framebuffer at contentWidth by contentHeight. */
    [[nodiscard]] id<MTLTexture> uploadFallbackLocked() noexcept
    {
        return uploadFramebufferLocked(fallbackTexture);
    }

    /* The same into a texture of the caller's own. The window's draw has
     * fallbackTexture, which one draw at a time reads; each frame of the
     * mirror has a slot (tapCpuTexture) that nothing else writes while the
     * GPU may still read it. */
    [[nodiscard]] id<MTLTexture> uploadFramebufferLocked(
        __strong id<MTLTexture>& texture) noexcept
    {
        std::lock_guard framebufferLock(framebuffer);
        if (!framebuffer.hasStorage()) {
            /* Cleared: the pass's clear is the whole picture. The texture
             * goes with the storage, and the first draw after the next
             * write makes another. */
            texture = nil;
            return nil;
        }
        const auto depth = framebuffer.depth();
        if (texture == nil ||
            texture.width != framebuffer.width() ||
            texture.height != framebuffer.height() ||
            isTenBitPixelFormat(texture.pixelFormat) !=
                (depth == FrameDepth::ten)) {
            /* Made here, under the same locks as the upload, so that the
             * framebuffer and its texture stay one snapshot. Creating it
             * costs far less than the upload this thread makes anyway. A
             * frame that changes depth makes another, as a size does. */
            texture = makeFallbackTexture(
                framebuffer.width(), framebuffer.height(), depth);
            if (texture == nil) {
                if (!fallbackFailureReported.exchange(
                        true, std::memory_order_relaxed)) {
                    std::fputs(
                        "Native Metal display could not allocate its CPU "
                        "fallback texture\n",
                        stderr);
                }
                return nil;
            }
        }
        [texture
            replaceRegion:MTLRegionMake2D(
                0, 0, framebuffer.width(), framebuffer.height())
            mipmapLevel:0
            withBytes:framebuffer.pixels().data()
            bytesPerRow:framebuffer.rowBytes()];
        return texture;
    }

    /* Display P3 as the system names it: the colour space a P3 frame's layer
     * is tagged with, made once. */
    [[nodiscard]] static CGColorSpaceRef displayP3Space() noexcept
    {
        static CGColorSpaceRef space =
            CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        return space;
    }

    /* The pass that draws into a drawable of ten bits (BGR10A2Unorm), made
     * once on demand: its library and pipelines are the memory and time an
     * 8-bit run never spends. Nothing when Metal cannot build it, which
     * leaves the glass at 8 bits. */
    [[nodiscard]] std::optional<ScanoutPipelines> tenBitPipelines() noexcept
    {
        std::lock_guard lock(tenPipelineMutex);
        if (!tenPipelinesFailed && !tenPipelines) {
            try {
                tenPipelines = makeScanoutPipelines(
                    device, MTLPixelFormatBGR10A2Unorm);
                tenBitPassBuilds.fetch_add(1, std::memory_order_relaxed);
            } catch (...) {
                tenPipelinesFailed = true;
                std::fputs(
                    "Native display: no 10-bit pass, frames stay 8-bit\n",
                    stderr);
            }
        }
        return tenPipelines;
    }

    /* The drawable's pixel format follows the depth of the frame it is
     * asked for: BGR10A2Unorm for a frame of ten bits, BGRA8Unorm for any
     * other, and for a blank frame (no pixels, no depth) what it is. It
     * is written before the drawable is acquired (a drawable keeps the
     * format the layer had at that moment), so a run of 8-bit frames never
     * writes it. The drawable takes ten bits once and keeps them until the
     * presentation stops: an 8-bit frame (`eightBitSource`, whose codes
     * BGR10A2Unorm holds exactly, each one back again by one rounding) is
     * drawn on it as it is, so a screen that scans out frames of ten bits
     * and of eight in turn, as a wide-colour run's does, never reallocates
     * the drawable pool for a change of depth. Only a ten-bit texture behind
     * an 8-bit scanout (not `eightBitSource`, not `ten`) turns it back,
     * which rounds it once on the store, as it always was. A layer that does
     * not take the format keeps its own: the pass is chosen by the
     * attachment's format (pipelineFor), so the frame is shown, at 8 bits.
     * Called by the one draw that holds the presentation. */
    void chooseDrawableFormat(
        MTKView* view, CAMetalLayer* layer, bool ten,
        bool eightBitSource) noexcept
    {
        const bool drawableIsTen = drawableTen.load(std::memory_order_acquire);
        if (ten == drawableIsTen || (ten && tenDrawableRefused) ||
            (eightBitSource && drawableIsTen))
            return;
        CAMetalLayer* target = layer;
        if (target == nil && view != nil &&
            [view.layer isKindOfClass:[CAMetalLayer class]]) {
            target = (CAMetalLayer*)view.layer;
        }
        if (target == nil)
            return;
        const MTLPixelFormat wanted =
            ten ? MTLPixelFormatBGR10A2Unorm : MTLPixelFormatBGRA8Unorm;
        std::lock_guard lock(layerMutex);
        /* As the colour tag: a presentation that has stopped no longer owns
         * the layer, and the stop reads what was written under this lock. */
        if (ten && !running.load(std::memory_order_acquire))
            return;
        if (ten && !tenBitPipelines())
            return;
        @try {
            if (view != nil)
                view.colorPixelFormat = wanted;
            else
                layer.pixelFormat = wanted;
        } @catch (NSException*) {
            tenDrawableRefused = true;
            return;
        }
        if (target.pixelFormat != wanted) {
            /* The view or layer did not take it. */
            if (ten)
                tenDrawableRefused = true;
            return;
        }
        drawableFormatWrites.fetch_add(1, std::memory_order_relaxed);
        drawableTen.store(ten, std::memory_order_release);
        formatLayer = target;
        formatView = view;
    }

    /* The pass for a drawable of the format the render pass really has,
     * which may differ from the one just asked for (a drawable held from
     * before the format was written). */
    [[nodiscard]] ScanoutPipelines pipelineSetFor(
        MTLPixelFormat attachment) noexcept
    {
        if (attachment == MTLPixelFormatBGR10A2Unorm) {
            if (const auto ten = tenBitPipelines())
                return *ten;
        }
        return pipelines;
    }

    /* The glass shows a frame in the colour space it was drawn in. A sRGB
     * frame, and one of any description that is neither sRGB nor Display P3,
     * is drawn into the layer as it always was, with the colour space the
     * layer came with (a view's layer is sRGB, as is any layer once its pixel
     * format is set); a Display P3 frame turns the layer's colour space to
     * Display P3 and the system converts it for the screen the window is on,
     * a P3 screen's own, or an sRGB screen's with the system's gamut mapping,
     * so the host adds no pass. The first frame of another colour gives the
     * layer back what it had.
     *
     * A drawable takes the layer's colour space when it is acquired, and a
     * later write to the layer leaves it as it was (the same on macOS and in
     * the Simulator: the drawable's surface carries the colour space of the
     * layer at `nextDrawable`/`currentDrawable`). So the tag is written
     * before the drawable is asked for, and a frame that changes the colour
     * is drawn into a drawable of its own colour with no synchronous present.
     * `nil` is a blank frame (the first after a resize), which has no colour
     * and leaves the layer as it is. Called by the one draw that holds the
     * presentation. A run that has shown no Display P3 frame writes nothing
     * and reads nothing from the layer. */
    void tagLayerColour(
        MTKView* view,
        CAMetalLayer* layer,
        std::optional<FrameColour> colour) noexcept
    {
        if (!colour)
            return;
        bool wide = *colour == FrameColour::displayP3;
        if (!wide && !layerTaggedWide.load(std::memory_order_acquire))
            return;
        CAMetalLayer* target = layer;
        if (target == nil && view != nil &&
            [view.layer isKindOfClass:[CAMetalLayer class]]) {
            target = (CAMetalLayer*)view.layer;
        }
        if (target == nil)
            return;
        std::lock_guard lock(layerMutex);
        /* A presentation that has stopped no longer owns the layer. This is
         * asked with the lock held, the lock under which the stop reads what
         * was tagged (restoreLayerColour): a draw that began before the stop
         * either tags first, and the stop gives the tag back, or finds the
         * presentation stopped and writes nothing. */
        if (wide && !running.load(std::memory_order_acquire))
            wide = false;
        if (!wide && !layerTaggedWide.load(std::memory_order_relaxed))
            return;
        CGColorSpaceRef current = target.colorspace;
        if (wide) {
            CGColorSpaceRef space = displayP3Space();
            if (space == nullptr)
                return;
            if (!layerTaggedWide.load(std::memory_order_relaxed) ||
                taggedLayer != target) {
                /* What this layer shows other frames in, to give back. */
                CGColorSpaceRelease(layerBaseSpace);
                layerBaseSpace = CGColorSpaceRetain(current);
                taggedLayer = target;
            }
            /* Compared with what the layer holds: the system may have set its
             * own, and nothing else is trusted to leave this one alone. */
            if (current == nullptr || !CFEqual(current, space)) {
                target.colorspace = space;
                colourLayerWrites.fetch_add(1, std::memory_order_relaxed);
            }
            layerTaggedWide.store(true, std::memory_order_release);
            return;
        }
        layerTaggedWide.store(false, std::memory_order_release);
        /* A layer this presentation never tagged is not its to write. */
        if (taggedLayer != target)
            return;
        giveBackLayerColourLocked(target, current);
    }

    /* With layerMutex held: the colour space the layer had before the first
     * Display P3 frame, unless it already has it. */
    void giveBackLayerColourLocked(
        CAMetalLayer* target, CGColorSpaceRef current) noexcept
    {
        const bool same = current == layerBaseSpace ||
            (current != nullptr && layerBaseSpace != nullptr &&
                CFEqual(current, layerBaseSpace));
        if (!same) {
            target.colorspace = layerBaseSpace;
            colourLayerWrites.fetch_add(1, std::memory_order_relaxed);
        }
    }

    /* The presentation stops: a layer it turned Display P3 goes back to what
     * it was, and one it turned to a drawable of ten bits goes back to
     * BGRA8Unorm, for whoever shows the next run in the same view. Runs
     * where the layer belongs (the main thread for a view), so a caller of
     * another thread books it there; the layer is a weak reference, and one
     * that is gone needs nothing. Nothing is written for a run that never
     * tagged or changed the format. */
    void restoreLayerColour() noexcept
    {
        {
            /* Under the lock of the draw that tags: one in progress finishes
             * first, so that its tag is seen here. */
            std::lock_guard lock(layerMutex);
            if (!layerTaggedWide.load(std::memory_order_relaxed) &&
                !drawableTen.load(std::memory_order_relaxed)) {
                return;
            }
        }
        auto state = shared_from_this();
        auto restore = ^{
            std::lock_guard lock(state->layerMutex);
            if (state->layerTaggedWide.exchange(
                    false, std::memory_order_acq_rel)) {
                CAMetalLayer* target = state->taggedLayer;
                if (target != nil) {
                    state->giveBackLayerColourLocked(
                        target, target.colorspace);
                }
            }
            if (state->drawableTen.exchange(
                    false, std::memory_order_acq_rel)) {
                MTKView* view = state->formatView;
                CAMetalLayer* target = state->formatLayer;
                @try {
                    if (view != nil)
                        view.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
                    else if (target != nil)
                        target.pixelFormat = MTLPixelFormatBGRA8Unorm;
                } @catch (NSException*) {
                }
                state->drawableFormatWrites.fetch_add(
                    1, std::memory_order_relaxed);
            }
        };
        if ([NSThread isMainThread])
            restore();
        else
            dispatch_async(dispatch_get_main_queue(), restore);
    }

    /* Draws the newest frame into the next drawable of a view, or, with no
     * view, of a layer that belongs to no window. It says when the frame is
     * owed and the view had no drawable or render pass to draw it into
     * (DrawResult::unavailable), the one case in which the frame is neither
     * shown nor retired and nothing else will ask for it again, how long the
     * request for the drawable took, and the frame it claimed. It asks for a
     * drawable once, and not at all when the waits of earlier draws of that
     * frame have used up its budget (`budget`). */
    DrawOutcome draw(
        MTKView* view,
        CAMetalLayer* layer,
        const DrawableBudget& budget = DrawableBudget::unlimited()) noexcept
    {
        @autoreleasepool {
            std::uint64_t contentGeneration = 0;
            std::uint64_t presentationGeneration = 0;
            std::optional<ScanoutSampling> activeSampling;
            DisplayRotation activeRotation = DisplayRotation::upright;
            bool useCpu = false;
            std::optional<FrameColour> activeColour;
            /* Whether a texture of 10-bit pixels is shown at ten bits
             * (MetalScanout::tenBitAllowed); a CPU frame's depth is its own. */
            bool tenBitAllowed = true;
            std::uint32_t cpuWidth = 0;
            std::uint32_t cpuHeight = 0;
            id<MTLTexture> sourceTexture;
            try {
                if (view == nil && layer == nil)
                    return DrawResult::done;
                {
                    std::lock_guard lock(presentationMutex);
                    /* A flight that is closed has no frame to start: the
                     * presentation is ending (shutdown()). */
                    if (!flight.available() ||
                        latestPresentationGeneration <=
                            presentedPresentationGeneration) {
                        return DrawResult::done;
                    }
                    contentGeneration = latestContentGeneration;
                    presentationGeneration = latestPresentationGeneration;
                    activeRotation = displayRotation;
                    useCpu = latestIsCpu;
                    if (!useCpu) {
                        activeColour = frameColour(latestScanout.description);
                        tenBitAllowed = latestScanout.tenBitAllowed;
                    }
                    cpuWidth = contentWidth;
                    cpuHeight = contentHeight;
                    activeSampling = useCpu ?
                        framebufferSampling(cpuWidth, cpuHeight) :
                        std::optional<ScanoutSampling> {latestSampling};
                    if (!activeSampling)
                        return DrawResult::done;
                    sourceTexture = useCpu ? nil : latestTexture;
                    if (!useCpu && sourceTexture == nil)
                        return DrawResult::done;
                    /* Acquiring a drawable can block until the display
                     * releases one, and this runs on the thread that owns the
                     * user interface. Claim the frame first so a redraw with
                     * nothing new to show never pays for it. If the waits of
                     * this frame's draws used up its budget, the frame stays
                     * owed and nothing asks the layer. */
                    if (!(budget.allowanceFor(presentationGeneration) > 0.0)) {
                        return DrawOutcome {
                            DrawResult::unavailable, 0.0,
                            presentationGeneration};
                    }
                    /* A CPU frame's pixels are taken with its colour, in the
                     * one section that holds both. A frame with no pixels (the
                     * first after a resize or a clear) shows the pass's clear
                     * alone, has no colour, and leaves the layer's tag as it
                     * is, so that it does not flip a wide display twice. */
                    if (useCpu) {
                        sourceTexture = uploadFallbackLocked();
                        if (sourceTexture != nil)
                            activeColour = latestCpuColour;
                    }
                    if (!flight.claim())
                        return DrawResult::done;
                }
                /* The drawable takes the layer's colour space and pixel
                 * format as it asks for them (tagLayerColour,
                 * chooseDrawableFormat). A blank frame has no depth, and the
                 * drawable stays as it is. */
                if (sourceTexture != nil) {
                    const bool tenBitSource =
                        isTenBitPixelFormat(sourceTexture.pixelFormat);
                    chooseDrawableFormat(
                        view, layer, tenBitAllowed && tenBitSource,
                        !tenBitSource);
                }
                tagLayerColour(view, layer, activeColour);
                /* One request, which is the only thing timed. The view's
                 * render pass is made from the drawable it holds, so it asks
                 * for no other. */
                const auto acquireStart = std::chrono::steady_clock::now();
                id<CAMetalDrawable> drawable = view != nil ?
                    view.currentDrawable : [layer nextDrawable];
                const double acquireSeconds = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - acquireStart).count();
                if (drawable == nil) {
                    /* Release the claim without retiring the generation: the
                     * frame was not shown, and the next guest frame asks for
                     * this one again. A caller that has no next frame to wait
                     * for draws it again itself (the result). */
                    std::lock_guard lock(presentationMutex);
                    flight.release();
                    return DrawOutcome {
                        DrawResult::unavailable, acquireSeconds, presentationGeneration};
                }
                /* A drawable in hand is drawn into, whatever the request
                 * cost: the view's pass, or one made from the drawable. */
                MTLClearColor clearColor = view != nil ?
                    view.clearColor : MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
                MTLRenderPassDescriptor* pass =
                    view != nil ? view.currentRenderPassDescriptor : nil;
                if (pass == nil) {
                    pass = [MTLRenderPassDescriptor renderPassDescriptor];
                    pass.colorAttachments[0].texture = drawable.texture;
                    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                }
                if (useCpu) {
                    bool current = false;
                    {
                        std::lock_guard presentationLock(presentationMutex);
                        /* A resize since the claim is shown by its own
                         * generation. */
                        current = contentWidth == cpuWidth &&
                            contentHeight == cpuHeight;
                    }
                    if (!current) {
                        finishPresentation(
                            contentGeneration, presentationGeneration);
                        return DrawResult::done;
                    }
                }
                /* A CPU frame with no pixels, the first after a resize or a
                 * clear, presents the pass's clear alone. It still retires
                 * its generation through the completed handler below. */
                const bool drawSource = sourceTexture != nil;
                MTLViewport viewport {};
                if (drawSource) {
                    const auto presented = presentedDisplaySize(
                        activeSampling->content, activeRotation);
                    const auto fitted = aspectFitRectangle(
                        static_cast<double>(drawable.texture.width),
                        static_cast<double>(drawable.texture.height),
                        static_cast<double>(presented.width),
                        static_cast<double>(presented.height));
                    if (fitted.width <= 0.0 || fitted.height <= 0.0) {
                        finishPresentation(
                            contentGeneration, presentationGeneration);
                        return DrawResult::done;
                    }
                    viewport = {
                        .originX = fitted.x,
                        .originY = fitted.y,
                        .width = fitted.width,
                        .height = fitted.height,
                        .znear = 0.0,
                        .zfar = 1.0,
                    };
                }
                id<MTLCommandBuffer> buffer = [commandQueue commandBuffer];
                if (buffer == nil) {
                    finishPresentation(
                        contentGeneration, presentationGeneration);
                    return DrawResult::done;
                }
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].clearColor = clearColor;
                id<MTLRenderCommandEncoder> encoder =
                    [buffer renderCommandEncoderWithDescriptor:pass];
                if (encoder == nil) {
                    finishPresentation(
                        contentGeneration, presentationGeneration);
                    return DrawResult::done;
                }
                if (drawSource) {
                    /* One pass, whatever the depth of the frame or of the
                     * drawable: the pass of the drawable's own format. */
                    encodeScanoutPass(
                        encoder,
                        pipelineSetFor(
                            pass.colorAttachments[0].texture.pixelFormat)
                            .forTexture(sourceTexture),
                        sourceTexture,
                        *activeSampling,
                        activeRotation,
                        viewport);
                    scanoutPasses.fetch_add(1, std::memory_order_relaxed);
                    if (tenBitAllowed &&
                        isTenBitPixelFormat(sourceTexture.pixelFormat)) {
                        tenBitFrames.fetch_add(
                            1, std::memory_order_relaxed);
                    }
                }
                [encoder endEncoding];
                [buffer presentDrawable:drawable];
                /* The device's Metal headers declare the drawable's presentation
                 * handler; the Simulator's do not. */
#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
                if (frameStatisticsInterval() > 0.0) {
                    auto shown = shared_from_this();
                    [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
                        shown->notePresented(presented.presentedTime);
                    }];
                }
#endif
                auto state = shared_from_this();
                [buffer addCompletedHandler:^(id<MTLCommandBuffer>) {
                    state->presentedFrames.fetch_add(
                        1, std::memory_order_relaxed);
                    state->finishPresentation(
                        contentGeneration, presentationGeneration);
                }];
                /* A stop that gave up on this frame (shutdown()'s bound) has
                 * been told there is none: nothing is committed after it. */
                if (!running.load(std::memory_order_acquire)) {
                    finishPresentation(
                        contentGeneration, presentationGeneration);
                    return DrawResult::done;
                }
                [buffer commit];
            } catch (...) {
                if (!renderFailureReported.exchange(
                        true, std::memory_order_relaxed)) {
                    std::fputs("Native Metal display failed\n", stderr);
                }
                if (presentationGeneration != 0) {
                    finishPresentation(
                        contentGeneration, presentationGeneration);
                }
            }
        }
        return DrawResult::done;
    }

#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
    /* The drawable's own presentation time says when iOS showed a frame, where
     * presentedFrames counts the end of the GPU work. The gaps between shown
     * frames fall in five bins: under 10 ms, 10-14, 14-20, 20-50, 50 or more.
     * Only a run that prints statistics keeps them. */
    void notePresented(CFTimeInterval shownAt) noexcept
    {
        if (!(shownAt > 0.0)) {
            onscreenMissed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        onscreenFrames.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(onscreenMutex);
        if (lastShownAt > 0.0) {
            const double gap = shownAt - lastShownAt;
            ++onscreenGaps[gap < 0.010 ? 0 : (gap < 0.014 ? 1 : (gap < 0.020 ? 2 : (gap < 0.050 ? 3 : 4)))];
        }
        lastShownAt = shownAt;
    }

    void reportOnscreen(double seconds) noexcept
    {
        std::array<std::uint64_t, 5> gaps;
        {
            std::lock_guard lock(onscreenMutex);
            gaps = onscreenGaps;
            onscreenGaps = {};
        }
        const auto shown = onscreenFrames.load(std::memory_order_relaxed);
        const auto missed = onscreenMissed.load(std::memory_order_relaxed);
        std::fprintf(
            stderr,
            "Native display onscreen: shown %.1f/s missed %llu/total "
            "shown-gap-ms <10 %llu 10-14 %llu 14-20 %llu 20-50 %llu >=50 %llu "
            "| totals shown %llu\n",
            static_cast<double>(shown - reportedOnscreen) / seconds,
            static_cast<unsigned long long>(missed),
            static_cast<unsigned long long>(gaps[0]),
            static_cast<unsigned long long>(gaps[1]),
            static_cast<unsigned long long>(gaps[2]),
            static_cast<unsigned long long>(gaps[3]),
            static_cast<unsigned long long>(gaps[4]),
            static_cast<unsigned long long>(shown));
        reportedOnscreen = shown;
    }

    std::atomic_uint64_t onscreenFrames {};
    std::atomic_uint64_t onscreenMissed {};
    std::mutex onscreenMutex;
    std::array<std::uint64_t, 5> onscreenGaps {};
    CFTimeInterval lastShownAt {};
    std::uint64_t reportedOnscreen {};
#endif

    DisplayStatistics snapshot() const noexcept
    {
        return DisplayStatistics {
            .guestFrames = guestFrames.load(std::memory_order_relaxed),
            .presentedFrames = presentedFrames.load(std::memory_order_relaxed),
            .droppedFrames = droppedFrames.load(std::memory_order_relaxed),
            .cpuFallbackFrames =
                cpuFallbackFrames.load(std::memory_order_relaxed),
            .offeredFrames = offeredFrames.load(std::memory_order_acquire),
            .colourLayerWrites =
                colourLayerWrites.load(std::memory_order_relaxed),
            .colourTapWrites = colourTapWrites.load(std::memory_order_relaxed),
            .tenBitFrames = tenBitFrames.load(std::memory_order_relaxed),
            .drawableFormatWrites =
                drawableFormatWrites.load(std::memory_order_relaxed),
            .scanoutPasses = scanoutPasses.load(std::memory_order_relaxed),
            .tenBitPassBuilds =
                tenBitPassBuilds.load(std::memory_order_relaxed),
        };
    }

    void reportFinal() const noexcept
    {
        if (frameStatisticsInterval() <= 0.0)
            return;
        const DisplayStatistics total = snapshot();
        std::fprintf(
            stderr,
            "Native display final: guest %llu presented %llu dropped %llu "
            "cpu-fallback %llu\n",
            static_cast<unsigned long long>(total.guestFrames),
            static_cast<unsigned long long>(total.presentedFrames),
            static_cast<unsigned long long>(total.droppedFrames),
            static_cast<unsigned long long>(total.cpuFallbackFrames));
        /* What showing Display P3 cost: nothing, for a run of sRGB frames. */
        std::fprintf(
            stderr,
            "Native display colour: layer-tags %llu tap-tags %llu\n",
            static_cast<unsigned long long>(total.colourLayerWrites),
            static_cast<unsigned long long>(total.colourTapWrites));
        /* What showing ten bits cost: nothing, for a run of 8-bit frames,
         * whose every frame is one pass. */
        std::fprintf(
            stderr,
            "Native display depth: ten-bit-frames %llu drawable-format-writes "
            "%llu scanout-passes %llu ten-bit-pass-builds %llu\n",
            static_cast<unsigned long long>(total.tenBitFrames),
            static_cast<unsigned long long>(total.drawableFormatWrites),
            static_cast<unsigned long long>(total.scanoutPasses),
            static_cast<unsigned long long>(total.tenBitPassBuilds));
    }

    void maybeReport() noexcept
    {
        const double interval = frameStatisticsInterval();
        if (interval <= 0.0)
            return;
        const auto now = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        auto previous = reportedAt.load(std::memory_order_relaxed);
        if (previous == 0) {
            reportedAt.compare_exchange_strong(
                previous, now, std::memory_order_relaxed);
            return;
        }
        const auto span = now - previous;
        if (static_cast<double>(span) < interval * 1e9 ||
            !reportedAt.compare_exchange_strong(
                previous, now, std::memory_order_relaxed)) {
            return;
        }
        const DisplayStatistics total = snapshot();
        const double seconds = static_cast<double>(span) / 1e9;
        const auto guest = total.guestFrames - reportedGuestFrames;
        const auto presented = total.presentedFrames - reportedPresentedFrames;
        const auto dropped = total.droppedFrames - reportedDroppedFrames;
        const auto fallback =
            total.cpuFallbackFrames - reportedCpuFallbackFrames;
        reportedGuestFrames = total.guestFrames;
        reportedPresentedFrames = total.presentedFrames;
        reportedDroppedFrames = total.droppedFrames;
        reportedCpuFallbackFrames = total.cpuFallbackFrames;
        std::fprintf(
            stderr,
            "Native display frames: guest %.1f/s presented %.1f/s dropped "
            "%.1f/s (%.1f%%) cpu-fallback %.1f/s | totals guest %llu "
            "presented %llu dropped %llu cpu-fallback %llu\n",
            static_cast<double>(guest) / seconds,
            static_cast<double>(presented) / seconds,
            static_cast<double>(dropped) / seconds,
            guest == 0 ? 0.0 : 100.0 * static_cast<double>(dropped) /
                static_cast<double>(guest),
            static_cast<double>(fallback) / seconds,
            static_cast<unsigned long long>(total.guestFrames),
            static_cast<unsigned long long>(total.presentedFrames),
            static_cast<unsigned long long>(total.droppedFrames),
            static_cast<unsigned long long>(total.cpuFallbackFrames));
#if TARGET_OS_IOS && !TARGET_OS_SIMULATOR
        reportOnscreen(seconds);
#endif
    }

    ScanoutFramebuffer framebuffer;
    id<MTLDevice> device;
    id<MTLCommandQueue> commandQueue;
    ScanoutPipelines pipelines;
    /* The pass of a drawable of ten bits, built by the first frame of ten
     * bits (tenBitPipelines). */
    std::mutex tenPipelineMutex;
    std::optional<ScanoutPipelines> tenPipelines;
    bool tenPipelinesFailed {};
    std::thread tapThread;
    std::atomic_bool tapDirty {};
    std::atomic_int tapInFlight {};
    CVMetalTextureCacheRef tapTextureCache {};
    CVPixelBufferPoolRef tapPool {};
    std::uint32_t tapPoolWidth {};
    std::uint32_t tapPoolHeight {};
    std::uint64_t tapFrames {};
    /* The pixels of the CPU framebuffer for the mirror's frames in flight,
     * one texture each (see TapSlot). */
    std::array<id<MTLTexture>, 2> tapCpuTexture;
    std::array<std::atomic_bool, 2> tapCpuBusy {};
    id<MTLTexture> fallbackTexture;
    id<MTLTexture> latestTexture;
    ScanoutSampling latestSampling;
    /* The scanout latestTexture and latestSampling came from, for a capture's
     * readback. */
    MetalScanout latestScanout;
    /* The capture in flight: its completion, the serial that names it, and
     * the readback that reads a scanout. */
    std::mutex captureMutex;
    FrameCaptureCompletion captureDone;
    /* From a capture's request (captureFile) to its written file. */
    CaptureFileBook captureFiles;
    std::uint32_t captureSerial {};
    /* What the codes of the frame the capture in flight reads mean. */
    CaptureEncoding captureEncoding {};
    /* The readback of the scanout capture in flight; the capture ends with
     * it. */
    ReadbackBox captureReadback;
    /* The picture captures whose command buffer is committed and not yet
     * completed (capturePresented). */
    std::atomic_int capturePicturesInFlight {};
    /* The capture's own queue for GPU work and thread for everything else,
     * apart from the view's draws. Its tag tells a block that runs on it. */
    id<MTLCommandQueue> captureCommandQueue;
    dispatch_queue_t captureWork;
    char captureQueueTag {};
    std::mutex callbackMutex;
    std::function<void()> redrawCallback;
    mutable std::mutex presentationMutex;
    std::uint64_t latestContentGeneration {1};
    std::uint64_t presentedContentGeneration {};
    std::uint64_t latestPresentationGeneration {1};
    std::uint64_t presentedPresentationGeneration {};
    std::uint32_t contentWidth;
    std::uint32_t contentHeight;
    DisplayRotation displayRotation {DisplayRotation::upright};
    bool latestIsCpu {true};
    /* The colour of the CPU frame the framebuffer holds, which is the frame's
     * only together with its pixels (updateCpuFrame). */
    FrameColour latestCpuColour {FrameColour::srgb};
    /* Whether the layer was last tagged Display P3 (read first by every draw,
     * so that a run of sRGB frames takes no lock); the layer, and the colour
     * space it had before, under layerMutex. */
    std::atomic_bool layerTaggedWide {};
    std::mutex layerMutex;
    __weak CAMetalLayer* taggedLayer;
    CGColorSpaceRef layerBaseSpace {};
    /* Whether the drawable's pixel format was last written BGR10A2Unorm
     * (chooseDrawableFormat), the layer or view it was written to, and
     * whether the layer refused it. Under layerMutex, but for the flag's own
     * reads. */
    std::atomic_bool drawableTen {};
    bool tenDrawableRefused {};
    __weak CAMetalLayer* formatLayer;
    __weak MTKView* formatView;
    /* The frame on the GPU, claimed under presentationMutex with the
     * generations it shows and released by its completed handler. */
    FrameFlight flight;
    std::atomic_bool running {true};
    std::atomic_bool directPathReported {};
    std::atomic_bool renderFailureReported {};
    std::atomic_bool fallbackFailureReported {};
    std::atomic_bool resizeFailureReported {};
    std::atomic_uint64_t guestFrames {};
    std::atomic_uint64_t presentedFrames {};
    std::atomic_uint64_t droppedFrames {};
    std::atomic_uint64_t cpuFallbackFrames {};
    std::atomic_uint64_t offeredFrames {};
    std::atomic_uint64_t colourLayerWrites {};
    std::atomic_uint64_t colourTapWrites {};
    std::atomic_uint64_t tenBitFrames {};
    std::atomic_uint64_t drawableFormatWrites {};
    std::atomic_uint64_t scanoutPasses {};
    std::atomic_uint64_t tenBitPassBuilds {};
    std::atomic_uint64_t reportedAt {};
    std::uint64_t reportedGuestFrames {};
    std::uint64_t reportedPresentedFrames {};
    std::uint64_t reportedDroppedFrames {};
    std::uint64_t reportedCpuFallbackFrames {};
};

MetalPresentation::MetalPresentation(
    std::uint32_t width, std::uint32_t height)
    : state_(std::make_shared<MetalPresentationState>(width, height))
{
    state_->startTap();
}

MetalPresentation::~MetalPresentation()
{
    shutdown();
}

void MetalPresentation::setRedrawCallback(std::function<void()> callback)
{
    std::lock_guard lock(state_->callbackMutex);
    state_->redrawCallback = std::move(callback);
}

void* MetalPresentation::device() const noexcept
{
    return (__bridge void*)state_->device;
}

ScanoutFramebuffer& MetalPresentation::framebuffer() noexcept
{
    return state_->framebuffer;
}

const ScanoutFramebuffer& MetalPresentation::framebuffer() const noexcept
{
    return state_->framebuffer;
}

bool MetalPresentation::resize(
    std::uint32_t width,
    std::uint32_t height,
    bool requestRedraw) noexcept
{
    return state_->resize(width, height, requestRedraw);
}

DisplayRotation MetalPresentation::rotation() const noexcept
{
    return state_->currentRotation();
}

bool MetalPresentation::setRotation(DisplayRotation rotation) noexcept
{
    return state_->setRotation(rotation);
}

void MetalPresentation::drawableSizeChanged() noexcept
{
    state_->drawableSizeChanged();
}

void MetalPresentation::publishCpuFrame() noexcept
{
    state_->publishCpuFrame();
}

void MetalPresentation::publishCpuFrame(
    const FrameDescription& description) noexcept
{
    state_->publishCpuFrame(&description);
}

bool MetalPresentation::updateCpuFrame(
    const FrameDescription& description,
    const std::function<bool(ScanoutFramebuffer&)>& write)
{
    return state_->updateCpuFrame(description, write);
}

PresentOutcome MetalPresentation::present(
    const MetalScanout& scanout) noexcept
{
    return state_->present(scanout);
}

DrawOutcome MetalPresentation::draw(
    void* nativeView, DrawableBudget budget) noexcept
{
    return state_->draw((__bridge MTKView*)nativeView, nil, budget);
}

void MetalPresentation::drawLayer(void* metalLayer) noexcept
{
    (void)state_->draw(nil, (__bridge CAMetalLayer*)metalLayer);
}

std::optional<PresentedGeometry> MetalPresentation::presentedGeometry(
    DisplaySize drawable) const noexcept
{
    return state_->presentedGeometry(drawable);
}

void MetalPresentation::captureFrame(
    CaptureGeometry geometry,
    DisplaySize drawable,
    CaptureAdmission admit,
    FrameCaptureCompletion done) noexcept
{
    state_->captureFrame(geometry, drawable, std::move(admit), std::move(done));
}

void MetalPresentation::captureFile(CaptureGeometry geometry, DisplaySize drawable,
    CaptureAdmission admit, CaptureCompletion done) noexcept {
    state_->captureFile(geometry, drawable, std::move(admit), std::move(done));
}

DisplayStatistics MetalPresentation::statistics() const noexcept
{
    return state_->snapshot();
}

void MetalPresentation::recordCpuFallbackFrame() noexcept
{
    state_->cpuFallbackFrames.fetch_add(1, std::memory_order_relaxed);
}

void MetalPresentation::recordGuestUpdate() noexcept
{
    state_->offeredFrames.fetch_add(1, std::memory_order_release);
}

bool MetalPresentation::settle(std::chrono::milliseconds timeout) noexcept
{
    if (!state_)
        return true;
    const auto end = std::chrono::steady_clock::now() + timeout;
    const auto left = [&] {
        return std::max(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                end - std::chrono::steady_clock::now()),
            std::chrono::milliseconds::zero());
    };
    bool settled = state_->flight.settle(timeout);
    if (!state_->settleTap(left()))
        settled = false;
    if (!state_->settleCapture(left()))
        settled = false;
    return settled;
}

void MetalPresentation::shutdown() noexcept
{
    if (!state_ ||
        !state_->running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    /* No frame starts from here, and the one on the GPU is waited for: the
     * process may end soon after this, and with its command buffer still
     * queued the host's kernel has an open command queue to finish. A frame
     * is a few milliseconds of GPU work; the bound is for a GPU that has
     * stopped answering. */
    if (!state_->flight.close(shutdownFrameWait)) {
        std::fputs(
            "Native Metal display: a frame was still on the GPU at "
            "shutdown\n",
            stderr);
    }
    state_->reportFinal();
    state_->restoreLayerColour();
    state_->stopTap();
    state_->shutdownCapture();
    std::lock_guard lock(state_->callbackMutex);
    state_->redrawCallback = {};
}

} // namespace uml::gpu

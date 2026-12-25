// SPDX-License-Identifier: GPL-2.0-or-later

/* A capture is busy until its file is written: the PNG is encoded after the
 * GPU's work is over, and a second capture asked for meanwhile is refused as
 * `busy` at once, with no frame read and no GPU work begun, so two files are
 * never made together. The test holds the encoder of the first capture at the
 * step where it is about to encode, asks for more captures of both geometries,
 * and lets the encoder go: the first ends as `captured`, a capture asked for
 * from its own completion is taken, and the display takes the next one. The
 * steps are those of the test variant of the display library. */

#include "capture_steps.hpp"
#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "require.hpp"
#include "vnc_display_testing.hpp"

#import <Metal/Metal.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureResult;
using uml::gpu::CaptureStatus;
using uml::gpu::MetalPresentation;
using uml::gpu::testing::CaptureStep;
using uml::testing::require;
using Steps = uml::testing::CaptureSteps;

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t width = 64;
constexpr std::uint32_t height = 36;
constexpr auto limit = std::chrono::seconds(20);

/* One capture's file: how often the completion ran, and what it was given. */
class Filed final {
public:
    [[nodiscard]] uml::gpu::CaptureCompletion completion() {
        return [this](CaptureResult result) {
            std::function<void()> next;
            {
                std::lock_guard lock(mutex_);
                ++calls_;
                result_ = std::move(result);
                next = std::move(next_);
            }
            changed_.notify_all();
            if (next)
                next();
        };
    }

    /* Runs `next` on the completion's thread, after it has been recorded. */
    void then(std::function<void()> next) {
        std::lock_guard lock(mutex_);
        next_ = std::move(next);
    }

    /* Waits for the completion, and then a little longer, so that a second
     * call would be seen. */
    void wait(const char* what) {
        std::unique_lock lock(mutex_);
        require(changed_.wait_for(lock, limit, [this] { return calls_ > 0; }), what);
        lock.unlock();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        lock.lock();
        require(calls_ == 1, what);
    }

    [[nodiscard]] bool done() const {
        std::lock_guard lock(mutex_);
        return calls_ > 0;
    }

    [[nodiscard]] CaptureStatus status() const {
        std::lock_guard lock(mutex_);
        return result_.status;
    }

    [[nodiscard]] std::size_t bytes() const {
        std::lock_guard lock(mutex_);
        return result_.png.size();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    int calls_{};
    CaptureResult result_;
    std::function<void()> next_;
};

enum class Shown { gpuTexture, cpuFrame };

void show(MetalPresentation& display, id<MTLTexture> texture, Shown shown) {
    if (shown == Shown::gpuTexture) {
        require(uml::gpu::presentAccepted(
                    display.present(uml::gpu::testing::wholeScanout(texture, width, height))),
            "a scanout was refused");
        return;
    }
    auto& framebuffer = display.framebuffer();
    const auto image = uml::gpu::testing::solidImage({10, 20, 30, 255}, width, height);
    const auto written =
        framebuffer.update(image, width, height, static_cast<std::size_t>(width) * 4U,
            uml::gpu::protocol::GpuFormat::b8g8r8a8Unorm, 0, 0, 0, 0, width, height);
    require(written.width == width && written.height == height, "the CPU frame was refused");
    display.publishCpuFrame();
}

void captureFile(MetalPresentation& display, CaptureGeometry geometry, Filed& filed) {
    display.captureFile(geometry, {width, height}, {}, filed.completion());
}

/* A capture whose file is being written refuses the next, of either geometry,
 * and the refusal begins no GPU work; once the file is written the display
 * takes the next capture. */
void busyUntilTheFileIsWritten(
    const char* what, CaptureGeometry first, CaptureGeometry second, Shown shown) {
    std::fprintf(stderr, "metal-capture-file: %s\n", what);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, shown);

    Steps steps;
    steps.hold(CaptureStep::encoding);
    Filed running;
    captureFile(display, first, running);
    require(steps.waitReached(), "the capture never began to encode its file");
    require(!running.done(), "a capture was complete before its file was written");

    const auto beginning = steps.count(CaptureStep::beginning);
    const auto committing = steps.count(CaptureStep::committing);
    for (const auto geometry : {first, second}) {
        Filed refused;
        captureFile(display, geometry, refused);
        refused.wait("a capture asked for while a file is written did not complete once");
        require(refused.status() == CaptureStatus::busy,
            "a capture asked for while a file is written was not refused as busy");
        require(refused.bytes() == 0, "a refused capture holds a file");
    }
    require(steps.count(CaptureStep::beginning) == beginning &&
            steps.count(CaptureStep::committing) == committing,
        "a capture refused as busy began GPU work");
    require(!running.done(), "the held capture completed with its encoder held");

    steps.release();
    running.wait("a capture whose file was written did not complete once");
    require(running.status() == CaptureStatus::captured && running.bytes() != 0,
        "a capture whose encoder was held did not end with its file");

    Filed next;
    captureFile(display, second, next);
    next.wait("the capture after a written file did not complete once");
    require(next.status() == CaptureStatus::captured && next.bytes() != 0,
        "the display did not take a capture after the file was written");
    display.shutdown();
}

/* The claim ends right before the completion runs, so a completion that asks
 * for the next capture is not refused, and the capture it asks for is held as
 * busy as any other: the finished capture's own end, which comes after its
 * completion has returned, does not free the next one. */
void theCompletionMayAskForTheNext() {
    std::fputs("metal-capture-file: a capture asked for from a completion\n", stderr);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, Shown::gpuTexture);

    Steps steps;
    Filed first;
    Filed second;
    first.then([&] {
        steps.hold(CaptureStep::encoding);
        captureFile(display, CaptureGeometry::scanout, second);
    });
    captureFile(display, CaptureGeometry::scanout, first);
    first.wait("the first capture did not complete once");
    require(steps.waitReached(), "a capture asked for from a completion was not taken");
    /* The first capture's job has long returned and let go of its completion. */
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    Filed third;
    captureFile(display, CaptureGeometry::scanout, third);
    third.wait("a capture asked for while the next file is written did not complete once");
    require(third.status() == CaptureStatus::busy,
        "the end of a finished capture freed the capture its completion asked for");
    steps.release();
    second.wait("a capture asked for from a completion did not complete once");
    require(second.status() == CaptureStatus::captured && second.bytes() != 0,
        "a capture asked for from a completion was refused");
    display.shutdown();
}

/* A capture the display refuses for another reason leaves the display free for
 * the next, and so does one that never got a frame. */
void aRefusalLeavesTheDisplayFree() {
    std::fputs("metal-capture-file: refusals leave the display free\n", stderr);
    MetalPresentation display{width, height};
    Filed none;
    captureFile(display, CaptureGeometry::scanout, none);
    none.wait("a capture of a display with no frame did not complete once");
    require(none.status() == CaptureStatus::noFrame, "nothing shown was not refused");
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, Shown::gpuTexture);
    Filed held;
    display.captureFile(
        CaptureGeometry::scanout, {}, []() -> std::shared_ptr<void> { return nullptr; },
        held.completion());
    held.wait("a capture the gate refused did not complete once");
    require(held.status() == CaptureStatus::gpuHeld, "a held GPU did not refuse the capture");
    Filed taken;
    captureFile(display, CaptureGeometry::scanout, taken);
    taken.wait("the capture after refusals did not complete once");
    require(taken.status() == CaptureStatus::captured, "the display stayed busy after refusals");
    display.shutdown();
    Filed stopped;
    captureFile(display, CaptureGeometry::scanout, stopped);
    stopped.wait("a capture of a stopped display did not complete once");
    require(stopped.status() == CaptureStatus::failed, "a stopped display took a capture");
    Filed again;
    captureFile(display, CaptureGeometry::scanout, again);
    again.wait("a second capture of a stopped display did not complete once");
    require(again.status() == CaptureStatus::failed, "a stopped display stayed busy");
}

int run() {
    try {
        MetalPresentation probe{width, height};
    } catch (const std::exception& error) {
        std::fprintf(stderr, "metal-capture-file: skipped: %s\n", error.what());
        return skipped;
    }
    busyUntilTheFileIsWritten("scanout, then a picture", CaptureGeometry::scanout,
        CaptureGeometry::presented, Shown::gpuTexture);
    busyUntilTheFileIsWritten("picture, then a scanout", CaptureGeometry::presented,
        CaptureGeometry::scanout, Shown::gpuTexture);
    busyUntilTheFileIsWritten("picture of a CPU frame", CaptureGeometry::presented,
        CaptureGeometry::presented, Shown::cpuFrame);
    theCompletionMayAskForTheNext();
    aRefusalLeavesTheDisplayFree();
    return 0;
}

} // namespace

int main() {
    @autoreleasepool {
        return run();
    }
}

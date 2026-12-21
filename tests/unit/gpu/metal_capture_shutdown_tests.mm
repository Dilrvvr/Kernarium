// SPDX-License-Identifier: GPL-2.0-or-later

/* A capture ends with its display. Once MetalPresentation::shutdown() has
 * returned, no capture of that display allocates, encodes, commits or copies
 * anything, on the scanout path and on the picture path, however far the
 * capture's own thread had got when the display stopped. The test holds that
 * thread at the step where a capture is about to begin its GPU work, stops
 * the display meanwhile, and lets the thread go: the stop must wait for it,
 * the capture must end once as `failed`, and the thread, let go, must commit
 * nothing. Another row holds the picture's GPU completion across the stop:
 * the stop waits for the picture. A stop does not wait past its bound for
 * either, and one made from the capture's own queue or from a picture's
 * completion handler does not wait for itself. The steps are those of the test
 * variant of the display library. */

#include "capture_steps.hpp"
#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "require.hpp"
#include "vnc_display_testing.hpp"

#import <Metal/Metal.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <thread>
#include <unistd.h>

using uml::gpu::CaptureFrame;
using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureStatus;
using uml::gpu::MetalPresentation;
using uml::gpu::testing::CaptureStep;
using uml::testing::require;

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t width = 64;
constexpr std::uint32_t height = 36;
constexpr auto limit = std::chrono::seconds(20);
/* How long a stop that must wait is given to show that it did not. */
constexpr auto waitedFor = std::chrono::milliseconds(300);
/* How long after a stop late work is looked for. */
constexpr auto lateWork = std::chrono::milliseconds(250);

/* One capture's completion: how often it ran, and how it ended. */
class Pending final {
public:
    [[nodiscard]] uml::gpu::FrameCaptureCompletion completion() {
        return [this](CaptureStatus status, CaptureFrame) {
            {
                std::lock_guard lock(mutex_);
                ++calls_;
                status_ = status;
            }
            changed_.notify_all();
        };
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

    [[nodiscard]] CaptureStatus status() const {
        std::lock_guard lock(mutex_);
        return status_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    int calls_{};
    CaptureStatus status_{CaptureStatus::captured};
};

using Steps = uml::testing::CaptureSteps;

/* What the process writes to stderr while it lives, to read the lines a stop
 * writes when it gives up. */
class StderrCapture final {
public:
    StderrCapture() : file_(std::tmpfile()), saved_(::dup(STDERR_FILENO)) {
        require(file_ != nullptr && saved_ >= 0, "stderr could not be captured");
        std::fflush(stderr);
        require(::dup2(::fileno(file_), STDERR_FILENO) >= 0, "stderr could not be captured");
    }
    ~StderrCapture() {
        restore();
        if (file_ != nullptr)
            std::fclose(file_);
    }
    StderrCapture(const StderrCapture&) = delete;
    StderrCapture& operator=(const StderrCapture&) = delete;

    /* Everything written so far. */
    [[nodiscard]] std::string text() {
        std::fflush(stderr);
        std::string text;
        const long end = std::ftell(file_);
        std::rewind(file_);
        text.resize(end > 0 ? static_cast<std::size_t>(end) : 0U);
        if (!text.empty() && std::fread(text.data(), 1, text.size(), file_) != text.size())
            text.clear();
        std::fseek(file_, 0, SEEK_END);
        return text;
    }

    void restore() {
        if (saved_ < 0)
            return;
        std::fflush(stderr);
        ::dup2(saved_, STDERR_FILENO);
        ::close(saved_);
        saved_ = -1;
    }

private:
    std::FILE* file_;
    int saved_;
};

/* What a display shows: a frame the GPU holds, or the CPU's. */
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

/* The display's stop while the capture's thread is held at the step where it
 * is about to begin its GPU work. */
void stopWhileTheCaptureQueueIsHeld(const char* what, CaptureGeometry geometry, Shown shown) {
    std::fprintf(stderr, "metal-capture-shutdown: %s\n", what);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, shown);

    Steps steps;
    steps.hold(CaptureStep::beginning);
    Pending pending;
    display.captureFrame(geometry, {width, height}, {}, pending.completion());
    require(steps.waitReached(), "the capture never began its GPU work");
    const auto committed = steps.count(CaptureStep::committing);

    std::atomic_bool returned{};
    std::thread stopper([&] {
        display.shutdown();
        returned = true;
    });
    std::this_thread::sleep_for(waitedFor);
    const bool waited = !returned.load();
    steps.release();
    stopper.join();

    require(waited, "the stop returned while the capture's thread still ran a block of it");
    pending.wait("a capture the stop met did not complete once");
    require(pending.status() == CaptureStatus::failed, "a capture the stop met did not fail");
    std::this_thread::sleep_for(lateWork);
    require(steps.count(CaptureStep::committing) == committed,
        "a capture committed GPU work after its display stopped");
    require(steps.count(CaptureStep::copying) == 0,
        "a capture copied a picture after its display stopped");
}

/* The display's stop between the GPU finishing the picture and the copy of
 * its pixels: the stop waits for the picture that is on the GPU, and the copy
 * is not made. */
void stopWhileThePictureCompletes(const char* what, Shown shown) {
    std::fprintf(stderr, "metal-capture-shutdown: %s\n", what);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, shown);

    Steps steps;
    steps.hold(CaptureStep::completed);
    Pending pending;
    display.captureFrame(CaptureGeometry::presented, {width, height}, {}, pending.completion());
    require(steps.waitReached(), "the picture's GPU work never completed");

    std::atomic_bool returned{};
    std::thread stopper([&] {
        display.shutdown();
        returned = true;
    });
    std::this_thread::sleep_for(waitedFor);
    const bool waited = !returned.load();
    steps.release();
    stopper.join();
    require(waited, "the stop returned while the picture was still on the GPU");

    pending.wait("a picture the stop met did not complete once");
    require(pending.status() == CaptureStatus::failed, "a picture the stop met did not fail");
    std::this_thread::sleep_for(lateWork);
    require(
        steps.count(CaptureStep::copying) == 0, "a picture was copied after its display stopped");
}

/* A stop that a block it waits for never lets return, or a picture the GPU
 * never completes, ends at the stop's bound: the display is stopped, the
 * capture has failed once, and the work that is let go later does nothing. */
void stopEndsAtItsBoundWhenCaptureWorkDoesNotReturn(
    const char* what, CaptureStep held, CaptureGeometry geometry, const char* line) {
    std::fprintf(stderr, "metal-capture-shutdown: %s\n", what);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, Shown::gpuTexture);

    Steps steps;
    steps.hold(held);
    Pending pending;
    display.captureFrame(geometry, {width, height}, {}, pending.completion());
    require(steps.waitReached(), "the capture never reached the step it is held at");
    const auto committed = steps.count(CaptureStep::committing);

    StderrCapture written;
    const auto begun = std::chrono::steady_clock::now();
    display.shutdown();
    const auto took = std::chrono::steady_clock::now() - begun;
    const std::string text = written.text();
    written.restore();
    require(took >= std::chrono::milliseconds(1500),
        "the stop returned before its bound with capture work still held");
    require(
        took < std::chrono::milliseconds(3000), "the stop waited past its bound for capture work");
    require(
        text.find(line) != std::string::npos, "a stop that gave up on capture work did not say so");

    pending.wait("a capture the stop gave up on did not complete once");
    require(
        pending.status() == CaptureStatus::failed, "a capture the stop gave up on did not fail");
    steps.release();
    std::this_thread::sleep_for(lateWork);
    require(steps.count(CaptureStep::committing) == committed,
        "a capture committed GPU work after its display stopped");
    require(steps.count(CaptureStep::copying) == 0,
        "a capture copied a picture after its display stopped");
}

/* A completion handler of a picture that stops the display does not wait for
 * the picture it runs for. */
void stopFromThePicturesCompletionHandler() {
    std::fputs("metal-capture-shutdown: a stop from the picture's completion handler\n", stderr);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, Shown::gpuTexture);

    std::binary_semaphore stopped{0};
    std::atomic<long long> tookMilliseconds{-1};
    std::atomic_bool stopping{};
    uml::gpu::testing::setCaptureObserver([&](CaptureStep step) {
        if (step != CaptureStep::completed || stopping.exchange(true))
            return;
        const auto begun = std::chrono::steady_clock::now();
        display.shutdown();
        tookMilliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - begun)
                               .count();
        stopped.release();
    });
    Pending pending;
    display.captureFrame(CaptureGeometry::presented, {width, height}, {}, pending.completion());
    const bool returned = stopped.try_acquire_for(limit);
    uml::gpu::testing::setCaptureObserver({});
    require(returned, "a stop from a picture's completion handler never returned");
    require(tookMilliseconds.load() < 1000,
        "a stop from a picture's completion handler waited for the picture it runs for");
    pending.wait("a picture stopped from its own handler did not complete once");
    require(pending.status() == CaptureStatus::failed,
        "a picture stopped from its own handler did not fail");
}

/* A settle for an exit that unwinds nothing finds a picture whose GPU work is
 * done but whose handler has not returned, and a scanout capture's readback
 * that has not completed, still the capture's: it waits for them, within its
 * bound, and stops nothing. */
void settleWaitsForTheCapturesGpuWork(const char* what, Shown shown) {
    std::fprintf(stderr, "metal-capture-shutdown: %s\n", what);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, shown);
    require(display.settle(limit), "an idle display did not settle");

    Steps steps;
    steps.hold(CaptureStep::completed);
    Pending pending;
    display.captureFrame(CaptureGeometry::presented, {width, height}, {}, pending.completion());
    require(steps.waitReached(), "the picture's GPU work never completed");
    const auto begun = std::chrono::steady_clock::now();
    require(!display.settle(waitedFor), "a settle did not wait for the capture's picture");
    require(std::chrono::steady_clock::now() - begun >= waitedFor / 2,
        "a settle gave up before its bound");
    steps.release();
    pending.wait("a picture settled across did not complete once");
    require(display.settle(limit), "a settle did not see the picture land");
}

void settleWaitsForTheScanoutReadback() {
    std::fputs("metal-capture-shutdown: a settle with a scanout readback out\n", stderr);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, Shown::gpuTexture);

    uml::gpu::testing::holdReadbackCompletions();
    Pending pending;
    display.captureFrame(CaptureGeometry::scanout, {}, {}, pending.completion());
    const auto until = std::chrono::steady_clock::now() + limit;
    while (uml::gpu::testing::heldReadbackCompletions() == 0 &&
        std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(uml::gpu::testing::heldReadbackCompletions() == 1,
        "the scanout readback never completed on the GPU");
    require(!display.settle(waitedFor), "a settle did not wait for the capture's readback");
    uml::gpu::testing::releaseReadbackCompletions();
    pending.wait("the held readback did not complete once");
    require(display.settle(limit), "a settle did not see the readback land");
}

/* The display's stop while a scanout capture's readback is held on the GPU
 * does not wait for it past its bound: the capture fails once, and the
 * readback that lands later publishes nothing. */
void stopWhileTheScanoutReadbackIsHeld() {
    std::fputs("metal-capture-shutdown: a stop with a scanout readback held\n", stderr);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, Shown::gpuTexture);

    uml::gpu::testing::holdReadbackCompletions();
    Pending pending;
    display.captureFrame(CaptureGeometry::scanout, {}, {}, pending.completion());
    const auto until = std::chrono::steady_clock::now() + limit;
    while (uml::gpu::testing::heldReadbackCompletions() == 0 &&
        std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    require(uml::gpu::testing::heldReadbackCompletions() == 1,
        "the scanout readback never completed on the GPU");
    StderrCapture written;
    const auto begun = std::chrono::steady_clock::now();
    display.shutdown();
    const auto took = std::chrono::steady_clock::now() - begun;
    const std::string text = written.text();
    written.restore();
    require(took < std::chrono::milliseconds(3000),
        "a stop waited for a readback the GPU held, past its bound");
    require(text.find("a capture was still running") == std::string::npos,
        "a stop whose readback used its bound up reported an idle capture queue as running");
    pending.wait("a capture stopped with its readback held did not complete once");
    require(pending.status() == CaptureStatus::failed,
        "a capture stopped with its readback held did not fail");
    uml::gpu::testing::releaseReadbackCompletions();
    std::this_thread::sleep_for(lateWork);
    require(pending.status() == CaptureStatus::failed,
        "a readback that landed after the stop completed the capture");
}

/* A completion that stops the display runs on the capture's own queue when
 * the capture is refused there; the stop must not wait for that queue. */
void stopFromTheCaptureQueue() {
    std::fputs("metal-capture-shutdown: a stop from the capture's queue\n", stderr);
    MetalPresentation display{width, height};
    std::binary_semaphore stopped{0};
    display.captureFrame(CaptureGeometry::scanout, {}, {}, [&](CaptureStatus status, CaptureFrame) {
        require(status == CaptureStatus::noFrame, "nothing shown was not refused");
        display.shutdown();
        stopped.release();
    });
    require(stopped.try_acquire_for(limit), "a stop from the capture's own queue never returned");
}

int run() {
    try {
        MetalPresentation probe{width, height};
    } catch (const std::exception& error) {
        std::fprintf(stderr, "metal-capture-shutdown: skipped: %s\n", error.what());
        return skipped;
    }
    stopWhileTheCaptureQueueIsHeld("scanout", CaptureGeometry::scanout, Shown::gpuTexture);
    stopWhileTheCaptureQueueIsHeld(
        "picture of a GPU frame", CaptureGeometry::presented, Shown::gpuTexture);
    stopWhileTheCaptureQueueIsHeld(
        "picture of a CPU frame", CaptureGeometry::presented, Shown::cpuFrame);
    stopWhileThePictureCompletes("picture completing across the stop", Shown::gpuTexture);
    stopWhileThePictureCompletes("CPU picture completing across the stop", Shown::cpuFrame);
    stopFromTheCaptureQueue();
    stopFromThePicturesCompletionHandler();
    stopEndsAtItsBoundWhenCaptureWorkDoesNotReturn(
        "a stop with the capture's queue held past its bound", CaptureStep::beginning,
        CaptureGeometry::presented, "a capture was still running at shutdown");
    stopEndsAtItsBoundWhenCaptureWorkDoesNotReturn(
        "a stop with a picture on the GPU past its bound", CaptureStep::completed,
        CaptureGeometry::presented, "a capture was still on the GPU at shutdown");
    settleWaitsForTheCapturesGpuWork("a settle with a picture out", Shown::gpuTexture);
    settleWaitsForTheScanoutReadback();
    stopWhileTheScanoutReadbackIsHeld();
    return 0;
}

} // namespace

int main() {
    @autoreleasepool {
        return run();
    }
}

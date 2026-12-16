// SPDX-License-Identifier: GPL-2.0-or-later

/* A capture ends with its display. Once MetalPresentation::shutdown() has
 * returned, no capture of that display allocates, encodes, commits or copies
 * anything, on the scanout path and on the picture path, however far the
 * capture's own thread had got when the display stopped. The test holds that
 * thread at the step where a capture is about to begin its GPU work, stops
 * the display meanwhile, and lets the thread go: the stop must wait for it,
 * the capture must end once as `failed`, and the thread, let go, must commit
 * nothing. Another row holds the picture's GPU completion across the stop, and
 * one stops the display from the capture's own queue, which must not wait for
 * itself. The steps are those of the test variant of the display library. */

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
#include <thread>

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

/* The capture steps a test watches, and the one thread it holds at a step
 * until it lets it go. A held thread gives up by itself and fails the run, so
 * that a hang is a failure. */
class Steps final {
public:
    Steps() {
        uml::gpu::testing::setCaptureObserver([this](CaptureStep step) { taken(step); });
    }
    ~Steps() {
        uml::gpu::testing::setCaptureObserver({});
    }
    Steps(const Steps&) = delete;
    Steps& operator=(const Steps&) = delete;

    /* The next thread that takes `step` waits there. */
    void hold(CaptureStep step) {
        std::lock_guard lock(mutex_);
        held_ = step;
        holding_ = true;
        reached_ = false;
        released_ = false;
    }

    [[nodiscard]] bool waitReached() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, limit, [this] { return reached_; });
    }

    void release() {
        {
            std::lock_guard lock(mutex_);
            released_ = true;
        }
        changed_.notify_all();
    }

    [[nodiscard]] unsigned count(CaptureStep step) {
        std::lock_guard lock(mutex_);
        return counts_[static_cast<std::size_t>(step)];
    }

private:
    void taken(CaptureStep step) {
        std::unique_lock lock(mutex_);
        ++counts_[static_cast<std::size_t>(step)];
        if (!holding_ || step != held_)
            return;
        holding_ = false;
        reached_ = true;
        changed_.notify_all();
        if (!changed_.wait_for(lock, limit, [this] { return released_; })) {
            std::fputs("metal-capture-shutdown: a held thread was never released\n", stderr);
            std::_Exit(1);
        }
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::array<unsigned, 5> counts_{};
    CaptureStep held_{};
    bool holding_{};
    bool reached_{};
    bool released_{};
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
 * its pixels: the copy is not made. */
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
    display.shutdown();
    steps.release();

    pending.wait("a picture the stop met did not complete once");
    require(pending.status() == CaptureStatus::failed, "a picture the stop met did not fail");
    std::this_thread::sleep_for(lateWork);
    require(
        steps.count(CaptureStep::copying) == 0, "a picture was copied after its display stopped");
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

/* A permission whose token the test can look at. */
class Token final {
public:
    [[nodiscard]] uml::gpu::CaptureAdmission admission() {
        return [this]() -> std::shared_ptr<void> {
            auto token = std::make_shared<int>(1);
            given_ = token;
            return token;
        };
    }
    [[nodiscard]] bool held() const {
        return !given_.expired();
    }

private:
    std::weak_ptr<void> given_;
};

/* How often the system had scheduled a capture's work when the capture
 * reported it, and how often the capture's permission was still held then. */
class Scheduling final {
public:
    explicit Scheduling(const Token& token) {
        uml::gpu::testing::setCaptureObserver([this, &token](CaptureStep step) {
            if (step != CaptureStep::scheduled)
                return;
            std::lock_guard lock(mutex_);
            ++scheduled_;
            if (!token.held())
                ++released_;
        });
    }
    ~Scheduling() {
        uml::gpu::testing::setCaptureObserver({});
    }
    Scheduling(const Scheduling&) = delete;
    Scheduling& operator=(const Scheduling&) = delete;

    [[nodiscard]] bool waitScheduled(unsigned count) {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (std::chrono::steady_clock::now() < end) {
            if (scheduled() >= count)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    }
    [[nodiscard]] unsigned scheduled() {
        std::lock_guard lock(mutex_);
        return scheduled_;
    }
    [[nodiscard]] unsigned released() {
        std::lock_guard lock(mutex_);
        return released_;
    }

private:
    std::mutex mutex_;
    unsigned scheduled_{};
    unsigned released_{};
};

/* What iOS takes from an app that leaves the screen is the GPU work it has
 * scheduled, and the capture's permission is what keeps the app on the screen:
 * a capture does not end it before the system has scheduled the work the
 * capture committed, on either path. */
void thePermissionOutlivesTheSchedulingOfItsWork(
    const char* what, CaptureGeometry geometry, Shown shown) {
    std::fprintf(stderr, "metal-capture-shutdown: %s\n", what);
    MetalPresentation display{width, height};
    id<MTLDevice> device = (__bridge id<MTLDevice>)display.device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});
    show(display, texture, shown);

    Token token;
    Scheduling scheduling(token);
    constexpr unsigned captures = 20;
    for (unsigned attempt = 0; attempt < captures; ++attempt) {
        Pending pending;
        display.captureFrame(geometry, {width, height}, token.admission(), pending.completion());
        pending.wait("a capture that was let in");
        require(pending.status() == CaptureStatus::captured, "a permitted capture was not taken");
    }
    require(scheduling.waitScheduled(captures),
        "a capture ended before the system had scheduled its work");
    require(scheduling.scheduled() == captures, "a capture reported its work scheduled twice");
    require(scheduling.released() == 0,
        "a capture gave its permission back before its work was scheduled");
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
    thePermissionOutlivesTheSchedulingOfItsWork("scanout work scheduled before the permission ends",
        CaptureGeometry::scanout, Shown::gpuTexture);
    thePermissionOutlivesTheSchedulingOfItsWork("picture work scheduled before the permission ends",
        CaptureGeometry::presented, Shown::gpuTexture);
    thePermissionOutlivesTheSchedulingOfItsWork(
        "CPU picture work scheduled before the permission ends", CaptureGeometry::presented,
        Shown::cpuFrame);
    return 0;
}

} // namespace

int main() {
    @autoreleasepool {
        return run();
    }
}

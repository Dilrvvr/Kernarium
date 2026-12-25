// SPDX-License-Identifier: GPL-2.0-or-later

#include "vnc_display_testing.hpp"

#include "vnc_display.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace uml::gpu::testing {
namespace {

std::atomic_bool failEventThreadStart {};
std::atomic<std::uint16_t> failedPort {};

std::mutex completionMutex;
std::condition_variable completionChanged;
bool completionsHeld {};
unsigned completionsWaiting {};
unsigned completionsToFail {};

std::mutex observerMutex;
std::function<void(CaptureStep)> captureObserver;

} // namespace

void failNextEventThreadStart() noexcept
{
    failedPort.store(0, std::memory_order_relaxed);
    failEventThreadStart.store(true, std::memory_order_release);
}

void eventThreadStartCheckpoint(const std::uint16_t port)
{
    if (!failEventThreadStart.exchange(false, std::memory_order_acq_rel))
        return;
    failedPort.store(port, std::memory_order_release);
    throw std::runtime_error("forced VNC event-thread startup failure");
}

std::uint16_t failedEventThreadPort() noexcept
{
    return failedPort.load(std::memory_order_acquire);
}

void holdReadbackCompletions() noexcept
{
    std::lock_guard lock(completionMutex);
    completionsHeld = true;
}

void releaseReadbackCompletions() noexcept
{
    {
        std::lock_guard lock(completionMutex);
        completionsHeld = false;
    }
    completionChanged.notify_all();
}

unsigned heldReadbackCompletions() noexcept
{
    std::lock_guard lock(completionMutex);
    return completionsWaiting;
}

void failNextReadbackCompletions(unsigned count) noexcept
{
    std::lock_guard lock(completionMutex);
    completionsToFail = count;
}

bool consumeReadbackFailure() noexcept
{
    std::lock_guard lock(completionMutex);
    if (completionsToFail == 0)
        return false;
    --completionsToFail;
    return true;
}

void readbackCompletionCheckpoint() noexcept
{
    std::unique_lock lock(completionMutex);
    if (!completionsHeld)
        return;
    ++completionsWaiting;
    (void)completionChanged.wait_for(
        lock, std::chrono::seconds(10), [] { return !completionsHeld; });
    --completionsWaiting;
}

void setCaptureObserver(std::function<void(CaptureStep)> observer) noexcept
{
    std::lock_guard lock(observerMutex);
    captureObserver = std::move(observer);
}

void captureStep(CaptureStep step) noexcept
{
    std::function<void(CaptureStep)> observer;
    {
        std::lock_guard lock(observerMutex);
        observer = captureObserver;
    }
    if (observer)
        observer(step);
}

} // namespace uml::gpu::testing

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"
#include "gpu/capture_writer.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <new>
#include <utility>

#include <dispatch/dispatch.h>

namespace kernarium::capture {

/* The runtime's capture of the guest's display (runtime API 66): how a result
 * becomes the application's callback, which runs exactly once, how the entry
 * stays off the calling thread, and how a capture that nothing completes
 * ends. */

/* The runtime's word for a status; a status it has no word for is a failure. */
[[nodiscard]] constexpr std::uint32_t statusCode(uml::gpu::CaptureStatus status) noexcept {
    using uml::gpu::CaptureStatus;
    switch (status) {
    case CaptureStatus::captured:
        return KERNARIUM_RUNTIME_CAPTURE_OK;
    case CaptureStatus::noGuest:
        return KERNARIUM_RUNTIME_CAPTURE_NO_GUEST;
    case CaptureStatus::noFrame:
        return KERNARIUM_RUNTIME_CAPTURE_NO_FRAME;
    case CaptureStatus::notOnScreen:
        return KERNARIUM_RUNTIME_CAPTURE_NOT_ON_SCREEN;
    case CaptureStatus::unsupportedEncoding:
        return KERNARIUM_RUNTIME_CAPTURE_UNSUPPORTED_ENCODING;
    case CaptureStatus::busy:
        return KERNARIUM_RUNTIME_CAPTURE_BUSY;
    case CaptureStatus::gpuHeld:
        return KERNARIUM_RUNTIME_CAPTURE_GPU_HELD;
    case CaptureStatus::failed:
        break;
    }
    return KERNARIUM_RUNTIME_CAPTURE_FAILED;
}

[[nodiscard]] constexpr std::uint32_t geometryCode(uml::gpu::CaptureGeometry geometry) noexcept {
    return geometry == uml::gpu::CaptureGeometry::presented ? KERNARIUM_RUNTIME_CAPTURE_PRESENTED
                                                            : KERNARIUM_RUNTIME_CAPTURE_SCANOUT;
}

[[nodiscard]] constexpr std::uint32_t primariesCode(uml::gpu::CapturePrimaries primaries) noexcept {
    switch (primaries) {
    case uml::gpu::CapturePrimaries::srgb:
        return KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_SRGB;
    case uml::gpu::CapturePrimaries::displayP3:
        return KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_DISPLAY_P3;
    case uml::gpu::CapturePrimaries::bt2020:
        break;
    }
    return KERNARIUM_RUNTIME_CAPTURE_PRIMARIES_BT2020;
}

[[nodiscard]] constexpr std::uint32_t transferCode(uml::gpu::CaptureTransfer transfer) noexcept {
    switch (transfer) {
    case uml::gpu::CaptureTransfer::srgb:
        return KERNARIUM_RUNTIME_CAPTURE_TRANSFER_SRGB;
    case uml::gpu::CaptureTransfer::pq:
        return KERNARIUM_RUNTIME_CAPTURE_TRANSFER_PQ;
    case uml::gpu::CaptureTransfer::hlg:
        break;
    }
    return KERNARIUM_RUNTIME_CAPTURE_TRANSFER_HLG;
}

/* The application's callback of one capture. Whoever delivers first, the
 * display's completion or the deadline, is the only one that does. */
class Request final {
public:
    Request(kernarium_runtime_capture_callback callback, void* context,
        uml::gpu::CaptureGeometry geometry) noexcept
        : callback_(callback), context_(context), geometry_(geometry) {}

    void deliver(const uml::gpu::CaptureResult& result) noexcept {
        if (delivered_.exchange(true, std::memory_order_acq_rel))
            return;
        kernarium_runtime_capture capture{
            .struct_size = sizeof(capture),
            .status = statusCode(result.status),
            .geometry = geometryCode(geometry_),
            .primaries = primariesCode(result.encoding.primaries),
            .transfer = transferCode(result.encoding.transfer),
            .bit_depth = result.encoding.bitDepth,
            .width = result.width,
            .height = result.height,
            .png = result.png.empty() ? nullptr : result.png.data(),
            .png_size = result.png.size(),
        };
        callback_(context_, &capture);
    }

    [[nodiscard]] bool delivered() const noexcept {
        return delivered_.load(std::memory_order_acquire);
    }

    void fail() noexcept {
        uml::gpu::CaptureResult result;
        result.status = uml::gpu::CaptureStatus::failed;
        result.geometry = geometry_;
        deliver(result);
    }

private:
    kernarium_runtime_capture_callback callback_;
    void* context_;
    uml::gpu::CaptureGeometry geometry_;
    std::atomic_bool delivered_{};
};

/* Where a capture's frame comes from: starts the capture of the geometry and
 * completes it exactly once, on any thread. It is called on a runtime utility
 * thread, never the application's, so it may wait for the runtime's locks. */
using Source = std::function<void(uml::gpu::CaptureGeometry, uml::gpu::CaptureCompletion)>;

/* What the utility thread runs for one capture. */
struct Job {
    std::shared_ptr<Request> request;
    uml::gpu::CaptureGeometry geometry;
    Source source;
};

/* What the utility thread does with a queued capture: starts it at the
 * source, unless the deadline has answered the application already and nobody
 * waits for it any more. */
inline void run(Job& job) noexcept {
    if (job.request->delivered())
        return;
    try {
        job.source(job.geometry, [request = job.request](uml::gpu::CaptureResult result) noexcept {
            request->deliver(result);
        });
    } catch (...) {
        job.request->fail();
    }
}

/* Runs `fire(held)` once, `delay` from now, on a thread of the runtime: what
 * ends a capture at its deadline. A test passes its own, to fire it itself. */
using Timer = void (*)(std::chrono::milliseconds delay, void* held, void (*fire)(void*)) noexcept;

inline void startTimer(std::chrono::milliseconds delay, void* held, void (*fire)(void*)) noexcept {
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW,
                         std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count()),
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), held, fire);
}

/* kernarium_runtime_capture_guest_frame_function: refuses a null callback and
 * a geometry it does not name, with nothing started; otherwise queues the
 * capture and returns without waiting for anything the source waits for. The
 * source is called on a utility thread, and the callback runs once, on a
 * thread of the runtime and never inside this call, with the source's result
 * or, when the source has not completed within `deadline`, as a failure. The
 * callback may start before this returns to its caller. */
[[nodiscard]] inline int begin(std::uint32_t geometry, kernarium_runtime_capture_callback callback,
    void* context, std::chrono::milliseconds deadline, const Source& source,
    Timer timer = startTimer) noexcept {
    if (callback == nullptr ||
        (geometry != KERNARIUM_RUNTIME_CAPTURE_SCANOUT &&
            geometry != KERNARIUM_RUNTIME_CAPTURE_PRESENTED)) {
        return -EINVAL;
    }
    const auto kind = geometry == KERNARIUM_RUNTIME_CAPTURE_PRESENTED
        ? uml::gpu::CaptureGeometry::presented
        : uml::gpu::CaptureGeometry::scanout;
    /* Everything that can throw is made before anything starts, so that a
     * refusal for want of memory leaves no deadline behind. */
    std::unique_ptr<std::shared_ptr<Request>> armed;
    std::unique_ptr<Job> job;
    try {
        auto request = std::make_shared<Request>(callback, context, kind);
        armed = std::make_unique<std::shared_ptr<Request>>(request);
        job = std::make_unique<Job>(Job{std::move(request), kind, source});
    } catch (...) {
        return -ENOMEM;
    }
    timer(deadline, armed.release(), [](void* held) {
        std::unique_ptr<std::shared_ptr<Request>> late(
            static_cast<std::shared_ptr<Request>*>(held));
        (*late)->fail();
    });
    dispatch_async_f(
        dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), job.release(), [](void* held) {
            std::unique_ptr<Job> queued(static_cast<Job*>(held));
            run(*queued);
        });
    return 0;
}

} // namespace kernarium::capture

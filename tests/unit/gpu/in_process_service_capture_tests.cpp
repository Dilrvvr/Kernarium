// SPDX-License-Identifier: GPL-2.0-or-later

/* The shipped service's capture and the hold of the guest's GPU. A held GPU
 * (the application in the background) is the request gate's, and a capture
 * follows that one rule: the service answers `gpuHeld` at once without asking
 * the display, and after the gate opens captures run as before. The permission
 * a capture takes before its GPU work is an entry of the same gate, so a hold
 * waits for a capture past its permission and a capture after a hold gets
 * none. */

#include "capture_admission.hpp"
#include "in_process_service.hpp"
#include "request_gate.hpp"
#include "require.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace {

using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureResult;
using uml::gpu::CaptureStatus;
using uml::gpu::RequestGate;
using uml::testing::require;

constexpr int skippedExitCode = 77;
constexpr auto limit = std::chrono::seconds(10);

/* One capture's completion: that it came once, from which thread, and what it
 * said. */
struct Answer {
    std::mutex mutex;
    std::condition_variable changed;
    int calls{};
    CaptureStatus status{CaptureStatus::captured};
    std::thread::id thread;
};

[[nodiscard]] CaptureStatus capture(
    uml::gpu::InProcessGpuService& service, CaptureGeometry geometry, const char* what) {
    Answer answer;
    const auto caller = std::this_thread::get_id();
    service.captureFrame(geometry, [&](CaptureResult result) {
        {
            std::lock_guard lock(answer.mutex);
            ++answer.calls;
            answer.status = result.status;
            answer.thread = std::this_thread::get_id();
        }
        answer.changed.notify_all();
    });
    std::unique_lock lock(answer.mutex);
    if (!answer.changed.wait_for(lock, limit, [&] { return answer.calls > 0; })) {
        std::fprintf(stderr, "service-capture: no completion: %s\n", what);
        require(false, "a capture never completed");
    }
    require(answer.thread != caller, "a capture was completed inside its own call");
    lock.unlock();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    lock.lock();
    require(answer.calls == 1, "a capture completed more than once");
    return answer.status;
}

/* The gate's permission: given while it is open, kept as an entry until it is
 * let go, refused once the gate is closed. */
void checkAdmission() {
    auto gate = std::make_shared<RequestGate>();
    const auto admit = uml::gpu::gateAdmission(gate);

    auto token = admit();
    require(token != nullptr, "an open gate refused a capture");
    /* A hold waits for the capture past its permission, as for a request. */
    require(!gate->hold(std::chrono::milliseconds(20)),
        "a hold did not wait for a capture that holds its permission");
    require(gate->held(), "the gate did not close");
    require(admit() == nullptr, "a closed gate gave a capture its permission");
    token.reset();
    require(gate->hold(std::chrono::milliseconds(100)),
        "a hold still waits after the capture let its permission go");
    gate->release();
    auto again = admit();
    require(again != nullptr, "an opened gate refused a capture");
    again.reset();
    require(!gate->held(), "a capture's permission closed the gate");

    /* Permissions of two captures at once are both entries. */
    auto first = admit();
    auto second = admit();
    require(first != nullptr && second != nullptr, "two permissions were not given");
    first.reset();
    require(
        !gate->hold(std::chrono::milliseconds(20)), "a hold did not wait for the second capture");
    second.reset();
    require(gate->hold(std::chrono::milliseconds(100)), "a hold waits for nothing");
}

} // namespace

int main() {
    checkAdmission();

    uml::gpu::InProcessGpuOptions options;
    options.displayMode = uml::gpu::DisplayMode::offscreen;
    options.vncPort = 0;
    options.deviceMemoryLimit = 4ULL << 30;
    options.width = 64;
    options.height = 64;
    std::unique_ptr<uml::gpu::InProcessGpuService> service;
    try {
        service = std::make_unique<uml::gpu::InProcessGpuService>(std::move(options));
    } catch (const std::exception& error) {
        std::fprintf(stderr, "renderer unavailable: %s; skipping\n", error.what());
        return skippedExitCode;
    }

    /* An open gate: the display answers (it has shown nothing yet). */
    require(capture(*service, CaptureGeometry::scanout, "open") == CaptureStatus::noFrame,
        "an open service did not ask its display");
    require(!service->requestsHeld(), "the service starts held");

    /* The application is leaving, or has left: nothing is asked of the
     * display, whichever geometry. */
    require(service->holdRequests(std::chrono::milliseconds(100)), "the hold did not take");
    require(service->requestsHeld(), "the hold did not close the gate");
    require(capture(*service, CaptureGeometry::scanout, "held scanout") == CaptureStatus::gpuHeld,
        "a held service took a scanout capture");
    require(capture(*service, CaptureGeometry::presented, "held picture") == CaptureStatus::gpuHeld,
        "a held service took a picture capture");

    /* Back in the foreground. */
    service->releaseRequests();
    require(capture(*service, CaptureGeometry::scanout, "released") == CaptureStatus::noFrame,
        "a released service did not ask its display again");
    return 0;
}

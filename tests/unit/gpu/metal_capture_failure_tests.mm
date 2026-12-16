// SPDX-License-Identifier: GPL-2.0-or-later

/* A scanout capture whose command buffer fails ends as `failed` at once, not
 * when its ten seconds run out, and leaves the next capture free (not `busy`).
 * The readback's own line about it names the capture, not the VNC display.
 * The GPU never fails a command buffer on demand, so this runs the
 * presentation in the test variant of the display library, whose readback can
 * be told that its next command buffers failed. */

#include "gpu_metal_test_support.hpp"
#include "metal_presentation.hpp"
#include "require.hpp"
#include "vnc_display_testing.hpp"

#import <Metal/Metal.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <unistd.h>

using uml::gpu::CaptureFrame;
using uml::gpu::CaptureGeometry;
using uml::gpu::CaptureStatus;
using uml::gpu::MetalPresentation;
using uml::gpu::MetalScanout;
using uml::testing::require;

namespace {

constexpr int skipped = 77;
constexpr std::uint32_t width = 64;
constexpr std::uint32_t height = 36;
constexpr auto limit = std::chrono::seconds(20);

/* One capture's answer. */
struct Answer {
    std::mutex mutex;
    std::condition_variable changed;
    int calls{};
    CaptureStatus status{CaptureStatus::captured};
    std::chrono::steady_clock::time_point at;
};

/* Takes a scanout capture, and says how it ended and how long that took. */
[[nodiscard]] CaptureStatus scanoutCapture(
    MetalPresentation& presentation, std::chrono::milliseconds& took) {
    Answer answer;
    const auto began = std::chrono::steady_clock::now();
    presentation.captureFrame(
        CaptureGeometry::scanout, {}, {}, [&](CaptureStatus status, CaptureFrame) {
            {
                std::lock_guard lock(answer.mutex);
                ++answer.calls;
                answer.status = status;
                answer.at = std::chrono::steady_clock::now();
            }
            answer.changed.notify_all();
        });
    std::unique_lock lock(answer.mutex);
    require(answer.changed.wait_for(lock, limit, [&] { return answer.calls > 0; }),
        "a capture never completed");
    took = std::chrono::duration_cast<std::chrono::milliseconds>(answer.at - began);
    return answer.status;
}

/* What the process wrote to its standard error while `work` ran. */
template <typename Work> [[nodiscard]] std::string standardErrorOf(Work work) {
    std::fflush(stderr);
    std::FILE* file = std::tmpfile();
    require(file != nullptr, "no temporary file");
    const int saved = dup(STDERR_FILENO);
    require(saved >= 0 && dup2(fileno(file), STDERR_FILENO) >= 0, "standard error was not moved");
    work();
    std::fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    std::rewind(file);
    std::string text;
    char buffer[256];
    while (std::fgets(buffer, sizeof buffer, file) != nullptr)
        text += buffer;
    std::fclose(file);
    return text;
}

int run() {
    std::unique_ptr<MetalPresentation> presentation;
    try {
        presentation = std::make_unique<MetalPresentation>(width, height);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "metal-capture-failure: skipped: %s\n", error.what());
        return skipped;
    }
    id<MTLDevice> device = (__bridge id<MTLDevice>)presentation->device();
    id<MTLTexture> texture = uml::gpu::testing::sharedTexture(device, width, height);
    uml::gpu::testing::fillTexture(texture, {10, 20, 30, 255});

    for (const bool flipped : {false, true}) {
        MetalScanout scanout = uml::gpu::testing::wholeScanout(texture, width, height, flipped);
        require(uml::gpu::presentAccepted(presentation->present(scanout)), "a scanout was refused");

        std::chrono::milliseconds took{};
        require(scanoutCapture(*presentation, took) == CaptureStatus::captured,
            "a capture before the failure was not taken");

        uml::gpu::testing::failNextReadbackCompletions(1);
        CaptureStatus status = CaptureStatus::captured;
        const auto text = standardErrorOf([&] { status = scanoutCapture(*presentation, took); });
        require(
            status == CaptureStatus::failed, "a failed command buffer did not fail the capture");
        require(took < std::chrono::seconds(3),
            "a failed command buffer was not answered until the capture's deadline");
        require(text.find("Capture Metal readback failed") != std::string::npos,
            "the readback's line does not name the capture");
        require(text.find("VNC") == std::string::npos, "a capture's failure names the VNC display");

        /* Not busy afterwards: the next capture is taken whole. */
        require(scanoutCapture(*presentation, took) == CaptureStatus::captured,
            "a capture after a failed one was not taken");
    }
    return 0;
}

} // namespace

int main() {
    @autoreleasepool {
        return run();
    }
}

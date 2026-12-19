// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <functional>

namespace uml::gpu {
class VncDisplay;
}

namespace uml::gpu::testing {

void failNextEventThreadStart() noexcept;
void eventThreadStartCheckpoint(std::uint16_t port);
[[nodiscard]] std::uint16_t failedEventThreadPort() noexcept;
void verifyPrivateMetalTextureReadback(VncDisplay& display);
void verifyScaledReadbackIsDamageBounded(VncDisplay& display);
void verifyClearDiscardsEarlierReadbacks(VncDisplay& display);
void verifyReadbackSettleAndShutdownAreBounded(VncDisplay& display);
void verifyDisplayP3IsConverted(VncDisplay& display);
void verifyTenBitFramesAreRounded(VncDisplay& display);
void verifyTenBitCpuFramesAreRoundedOnceWhenScaled(VncDisplay& display);

/* Holds every readback completion at its start, before it publishes, until
 * released, so a test can act while a readback is provably in flight. A held
 * completion gives up after a bounded wait rather than hang the test. */
void holdReadbackCompletions() noexcept;
void releaseReadbackCompletions() noexcept;
[[nodiscard]] unsigned heldReadbackCompletions() noexcept;
void readbackCompletionCheckpoint() noexcept;

/* Makes the next `count` readback completions find a failed command buffer,
 * whatever the GPU did, as one the host reports with an error status. */
void failNextReadbackCompletions(unsigned count) noexcept;
[[nodiscard]] bool consumeReadbackFailure() noexcept;

/* The steps of a capture that a test watches, and holds, to meet a display's
 * stop at an exact point. Each is reported on the thread that takes it, to the
 * observer a test sets, which may block (a held step gives up by itself). */
enum class CaptureStep : std::uint8_t {
    /* A capture is about to begin its GPU work: a scanout capture has
     * registered its readback, a picture has not yet checked that it is
     * wanted. On the capture's own queue. */
    beginning,
    /* A command buffer of a capture, or of a readback, is about to be
     * committed. */
    committing,
    /* The system has scheduled what a capture committed, before the capture
     * gives its permission back, on the capture's own queue. */
    scheduled,
    /* The GPU has finished the picture, on its completion thread. */
    completed,
    /* The picture's pixels are about to be copied out of its target, on the
     * capture's own queue. */
    copying,
    /* The file of a capture is about to be encoded, on the writer's host
     * queue: the capture's GPU work is over and its file is not written. */
    encoding,
};
void setCaptureObserver(std::function<void(CaptureStep)> observer) noexcept;
void captureStep(CaptureStep step) noexcept;

} // namespace uml::gpu::testing

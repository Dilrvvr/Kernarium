// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "capture_writer.hpp"
#include "display.hpp"
#include "display_geometry.hpp"
#include "present_pacer.hpp"
#include "scanout_framebuffer.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>

namespace uml::gpu {

struct MetalPresentationState;

/* Where the newest frame lands in a view's drawable: the size of the display
 * as the view shows it (the guest's frame, turned the way the user turned it),
 * the turn, and the aspect-fit rectangle that display fills, in drawable
 * pixels from the top left. The rest of the drawable is the clear colour. */
struct PresentedGeometry final {
    DisplaySize content;
    DisplayRotation rotation {DisplayRotation::upright};
    AspectFitRectangle viewport;
};

/* A frame's capture, made once the GPU has finished reading it: its status,
 * and for `captured` the pixels the capture owns. */
using FrameCaptureCompletion = std::function<void(CaptureStatus, CaptureFrame)>;

/* What a draw left owed. `unavailable`: the newest frame is owed and the view
 * had no drawable or render pass to draw it into (a transient failure), so it
 * is neither shown nor retired, and with no later frame nothing asks for it
 * again; a caller that paces its draws draws again. `done`: nothing is owed,
 * or the frame is shown or in flight, or it was retired. */
enum class DrawResult : std::uint8_t {
    done,
    unavailable,
};

/* A draw's result, and for an `unavailable` one how long the request for the
 * drawable blocked the calling thread (a layer waits up to a second for a
 * drawable that the display holds): that time alone, not a wait for any lock
 * of the presentation and not the setting up of the render pass. A caller
 * that draws again counts it, because each retry pays it again. `frame` is
 * the frame the draw claimed (0 when it claimed none): the frame whose
 * budget the wait is counted against. */
struct DrawOutcome {
    DrawResult result {DrawResult::done};
    double drawableWaitSeconds {};
    std::uint64_t frame {};

    DrawOutcome() = default;
    DrawOutcome(DrawResult drawResult, double waitSeconds = 0.0, std::uint64_t claimed = 0) noexcept
        : result(drawResult)
        , drawableWaitSeconds(waitSeconds)
        , frame(claimed)
    {
    }
};

// Common newest-frame-wins Metal timeline used by the AppKit and UIKit shells.
// Objective-C and Metal types remain inside the implementation.
class MetalPresentation final {
public:
    MetalPresentation(std::uint32_t width, std::uint32_t height);
    ~MetalPresentation();

    MetalPresentation(const MetalPresentation&) = delete;
    MetalPresentation& operator=(const MetalPresentation&) = delete;

    void setRedrawCallback(std::function<void()> callback);
    [[nodiscard]] void* device() const noexcept;
    [[nodiscard]] ScanoutFramebuffer& framebuffer() noexcept;
    [[nodiscard]] const ScanoutFramebuffer& framebuffer() const noexcept;
    [[nodiscard]] bool resize(
        std::uint32_t width,
        std::uint32_t height,
        bool requestRedraw = true) noexcept;
    [[nodiscard]] DisplayRotation rotation() const noexcept;
    /* Rotates only host presentation. The guest scanout dimensions and
     * contents remain unchanged. */
    [[nodiscard]] bool setRotation(DisplayRotation rotation) noexcept;
    /* Re-present the latest guest content after the host drawable changes.
     * This is independent of the guest frame timeline and therefore must not
     * make a later guest frame look superseded. */
    void drawableSizeChanged() noexcept;
    /* The framebuffer's image shown again, as it is: a clear or a new guest
     * mode. It keeps the colour the last frame described. A frame with no
     * pixels (a new mode's first) has no colour: the window's layer keeps the
     * tag it has, so that a blank frame does not turn a wide display twice,
     * and the mirror and a capture read it as sRGB (a resize sets that). */
    void publishCpuFrame() noexcept;
    /* A new CPU frame whose description is `description`: the colour of the
     * whole framebuffer from now on (see frame_colour.hpp). A default
     * description is the sRGB frame every display always showed. */
    void publishCpuFrame(const FrameDescription& description) noexcept;
    /* A new CPU frame as one step: `write` changes the framebuffer and
     * answers whether it did (nothing is published when it did not), and the
     * frame's description is published with it. No draw, mirror frame or
     * capture sees the new pixels under the old description, or the old
     * pixels under the new one. `write` runs on the caller's thread with
     * the presentation's lock held: it must not call the presentation. An
     * exception of `write` leaves the frame as it was and reaches the
     * caller. */
    [[nodiscard]] bool updateCpuFrame(
        const FrameDescription& description,
        const std::function<bool(ScanoutFramebuffer&)>& write);
    [[nodiscard]] PresentOutcome present(
        const MetalScanout& scanout) noexcept;
    /* `budget` is what the draw may still wait for a drawable: it asks the
     * view for one only while the frame it claims has budget left. */
    DrawOutcome draw(
        void* nativeView,
        DrawableBudget budget = DrawableBudget::unlimited()) noexcept;
    /* The same into the next drawable of a CAMetalLayer, which need belong to
     * no window and then has no display link to ask for a frame: whoever owns
     * the layer calls this from the redraw callback. */
    void drawLayer(void* metalLayer) noexcept;
    /* Where draw() puts the newest frame in a drawable of this size, from the
     * presentation's current content and rotation; nothing for a drawable
     * with no area. A capture of the presented geometry places the frame
     * with this and nothing else. */
    [[nodiscard]] std::optional<PresentedGeometry> presentedGeometry(
        DisplaySize drawable) const noexcept;
    /* Reads the newest frame, as the guest's own pixels (`scanout`: its own
     * size, top row first, with the texture's codes, ten bits when the glass
     * shows ten; none of the user's turn) or as the view shows them
     * (`presented`: the same pass and viewport as draw() into a BGRA8 target
     * of `drawable`'s size, so at 8 bits, the one rounding the glass makes of
     * a frame of ten). It changes nothing the presentation shows. One capture
     * runs at a time; the next is refused with `busy`. This call only books
     * the capture and returns: the frame is read, copied and drawn on the
     * capture's own thread and queue, never the caller's and never the
     * view's. The completion runs exactly once, on a host thread (a refusal
     * may run it before this returns), and a capture the GPU never finishes
     * completes as `failed` after ten seconds, as does one whose command
     * buffer fails, at once. A scanout capture is `noFrame` while the
     * presentation holds no pixels of the guest's (nothing shown yet, or the
     * display cleared); a presented one then is the black the view shows. A
     * drawable with no area, or larger than a display can be, is
     * `notOnScreen`. `admit` is asked right before the capture's first GPU
     * work, and the permission it gives is kept until that work is
     * committed; a capture it refuses completes as `gpuHeld` having begun
     * none. Memory the capture took is released when it ends. */
    void captureFrame(
        CaptureGeometry geometry,
        DisplaySize drawable,
        CaptureAdmission admit,
        FrameCaptureCompletion done) noexcept;
    /* captureFrame() to a written file: the frame is encoded on a host queue
     * (encodeCaptureLater) and `done` is given the PNG, or the reason there
     * is none. The capture is busy until that file is written: a capture asked
     * for before then is refused with `busy` at once, with no frame read and
     * no GPU work begun, so two files are never made at the same time. */
    void captureFile(CaptureGeometry geometry, DisplaySize drawable, CaptureAdmission admit,
        CaptureCompletion done) noexcept;
    [[nodiscard]] DisplayStatistics statistics() const noexcept;
    void recordCpuFallbackFrame() noexcept;
    /* A CPU update of the guest's pixels was accepted: one offered frame
     * (DisplayStatistics::offeredFrames), counted before the frame is
     * published. A direct scanout counts itself in present(). */
    void recordGuestUpdate() noexcept;
    /* How long shutdown() waits for the frame that is on the GPU. */
    static constexpr std::chrono::milliseconds shutdownFrameWait {2000};
    /* Waits, for at most `timeout`, until nothing of this presentation is on
     * the host GPU (the frame of the view, a frame of the mirror, a capture's
     * picture or readback); whether nothing is. It stops nothing: the exit
     * that unwinds no destructor settles the presentation with it. */
    [[nodiscard]] bool settle(std::chrono::milliseconds timeout) noexcept;
    void shutdown() noexcept;

private:
    std::shared_ptr<MetalPresentationState> state_;
};

} // namespace uml::gpu

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "capture_writer.hpp"
#include "colour_capability.hpp"
#include "context_memory_ledger.hpp"
#include "protocol.hpp"
#include "reclaim_wait.hpp"
#include "../input/vnc/vnc_input.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>

namespace uml::gpu {

enum class DisplayMode {
    vnc,
    native,
    /* The native display's presentation into a Metal layer that belongs to
     * no window, on macOS. See OffscreenDisplayOptions. */
    offscreen,
};

/* What DisplayMode::offscreen presents into and keeps alive. A window and a
 * screen are the things a measurement run cannot have: the iPad allocates the
 * memory of its presentation (drawables of the view's size and, in Picture in
 * Picture, the pool of the frame mirror) and a run on a Mac with a VNC
 * display allocates none of it. The offscreen display makes the same
 * allocations with nothing to show them on, takes no input, and presents each
 * guest frame as it arrives, since there is no display to pace it. */
struct OffscreenDisplayOptions {
    /* The drawables' size in pixels: the size of the view the iPad shows the
     * guest in. Zero in either dimension keeps the display's own size. */
    std::uint32_t drawableWidth {};
    std::uint32_t drawableHeight {};
    /* The frame mirror (frame_tap.hpp) that Picture in Picture runs, kept
     * running at this width and rate with a receiver that holds the last two
     * frames, as Picture in Picture's display layer does.
     * Zero in either leaves the mirror off, as it is without Picture in
     * Picture. */
    std::uint32_t mirrorWidth {};
    std::uint32_t mirrorFramesPerSecond {};

    [[nodiscard]] bool operator==(const OffscreenDisplayOptions&) const =
        default;
};

/* What a guest's scanout says its frames hold, from the colour extension's
 * SET_SCANOUT_DESCRIPTION (kernel/common/gpu/virtio_gpu_uml.h): the DRM
 * colorimetry its connector committed and the HDR_OUTPUT_METADATA it
 * committed with it, if any. A guest without the extension, and one that has
 * not described a frame since its device was reset or its features were
 * negotiated again, has the default value, which is sRGB SDR; one that
 * resumed from a suspend keeps the description it had. The device keeps one
 * per scanout and hands the one in force at a frame's flush, not at the next
 * description command, to the display with that frame, in the call that
 * publishes its pixels (update, or MetalScanout::description). The display
 * keeps no description of its own between frames: whatever a guest before
 * this one left, this one's first frame carries its own. Each display shows a
 * frame in the colour space the description names (frame_colour.hpp): a frame
 * with no description, or one of sRGB SDR, exactly as it always was. */
struct FrameDescription {
    /* A DRM_MODE_COLORIMETRY_* value; 0 is Default, which is sRGB. */
    std::uint32_t colorimetry {};
    /* The guest committed an HDR_OUTPUT_METADATA blob with the frame. */
    bool hasMetadata {};
    /* hdr_metadata_infoframe's EOTF: 0 traditional gamma SDR, 1 traditional
     * gamma HDR, 2 SMPTE ST 2084 (PQ), 3 hybrid log-gamma. */
    std::uint8_t eotf {};
    /* The primaries' x and y, then the white point's, in units of 0.00002. */
    std::array<std::array<std::uint16_t, 2>, 3> displayPrimaries {};
    std::array<std::uint16_t, 2> whitePoint {};
    /* In cd/m2, the minimum in 0.0001 cd/m2. */
    std::uint16_t maxDisplayMasteringLuminance {};
    std::uint16_t minDisplayMasteringLuminance {};
    std::uint16_t maxCll {};
    std::uint16_t maxFall {};

    [[nodiscard]] bool operator==(const FrameDescription&) const = default;

    /* Metadata with the SDR EOTF describes an SDR frame, as no metadata
     * does. */
    [[nodiscard]] constexpr bool hdr() const noexcept
    {
        return hasMetadata && eotf != 0;
    }
};

struct MetalScanout {
    void* texture {};
    std::uint32_t sourceWidth {};
    std::uint32_t sourceHeight {};
    std::uint32_t sourceX {};
    std::uint32_t sourceY {};
    std::uint32_t width {};
    std::uint32_t height {};
    std::uint32_t damageX {};
    std::uint32_t damageY {};
    std::uint32_t damageWidth {};
    std::uint32_t damageHeight {};
    /* The texture stores the image bottom row first. */
    bool flipped {};
    /* What the guest said this frame holds. */
    FrameDescription description {};
    /* The glass may show a texture of 10-bit pixels at ten bits. A scanout the
     * guest declared in an 8-bit format is shown at 8 bits whatever its
     * texture holds: only a scanout the guest declared with a 10-bit format
     * has the right to the drawable's. */
    bool tenBitAllowed {true};
};

/* A direct presentation either cannot be expressed by this display at all, or
 * it was accepted. Acceptance is deliberately two outcomes: the guest must not
 * distinguish them, because a dropped frame is a normal result of rendering
 * faster than the host presents, and treating it as a failure would send the
 * scanout flush down the CPU readback path that this decoupling exists to
 * avoid. */
enum class PresentOutcome {
    unsupported,
    presented,
    dropped,
};

[[nodiscard]] constexpr bool presentAccepted(PresentOutcome outcome) noexcept
{
    return outcome != PresentOutcome::unsupported;
}

/* Guest and host rendering are independent timelines once a display accepts
 * direct presentation, so their frame counts are reported separately rather
 * than as one rate. */
struct DisplayStatistics {
    /* Scanout flushes the guest offered to this display. */
    std::uint64_t guestFrames {};
    /* Frames the host actually finished presenting. */
    std::uint64_t presentedFrames {};
    /* Guest frames retired without ever being presented, because a newer one
     * replaced them or no free surface was available. */
    std::uint64_t droppedFrames {};
    /* Guest frames that could not use direct presentation and took the CPU
     * readback path instead. */
    std::uint64_t cpuFallbackFrames {};
    /* Guest updates the display accepted, each once, however it is shown: a
     * direct Metal texture, a 2-D resource's CPU update or a readback. The
     * counters above are not that count (guestFrames counts direct attempts
     * the display refused, and neither of the others counts a 2-D update), so
     * it is what the 120 Hz display link paces by. */
    std::uint64_t offeredFrames {};
    /* What showing a Display P3 frame cost, which a display that has shown
     * only sRGB frames reports as zero (frame_colour.hpp): the writes of the
     * glass layer's colour space (one when the frames turn to P3 and one when
     * they turn back, never one a frame), the frame mirror's buffers tagged
     * Display P3 (one for each P3 frame it mirrors), and the frames the
     * display converted to sRGB itself, as a VNC display must. */
    std::uint64_t colourLayerWrites {};
    std::uint64_t colourTapWrites {};
    std::uint64_t convertedFrames {};
    /* What showing ten bits cost, which a display that has shown only 8-bit
     * frames reports as zero: the frames drawn from a 10-bit source, the
     * writes of the glass layer's pixel format (one when the frames turn to
     * ten bits and one when they turn back, never one a frame), and the
     * scanout passes of the glass (one a drawn frame, whichever depth), and
     * the builds of the pass that draws into a 10-bit drawable (one, made
     * when the first frame of ten bits arrives, never in an 8-bit run). */
    std::uint64_t tenBitFrames {};
    std::uint64_t drawableFormatWrites {};
    std::uint64_t scanoutPasses {};
    std::uint64_t tenBitPassBuilds {};
};

class Display {
public:
    virtual ~Display() = default;

    Display(const Display&) = delete;
    Display& operator=(const Display&) = delete;

    [[nodiscard]] virtual std::uint32_t width() const noexcept = 0;
    [[nodiscard]] virtual std::uint32_t height() const noexcept = 0;
    /* The refresh rate, in hertz, that the host grants the display's one mode
     * for this run: 60, or 120 on a display that was asked for the 120 Hz
     * mode, whose screen and size the host checked once, before the guest
     * booted, and that paces its presents from a display link at the rate the
     * guest renders at (present_pacer.hpp). Any other value is the 60 Hz mode.
     * It is the highest rate the mode can have and does not change while the
     * display lives. The mode the guest is shown at a moment has the rate its
     * size's EDID timing states (statedRefreshRate in edid_timing.hpp): a size
     * whose 120 Hz clock the EDID cannot state is a 60 Hz mode while that size
     * lasts, and one whose 60 Hz clock it cannot state has the rate of the
     * largest clock. */
    [[nodiscard]] virtual std::uint32_t refreshRate() const noexcept
    {
        return 60;
    }
    /* The device tells the display the rate of the mode it just stated to the
     * guest (the EDID of the size the display has now: 120, 60, or the rate of
     * the largest clock for a size beyond it), so that a display that paces by
     * the mode follows it across a resize. */
    virtual void noteModeRefreshRate(std::uint32_t) noexcept {}
    /* What the display tells its guest it can show (colour_capability.hpp).
     * The sRGB display the guest has always seen unless the run states
     * otherwise, before the guest starts; read from any thread. */
    void setColourOptions(const DisplayColourOptions& options) noexcept
    {
        colourOptions_.store(packColour(options), std::memory_order_release);
    }
    [[nodiscard]] DisplayColourOptions colourOptions() const noexcept
    {
        return unpackColour(colourOptions_.load(std::memory_order_acquire));
    }
    /* Native AppKit/UIKit surfaces publish resize readiness from the UI
     * thread. The transport drains and applies it on its GPU owner thread. */
    [[nodiscard]] virtual int resizeEventDescriptor() const noexcept
    {
        return -1;
    }
    [[nodiscard]] virtual bool drainResizeEvent() { return false; }
    /* SET_SCANOUT is the point at which a guest mode becomes active. Native
     * displays keep that content geometry separate from their host-preferred
     * mode so either side can resize without distorting the other. Returning
     * false rejects the modeset when presentation storage cannot be prepared
     * transactionally. */
    [[nodiscard]] virtual bool guestScanoutChanged(
        std::uint32_t,
        std::uint32_t) noexcept
    {
        return true;
    }
    /* A new guest boot seeds presentation from the latest settled host
     * geometry while retaining the configured host-to-guest policy. */
    virtual void resetGuestSession() noexcept {}
    /* Waits, for at most `timeout`, until the display has no frame on the
     * host GPU; whether it has none. It stops nothing. The process's end that
     * unwinds no destructor calls it so that the host's kernel has no
     * presentation command buffer left to finish; a display that presents
     * through no queue of its own has none. */
    [[nodiscard]] virtual bool settleFrames(
        std::chrono::milliseconds timeout) noexcept
    {
        (void)timeout;
        return true;
    }
    /* Serialize a guest config notification against the beginning of an
     * interactive host transition. A successful claim remains held until the
     * transport calls releaseResizeNotification(). */
    [[nodiscard]] virtual bool claimResizeNotification() noexcept
    {
        return true;
    }
    virtual void releaseResizeNotification() noexcept {}
    [[nodiscard]] virtual std::optional<std::uint16_t> vncPort() const noexcept
    {
        return std::nullopt;
    }
    virtual void clear() noexcept = 0;
    /* Whether the guest has its primary scanout on. The device sets it when
     * the guest binds a resource to the scanout and clears it when the guest
     * unbinds it, which an Android screen turning off does through its
     * disabled CRTC, and when the guest is reset or gone. It is read from
     * any thread, by the application waiting for a guest's screen to go off. */
    [[nodiscard]] bool guestScanoutActive() const noexcept
    {
        return guestScanoutActive_.load(std::memory_order_acquire);
    }
    void setGuestScanoutActive(bool active) noexcept
    {
        if (!active)
            guestScanoutMode_.store(0, std::memory_order_release);
        guestScanoutActive_.store(active, std::memory_order_release);
    }
    /* The size in pixels of the guest's primary scanout, which is the area a
     * pointer position is relative to: the device sets it whenever the guest
     * binds a resource to the scanout, and it is gone with the scanout
     * (setGuestScanoutActive(false)). Read from any thread. */
    struct GuestScanoutMode {
        std::uint32_t width {};
        std::uint32_t height {};
    };
    void setGuestScanoutMode(
        std::uint32_t width, std::uint32_t height) noexcept
    {
        guestScanoutMode_.store(
            static_cast<std::uint64_t>(width) << 32U | height,
            std::memory_order_release);
    }
    [[nodiscard]] std::optional<GuestScanoutMode> guestScanoutMode()
        const noexcept
    {
        const auto mode = guestScanoutMode_.load(std::memory_order_acquire);
        if (mode == 0)
            return std::nullopt;
        return GuestScanoutMode {
            .width = static_cast<std::uint32_t>(mode >> 32U),
            .height = static_cast<std::uint32_t>(mode),
        };
    }
    /* Told how many clients the display has whenever that changes, on the
     * thread that serves them: a VNC display counts its connected clients,
     * and a display with no clients never reports. A null observer clears
     * it. The observer must return promptly and must not call back into the
     * display; once this returns no call to the old one is running. */
    using ClientObserver = std::function<void(std::uint32_t clients)>;
    void setClientObserver(ClientObserver observer)
    {
        std::lock_guard lock(observerMutex_);
        clientObserver_ = std::move(observer);
    }
    /* Publishes the pixels of one flush. The description is the one of the
     * frame they belong to; a display that shows frames differently for it
     * keeps it with the pixels it holds, so that it never holds the pixels of
     * one frame with the description of another. A call that does not publish
     * (a readback that failed never reaches it) changes neither. */
    virtual void update(
        std::span<const std::uint8_t> source,
        std::uint32_t sourceWidth,
        std::uint32_t sourceHeight,
        std::size_t sourceRowBytes,
        protocol::GpuFormat sourceFormat,
        std::uint32_t sourceX,
        std::uint32_t sourceY,
        std::uint32_t destinationX,
        std::uint32_t destinationY,
        std::uint32_t width,
        std::uint32_t height,
        const FrameDescription& description) = 0;
    virtual void fillSelfTestPattern() = 0;
    /* Apple renderer backends expose a scanout as the native MTLTexture they
     * already render into. The opaque pointer keeps AppKit, UIKit, and
     * Objective-C types out of the platform-neutral device contract. */
    [[nodiscard]] virtual PresentOutcome presentMetal(
        const MetalScanout& scanout) noexcept
    {
        (void)scanout;
        return PresentOutcome::unsupported;
    }
    /* Captures the newest frame the display holds as a PNG file
     * (capture_writer.hpp) and completes `done` exactly once, from a host
     * utility queue and never inside this call. A display that holds no frame
     * it can read, such as the VNC display, completes with `noFrame`. The
     * capture asks `admit` right before it begins GPU work and completes with
     * `gpuHeld`, having begun none, when it is refused; an empty `admit`
     * asks nothing. Any thread, and the call itself only queues the work: it
     * waits for no frame, texture or lock of the display. */
    virtual void captureFrame(
        CaptureGeometry geometry, CaptureAdmission admit,
        CaptureCompletion done) noexcept
    {
        (void)admit;
        completeCaptureLater(
            CaptureStatus::noFrame, CaptureEncoding {}, geometry,
            std::move(done));
    }
    /* A native display can switch from direct GPU presentation to CPU
     * fallback after prior frames never populated its CPU framebuffer. */
    [[nodiscard]] virtual bool needsFullCpuFallback() const noexcept
    {
        return false;
    }
    /* The same for the frame that `next` describes, which the caller is about
     * to read: a display that holds the frames before it in one colour class
     * needs a frame of another class whole, since the part of the image an
     * update leaves alone is in the old class. */
    [[nodiscard]] virtual bool needsFullCpuFallbackFor(
        const FrameDescription& next) const noexcept
    {
        (void)next;
        return needsFullCpuFallback();
    }
    /* Counters for the guest and host timelines. A display that never presents
     * directly still counts the guest frames it was offered. */
    [[nodiscard]] virtual DisplayStatistics statistics() const noexcept
    {
        return {};
    }
    /* The device records its own CPU readback frames here, because only the
     * device knows a direct presentation was refused. */
    virtual void recordCpuFallbackFrame() noexcept {}
    /* The device counts here each time it tells the guest that the host GPU
     * has no room for a graphics allocation: a refusal that the host's
     * reclaim and retry did not avoid, because only the device knows what the
     * guest was answered. Like the frame counters it belongs to the display,
     * so a guest that restarts does not reset it. Read from any thread. */
    void recordMemoryRefusal() noexcept
    {
        memoryRefusals_.fetch_add(1, std::memory_order_relaxed);
        /* A guest that asked to hear of refusals is told through the
         * ledger's observer. */
        graphicsLedger_.notify();
    }
    [[nodiscard]] std::uint64_t memoryRefusals() const noexcept
    {
        return memoryRefusals_.load(std::memory_order_relaxed);
    }
    /* A refused allocation waits for the guest's reclaimer (ReclaimWait).
     * The guest is told of it as of a refusal, at once, so its reclaimer
     * acts; the application's count, memoryRefusals(), holds only the
     * refusals the guest was answered with. */
    void recordMemoryWait() noexcept
    {
        memoryWaits_.fetch_add(1, std::memory_order_relaxed);
        graphicsLedger_.notify();
    }
    [[nodiscard]] std::uint64_t memoryWaits() const noexcept
    {
        return memoryWaits_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] ReclaimWait& reclaimWait() noexcept { return reclaimWait_; }
    /* What the guest's contexts hold of the host GPU's memory, by process.
     * The device keeps it for as long as its guest runs, and clears it when
     * that guest is gone; it lives here because the display outlives the
     * connection and any thread may read it. */
    [[nodiscard]] ContextMemoryLedger& graphicsLedger() noexcept
    {
        return graphicsLedger_;
    }
    [[nodiscard]] const ContextMemoryLedger& graphicsLedger() const noexcept
    {
        return graphicsLedger_;
    }

    /* Whether a reclaimer in the guest acts on the memory reports the device
     * sends (the Virtio-GPU memory report's GUEST_RECLAIMS flag), so the
     * host's own reclaimer stands down. The device sets it with each query of
     * the guest and clears it when the connection ends; it lives here because
     * the display outlives the connection and any thread reads it. */
    void setGuestReclaims(bool reclaims) noexcept
    {
        guestReclaims_.store(reclaims, std::memory_order_relaxed);
    }
    [[nodiscard]] bool guestReclaims() const noexcept
    {
        return guestReclaims_.load(std::memory_order_relaxed);
    }
    /* The least a process holds, and how long it has been quiet, for the
     * guest's reclaimer to end it: the terms of the guest's last query. */
    void setGuestReclaimTerms(
        std::uint64_t minimumBytes, std::uint32_t minimumIdleMs) noexcept
    {
        reclaimMinimumBytes_.store(minimumBytes, std::memory_order_relaxed);
        reclaimMinimumIdleMs_.store(minimumIdleMs, std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t guestReclaimMinimumBytes() const noexcept
    {
        return reclaimMinimumBytes_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::chrono::milliseconds guestReclaimMinimumIdle()
        const noexcept
    {
        return std::chrono::milliseconds {
            reclaimMinimumIdleMs_.load(std::memory_order_relaxed)};
    }

protected:
    Display() = default;

    /* For a display whose clients come and go. */
    void reportClients(std::uint32_t clients) noexcept
    {
        std::lock_guard lock(observerMutex_);
        if (clientObserver_)
            clientObserver_(clients);
    }

private:
    /* The colour options in one word: bit 0 W, 1 E, 2 offers the 10-bit
     * formats, 3 passes low headroom, 4-5 the transfer, 6 a run that states
     * W, 8-15 CV. */
    static constexpr std::uint32_t packColour(
        const DisplayColourOptions& options) noexcept
    {
        const auto& capability = options.capability;
        return (capability.wide ? 1U : 0U) | (capability.hdr ? 2U : 0U) |
            (options.test.offerScanout10Bit ? 4U : 0U) |
            (options.test.allowLowHeadroom ? 8U : 0U) |
            (options.wideRun ? 64U : 0U) |
            (static_cast<std::uint32_t>(capability.transfer) << 4U) |
            (static_cast<std::uint32_t>(capability.luminanceCode) << 8U);
    }
    static constexpr DisplayColourOptions unpackColour(
        std::uint32_t word) noexcept
    {
        return {
            .capability = {
                .wide = (word & 1U) != 0,
                .hdr = (word & 2U) != 0,
                .luminanceCode = static_cast<std::uint8_t>(word >> 8U),
                .transfer = static_cast<HdrTransfer>((word >> 4U) & 3U),
            },
            .test = {
                .offerScanout10Bit = (word & 4U) != 0,
                .allowLowHeadroom = (word & 8U) != 0,
            },
            .wideRun = (word & 64U) != 0,
        };
    }

    std::atomic<std::uint32_t> colourOptions_ {
        packColour(DisplayColourOptions {})};
    std::atomic_bool guestScanoutActive_ {};
    /* Width in the high word and height in the low one; zero when none. */
    std::atomic<std::uint64_t> guestScanoutMode_ {};
    std::mutex observerMutex_;
    ClientObserver clientObserver_;
    std::atomic_bool guestReclaims_ {};
    std::atomic<std::uint64_t> reclaimMinimumBytes_ {};
    std::atomic<std::uint32_t> reclaimMinimumIdleMs_ {};
    std::atomic<std::uint64_t> memoryRefusals_ {};
    std::atomic<std::uint64_t> memoryWaits_ {};
    ContextMemoryLedger graphicsLedger_;
    ReclaimWait reclaimWait_;
};

[[nodiscard]] std::unique_ptr<Display> makeDisplay(
    DisplayMode mode,
    const std::string& vncBindAddress,
    std::uint16_t vncPort,
    std::string vncPassword,
    std::uint32_t width,
    std::uint32_t height,
    uml::input::vnc::VncInputSink inputSink = {},
    void* nativeView = nullptr,
    uml::input::vnc::PointerMode pointerMode =
        uml::input::vnc::PointerMode::mouse,
    std::uint32_t maximumDimension = protocol::maximumDisplayDimension,
    bool autoResizeGuest = true,
    OffscreenDisplayOptions offscreen = {},
    std::uint32_t refreshRate = 60);

} // namespace uml::gpu

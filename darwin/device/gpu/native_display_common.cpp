// SPDX-License-Identifier: GPL-2.0-or-later

#include "native_display.hpp"

#include "native_display_state.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace uml::gpu {

NativeDisplayStateCore::NativeDisplayStateCore(
    std::uint32_t width,
    std::uint32_t height,
    std::uint32_t maximumDimension,
    bool autoResizeGuest)
    : presentation(
          DisplayResizeNotifier::clampDimension(width, maximumDimension),
          DisplayResizeNotifier::clampDimension(height, maximumDimension))
    , resizeNotifier(width, height, maximumDimension)
    , geometryPolicy(
          DisplayResizeNotifier::clampDimension(width, maximumDimension),
          DisplayResizeNotifier::clampDimension(height, maximumDimension),
          autoResizeGuest)
{
}

bool NativeDisplayStateCore::drainResizeEvent()
{
    std::lock_guard lock(resizeLifecycleMutex);
    const auto size = resizeNotifier.drain();
    if (resizeInProgress.load(std::memory_order_acquire))
        return false;
    const bool changed = geometryPolicy.hostSizeSettled(
        size.width, size.height);
    resizeCommitPending.store(false, std::memory_order_release);
    return changed;
}

std::optional<std::uint32_t> displayDimension(
    double dimension,
    std::uint32_t maximum) noexcept
{
    if (!std::isfinite(dimension) || dimension < 1.0)
        return std::nullopt;
    return static_cast<std::uint32_t>(std::min<double>(
        std::floor(dimension), maximum));
}

NativeDisplay::NativeDisplay(std::shared_ptr<NativeDisplayStateCore> state)
    : state_(std::move(state))
{
    if (!state_)
        throw std::invalid_argument("a native display needs a state");
}

NativeDisplay::~NativeDisplay()
{
    state_->shutdown();
}

std::uint32_t NativeDisplay::width() const noexcept
{
    return state_->geometryPolicy.advertisedSize().width;
}

std::uint32_t NativeDisplay::height() const noexcept
{
    return state_->geometryPolicy.advertisedSize().height;
}

std::uint32_t NativeDisplay::refreshRate() const noexcept
{
    return state_->refreshRate();
}

void NativeDisplay::noteModeRefreshRate(std::uint32_t rate) noexcept
{
    state_->modeRefreshRateNoted(rate);
}

int NativeDisplay::resizeEventDescriptor() const noexcept
{
    return state_->resizeNotifier.descriptor();
}

bool NativeDisplay::drainResizeEvent()
{
    return state_->drainResizeEvent();
}

bool NativeDisplay::guestScanoutChanged(
    std::uint32_t width,
    std::uint32_t height) noexcept
{
    return state_->guestScanoutChanged(width, height);
}

void NativeDisplay::resetGuestSession() noexcept
{
    state_->resetGuestSession();
}

bool NativeDisplay::claimResizeNotification() noexcept
{
    state_->resizeLifecycleMutex.lock();
    if (!state_->geometryPolicy.autoResizeGuestEnabled() ||
        state_->resizeInProgress.load(std::memory_order_acquire) ||
        state_->resizeCommitPending.load(std::memory_order_acquire)) {
        state_->resizeLifecycleMutex.unlock();
        return false;
    }
    return true;
}

void NativeDisplay::releaseResizeNotification() noexcept
{
    state_->resizeLifecycleMutex.unlock();
}

void NativeDisplay::clear() noexcept
{
    (void)state_->presentation.updateCpuFrame(
        FrameDescription {}, [](ScanoutFramebuffer& framebuffer) {
            framebuffer.clear();
            return true;
        });
}

void NativeDisplay::update(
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
    const FrameDescription& description)
{
    /* The pixels and the description are one frame: neither is visible to a
     * draw, a mirror frame or a capture without the other. An empty
     * rectangle changes neither. */
    const bool published = state_->presentation.updateCpuFrame(
        description, [&](ScanoutFramebuffer& framebuffer) {
            const auto rectangle = framebuffer.update(
                source,
                sourceWidth,
                sourceHeight,
                sourceRowBytes,
                sourceFormat,
                sourceX,
                sourceY,
                destinationX,
                destinationY,
                width,
                height);
            return rectangle.width != 0 && rectangle.height != 0;
        });
    if (published)
        state_->presentation.recordGuestUpdate();
}

void NativeDisplay::fillSelfTestPattern()
{
    /* A self-test pattern is an sRGB picture, whatever the last guest frame
     * was. */
    (void)state_->presentation.updateCpuFrame(
        FrameDescription {}, [](ScanoutFramebuffer& framebuffer) {
            framebuffer.fillSelfTestPattern();
            return true;
        });
}

PresentOutcome NativeDisplay::presentMetal(
    const MetalScanout& scanout) noexcept
{
    return state_->presentation.present(scanout);
}

void NativeDisplay::captureFrame(
    CaptureGeometry geometry,
    CaptureAdmission admit,
    CaptureCompletion done) noexcept
{
    /* The frame's encoding is the one its description named when the
     * presentation took the frame (frame_colour.hpp); a capture that made no
     * frame states the sRGB default. */
    auto finish = [geometry, done = std::move(done)](
                      CaptureStatus status, CaptureFrame frame) mutable {
        const CaptureEncoding encoding = frame.encoding;
        if (status == CaptureStatus::captured) {
            encodeCaptureLater(
                std::move(frame), encoding, geometry, std::move(done));
        } else {
            completeCaptureLater(status, encoding, geometry, std::move(done));
        }
    };
    if (geometry == CaptureGeometry::scanout) {
        state_->presentation.captureFrame(
            geometry, {}, std::move(admit), std::move(finish));
        return;
    }
    /* The presented picture is the view's, so the view says first whether it
     * shows and how large its drawable is: the one thing read on the thread
     * that owns the view. The capture itself only books its work there; the
     * frame is read, copied and drawn on the capture's own thread. */
    state_->captureDrawableSize(
        [state = state_, geometry, admit = std::move(admit),
            finish = std::move(finish)](
            std::optional<DisplaySize> drawable) mutable {
            if (!drawable) {
                finish(CaptureStatus::notOnScreen, {});
                return;
            }
            state->presentation.captureFrame(
                geometry, *drawable, std::move(admit), std::move(finish));
        });
}

DisplayStatistics NativeDisplay::statistics() const noexcept
{
    return state_->presentation.statistics();
}

void NativeDisplay::recordCpuFallbackFrame() noexcept
{
    state_->presentation.recordCpuFallbackFrame();
}

} // namespace uml::gpu

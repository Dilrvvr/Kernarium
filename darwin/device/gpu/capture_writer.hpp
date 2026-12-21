// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "protocol.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <dispatch/dispatch.h>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace uml::gpu {

/* What a captured frame's codes mean: the writer's own description, which no
 * kernel wire, frame description or display state names. The part that makes
 * a frame is the display's to decide; the writer encodes only the encodings it
 * can state in a file without changing a code, and refuses the rest by name
 * (CaptureStatus::unsupportedEncoding). */
enum class CapturePrimaries : std::uint8_t {
    srgb,
    displayP3,
    bt2020,
};

enum class CaptureTransfer : std::uint8_t {
    srgb,
    pq,
    hlg,
};

struct CaptureEncoding {
    CapturePrimaries primaries{CapturePrimaries::srgb};
    CaptureTransfer transfer{CaptureTransfer::srgb};
    /* The bits of each colour code in the frame: 8 or 10 (only a scanout
     * capture of a frame of ten bits is 10). */
    std::uint8_t bitDepth{8};

    [[nodiscard]] friend constexpr bool operator==(
        const CaptureEncoding&, const CaptureEncoding&) noexcept = default;
};

/* The picture a capture makes of the guest's newest frame. `scanout` is the
 * frame as the guest drew it, at its own size and the way up the guest sees
 * it, with the codes of the frame as they are (ten bits when the frame has
 * them). `presented` is the frame as the display view shows it: the
 * presentation's own sampling, rotation and aspect-fit placement, at the size
 * of the view's drawable, at 8 bits. */
enum class CaptureGeometry : std::uint8_t {
    scanout,
    presented,
};

enum class CaptureStatus : std::uint8_t {
    captured,
    /* No guest runs, or its display has not started. */
    noGuest,
    /* The guest has drawn nothing the display holds yet. */
    noFrame,
    /* A presented capture while the display's view is in no window, hidden, or
     * has no drawable. */
    notOnScreen,
    unsupportedEncoding,
    /* Another capture of this display has not finished: its file is not
     * yet written. */
    busy,
    failed,
    /* The GPU is held (the application is leaving the foreground, or has left
     * it): no GPU work was begun. */
    gpuHeld,
};

[[nodiscard]] constexpr const char* describe(CaptureStatus status) noexcept {
    switch (status) {
    case CaptureStatus::captured:
        return "captured";
    case CaptureStatus::noGuest:
        return "no guest is running";
    case CaptureStatus::noFrame:
        return "the guest has shown no frame yet";
    case CaptureStatus::notOnScreen:
        return "the display's view is not on screen";
    case CaptureStatus::unsupportedEncoding:
        return "the frame's encoding is not one the capture writes";
    case CaptureStatus::busy:
        return "another capture has not finished";
    case CaptureStatus::failed:
        return "the capture failed";
    case CaptureStatus::gpuHeld:
        return "the GPU is held";
    }
    return "the capture failed";
}

/* A frame read back from the host GPU, or from the display's CPU image of the
 * guest, borrowed for the call that takes it. Only the orders the readback
 * produces are frames: BGRA and RGBA, four bytes a pixel, the fourth byte
 * ignored, and the 10-bit words of the private A2 and X2 formats (ten_bit.hpp),
 * which the writer keeps (a 16-bit file) when the encoding says 10 bits and
 * rounds to 8 bits, once, when it says 8. */
struct CaptureImage {
    std::span<const std::uint8_t> pixels;
    std::size_t rowBytes{};
    std::uint32_t width{};
    std::uint32_t height{};
    protocol::GpuFormat format{protocol::GpuFormat::b8g8r8a8Unorm};
};

/* Up to `count` bytes, from byte `position` on, of the rows of the 16-bit
 * file of `image` (a frame of ten-bit words): RGB, big-endian, each code
 * scaled by tenbit::toSixteen, a row of width * 6 bytes whatever the frame's
 * stride. Any position and count are answered, in any order; fewer bytes come
 * back at the end of the rows and none past it. The writer's own source for
 * the encoder, public so that a test can read the rows in pieces. */
[[nodiscard]] std::size_t sixteenBitRows(
    const CaptureImage& image, std::size_t position, std::uint8_t* out, std::size_t count) noexcept;

/* A frame the capture owns, as a presentation hands it over once the GPU is
 * done with it. `encoding` is what the display's frame description says the
 * codes mean, taken with the pixels from the same frame; the caller gives it
 * to the writer as the file's encoding. */
struct CaptureFrame {
    std::vector<std::uint8_t> pixels;
    std::size_t rowBytes{};
    std::uint32_t width{};
    std::uint32_t height{};
    protocol::GpuFormat format{protocol::GpuFormat::b8g8r8a8Unorm};
    CaptureEncoding encoding{};

    [[nodiscard]] CaptureImage image() const noexcept {
        return {pixels, rowBytes, width, height, format};
    }
};

struct CaptureResult {
    CaptureStatus status{CaptureStatus::failed};
    /* The PNG file; empty unless the status is `captured`. */
    std::vector<std::uint8_t> png;
    CaptureEncoding encoding;
    CaptureGeometry geometry{CaptureGeometry::scanout};
    std::uint32_t width{};
    std::uint32_t height{};
};

/* Writes `image` as a lossless PNG tagged with `encoding`: sRGB as an RGB PNG
 * that ImageIO reads back as sRGB, Display P3 as an RGB PNG with the Display P3
 * profile. At 8 bits the decoded file holds the image's codes exactly, the
 * ignored fourth byte aside; an image of 10-bit words under an encoding of 8
 * bits is rounded once (tenbit::toEight). At 10 bits the image must be 10-bit
 * words and the file is 16 bits a channel, each code scaled by
 * tenbit::toSixteen, with no alpha. Any other encoding is refused, and so is
 * an image whose rows or size do not fit its pixels. The result carries the
 * geometry it is given and the image's size. Any thread. */
[[nodiscard]] CaptureResult encodeCapture(
    const CaptureImage& image, const CaptureEncoding& encoding, CaptureGeometry geometry) noexcept;

using CaptureCompletion = std::function<void(CaptureResult)>;

/* The permission a capture asks for right before it begins GPU work: a token
 * that keeps the permission until it is released, or nothing when the GPU may
 * not be touched now. The hold of the guest's GPU (the request gate) owns the
 * rule; an empty admission asks nothing, which is what a test of the capture
 * alone passes. */
using CaptureAdmission = std::function<std::shared_ptr<void>()>;

/* Whether a display's capture is still in flight, from the request to the
 * written file: a capture is busy until the file it makes is written (or its
 * completion is dropped unanswered), not only while the GPU works on it, so
 * that two files never take memory at once. */
class CaptureFileBook final {
public:
    /* Claims the book for one capture and wraps `done` in place, so that the
     * claim ends right before `done` runs, or when the wrapper is destroyed
     * without running. `busy` leaves `done` as it was when an earlier
     * capture's file is not yet written; `failed` when memory ran out. */
    [[nodiscard]] CaptureStatus claim(CaptureCompletion& done) noexcept {
        if (busy_->exchange(true, std::memory_order_acq_rel))
            return CaptureStatus::busy;
        try {
            auto claimed = std::make_shared<Claim>(busy_);
            done = [claimed, inner = std::move(done)](CaptureResult result) mutable {
                claimed->end();
                inner(std::move(result));
            };
        } catch (...) {
            busy_->store(false, std::memory_order_release);
            return CaptureStatus::failed;
        }
        return CaptureStatus::captured;
    }

private:
    class Claim final {
    public:
        explicit Claim(std::shared_ptr<std::atomic_bool> busy) noexcept : busy_(std::move(busy)) {}
        ~Claim() {
            end();
        }
        Claim(const Claim&) = delete;
        Claim& operator=(const Claim&) = delete;
        void end() noexcept {
            if (!held_.exchange(false, std::memory_order_acq_rel))
                return;
            busy_->store(false, std::memory_order_release);
        }

    private:
        std::shared_ptr<std::atomic_bool> busy_;
        std::atomic_bool held_{true};
    };

    std::shared_ptr<std::atomic_bool> busy_{std::make_shared<std::atomic_bool>(false)};
};

/* Runs `work` on a host utility queue after this call returns. A job the host
 * has no memory to queue is lost, and so is its completion: whoever waits for
 * a capture bounds the wait. */
inline void runCaptureLater(std::function<void()> work) noexcept {
    try {
        auto* boxed = new std::function<void()>(std::move(work));
        dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), boxed, [](void* context) {
            std::unique_ptr<std::function<void()>> job(
                static_cast<std::function<void()>*>(context));
            (*job)();
        });
    } catch (...) {
    }
}

/* encodeCapture() of an owned frame, and the completion of a capture that has
 * nothing to encode, each run on a host utility queue after the call returns,
 * so that a PNG is never written on a GPU completion thread and a refusal is
 * never answered on the caller's own stack. */
void encodeCaptureLater(CaptureFrame frame, const CaptureEncoding& encoding,
    CaptureGeometry geometry, CaptureCompletion done) noexcept;

inline void completeCaptureLater(CaptureStatus status, const CaptureEncoding& encoding,
    CaptureGeometry geometry, CaptureCompletion done) noexcept {
    runCaptureLater([status, encoding, geometry, done = std::move(done)]() mutable {
        CaptureResult result;
        result.status = status;
        result.encoding = encoding;
        result.geometry = geometry;
        done(std::move(result));
    });
}

} // namespace uml::gpu

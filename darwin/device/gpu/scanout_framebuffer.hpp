// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "protocol.hpp"
#include "ten_bit.hpp"

#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

#include <os/lock.h>

namespace uml::gpu {

struct ScanoutRectangle {
    std::uint32_t x {};
    std::uint32_t y {};
    std::uint32_t width {};
    std::uint32_t height {};
};

class FramebufferMutex final {
public:
    void lock() noexcept { os_unfair_lock_lock(&lock_); }
    void unlock() noexcept { os_unfair_lock_unlock(&lock_); }

private:
    os_unfair_lock lock_ = OS_UNFAIR_LOCK_INIT;
};

/* When a framebuffer holds pixel storage. The dimensions are always valid;
 * only the pixels come and go. */
enum class FramebufferStorage : std::uint8_t {
    /* None until the first write, which allocates it zeroed. resize() and
     * clear() release it again, so a framebuffer without storage is black. */
    lazy,
    /* Zeroed from construction on and cleared in place, for a reader that
     * keeps data() across calls, as LibVNCServer does. */
    retained,
};

/* A framebuffer holds one image in one depth, 4 bytes a pixel either way.
 * Eight-bit pixels are BGRA bytes. A framebuffer that keeps ten bits
 * (`keepsTenBit`) holds the 10-bit words of ten_bit.hpp after an update from
 * a 10-bit format, and the glass uploads them as they are; one that does not
 * rounds such an update to 8 bits, once, as it writes it. */
class ScanoutFramebuffer final {
public:
    ScanoutFramebuffer(
        std::uint32_t width,
        std::uint32_t height,
        FramebufferStorage storage = FramebufferStorage::lazy,
        bool keepsTenBit = false);

    ScanoutFramebuffer(const ScanoutFramebuffer&) = delete;
    ScanoutFramebuffer& operator=(const ScanoutFramebuffer&) = delete;

    [[nodiscard]] std::uint32_t width() const noexcept;
    [[nodiscard]] std::uint32_t height() const noexcept;
    [[nodiscard]] std::size_t rowBytes() const noexcept;
    /* These three read the storage, so they need the framebuffer locked
     * unless nothing else can reach it. Without storage the pixels are an
     * empty span and data() is null. */
    [[nodiscard]] bool hasStorage() const noexcept;
    /* The depth of the pixels, which an update in the other depth changes:
     * the pixels it leaves alone keep their colour, as an 8-bit pixel's code
     * widened or a 10-bit pixel's rounded, so the image is never half of one
     * depth and half of the other. Always eight in a framebuffer that does
     * not keep ten bits. */
    [[nodiscard]] FrameDepth depth() const noexcept;
    [[nodiscard]] std::span<const std::uint8_t> pixels() const noexcept;
    [[nodiscard]] std::uint8_t* data() noexcept;
    void lock() noexcept;
    void unlock() noexcept;

    void resize(std::uint32_t width, std::uint32_t height);
    void clear() noexcept;
    void clearLocked() noexcept;
    /* Writes the rectangle of the source into the framebuffer. An 8-bit
     * source is converted to BGRA bytes; a 10-bit one is kept as it is by a
     * framebuffer that keeps ten bits, and rounded to BGRA bytes otherwise.
     * With `displayP3ToSrgb` the source's codes are Display P3's and an 8-bit
     * framebuffer takes them as sRGB codes by the gamut map (gamut_map.hpp,
     * a 10-bit source rounded once, by it), in the same critical section as
     * the write; a framebuffer that keeps ten bits has no sRGB codes to
     * take them as, and its caller tags the frame instead. */
    [[nodiscard]] ScanoutRectangle update(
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
        bool displayP3ToSrgb = false);
    void fillSelfTestPattern();
    void fillSelfTestPatternLocked();

private:
    void ensureStorageLocked(std::uint64_t dimensions);
    /* The depth the pixels are about to be written in. `whole` says the
     * write covers the whole image, which needs no conversion of it. */
    void prepareDepthLocked(FrameDepth depth, bool whole) noexcept;

    std::atomic_uint64_t dimensions_;
    FramebufferStorage storage_;
    bool keepsTenBit_;
    FrameDepth depth_ {FrameDepth::eight};
    std::vector<std::uint8_t> pixels_;
    FramebufferMutex mutex_;
};

} // namespace uml::gpu

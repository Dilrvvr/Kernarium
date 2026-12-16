// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace uml::audio {

/* Blocks of planar float audio handed from a real-time thread to an ordinary
 * one: the microphone's sink node pushes what the system delivers each cycle,
 * and a thread of the microphone's own converts it.
 *
 * Everything is allocated by the constructor. push() copies, publishes and
 * returns: it allocates nothing, takes no lock and calls nothing outside this
 * class, so the real-time thread that calls it is never made to wait. The
 * consumer calls pop() only. A block that does not fit is dropped whole, and
 * counted, so that a consumer that stalls loses audio instead of making the
 * producer wait or the latency grow.
 *
 * A block carries the time the system stamped it with. pop() hands over the
 * oldest whole blocks that fit the room it is given, as one run of frames
 * stamped with the first block's time: blocks that follow each other are
 * contiguous audio. The first block pushed after one was dropped is marked,
 * because audio is missing before it: a run never spans the mark, and pop()
 * reports a run that begins at one, so that the consumer does not take its
 * stamp and count for the continuation of what it had. */
class CaptureBlockRing final {
public:
    /* `maximumBlockFrames` is the largest block push() takes and the least
     * room pop() must be given. Capacities are rounded up to a power of two. */
    CaptureBlockRing(std::uint32_t channels, std::size_t frameCapacity, std::size_t blockCapacity,
        std::size_t maximumBlockFrames)
        : channels_(channels),
          frameCapacity_(std::bit_ceil(std::max<std::size_t>(frameCapacity, maximumBlockFrames))),
          blockCapacity_(std::bit_ceil(std::max<std::size_t>(blockCapacity, 2))),
          maximumBlockFrames_(maximumBlockFrames),
          samples_(std::make_unique<float[]>(std::size_t{channels} * frameCapacity_)),
          blocks_(std::make_unique<Block[]>(blockCapacity_)) {}

    /* Producer. `planes` holds one pointer per channel, each to `frames`
     * samples. Returns false, and keeps nothing, when the block does not fit
     * or is larger than the maximum. */
    bool push(const float* const* planes, std::size_t frames, std::uint64_t time) noexcept {
        if (frames == 0)
            return true;
        const auto tailFrames = tailFrames_.load(std::memory_order_acquire);
        const auto tailBlocks = tailBlocks_.load(std::memory_order_acquire);
        if (frames > maximumBlockFrames_ || frameCapacity_ - (writeFrames_ - tailFrames) < frames ||
            writeBlocks_ - tailBlocks == blockCapacity_) {
            dropped_.fetch_add(frames, std::memory_order_relaxed);
            afterDrop_ = true;
            return false;
        }
        const auto start = writeFrames_ & (frameCapacity_ - 1U);
        const auto first = std::min(frames, frameCapacity_ - start);
        for (std::uint32_t channel = 0; channel < channels_; ++channel) {
            float* const plane = samples_.get() + std::size_t{channel} * frameCapacity_;
            std::memcpy(plane + start, planes[channel], first * sizeof(float));
            std::memcpy(plane, planes[channel] + first, (frames - first) * sizeof(float));
        }
        blocks_[writeBlocks_ & (blockCapacity_ - 1U)] = {frames, time, afterDrop_};
        afterDrop_ = false;
        writeFrames_ += frames;
        headBlocks_.store(++writeBlocks_, std::memory_order_release);
        return true;
    }

    /* Producer: the frames the consumer has not taken yet, so that it can
     * decide how much to hold before it wakes the consumer. */
    [[nodiscard]] std::size_t held() const noexcept {
        return writeFrames_ - tailFrames_.load(std::memory_order_acquire);
    }

    /* Consumer. Moves the oldest whole blocks into `planes`, one array per
     * channel, and returns how many frames: the first block whatever its size
     * (up to the maximum), then the next ones while the run fits `room`.
     * `time` is the first block's. A run stops before a block that follows a
     * drop; `afterDrop`, if given, says whether the run's first block is one.
     * Zero when nothing is held. */
    std::size_t pop(float* const* planes, std::size_t room, std::uint64_t& time,
        bool* afterDrop = nullptr) noexcept {
        const auto head = headBlocks_.load(std::memory_order_acquire);
        std::size_t frames = 0;
        while (readBlocks_ != head) {
            const Block block = blocks_[readBlocks_ & (blockCapacity_ - 1U)];
            if (frames != 0 && (block.afterDrop || frames + block.frames > room))
                break;
            if (frames == 0) {
                time = block.time;
                if (afterDrop != nullptr)
                    *afterDrop = block.afterDrop;
            }
            const auto start = readFrames_ & (frameCapacity_ - 1U);
            const auto first = std::min(block.frames, frameCapacity_ - start);
            for (std::uint32_t channel = 0; channel < channels_; ++channel) {
                const float* const plane = samples_.get() + std::size_t{channel} * frameCapacity_;
                std::memcpy(planes[channel] + frames, plane + start, first * sizeof(float));
                std::memcpy(planes[channel] + frames + first, plane,
                    (block.frames - first) * sizeof(float));
            }
            readFrames_ += block.frames;
            ++readBlocks_;
            frames += block.frames;
        }
        if (frames != 0) {
            tailFrames_.store(readFrames_, std::memory_order_release);
            tailBlocks_.store(readBlocks_, std::memory_order_release);
        }
        return frames;
    }

    /* Frames the ring dropped for want of room. */
    [[nodiscard]] std::uint64_t dropped() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }

private:
    struct Block {
        std::size_t frames{};
        std::uint64_t time{};
        bool afterDrop{};
    };

    const std::uint32_t channels_;
    const std::size_t frameCapacity_;
    const std::size_t blockCapacity_;
    const std::size_t maximumBlockFrames_;
    std::unique_ptr<float[]> samples_;
    std::unique_ptr<Block[]> blocks_;
    // The producer's own positions, free-running; the consumer's are published through the tails.
    std::size_t writeFrames_{};
    std::size_t writeBlocks_{};
    bool afterDrop_{};
    std::atomic<std::size_t> headBlocks_{};
    // The consumer's own positions.
    std::size_t readFrames_{};
    std::size_t readBlocks_{};
    std::atomic<std::size_t> tailFrames_{};
    std::atomic<std::size_t> tailBlocks_{};
    std::atomic<std::uint64_t> dropped_{};
};

} // namespace uml::audio

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// A Venus ring driven from a test the way the guest's driver drives one: a
// shared-memory region holds the head, the tail, the status and a buffer of
// commands; the context creates a ring on it, and the renderer runs one thread
// per ring that reads the commands in. The commands a test puts in the buffer
// are ones that need no Vulkan device, so a ring is as live without a host
// driver as with one.

#include "require.hpp"
#include "venus_wire.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>

#include <sys/mman.h>
#include <unistd.h>

namespace uml::gpu::testing::venus {

// VK_MESA_venus_protocol is extension 385.
constexpr std::uint32_t ringCreateInfoType = 1000384000;
constexpr std::uint32_t ringPriorityInfoType = 1000384007;

// The bytes of a ring's window of the shared region.
constexpr std::uint64_t ringWindowSize = 8192;

class Ring {
public:
    static constexpr std::uint64_t headOffset = 0, tailOffset = 64,
        statusOffset = 128, bufferOffset = 256, bufferSize = 4096,
        extraOffset = 4352, extraSize = 64;

    // A region of `windows` rings' worth, made once by the context and shared by
    // its rings.
    class Region {
    public:
        Region(std::uint32_t ctxId, std::uint32_t resourceId, std::uint32_t windows)
            : ctxId_(ctxId), resourceId_(resourceId), size_(windows * ringWindowSize)
        {
            int fdType = 0;
            std::uint32_t mapInfo = 0;
            alignas(16) unsigned char vulkanInfo[256] {};
            uml::testing::require(
                vkr_renderer_create_resource(ctxId, resourceId, 0, size_,
                    blobFlagUseMappable, &fdType, &fd_, &mapInfo, vulkanInfo));
            data_ = static_cast<std::uint8_t*>(mmap(
                nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0));
            uml::testing::require(data_ != MAP_FAILED);
        }
        ~Region()
        {
            munmap(data_, size_);
            close(fd_);
            vkr_renderer_destroy_resource(ctxId_, resourceId_);
        }
        Region(const Region&) = delete;
        Region& operator=(const Region&) = delete;
        [[nodiscard]] std::uint8_t* data() const { return data_; }
        [[nodiscard]] std::uint32_t resourceId() const { return resourceId_; }

    private:
        std::uint32_t ctxId_, resourceId_;
        std::uint64_t size_;
        int fd_ = -1;
        std::uint8_t* data_ = nullptr;
    };

    static constexpr int noPriority = INT32_MIN;

    // The ring `ringId` of the context, in window `window` of the region. A
    // ring that is idle for `idleTimeoutNs` waits to be notified.
    Ring(std::uint32_t ctxId, const Region& region, std::uint32_t window,
        std::uint64_t ringId, int priority = noPriority,
        std::uint64_t idleTimeoutNs = 20'000'000)
        : ctxId_(ctxId), ringId_(ringId), window_(region.data() + window * ringWindowSize)
    {
        Stream s = createCommand(ringId, priority, region.resourceId(),
            window * ringWindowSize, idleTimeoutNs);
        uml::testing::require(vkr_renderer_submit_cmd(ctxId, s.bytes().data(), s.size()));
        created_ = true;
    }
    ~Ring() { destroy(); }
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;

    // The ring thread stops and the ring is gone.
    void destroy()
    {
        if (!created_)
            return;
        created_ = false;
        Stream s = destroyCommand(ringId_);
        uml::testing::require(vkr_renderer_submit_cmd(ctxId_, s.bytes().data(), s.size()));
    }

    // For a ring whose thread has failed and whose context is lost: the
    // context's own destruction takes the ring, and a command to destroy it
    // would be refused.
    void abandon() { created_ = false; }

    // Puts the commands in the ring and wakes its thread. A ring that runs a
    // command which ends the context may do so before the wake is submitted: with
    // `mayFail` the refusal of that submission is not an error.
    void submit(Stream& commands, bool mayFail = false)
    {
        const std::uint32_t size = commands.size();
        uml::testing::require(size > 0 && size <= bufferSize);
        const std::uint32_t cur = tail_;
        for (std::uint32_t i = 0; i < size; ++i)
            window_[bufferOffset + ((cur + i) & (bufferSize - 1))] = commands.bytes()[i];
        tail_ += size;
        std::atomic_ref<std::uint32_t>(*word(tailOffset))
            .store(tail_, std::memory_order_release);

        Stream notify = notifyCommand(ringId_, tail_);
        const bool accepted = vkr_renderer_submit_cmd(ctxId_, notify.bytes().data(), notify.size());
        uml::testing::require(accepted || mayFail);
    }

    // The status word the ring thread keeps: the bit it sets when its thread
    // has failed is VK_RING_STATUS_FATAL_BIT_MESA.
    static constexpr std::uint32_t fatalBit = 2;
    [[nodiscard]] std::uint32_t status() const
    {
        return std::atomic_ref<std::uint32_t>(*word(statusOffset)).load(std::memory_order_acquire);
    }

    // Whether the ring thread has run everything that was submitted, within
    // `limit`.
    [[nodiscard]] bool drained(std::chrono::milliseconds limit = std::chrono::seconds(10)) const
    {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (std::atomic_ref<std::uint32_t>(*word(headOffset))
                   .load(std::memory_order_acquire) != tail_) {
            if (std::chrono::steady_clock::now() > deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    // vkSubmitVirtqueueSeqnoMESA: lets a ring command that waits for the
    // virtqueue's seqno go on, as the context's own dispatch does.
    void submitSeqno(std::uint64_t seqno) const
    {
        Stream s;
        s.command(submitVirtqueueSeqno);
        s.u64(ringId_);
        s.u64(seqno);
        uml::testing::require(vkr_renderer_submit_cmd(ctxId_, s.bytes().data(), s.size()));
    }

    // A ring command that returns at once: the virtqueue's seqno is never
    // below zero.
    static void shortCommand(Stream& s)
    {
        s.command(waitVirtqueueSeqno);
        s.u64(0);
    }

    // A ring command that returns once the context has submitted `seqno`.
    static void waitCommand(Stream& s, std::uint64_t seqno)
    {
        s.command(waitVirtqueueSeqno);
        s.u64(seqno);
    }

    // vkCreateRingMESA for the ring `ringId` in the window at `offset` of the
    // region's resource: a ring that is idle for `idleTimeoutNs` waits to be
    // notified.
    static Stream createCommand(std::uint64_t ringId, int priority,
        std::uint32_t resourceId, std::uint64_t offset, std::uint64_t idleTimeoutNs)
    {
        Stream s;
        s.command(createRing);
        s.u64(ringId);
        s.ptr(true);
        s.u32(ringCreateInfoType);
        if (priority != noPriority) {
            s.ptr(true);
            s.u32(ringPriorityInfoType);
        }
        s.ptr(false);
        if (priority != noPriority)
            s.u32(static_cast<std::uint32_t>(priority));
        s.u32(0);                                   // flags
        s.u32(resourceId);
        s.u64(offset);
        s.u64(ringWindowSize);                      // size
        s.u64(idleTimeoutNs);
        s.u64(headOffset); s.u64(tailOffset); s.u64(statusOffset);
        s.u64(bufferOffset); s.u64(bufferSize);
        s.u64(extraOffset); s.u64(extraSize);
        return s;
    }

    static Stream destroyCommand(std::uint64_t ringId)
    {
        Stream s;
        s.command(destroyRing);
        s.u64(ringId);
        return s;
    }

    // vkNotifyRingMESA: the ring's tail is now `tail`.
    static Stream notifyCommand(std::uint64_t ringId, std::uint32_t tail)
    {
        Stream s;
        s.command(notifyRing);
        s.u64(ringId);
        s.u32(tail);
        s.u32(0);
        return s;
    }

private:
    [[nodiscard]] std::uint32_t* word(std::uint64_t offset) const
    {
        return reinterpret_cast<std::uint32_t*>(window_ + offset);
    }
    std::uint32_t ctxId_;
    std::uint64_t ringId_;
    std::uint8_t* window_;
    std::uint32_t tail_ = 0;
    bool created_ = false;
};

} // namespace uml::gpu::testing::venus

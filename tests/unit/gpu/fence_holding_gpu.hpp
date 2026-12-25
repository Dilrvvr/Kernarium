// SPDX-License-Identifier: GPL-2.0-or-later
// The production Virtio-GPU device behind the production transport, on a
// renderer whose fences a test retires, and the guest driver that talks to
// it: what the tests of a command held behind a fence share.
#pragma once

#include "context_idle_tracker.hpp"
#include "gpu_test_support.hpp"
#include "gpu_vhost_user_server_testing.hpp"
#include "virtio_gpu_device_testing.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>

namespace uml::gpu::testing {

using protocol::GpuCommand;
using protocol::GpuResponse;

inline constexpr std::uint32_t controlQueue = 0;
inline constexpr std::uint32_t cursorQueue = 1;

/* A display that shows nothing: the device only reads its size. */
class PlainDisplay final : public Display {
public:
    PlainDisplay() = default;
    [[nodiscard]] std::uint32_t width() const noexcept override { return 64; }
    [[nodiscard]] std::uint32_t height() const noexcept override { return 64; }
    void clear() noexcept override {}
    void update(
        std::span<const std::uint8_t>,
        std::uint32_t,
        std::uint32_t,
        std::size_t,
        protocol::GpuFormat,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        const FrameDescription&) override
    {
    }
    void fillSelfTestPattern() override {}
};

/* A renderer that accepts every command and keeps each fence busy until the
 * test retires them all. It counts the contexts the device destroys and the
 * times it resets the renderer's fence state, which a reset of the device
 * does and a suspend does not, and it records when the device polls a
 * context's fences. */
class FenceHoldingRenderer final : public VirtioGpuDeviceDependencies {
public:
    using Clock = std::chrono::steady_clock;

    /* One call of the device's poll for a context's fences, and how many
     * times the device had armed its poll timer before it. */
    struct Poll {
        std::uint32_t contextId {};
        Clock::time_point when;
        std::size_t armsBefore {};
    };

    /* One arming of the device's poll timer. */
    struct Arm {
        std::intptr_t microseconds {};
        Clock::time_point when;
    };

    /* How long each submission takes on the host: the encoding a fence is
     * not waiting for yet. */
    void setSubmitDelay(std::chrono::microseconds delay)
    {
        submitDelay_.store(delay.count(), std::memory_order_release);
    }

    /* How many context fences the device has asked the renderer for, and
     * when it last did: the last thing it does before it holds the command. */
    [[nodiscard]] std::size_t fencesCreated() const
    {
        const std::lock_guard lock {logMutex_};
        return fencesCreated_;
    }
    [[nodiscard]] Clock::time_point lastFenceCreated() const
    {
        const std::lock_guard lock {logMutex_};
        return lastFenceCreated_;
    }

    [[nodiscard]] std::vector<Poll> polls() const
    {
        const std::lock_guard lock {logMutex_};
        return polls_;
    }

    [[nodiscard]] std::vector<Arm> arms() const
    {
        const std::lock_guard lock {logMutex_};
        return arms_;
    }

    /* Whether the renderer owns work that only a poll of its own completes:
     * a query that a guest thread spins on. Until the test says there is
     * none, and the times the device polled the renderer itself. */
    void setRendererWork(bool queries)
    {
        rendererQueries_.store(queries, std::memory_order_release);
    }
    [[nodiscard]] std::vector<Clock::time_point> rendererPolls() const
    {
        const std::lock_guard lock {logMutex_};
        return rendererPolls_;
    }

    /* When the device ran each submission, and when each one returned. */
    [[nodiscard]] std::vector<Clock::time_point> submitTimes() const
    {
        const std::lock_guard lock {logMutex_};
        return submitTimes_;
    }
    [[nodiscard]] std::vector<Clock::time_point> submitEnds() const
    {
        const std::lock_guard lock {logMutex_};
        return submitEnds_;
    }

    /* The fences retire, once, from now on. */
    void retireFences() { retired_.store(true, std::memory_order_release); }

    /* The fences of one context retire, from now on. */
    void retireContext(std::uint32_t contextId)
    {
        const std::lock_guard lock {logMutex_};
        retiredContexts_.push_back(contextId);
    }

    /* The fences of one ring of a context do not retire, whatever retires
     * for its context, until releaseRing(). */
    void holdRing(std::uint32_t contextId, std::uint32_t ringIndex)
    {
        const std::lock_guard lock {logMutex_};
        heldRings_.emplace_back(contextId, ringIndex);
    }
    void releaseRing(std::uint32_t contextId, std::uint32_t ringIndex)
    {
        const std::lock_guard lock {logMutex_};
        std::erase(heldRings_, std::pair {contextId, ringIndex});
    }

    /* `hook(arms)` runs on the device's thread each time it arms its poll
     * timer, with how many times it has by then. */
    void onArm(std::function<void(std::size_t)> hook)
    {
        const std::lock_guard lock {logMutex_};
        armHook_ = std::move(hook);
    }

    /* `hook(contextId, reads)` runs on the device's thread each time a
     * context's fence reads as busy, with how many times that context's
     * fences have by then, before the device goes on. */
    void onBusyRead(std::function<void(std::uint32_t, unsigned)> hook)
    {
        const std::lock_guard lock {logMutex_};
        busyHook_ = std::move(hook);
    }

    /* Every call the device made that reaches the host's GPU or renderer:
     * the creations, submissions, transfers, polls, trims and releases, and
     * the capability sets; not the display's size or its drawing. */
    [[nodiscard]] unsigned rendererCalls() const
    {
        return calls_.load(std::memory_order_acquire);
    }
    /* What the renderer answers when asked to settle the work of its contexts
     * (a hold, or a reset): 0, or ETIMEDOUT, after `delay`. */
    void setQuiesce(int result, std::chrono::milliseconds delay = {})
    {
        quiesceResult_.store(result, std::memory_order_release);
        quiesceDelay_.store(delay.count(), std::memory_order_release);
    }
    /* The time each of those calls was given. */
    [[nodiscard]] std::vector<std::chrono::milliseconds> quiesceTimeouts() const
    {
        const std::lock_guard lock {logMutex_};
        return quiesceTimeouts_;
    }
    /* What the device did on the renderer, in order, one entry for each of the
     * creations, submissions, releases and attachments: "createContext 3",
     * "submit 3", "createResource3d 11", "unref 11", "attachResource 3 11",
     * "detachResource 3 11", "attachBacking 11", "detachBacking 11",
     * "destroyContext 3", "transfer 11", "fence 3", "quiesce". */
    [[nodiscard]] std::vector<std::string> events() const
    {
        const std::lock_guard lock {logMutex_};
        return events_;
    }
    /* The renderer accepts the creation of a resource and the attachments,
     * which it refuses by default. */
    void setCreationsSucceed(bool succeed)
    {
        creationsSucceed_.store(succeed, std::memory_order_release);
    }
    /* The device offers a memory budget, as a renderer with one does, and
     * counts how many times it read it. */
    void offerDeviceMemory(bool offer)
    {
        offersDeviceMemory_.store(offer, std::memory_order_release);
    }
    [[nodiscard]] unsigned deviceMemoryReads() const
    {
        return deviceMemoryReads_.load(std::memory_order_acquire);
    }
    /* The bounds of the held spool, in place of the production ones. */
    void setHeldSpoolBounds(std::size_t entries, std::size_t bytes)
    {
        heldEntries_.store(entries, std::memory_order_release);
        heldBytes_.store(bytes, std::memory_order_release);
    }
    [[nodiscard]] std::size_t heldSpoolEntries() const noexcept override
    {
        return heldEntries_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t heldSpoolBytes() const noexcept override
    {
        return heldBytes_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::optional<VirglRenderer::DeviceMemory>
        deviceMemory() const noexcept override
    {
        if (!offersDeviceMemory_.load(std::memory_order_acquire))
            return std::nullopt;
        deviceMemoryReads_.fetch_add(1, std::memory_order_acq_rel);
        return VirglRenderer::DeviceMemory {
            .budgetBytes = 1ULL << 30,
            .usageBytes = 1ULL << 20,
            .ceilingBytes = 1ULL << 30,
        };
    }
    /* How many times the device trimmed its idle contexts. */
    [[nodiscard]] unsigned idleTrims() const
    {
        return trims_.load(std::memory_order_acquire);
    }
    /* The idle trim becomes due this long after the last command; none by
     * default. */
    void setIdleTrimDelay(std::chrono::microseconds delay)
    {
        idleTrimDelayMicroseconds_.store(delay.count(), std::memory_order_release);
    }

    /* The idle trim follows a ContextIdleTracker of `interval` in place of
     * that delay, told of what the production renderer tells its own: each
     * context as Virgl or Venus, its submissions and fences, and the answering
     * of its fences without the renderer. Set before the connection starts. */
    void followIdleContexts(std::chrono::milliseconds interval)
    {
        idle_.emplace(interval);
    }
    /* How many trims found a Virgl context due, and a Venus one. */
    [[nodiscard]] unsigned glIdleReports() const
    {
        return glIdleReports_.load(std::memory_order_acquire);
    }
    [[nodiscard]] unsigned vulkanIdleReports() const
    {
        return vulkanIdleReports_.load(std::memory_order_acquire);
    }

    [[nodiscard]] unsigned contextsDestroyed() const
    {
        return destroyed_.load(std::memory_order_acquire);
    }
    [[nodiscard]] unsigned fenceStateResets() const
    {
        return fenceResets_.load(std::memory_order_acquire);
    }
    [[nodiscard]] unsigned submissions() const
    {
        return submissions_.load(std::memory_order_acquire);
    }
    /* How many times the device read a fence as retired. */
    [[nodiscard]] unsigned retirementsRead() const
    {
        return retirementsRead_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint32_t width() const noexcept override { return 64; }
    [[nodiscard]] std::uint32_t height() const noexcept override { return 64; }
    [[nodiscard]] bool guestScanoutChanged(std::uint32_t, std::uint32_t) noexcept override
    {
        return true;
    }
    void resetGuestSession() noexcept override {}
    void clear() noexcept override {}
    void update(
        std::span<const std::uint8_t>,
        std::uint32_t,
        std::uint32_t,
        std::size_t,
        protocol::GpuFormat,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        const FrameDescription&) override
    {
    }
    [[nodiscard]] VirglRenderer::Capset capset(std::uint32_t capsetId) const override
    {
        touch();
        record("capset " + std::to_string(capsetId));
        return {.maximumVersion = 1U, .data = {0, 0, 0, 0}};
    }
    [[nodiscard]] int createContext(
        std::uint32_t contextId,
        std::uint32_t flags,
        std::string_view) noexcept override
    {
        touch();
        record("createContext " + std::to_string(contextId));
        if (idle_) {
            if ((flags & protocol::contextInitCapsetMask) == protocol::venusCapsetId)
                idle_->addVulkan(contextId, Clock::now());
            else
                idle_->add(contextId, Clock::now());
        }
        return 0;
    }
    void destroyContext(std::uint32_t contextId) noexcept override
    {
        touch();
        record("destroyContext " + std::to_string(contextId));
        if (idle_)
            idle_->remove(contextId);
        destroyed_.fetch_add(1, std::memory_order_acq_rel);
    }
    [[nodiscard]] int submit(
        std::uint32_t contextId, std::span<const std::uint8_t>) noexcept override
    {
        touch();
        record("submit " + std::to_string(contextId));
        {
            const std::lock_guard lock {logMutex_};
            submitTimes_.push_back(Clock::now());
        }
        const auto delay = submitDelay_.load(std::memory_order_acquire);
        if (delay > 0)
            std::this_thread::sleep_for(std::chrono::microseconds {delay});
        {
            const std::lock_guard lock {logMutex_};
            submitEnds_.push_back(Clock::now());
        }
        submissions_.fetch_add(1, std::memory_order_acq_rel);
        if (idle_)
            idle_->activity(contextId, Clock::now());
        return 0;
    }
    [[nodiscard]] int createResource3d(
        const VirglRenderer::Resource3d& resource) noexcept override
    {
        touch();
        record("createResource3d " + std::to_string(resource.resourceId));
        return creationsSucceed_.load(std::memory_order_acquire) ? 0 : EINVAL;
    }
    [[nodiscard]] int createResourceBlob(
        const VirglRenderer::ResourceBlob& resource) noexcept override
    {
        touch();
        record("createBlob " + std::to_string(resource.resourceId));
        return creationsSucceed_.load(std::memory_order_acquire) ? 0 : EINVAL;
    }
    [[nodiscard]] int exportResourceBlob(std::uint32_t, std::uint32_t&, int&) noexcept override
    {
        touch();
        return EINVAL;
    }
    [[nodiscard]] int resourceMapInfo(std::uint32_t, std::uint32_t&) noexcept override
    {
        touch();
        return EINVAL;
    }
    [[nodiscard]] int mapResource(std::uint32_t, void*&, std::uint64_t&) noexcept override
    {
        touch();
        return EINVAL;
    }
    void unmapResource(std::uint32_t) noexcept override { touch(); }
    [[nodiscard]] int createBlobScanout(
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        void*&) noexcept override
    {
        touch();
        return EINVAL;
    }
    void releaseBlobScanout(void*) noexcept override { touch(); }
    [[nodiscard]] int transferResource(
        bool toHost,
        std::uint32_t resourceId,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        const VirglRenderer::Box&,
        std::uint64_t) noexcept override
    {
        touch();
        record("transfer " + std::to_string(resourceId));
        std::lock_guard lock(transferMutex_);
        const auto backing = backings_.find(resourceId);
        if (backing == backings_.end())
            return EINVAL;
        if (!toHost) {
            /* A readback writes the guest's pages. */
            const auto fill = readbackFill_.load(std::memory_order_acquire);
            if (fill >= 0) {
                for (const auto& vector : backing->second)
                    std::memset(vector.iov_base, fill, vector.iov_len);
            }
            return EINVAL;
        }
        /* A transfer that runs on the guest's pages reads them now. */
        std::vector<std::uint8_t> bytes;
        for (const auto& vector : backing->second) {
            const auto* data = static_cast<const std::uint8_t*>(vector.iov_base);
            bytes.insert(bytes.end(), data, data + vector.iov_len);
        }
        pageTransfers_.push_back(std::move(bytes));
        return EINVAL;
    }
    /* What a transfer from the host writes into a resource's backing: the
     * fill byte, until it is changed. None by default. */
    void readbackWrites(std::uint8_t fill)
    {
        readbackFill_.store(fill, std::memory_order_release);
    }
    /* The bytes of the guest's pages each transfer to the host that ran on
     * them found, in order. */
    [[nodiscard]] std::vector<std::vector<std::uint8_t>> pageTransfers() const
    {
        std::lock_guard lock(transferMutex_);
        return pageTransfers_;
    }
    [[nodiscard]] int transferResourceFromBytes(
        std::uint32_t resourceId,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        const VirglRenderer::Box&,
        std::span<const std::uint8_t> bytes) noexcept override
    {
        touch();
        record("transferBytes " + std::to_string(resourceId));
        std::lock_guard lock(transferMutex_);
        transferred_.emplace_back(bytes.begin(), bytes.end());
        return 0;
    }
    /* The bytes each transfer to the host was given, in order. */
    [[nodiscard]] std::vector<std::vector<std::uint8_t>> transferredBytes() const
    {
        std::lock_guard lock(transferMutex_);
        return transferred_;
    }
    [[nodiscard]] int readResourceRectangle(
        std::uint32_t,
        std::span<std::uint8_t>,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t) override
    {
        touch();
        readbacks_.fetch_add(1, std::memory_order_acq_rel);
        return EINVAL;
    }
    /* The renderer offers a Metal texture of `width` x `height` for every
     * resource, as the host's GL driver does once its commands are through,
     * and the display presents it. None by default. */
    void offerMetalTexture(std::uint32_t width, std::uint32_t height)
    {
        metalHeight_.store(height, std::memory_order_release);
        metalWidth_.store(width, std::memory_order_release);
    }
    /* The texture is still being produced by a driver thread that has not
     * come to it: the renderer says so (EAGAIN) in place of waiting. */
    void setMetalTextureBusy(bool busy)
    {
        metalBusy_.store(busy, std::memory_order_release);
    }
    /* How many times the device asked for the texture, how many frames the
     * display was handed (what it was told to show), and how many times a
     * resource was read back instead. */
    [[nodiscard]] unsigned metalTextureLooks() const
    {
        return metalLooks_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::vector<MetalScanout> presentations() const
    {
        const std::lock_guard lock {logMutex_};
        return presentations_;
    }
    [[nodiscard]] unsigned readbacks() const
    {
        return readbacks_.load(std::memory_order_acquire);
    }
    [[nodiscard]] int resourceMetalTexture(
        std::uint32_t, VirglRenderer::NativeTexture& texture) noexcept override
    {
        touch();
        texture = {};
        const auto width = metalWidth_.load(std::memory_order_acquire);
        if (width == 0)
            return EINVAL;
        metalLooks_.fetch_add(1, std::memory_order_acq_rel);
        if (metalBusy_.load(std::memory_order_acquire))
            return EAGAIN;
        texture = offeredMetalTexture(width);
        return 0;
    }
    /* The export that waits for the work on the texture: the texture is there
     * when it returns, busy or not. */
    [[nodiscard]] int resourceMetalTextureWaiting(
        std::uint32_t, VirglRenderer::NativeTexture& texture) noexcept override
    {
        touch();
        texture = {};
        const auto width = metalWidth_.load(std::memory_order_acquire);
        if (width == 0)
            return EINVAL;
        metalWaits_.fetch_add(1, std::memory_order_acq_rel);
        texture = offeredMetalTexture(width);
        return 0;
    }
    /* How many times the device asked for the texture and would wait for it. */
    [[nodiscard]] unsigned metalTextureWaits() const
    {
        return metalWaits_.load(std::memory_order_acquire);
    }
    [[nodiscard]] PresentOutcome presentMetal(const MetalScanout& scanout) noexcept override
    {
        touch();
        if (metalWidth_.load(std::memory_order_acquire) == 0)
            return PresentOutcome::unsupported;
        const std::lock_guard lock {logMutex_};
        presentations_.push_back(scanout);
        return PresentOutcome::presented;
    }
    [[nodiscard]] bool needsFullCpuFallback() const noexcept override { return false; }
    void recordCpuFallbackFrame() noexcept override {}
    [[nodiscard]] int createFenceAndWait(
        std::uint32_t contextId,
        std::uint32_t,
        std::uint64_t,
        const std::atomic_bool*) noexcept override
    {
        touch();
        record("fence " + std::to_string(contextId));
        return 0;
    }
    [[nodiscard]] int createContextFence(
        std::uint32_t contextId,
        std::uint32_t ringIndex,
        std::uint64_t cookie) noexcept override
    {
        touch();
        record("fence " + std::to_string(contextId));
        if (idle_)
            idle_->fenceCreated(contextId, ringIndex, cookie, Clock::now());
        const std::lock_guard lock {logMutex_};
        lastFenceCreated_ = Clock::now();
        ++fencesCreated_;
        return 0;
    }
    [[nodiscard]] int pollContextFences(std::uint32_t contextId) noexcept override
    {
        touch();
        const std::lock_guard lock {logMutex_};
        polls_.push_back({contextId, Clock::now(), arms_.size()});
        return 0;
    }
    [[nodiscard]] int pollRenderer() noexcept override
    {
        touch();
        const std::lock_guard lock {logMutex_};
        rendererPolls_.push_back(Clock::now());
        return 0;
    }
    [[nodiscard]] bool hasPendingWork() noexcept override
    {
        touch();
        return rendererQueries_.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::optional<std::chrono::steady_clock::duration>
        nextIdleTrimDelay() const noexcept override
    {
        if (idle_)
            return idle_->nextDelay(Clock::now());
        const auto delay = idleTrimDelayMicroseconds_.load(std::memory_order_acquire);
        if (delay < 0)
            return std::nullopt;
        return std::chrono::microseconds {delay};
    }
    void trimIdleContexts() noexcept override
    {
        touch();
        trims_.fetch_add(1, std::memory_order_acq_rel);
        if (idle_) {
            const auto now = Clock::now();
            if (!idle_->takeIdle(now).empty())
                glIdleReports_.fetch_add(1, std::memory_order_acq_rel);
            if (idle_->takeVulkanIdle(now))
                vulkanIdleReports_.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    void noteFencesAnswered() noexcept override
    {
        if (idle_)
            idle_->fencesAnswered(Clock::now());
    }
    [[nodiscard]] int contextFenceStatus(
        std::uint32_t contextId,
        std::uint32_t ringIndex,
        std::uint64_t cookie) noexcept override
    {
        touch();
        std::function<void(std::uint32_t, unsigned)> hook;
        unsigned reads = 0;
        {
            const std::lock_guard lock {logMutex_};
            const bool held = std::find(
                heldRings_.begin(), heldRings_.end(),
                std::pair {contextId, ringIndex}) != heldRings_.end();
            const bool retired = !held && (retired_.load(std::memory_order_acquire) ||
                std::find(
                    retiredContexts_.begin(),
                    retiredContexts_.end(),
                    contextId) != retiredContexts_.end());
            if (retired) {
                retirementsRead_.fetch_add(1, std::memory_order_acq_rel);
                if (idle_)
                    idle_->fenceRetired(contextId, ringIndex, cookie, Clock::now());
                return 0;
            }
            reads = ++busyReads_[contextId];
            hook = busyHook_;
        }
        if (hook)
            hook(contextId, reads);
        return EBUSY;
    }
    void unrefResource(std::uint32_t resourceId) noexcept override
    {
        touch();
        record("unref " + std::to_string(resourceId));
    }
    [[nodiscard]] int quiesce(
        std::chrono::milliseconds timeout) noexcept override
    {
        touch();
        record("quiesce");
        {
            const std::lock_guard lock {logMutex_};
            quiesceTimeouts_.push_back(timeout);
        }
        const auto delay = quiesceDelay_.load(std::memory_order_acquire);
        if (delay != 0)
            std::this_thread::sleep_for(std::chrono::milliseconds {delay});
        return quiesceResult_.load(std::memory_order_acquire);
    }
    [[nodiscard]] int attachBacking(
        std::uint32_t resourceId, std::span<iovec> vectors) noexcept override
    {
        touch();
        record("attachBacking " + std::to_string(resourceId));
        if (!creationsSucceed_.load(std::memory_order_acquire))
            return EINVAL;
        std::lock_guard lock(transferMutex_);
        backings_[resourceId].assign(vectors.begin(), vectors.end());
        return 0;
    }
    void detachBacking(std::uint32_t resourceId) noexcept override
    {
        touch();
        record("detachBacking " + std::to_string(resourceId));
        std::lock_guard lock(transferMutex_);
        backings_.erase(resourceId);
    }
    [[nodiscard]] int attachResource(
        std::uint32_t contextId, std::uint32_t resourceId) noexcept override
    {
        touch();
        record(
            "attachResource " + std::to_string(contextId) + " " +
            std::to_string(resourceId));
        return creationsSucceed_.load(std::memory_order_acquire) ? 0 : EINVAL;
    }
    [[nodiscard]] int detachResource(
        std::uint32_t contextId, std::uint32_t resourceId) noexcept override
    {
        touch();
        record(
            "detachResource " + std::to_string(contextId) + " " +
            std::to_string(resourceId));
        return creationsSucceed_.load(std::memory_order_acquire) ? 0 : EINVAL;
    }
    void resetFenceState() noexcept override
    {
        touch();
        fenceResets_.fetch_add(1, std::memory_order_acq_rel);
    }
    void fenceTimerArmed(std::intptr_t microseconds) noexcept override
    {
        std::function<void(std::size_t)> hook;
        std::size_t armed = 0;
        {
            const std::lock_guard lock {logMutex_};
            arms_.push_back({microseconds, Clock::now()});
            armed = arms_.size();
            hook = armHook_;
        }
        if (hook)
            hook(armed);
    }

private:
    [[nodiscard]] VirglRenderer::NativeTexture offeredMetalTexture(
        std::uint32_t width) const
    {
        return {
            .texture = reinterpret_cast<void*>(std::uintptr_t {0x1000}),
            .format = 1,
            .width = width,
            .height = metalHeight_.load(std::memory_order_acquire),
        };
    }
    void touch() const noexcept { calls_.fetch_add(1, std::memory_order_acq_rel); }
    void record(std::string event) const noexcept
    {
        try {
            const std::lock_guard lock {logMutex_};
            events_.push_back(std::move(event));
        } catch (...) {
        }
    }

    std::optional<ContextIdleTracker> idle_;
    std::atomic_uint glIdleReports_ {};
    std::atomic_uint vulkanIdleReports_ {};
    mutable std::atomic_uint calls_ {};
    mutable std::atomic_uint deviceMemoryReads_ {};
    std::atomic_bool creationsSucceed_ {};
    std::atomic_bool offersDeviceMemory_ {};
    mutable std::mutex transferMutex_;
    std::vector<std::vector<std::uint8_t>> transferred_;
    std::vector<std::vector<std::uint8_t>> pageTransfers_;
    std::map<std::uint32_t, std::vector<iovec>> backings_;
    std::atomic<int> readbackFill_ {-1};
    std::atomic<std::size_t> heldEntries_ {heldSpoolMaximumEntries};
    std::atomic<std::size_t> heldBytes_ {heldSpoolMaximumBytes};
    mutable std::vector<std::string> events_;
    std::atomic_uint trims_ {};
    std::atomic<std::int64_t> idleTrimDelayMicroseconds_ {-1};
    std::atomic_bool retired_ {};
    std::atomic<std::uint32_t> metalWidth_ {};
    std::atomic<std::uint32_t> metalHeight_ {};
    std::atomic_bool metalBusy_ {};
    std::atomic_uint metalLooks_ {};
    std::atomic_uint metalWaits_ {};
    std::atomic_uint readbacks_ {};
    std::vector<MetalScanout> presentations_;
    std::atomic_uint destroyed_ {};
    std::atomic_uint fenceResets_ {};
    std::atomic_uint submissions_ {};
    std::atomic_uint retirementsRead_ {};
    std::atomic<std::int64_t> submitDelay_ {};
    std::atomic_bool rendererQueries_ {};
    std::vector<Clock::time_point> rendererPolls_;
    std::atomic<int> quiesceResult_ {};
    std::atomic<std::int64_t> quiesceDelay_ {};
    std::vector<std::chrono::milliseconds> quiesceTimeouts_;
    mutable std::mutex logMutex_;
    std::size_t fencesCreated_ {};
    Clock::time_point lastFenceCreated_;
    std::vector<Poll> polls_;
    std::vector<Arm> arms_;
    std::vector<Clock::time_point> submitTimes_;
    std::vector<Clock::time_point> submitEnds_;
    std::vector<std::uint32_t> retiredContexts_;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> heldRings_;
    std::map<std::uint32_t, unsigned> busyReads_;
    std::function<void(std::size_t)> armHook_;
    std::function<void(std::uint32_t, unsigned)> busyHook_;
};

/* Where the two queues' rings lie in the ring's one page, and the guest's
 * request and response buffers after them. */
struct Layout {
    std::size_t descriptors;
    std::size_t available;
    std::size_t used;
};
inline constexpr Layout controlLayout {0x400, 0x500, 0x600};
inline constexpr Layout cursorLayout {0x000, 0x100, 0x200};
inline constexpr std::size_t buffersOffset = 0x700;
inline constexpr std::size_t bufferStride = 0x80;
inline constexpr std::uint16_t queueDepth = 16;

/* The guest's driver for the two queues of one page: it places and enables
 * them, posts control commands and reads what the device wrote back. */
class GpuGuest {
public:
    /* A second range of the guest's memory, past the ring's page, that a
     * request too large for the page lies in (placeAt). */
    struct ExtraMemory {
        int descriptor;
        std::uint64_t guestAddress;
        std::uint64_t size;
    };

    GpuGuest(int socket, bool enable, std::optional<ExtraMemory> extra = std::nullopt)
        : socket_(socket)
    {
        negotiateProtocolFeatures(
            socket_, protocol::protocolFeatureReplyAck | protocol::protocolFeatureConfig);
        if (extra) {
            const std::array regions {
                protocol::MemoryRegion {
                    .guestAddress = SplitRing::guestBase,
                    .size = SplitRing::size,
                    .userAddress = SplitRing::userBase,
                    .mmapOffset = 0,
                },
                protocol::MemoryRegion {
                    .guestAddress = extra->guestAddress,
                    .size = extra->size,
                    .userAddress = 0x2000'0000,
                    .mmapOffset = 0,
                },
            };
            const std::array descriptors {ring_.descriptor(), extra->descriptor};
            sendRequestAndReadAcknowledgement(
                socket_,
                protocol::VhostRequest::setMemTable,
                memoryTablePayload(regions),
                descriptors);
        } else {
            configureMemory(socket_, ring_.descriptor());
        }
        start(controlQueue, controlLayout, enable);
        start(cursorQueue, cursorLayout, enable);
    }

    [[nodiscard]] int socket() const noexcept { return socket_; }

    /* The guest's page, which resources' backing points into. */
    [[nodiscard]] std::span<std::uint8_t> memory() const { return ring_.memory(); }

    /* The guest suspends, or resumes: both rings, in order. */
    void enableRings(bool on) const
    {
        enable(controlQueue, on);
        enable(cursorQueue, on);
    }

    /* Queues a control command and returns its number: its head in the
     * descriptor table is twice that. The device reads `request` and writes
     * a header-sized response, or up to `responseLength` bytes. A request or
     * a response that does not fit its half of a slot goes in the room after
     * the slots, which holds a few such requests. */
    std::size_t post(
        std::span<const std::uint8_t> request,
        std::size_t responseLength = sizeof(protocol::GpuControlHeader))
    {
        const auto number = place(request, responseLength);
        publishControl();
        return number;
    }

    /* As post(), but the device is told of nothing until publishControl():
     * a pass of the server meets all the commands placed before that call, or
     * none of them. The server runs passes without a kick, the one a closing
     * gate wakes it for among them, so commands posted one by one may be met
     * by several. */
    std::size_t place(
        std::span<const std::uint8_t> request,
        std::size_t responseLength = sizeof(protocol::GpuControlHeader))
    {
        const auto number = posted_++;
        require(number < queueDepth / 2U);
        require(responseLength >= sizeof(protocol::GpuControlHeader));
        std::size_t requestOffset = 0;
        std::size_t responseOffset = 0;
        if (request.size() <= bufferStride / 2U && responseLength <= bufferStride / 2U) {
            requestOffset = buffersOffset + number * bufferStride;
            responseOffset = requestOffset + bufferStride / 2U;
        } else {
            constexpr auto align = [](std::size_t size) { return (size + 15U) & ~std::size_t {15U}; };
            requestOffset = spillOffset_;
            responseOffset = requestOffset + align(request.size());
            spillOffset_ = responseOffset + align(responseLength);
            require(spillOffset_ <= SplitRing::size, "the guest's page has no room for the request");
        }
        std::memcpy(ring_.memory().data() + requestOffset, request.data(), request.size());
        link(number, requestOffset, request.size(), responseOffset, responseLength);
        return number;
    }
    /* As place(), but the request of `length` bytes lies at `guestAddress`,
     * in the extra range of the guest's memory, which the caller has filled:
     * a request that does not fit the ring's page. */
    std::size_t placeAt(
        std::uint64_t guestAddress,
        std::uint32_t length,
        std::size_t responseLength = sizeof(protocol::GpuControlHeader))
    {
        const auto number = posted_++;
        require(number < queueDepth / 2U);
        require(responseLength >= sizeof(protocol::GpuControlHeader) &&
                responseLength <= bufferStride);
        link(number, guestAddress - SplitRing::guestBase, length,
             buffersOffset + number * bufferStride, responseLength);
        return number;
    }
    /* The driver reuses the slots of the commands the device has answered, as
     * a driver does once it has read them: the numbers of the commands
     * placed from here on begin again at zero, and the device's answers keep
     * counting. */
    void reuseAnsweredSlots()
    {
        require(controlUsed() == static_cast<std::uint16_t>(first_ + posted_),
                "a command was not answered");
        first_ = static_cast<std::uint16_t>(first_ + posted_);
        posted_ = 0;
        responseOffsets_.clear();
        spillOffset_ = buffersOffset + (queueDepth / 2U) * bufferStride;
    }
    /* Makes every command placed so far available to the device. */
    void publishControl() const
    {
        std::atomic_ref<std::uint16_t>(
            *reinterpret_cast<std::uint16_t*>(
                ring_.memory().data() + controlLayout.available + sizeof(std::uint16_t)))
            .store(static_cast<std::uint16_t>(first_ + posted_), std::memory_order_release);
    }
    void kickControl() const { writeKick(control_.kick); }

    [[nodiscard]] std::uint16_t controlUsed() const
    {
        return std::atomic_ref<std::uint16_t>(
                   *reinterpret_cast<std::uint16_t*>(
                       ring_.memory().data() + controlLayout.used + sizeof(std::uint16_t)))
            .load(std::memory_order_acquire);
    }
    /* The head the device returned in the used ring's entry `entry`. */
    [[nodiscard]] std::uint32_t controlUsedHead(std::size_t entry) const
    {
        protocol::VirtqueueUsedElement element {};
        std::memcpy(
            &element,
            ring_.memory().data() + controlLayout.used + protocol::splitRingHeaderSize +
                entry * sizeof(element),
            sizeof(element));
        return element.id;
    }
    /* The response header the device wrote for command `number`. */
    [[nodiscard]] protocol::GpuControlHeader responseTo(std::size_t number) const
    {
        protocol::GpuControlHeader header {};
        std::memcpy(
            &header,
            ring_.memory().data() + responseOffsets_.at(number),
            sizeof(header));
        return header;
    }
    /* The `length` bytes of the response buffer of command `number`. */
    [[nodiscard]] std::vector<std::uint8_t> responseBytes(
        std::size_t number, std::size_t length) const
    {
        std::vector<std::uint8_t> bytes(length);
        std::memcpy(bytes.data(), ring_.memory().data() + responseOffsets_.at(number), length);
        return bytes;
    }
    /* Queues a cursor command: a request the device reads and answers with
     * nothing. */
    void postCursor(std::span<const std::uint8_t> request)
    {
        const auto number = cursorPosted_++;
        require(number < queueDepth);
        const auto offset = spillOffset_;
        spillOffset_ += 0x40U;
        require(request.size() <= 0x40U && spillOffset_ <= SplitRing::size);
        std::memcpy(ring_.memory().data() + offset, request.data(), request.size());
        const protocol::VirtqueueDescriptor descriptor {
            .address = SplitRing::guestBase + offset,
            .length = static_cast<std::uint32_t>(request.size()),
            .flags = 0,
            .next = 0,
        };
        auto* memory = ring_.memory().data();
        const auto head = static_cast<std::uint16_t>(number);
        std::memcpy(
            memory + cursorLayout.descriptors + head * sizeof(protocol::VirtqueueDescriptor),
            &descriptor,
            sizeof(descriptor));
        std::memcpy(
            memory + cursorLayout.available + protocol::splitRingHeaderSize +
                (number % queueDepth) * sizeof(std::uint16_t),
            &head,
            sizeof(head));
        std::atomic_ref<std::uint16_t>(
            *reinterpret_cast<std::uint16_t*>(
                memory + cursorLayout.available + sizeof(std::uint16_t)))
            .store(static_cast<std::uint16_t>(cursorPosted_), std::memory_order_release);
    }
    void kickCursor() const { writeKick(cursor_.kick); }
    [[nodiscard]] std::uint16_t cursorUsed() const
    {
        return std::atomic_ref<std::uint16_t>(
                   *reinterpret_cast<std::uint16_t*>(
                       ring_.memory().data() + cursorLayout.used + sizeof(std::uint16_t)))
            .load(std::memory_order_acquire);
    }
    [[nodiscard]] GpuResponse responseType(std::size_t number) const
    {
        return static_cast<GpuResponse>(responseTo(number).type);
    }
    /* Whether the guest has been called since it last was. */
    [[nodiscard]] bool called(int timeoutMilliseconds = 100) const
    {
        pollfd call {.fd = control_.call.readEnd.get(), .events = POLLIN};
        if (::poll(&call, 1, timeoutMilliseconds) != 1)
            return false;
        std::uint64_t count {};
        readExact(control_.call.readEnd.get(), &count, sizeof(count));
        return true;
    }
    /* The guest has seen everything it was called for so far. */
    void takeCalls() const
    {
        while (called(0)) {}
    }
    /* The interrupt descriptor of `queue`, which the guest reads. */
    [[nodiscard]] const Pipe& calls(std::uint32_t queue) const
    {
        return (queue == controlQueue ? control_ : cursor_).call;
    }
    /* The guest stops reading its interrupt descriptor for `queue`: its pipe
     * is filled until it takes no more, which is what a run of ordinary
     * completions leaves there when nobody reads. Returns the bytes in it. */
    [[nodiscard]] std::size_t fillCalls(std::uint32_t queue) const
    {
        const int descriptor = calls(queue).writeEnd.get();
        require((::fcntl(descriptor, F_GETFL) & O_NONBLOCK) != 0,
                "the device left the interrupt descriptor blocking");
        const std::uint64_t count = 1;
        std::size_t written = 0;
        for (;;) {
            const auto result = ::write(descriptor, &count, sizeof(count));
            if (result < 0 && errno == EINTR)
                continue;
            if (result != static_cast<ssize_t>(sizeof(count))) {
                require(result < 0 && errno == EAGAIN);
                return written;
            }
            written += sizeof(count);
        }
    }
    /* The guest reads what `descriptor` holds, and whatever the device adds
     * until it adds nothing for `quiet`, but for at least `atLeast` bytes
     * within two seconds. Returns the bytes read. */
    [[nodiscard]] static std::size_t readCalls(
        int descriptor,
        std::size_t atLeast,
        std::chrono::milliseconds quiet = std::chrono::milliseconds {150})
    {
        std::array<std::uint8_t, 4096> sink {};
        std::size_t total = 0;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds {2};
        for (;;) {
            pollfd input {.fd = descriptor, .events = POLLIN};
            const int ready = ::poll(&input, 1, static_cast<int>(quiet.count()));
            if (ready == 1) {
                const auto count = ::read(descriptor, sink.data(), sink.size());
                require(count > 0);
                total += static_cast<std::size_t>(count);
                continue;
            }
            if (total >= atLeast || std::chrono::steady_clock::now() >= deadline)
                return total;
        }
    }
    /* The guest installs a new interrupt descriptor for `queue`, and the old
     * pipe stays open here, so a write to the descriptor it replaced shows
     * in the pipe `calls()` no longer names. Returns the old pipe. */
    [[nodiscard]] Pipe replaceCalls(std::uint32_t queue)
    {
        auto& channels = queue == controlQueue ? control_ : cursor_;
        auto replaced = std::move(channels.call);
        channels.call = makePipe();
        const std::uint64_t index = queue;
        const std::array callDescriptors {channels.call.writeEnd.get()};
        sendRequestAndReadAcknowledgement(
            socket_,
            protocol::VhostRequest::setVringCall,
            bytesOf(index),
            callDescriptors);
        return replaced;
    }
    /* The front-end stops `queue`, and the device answers with its base. */
    void stop(std::uint32_t queue) const
    {
        const protocol::VringState state {.index = queue, .value = 0};
        sendRequest(
            socket_, protocol::VhostRequest::getVringBase, bytesOf(state), {}, false);
        (void)readValueReply<protocol::VringState>(
            socket_, protocol::VhostRequest::getVringBase);
    }
    /* The front-end gives up its ownership of the device. */
    void resetOwner() const
    {
        sendRequestAndReadAcknowledgement(
            socket_, protocol::VhostRequest::resetOwner, {});
    }
    /* The driver ends: the rings are disabled, and the GET_FEATURES of its
     * teardown retires them. */
    void endDriver() const
    {
        enableRings(false);
        (void)getFeatures(socket_);
    }
    /* The guest closes the end of the pipe that it reads. */
    void closeCalls(std::uint32_t queue)
    {
        (queue == controlQueue ? control_ : cursor_).call.readEnd.reset();
    }

private:
    struct Channels {
        Pipe call;
        Pipe kick;
    };

    /* Writes the chain of command `number`: its request at `requestOffset`
     * from the ring's page, which the device reads, and its response at
     * `responseOffset`, which it writes; and makes it the next entry of the
     * available ring. */
    void link(
        std::size_t number,
        std::size_t requestOffset,
        std::size_t requestLength,
        std::size_t responseOffset,
        std::size_t responseLength)
    {
        responseOffsets_.resize(number + 1U);
        responseOffsets_[number] = responseOffset;
        std::memset(ring_.memory().data() + responseOffset, 0xa5, responseLength);
        const auto head = static_cast<std::uint16_t>(2U * number);
        const auto chain = requestChain(
            requestOffset,
            static_cast<std::uint32_t>(requestLength),
            responseOffset,
            static_cast<std::uint32_t>(responseLength),
            head);
        auto* memory = ring_.memory().data();
        std::memcpy(
            memory + controlLayout.descriptors + head * sizeof(protocol::VirtqueueDescriptor),
            chain.data(),
            chain.size() * sizeof(chain[0]));
        std::memcpy(
            memory + controlLayout.available + protocol::splitRingHeaderSize +
                ((first_ + number) % queueDepth) * sizeof(std::uint16_t),
            &head,
            sizeof(head));
    }
    void start(std::uint32_t index, Layout layout, bool enableRing)
    {
        const protocol::VringState size {.index = index, .value = queueDepth};
        sendRequestAndReadAcknowledgement(
            socket_, protocol::VhostRequest::setVringNum, bytesOf(size));
        const protocol::VringAddress address {
            .index = index,
            .flags = 0,
            .descriptor = SplitRing::userBase + layout.descriptors,
            .used = SplitRing::userBase + layout.used,
            .available = SplitRing::userBase + layout.available,
            .log = 0,
        };
        sendRequestAndReadAcknowledgement(
            socket_, protocol::VhostRequest::setVringAddr, bytesOf(address));
        if (enableRing)
            enable(index, true);
        auto& channels = index == controlQueue ? control_ : cursor_;
        channels.call = makePipe();
        channels.kick = makePipe();
        const std::uint64_t queue = index;
        const std::array callDescriptors {channels.call.writeEnd.get()};
        sendRequestAndReadAcknowledgement(
            socket_, protocol::VhostRequest::setVringCall, bytesOf(queue), callDescriptors);
        const std::array kickDescriptors {channels.kick.readEnd.get()};
        sendRequestAndReadAcknowledgement(
            socket_, protocol::VhostRequest::setVringKick, bytesOf(queue), kickDescriptors);
    }
    void enable(std::uint32_t index, bool on) const
    {
        const protocol::VringState state {.index = index, .value = on ? 1U : 0U};
        sendRequestAndReadAcknowledgement(
            socket_, protocol::VhostRequest::setVringEnable, bytesOf(state));
    }

    int socket_;
    SplitRing ring_;
    Channels control_;
    Channels cursor_;
    std::size_t posted_ {};
    std::uint16_t first_ {};
    std::size_t cursorPosted_ {};
    std::size_t spillOffset_ {buffersOffset + (queueDepth / 2U) * bufferStride};
    std::vector<std::size_t> responseOffsets_;
};

/* A context the guest creates on the Virgl renderer, or on Venus when given
 * protocol::venusCapsetId. */
[[nodiscard]] inline std::vector<std::uint8_t> contextCreate(
    std::uint32_t contextId,
    std::uint32_t capset = protocol::virglCapsetId)
{
    protocol::GpuContextCreate create {};
    create.header.type = static_cast<std::uint32_t>(GpuCommand::contextCreate);
    create.header.contextId = contextId;
    create.nameLength = 1;
    create.contextInit = capset;
    create.debugName[0] = 'g';
    const auto bytes = bytesOf(create);
    return {bytes.begin(), bytes.end()};
}

/* A submission of one command word, with the fence the device defers. */
[[nodiscard]] inline std::vector<std::uint8_t> fencedSubmit(
    std::uint32_t contextId,
    std::uint64_t fenceId)
{
    protocol::GpuSubmit3d submit {};
    submit.header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    submit.header.flags = protocol::gpuFlagFence;
    submit.header.fenceId = fenceId;
    submit.header.contextId = contextId;
    submit.size = sizeof(std::uint32_t);
    std::vector<std::uint8_t> bytes(sizeof(submit) + submit.size);
    std::memcpy(bytes.data(), &submit, sizeof(submit));
    return bytes;
}

/* A submission of one command word whose fence is on the context's own
 * timeline, as a guest kernel with VIRTIO_GPU_F_UML_VIRGL_CTX_FENCE sends
 * it: the ring-index flag, and ring zero, the one a Virgl context has. */
[[nodiscard]] inline std::vector<std::uint8_t> ownTimelineSubmit(
    std::uint32_t contextId,
    std::uint64_t fenceId,
    std::uint8_t ringIndex = 0)
{
    protocol::GpuSubmit3d submit {};
    submit.header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    submit.header.flags =
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    submit.header.fenceId = fenceId;
    submit.header.contextId = contextId;
    submit.header.ringIndex = ringIndex;
    submit.size = sizeof(std::uint32_t);
    std::vector<std::uint8_t> bytes(sizeof(submit) + submit.size);
    std::memcpy(bytes.data(), &submit, sizeof(submit));
    return bytes;
}

/* A submission of one command word, with no fence. */
[[nodiscard]] inline std::vector<std::uint8_t> unfencedSubmit(
    std::uint32_t contextId)
{
    protocol::GpuSubmit3d submit {};
    submit.header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    submit.header.contextId = contextId;
    submit.size = sizeof(std::uint32_t);
    std::vector<std::uint8_t> bytes(sizeof(submit) + submit.size);
    std::memcpy(bytes.data(), &submit, sizeof(submit));
    return bytes;
}

/* The command that waits behind the fence and answers whether the context is
 * still there. */
[[nodiscard]] inline std::vector<std::uint8_t> contextDestroy(
    std::uint32_t contextId)
{
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::contextDestroy);
    header.contextId = contextId;
    const auto bytes = bytesOf(header);
    return {bytes.begin(), bytes.end()};
}

/* Returns once the server has handled every message sent before: its answer
 * to a configuration read comes after. Unlike GET_FEATURES, which a driver
 * sends to end, it asks nothing of the device. */
inline void settle(int socket)
{
    (void)readConfig(socket, 0, sizeof(protocol::GpuConfig));
}

} // namespace uml::gpu::testing

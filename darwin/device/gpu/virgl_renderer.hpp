// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "context_idle_tracker.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

struct iovec;
struct virgl_renderer_gl_ctx_param;

namespace uml::platform {
struct GraphicsRingFigures;
}

namespace uml::gpu {

class HostGlProvider;

// Owns the process-global virglrenderer instance. Every Apple product uses the
// same opaque EGL provider backed by Metal; provider state never changes this
// public class layout.
class VirglRenderer {
public:
    static constexpr std::uint32_t sharedMemoryBlobDescriptor = 3;

    struct Capset {
        std::uint32_t maximumVersion {};
        std::vector<std::uint8_t> data;
    };

    struct Resource3d {
        std::uint32_t resourceId {};
        std::uint32_t target {};
        std::uint32_t format {};
        std::uint32_t bind {};
        std::uint32_t width {};
        std::uint32_t height {};
        std::uint32_t depth {};
        std::uint32_t arraySize {};
        std::uint32_t lastLevel {};
        std::uint32_t sampleCount {};
        std::uint32_t flags {};
    };

    struct Box {
        std::uint32_t x {};
        std::uint32_t y {};
        std::uint32_t z {};
        std::uint32_t width {};
        std::uint32_t height {};
        std::uint32_t depth {};
    };

    /* The Metal texture a resource is stored in, as the renderer describes
     * it. The texture is borrowed: it stays valid while the resource keeps
     * its storage, so a caller asks again for every frame. */
    struct NativeTexture {
        void* texture {};
        std::uint32_t format {};
        std::uint32_t width {};
        std::uint32_t height {};
        /* The resource's first row is the bottom of the image it holds. */
        bool bottomUp {};
    };

    struct ResourceBlob {
        std::uint32_t resourceId {};
        std::uint32_t contextId {};
        std::uint32_t memory {};
        std::uint32_t flags {};
        std::uint64_t blobId {};
        std::uint64_t size {};
    };

    VirglRenderer();
    ~VirglRenderer();

    /* Bounds the device memory a Venus guest may allocate to `bytes`,
     * counted against everything the host GPU holds for this process, or
     * zero for no bound. Takes effect for the next renderer constructed. The
     * pool admits reservations only up to `bytes` less
     * deviceMemoryReserveBytes, the room the memory it never refuses grows
     * into. */
    static void setDeviceMemoryLimit(std::uint64_t bytes) noexcept;
    static constexpr std::uint64_t deviceMemoryReserveBytes = 16ULL << 20;

    /* Whether the host's Vulkan driver may advertise ray tracing to the
     * guests of the next renderer constructed, on a GPU that has the
     * hardware. Without a call it may not. */
    static void setRayTracingAllowed(bool allowed) noexcept;

    /* Called, from the render server's threads, for each allocation of a
     * Venus guest that failed for want of device memory, after the pool had
     * freed what it could. Cleared when the renderer goes. */
    using MemoryRefusalObserver = void (*)(void* data) noexcept;
    static void setMemoryRefusalObserver(
        MemoryRefusalObserver observer, void* data) noexcept;

    /* Called, from the render server's threads, whenever the device memory a
     * Venus context's guest holds changes: its size when an allocation
     * succeeds and minus that size when the memory is freed or the context
     * goes. Memory the host driver only imports is not reported. Cleared
     * when the renderer goes. */
    using MemoryAccountObserver = void (*)(
        void* data, std::uint32_t contextId, std::int64_t delta) noexcept;
    static void setMemoryAccountObserver(
        MemoryAccountObserver observer, void* data) noexcept;

    /* Called, from the render server's thread that runs a Venus allocation
     * the pool refused, before the guest is answered: returns whether to try
     * the allocation again, after waiting as long as the observer chooses.
     * `waited` follows, on the same thread, for each allocation the observer
     * returned true for, with whether it was made. Cleared when the renderer
     * goes. */
    using MemoryWaitObserver = bool (*)(void* data, std::uint32_t contextId,
        std::uint64_t bytes, std::uint32_t attempt) noexcept;
    using MemoryWaitedObserver = void (*)(void* data, bool admitted) noexcept;
    static void setMemoryWaitObserver(MemoryWaitObserver wait,
        MemoryWaitedObserver waited, void* data) noexcept;

    /* The device memory budget and what the process holds against it, while
     * a renderer with a budget exists; any thread. Nothing without one. The
     * usage is the pool's own, which is what the budget refuses by
     * (accountedGpuBytes(), plus the reservations in flight). It includes
     * memory the host's drivers hold for reuse. The ceiling is the usage the
     * pool refuses above: the budget less deviceMemoryReserveBytes. */
    struct DeviceMemory {
        std::uint64_t budgetBytes {};
        std::uint64_t usageBytes {};
        std::uint64_t ceilingBytes {};
    };
    [[nodiscard]] static std::optional<DeviceMemory> deviceMemory() noexcept;

    /* Frees what the host's drivers cache for reuse, the way the pool does
     * before it refuses, and returns how many cached allocations that freed;
     * any thread. Nothing while no renderer with a budget exists. */
    static std::uint64_t reclaimCachedMemory() noexcept;

    /* While the application holds the guest's GPU requests (the gate of
     * request_gate.hpp is closed) the host's GPU is not to be used, and a
     * reclaim, which frees driver allocations and so touches it, does nothing:
     * it returns 0. Setting it waits for a reclaim that is inside, and clearing
     * it waits for nothing; any thread. */
    static void setBackgroundHeld(bool held) noexcept;
    /* Whether it is set. */
    [[nodiscard]] static bool backgroundHeld() noexcept;

    /* Where each Venus ring thread is in its commands, for the graphics wait
     * record: the renderer library's own table, read without a lock or a
     * wait, so it is safe on any thread and while a ring runs. It names at
     * most `max` rings, and no renderer is needed to ask. A renderer has the
     * platform's wait figures read it for as long as it is up. */
    static std::size_t readVenusRingFigures(
        uml::platform::GraphicsRingFigures* out, std::size_t max) noexcept;
    static std::uint32_t readVenusEndingContexts() noexcept;

    VirglRenderer(const VirglRenderer&) = delete;
    VirglRenderer& operator=(const VirglRenderer&) = delete;

    [[nodiscard]] Capset capset(std::uint32_t capsetId) const;
    [[nodiscard]] int createContext(
        std::uint32_t contextId,
        std::uint32_t flags,
        std::string_view debugName) noexcept;
    void destroyContext(std::uint32_t contextId) noexcept;

    [[nodiscard]] int submit(
        std::uint32_t contextId,
        std::span<const std::uint8_t> command) noexcept;
    [[nodiscard]] int createResource3d(
        const Resource3d& resource) noexcept;
    [[nodiscard]] int createResourceBlob(
        const ResourceBlob& resource) noexcept;
    [[nodiscard]] int exportResourceBlob(
        std::uint32_t resourceId,
        std::uint32_t& descriptorType,
        int& descriptor) noexcept;
    [[nodiscard]] int resourceMapInfo(
        std::uint32_t resourceId,
        std::uint32_t& mapInfo) noexcept;
    [[nodiscard]] int mapResource(
        std::uint32_t resourceId,
        void*& mapping,
        std::uint64_t& size) noexcept;
    void unmapResource(std::uint32_t resourceId) noexcept;
    [[nodiscard]] int createBlobScanout(
        std::uint32_t resourceId,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t format,
        std::uint32_t stride,
        std::uint32_t offset,
        void*& texture) noexcept;
    void releaseBlobScanout(void* texture) noexcept;
    [[nodiscard]] int transferResource(
        bool toHost,
        std::uint32_t resourceId,
        std::uint32_t contextId,
        std::uint32_t level,
        std::uint32_t stride,
        std::uint32_t layerStride,
        const Box& box,
        std::uint64_t offset) noexcept;
    /* A transfer to the host of a resource whose bytes the caller holds, as the
     * guest's backing held them at the transfer's `offset`. */
    [[nodiscard]] int transferResourceFromBytes(
        std::uint32_t resourceId,
        std::uint32_t contextId,
        std::uint32_t level,
        std::uint32_t stride,
        std::uint32_t layerStride,
        const Box& box,
        std::span<const std::uint8_t> bytes) noexcept;
    [[nodiscard]] int readResourceRectangle(
        std::uint32_t resourceId,
        std::span<std::uint8_t> destination,
        std::uint32_t x,
        std::uint32_t y,
        std::uint32_t width,
        std::uint32_t height) noexcept;
    [[nodiscard]] int resourceMetalTexture(
        std::uint32_t resourceId,
        NativeTexture& texture) noexcept;
    /* The same, but waits for the work another context has queued on the
     * texture to be submitted instead of answering EAGAIN. */
    [[nodiscard]] int resourceMetalTextureWaiting(
        std::uint32_t resourceId,
        NativeTexture& texture) noexcept;
    [[nodiscard]] int createFenceAndWait(
        std::uint32_t contextId,
        std::uint32_t ringIndex,
        std::uint64_t fenceId,
        const std::atomic_bool* stopRequested) noexcept;
    [[nodiscard]] int createContextFence(
        std::uint32_t contextId,
        std::uint32_t ringIndex,
        std::uint64_t fenceCookie) noexcept;
    [[nodiscard]] int pollContextFences(
        std::uint32_t contextId) noexcept;
    [[nodiscard]] int pollRenderer() noexcept;
    [[nodiscard]] bool hasPendingWork() noexcept;
    [[nodiscard]] int contextFenceStatus(
        std::uint32_t contextId,
        std::uint32_t ringIndex,
        std::uint64_t fenceCookie) noexcept;
    void unrefResource(std::uint32_t resourceId) noexcept;
    /* The bytes a Virgl resource's storage takes on the host; 0 for a
     * resource with none of its own. */
    [[nodiscard]] std::uint64_t resourceStorageBytes(
        std::uint32_t resourceId) noexcept;
    [[nodiscard]] int attachBacking(
        std::uint32_t resourceId,
        std::span<iovec> backing) noexcept;
    void detachBacking(std::uint32_t resourceId) noexcept;
    [[nodiscard]] int attachResource(
        std::uint32_t contextId,
        std::uint32_t resourceId) noexcept;
    [[nodiscard]] int detachResource(
        std::uint32_t contextId,
        std::uint32_t resourceId) noexcept;
    void resetFenceState() noexcept;

    /* Guest GL contexts that have gone quiet release what the host GL driver
     * keeps for them, and so does the renderer's own context (context 0),
     * where a resource is made and transferred when a command names no guest
     * context. A context is idle once a second has passed since its last
     * command, transfer, resource creation or fence and it has no fence
     * outstanding; the renderer is told once, and again after the context is
     * next active. The service thread asks how long until the next context
     * could be idle, arms a timer for it, and calls trimIdleContexts when it
     * fires. A destroyed context leaves the driver caching what it used, and
     * trimIdleContexts also asks the host drivers to release their caches
     * once the surviving contexts have released what the destruction freed
     * (ContextIdleTracker::noteDestroyed). A Venus context that has been
     * quiet for twice the interval has the host's Vulkan devices release the
     * command storage they keep for reuse and have not used for a second; so
     * do reclaimCachedMemory and a refused reservation. */
    [[nodiscard]] std::optional<std::chrono::steady_clock::duration>
        nextIdleTrimDelay() const noexcept;
    void trimIdleContexts() noexcept;
    /* Every fence the guest was owed has been answered without the renderer,
     * so the idle trim stops waiting for them
     * (ContextIdleTracker::fencesAnswered). Calls nothing of the host's GPU. */
    void noteFencesAnswered() noexcept;

    /* Waits up to `timeout` for the work of every guest GL context to have
     * reached the host GPU and finished, including what a context's driver
     * thread has queued and not yet submitted. 0 when nothing is left,
     * ETIMEDOUT when something is. Submits nothing; the thread that drives
     * the renderer calls it. */
    [[nodiscard]] int quiesce(std::chrono::milliseconds timeout) noexcept;

    /* The same for every Venus context's fenced work: 0 once every fence the
     * guest was owed has retired, which the host queue it was submitted to
     * does only after the work before it is done, ETIMEDOUT when one has not
     * at `timeout`. Retires fences, as pollRenderer does, and submits nothing;
     * work with no fence behind it is not waited for. */
    [[nodiscard]] int quiesceVenus(std::chrono::milliseconds timeout) noexcept;

    /* The process is ending without unwinding (exit_drain.hpp): closes the
     * Venus queues to every later submission, from whichever ring or socket
     * it comes, and waits up to `timeout` for the commits they already took,
     * which no fence of the guest's names when it had none. 0 when nothing is
     * left, ETIMEDOUT when something is. There is no way back: only a process
     * that is ending calls it. Needs no renderer and no thread of its own. */
    [[nodiscard]] static int stopVenusForExit(
        std::chrono::milliseconds timeout) noexcept;

    /* Arms, with a nonzero `limit`, a deadline that far from now after which a
     * Venus device's teardown stops waiting for its queues' work and loses the
     * device instead; disarms it with zero. A clean stop of a guest that keeps
     * its queues busy then ends by the deadline. */
    static void setVenusTeardownDeadline(
        std::chrono::milliseconds limit) noexcept;

    /* How long a teardown of Venus devices may take, from the moment it is
     * armed: a reset's, and the renderer's own cleanup. */
    static constexpr std::chrono::milliseconds venusTeardownLimit {15'000};

    /* Destroying a context only asks the render server to end it; the
     * worker's own teardown (a Venus device waits for its queues in it) runs
     * after destroyContext has returned. Waits up to `timeout` for every
     * context destroyed so far to have ended: 0 once they have, ETIMEDOUT when
     * `timeout` passed first, EIO when the render server cannot be reached.
     * Nothing waits, and 0 is returned, for a renderer with no render server.
     * Runs on the thread that destroyed the contexts. */
    [[nodiscard]] int waitContextTeardown(
        std::chrono::milliseconds timeout) noexcept;

private:
    [[nodiscard]] int metalTexture(
        std::uint32_t resourceId,
        NativeTexture& texture,
        bool wait) noexcept;
    static void* createGlContext(
        void* cookie,
        int scanoutIndex,
        virgl_renderer_gl_ctx_param* parameters) noexcept;
    static void destroyGlContext(void* cookie, void* context) noexcept;
    static int makeGlContextCurrent(
        void* cookie,
        int scanoutIndex,
        void* context) noexcept;
    static void* getEglDisplay(void* cookie) noexcept;
    static void writeFence(void* cookie, std::uint32_t fenceId) noexcept;
    static void writeContextFence(
        void* cookie,
        std::uint32_t contextId,
        std::uint32_t ringIndex,
        std::uint64_t fenceId) noexcept;
    void noteContextActivity(std::uint32_t contextId) noexcept;
    void noteResourceReleased() noexcept;
    [[nodiscard]] static std::uint64_t contextRingKey(
        std::uint32_t contextId,
        std::uint32_t ringIndex) noexcept;

    mutable std::mutex mutex_;
    std::condition_variable fenceCondition_;
    std::unordered_map<std::uint64_t, std::uint64_t> retiredContextFences_;
    std::atomic_bool fenceCallbackFailed_ {};
    std::unique_ptr<HostGlProvider> provider_;
    std::uint32_t retiredFence_ {};
    ContextIdleTracker idleContexts_;
    bool idleTrimEnabled_ {true};
};

} // namespace uml::gpu

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct virgl_renderer_gl_ctx_param;

namespace uml::gpu {

// Owns the single product-fixed host GL facade. The public renderer retains
// only an opaque pointer to this object, so provider state cannot change the
// layout seen by protocol, transport, or application consumers. Every provider
// of a process has the same EGL display, which lives as long as one uses it.
class HostGlProvider final {
public:
    struct ContextProbe {
        std::uint32_t requestedMajor {};
        std::uint32_t requestedMinor {};
        bool created {};
        std::uint32_t eglError {};
        std::uint32_t actualMajor {};
        std::uint32_t actualMinor {};
        std::string vendor;
        std::string renderer;
        std::string version;
        std::string shadingLanguageVersion;
        std::vector<std::string> extensions;
    };

    HostGlProvider() = default;
    ~HostGlProvider();

    HostGlProvider(const HostGlProvider&) = delete;
    HostGlProvider& operator=(const HostGlProvider&) = delete;

    [[nodiscard]] void* createContext(
        const virgl_renderer_gl_ctx_param& parameters) noexcept;
    void destroyContext(void* context) noexcept;
    [[nodiscard]] int makeCurrent(void* context) noexcept;
    [[nodiscard]] void* display() noexcept;
    [[nodiscard]] ContextProbe probeContext(
        std::uint32_t major,
        std::uint32_t minor) noexcept;

    /* Frees what the provider's GL driver keeps for reuse and nothing uses,
     * and returns how many cached allocations that released. The device
     * memory pool calls it, when it is about to refuse a reservation, on the
     * refused thread, and the device calls it for the memory report, on the
     * transport thread: a thread may be inside a call of this provider and
     * hold the provider's lock or EGL's, so this takes no lock of either. */
    [[nodiscard]] std::uint64_t releaseCachedMemory() noexcept;

    /* Leaves this provider's use of the display to the next provider that
     * comes, so that the display and what its driver holds outlive this object
     * until then. Destroy this provider's contexts first. */
    void leaveDisplayToNextUser() noexcept;

private:
    // EGL display creation and context topology changes are serialized.
    // makeCurrent remains per-thread and lock-free after display publication;
    // renderer cleanup completes before this object's destructor can retire
    // that immutable display.
    std::mutex mutex_;
    std::atomic<void*> display_ {};
    // eglReleaseCachedMemoryMESA, found on first use. A pointer found twice
    // is the same pointer.
    std::atomic<void*> releaseCachedMemory_ {};
    void* config_ {};
    void* sharedContext_ {};
};

} // namespace uml::gpu

// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

namespace uml::platform {

/* What a full table of direct-link records costs the AArch32 JIT, for a reader
 * that must not wait on an executor: the session record's checkpoint
 * (runtime/session_record.hpp) writes both for the session. An executor whose
 * table is full stores later blocks without a record, so that every warm jump
 * to one goes back through the dispatcher; it counts those entries and, past
 * a threshold, recycles its cache (cpu/arm64/jit/README.md). One copy per
 * image, and the runtime and the JIT share an image. */
struct JitLinkFigures final {
    /* Warm entries into blocks without a record since the process began. An
     * executor adds them in batches and when its cache is cleared, so the
     * total is at most a batch per executor behind. */
    std::uint64_t unlinkedHits {};
    /* Caches recycled because of them. */
    std::uint64_t recycles {};
};

namespace detail {
inline std::atomic<std::uint64_t> jitUnlinkedHits {0};
inline std::atomic<std::uint64_t> jitLinkRecycles {0};
} // namespace detail

inline void noteJitUnlinkedHits(std::uint64_t count) noexcept
{
    detail::jitUnlinkedHits.fetch_add(count, std::memory_order_relaxed);
}

inline void noteJitLinkRecycle() noexcept
{
    detail::jitLinkRecycles.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline JitLinkFigures jitLinkFigures() noexcept
{
    return {detail::jitUnlinkedHits.load(std::memory_order_relaxed),
        detail::jitLinkRecycles.load(std::memory_order_relaxed)};
}

} // namespace uml::platform

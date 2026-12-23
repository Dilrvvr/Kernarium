// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace uml::platform {

/* What the x86-64 JIT translated and lost, for a reader that must not wait on
 * a vCPU: the session record's checkpoint (runtime/session_record.hpp) writes
 * them for the session. Each engine counts on a cache line of its own, outside
 * translated code (cpu/x86_64/jit/README.md). One copy per image, and the
 * runtime and the JIT share an image. All totals since the process began. */
struct X86JitFigures final {
    /* Units compiled: a request to the translated code store that ended
     * without a placement, and a unit compiled without one (a single
     * instruction, a capped compile, no store). An attempt that a fetch fault
     * ends counts. */
    std::uint64_t made{};
    /* Units placed from the store. */
    std::uint64_t placed{};
    /* Live address spaces released because the engine held as many as it
     * keeps. */
    std::uint64_t evicted{};
    /* Segments of a code pool given up to make room: their units alone are
     * lost. */
    std::uint64_t wrapped{};
    /* Every other drop of an address space's whole translation: changed code
     * the engine could not narrow, more pages than it may track, a stuck
     * writer it lost count of. A publication that reaches more addresses
     * than it can name drops translations without counting here. */
    std::uint64_t lost{};
    /* vCPU time in store requests: that of one in 64, times 64. */
    std::uint64_t timedNs{};
    /* Pages whose translations stayed where the code history was too short to
     * name what changed, and only the pages that may have changed were
     * dropped. */
    std::uint64_t kept{};
};

/* The sizes the run's JIT was given; all zero where it takes no plan. */
struct X86JitPlan final {
    std::uint32_t vcpus{};
    std::uint32_t spaces{};
    std::uint32_t poolKib{};
    std::uint32_t storeKib{};
    std::uint32_t regionMib{};
};

struct X86JitReading final {
    /* Whether the run's JIT is the x86-64 one, and whether an engine of it
     * has a store, so that timedNs says something. */
    bool running{};
    bool timed{};
    X86JitPlan plan{};
    X86JitFigures figures{};
};

/* One engine's counts. */
struct alignas(128) X86JitCounters final {
    std::atomic<std::uint64_t> made{0};
    std::atomic<std::uint64_t> placed{0};
    std::atomic<std::uint64_t> evicted{0};
    std::atomic<std::uint64_t> wrapped{0};
    std::atomic<std::uint64_t> lost{0};
    std::atomic<std::uint64_t> timedNs{0};
    std::atomic<std::uint64_t> kept{0};
};

namespace detail {
/* More than the vCPUs of a run; engines past that share a line, which is
 * only slower. */
inline std::array<X86JitCounters, 64> x86JitCounters{};
inline std::atomic<std::uint32_t> x86JitEngines{0};
inline constexpr std::uint32_t x86JitRunning = 1U << 0;
inline constexpr std::uint32_t x86JitTimed = 1U << 1;
inline std::atomic<std::uint32_t> x86JitState{0};
inline std::array<std::atomic<std::uint32_t>, 5> x86JitPlan{};
} // namespace detail

[[nodiscard]] inline X86JitCounters& claimX86JitCounters() noexcept {
    const auto engine = detail::x86JitEngines.fetch_add(1, std::memory_order_relaxed);
    return detail::x86JitCounters[engine % detail::x86JitCounters.size()];
}

/* Before a run's first engine. */
inline void beginX86JitRun(const X86JitPlan& plan) noexcept {
    const std::array<std::uint32_t, 5> sizes{
        plan.vcpus, plan.spaces, plan.poolKib, plan.storeKib, plan.regionMib};
    for (std::size_t size = 0; size != sizes.size(); ++size) {
        detail::x86JitPlan[size].store(sizes[size], std::memory_order_relaxed);
    }
    detail::x86JitState.store(detail::x86JitRunning, std::memory_order_release);
}

inline void noteX86JitTimed() noexcept {
    detail::x86JitState.fetch_or(detail::x86JitTimed, std::memory_order_relaxed);
}

inline void endX86JitRun() noexcept {
    detail::x86JitState.store(0, std::memory_order_release);
}

[[nodiscard]] inline X86JitReading x86JitReading() noexcept {
    X86JitReading reading;
    const auto state = detail::x86JitState.load(std::memory_order_acquire);
    reading.running = (state & detail::x86JitRunning) != 0;
    reading.timed = (state & detail::x86JitTimed) != 0;
    reading.plan = {detail::x86JitPlan[0].load(std::memory_order_relaxed),
        detail::x86JitPlan[1].load(std::memory_order_relaxed),
        detail::x86JitPlan[2].load(std::memory_order_relaxed),
        detail::x86JitPlan[3].load(std::memory_order_relaxed),
        detail::x86JitPlan[4].load(std::memory_order_relaxed)};
    for (const auto& engine : detail::x86JitCounters) {
        reading.figures.made += engine.made.load(std::memory_order_relaxed);
        reading.figures.placed += engine.placed.load(std::memory_order_relaxed);
        reading.figures.evicted += engine.evicted.load(std::memory_order_relaxed);
        reading.figures.wrapped += engine.wrapped.load(std::memory_order_relaxed);
        reading.figures.lost += engine.lost.load(std::memory_order_relaxed);
        reading.figures.timedNs += engine.timedNs.load(std::memory_order_relaxed);
        reading.figures.kept += engine.kept.load(std::memory_order_relaxed);
    }
    return reading;
}

} // namespace uml::platform

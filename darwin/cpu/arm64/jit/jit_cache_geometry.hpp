// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>

#ifndef UML_JIT_RUNTIME_DIAGNOSTICS
#define UML_JIT_RUNTIME_DIAGNOSTICS 0
#endif

namespace uml::cpu::arm64 {

class JitExecutor;

/*
 * How much retained host memory the JIT cache may spend, and how it is
 * divided. This covers every allocation made eagerly for an admitted
 * executor. Compiler results beyond the executor's compile arena remain
 * transient caller scratch rather than cache-owned storage.
 *
 * The total is chosen and every per-executor structure is derived from it
 * (G135), so retained JIT memory stays bounded however many guest CPUs run.
 *
 * The budget is a whole-process figure. Each expected executor, one per guest
 * CPU, receives a private cache of min(cap, budget / executors); a budget
 * beyond the executors' caps is not allocated. The rule depends on the budget
 * and the executor count alone, so every platform splits the same way. The
 * whole budget defaults to half of guest
 * memory, which the emulator reads from the guest's own `mem=` argument, and
 * under a process memory limit to the gadget cache's budget
 * (runtime/guest_memory_budget.hpp).
 * `--jit-cache-budget=` overrides the whole budget and
 * `--jit-executor-cache-budget=` may lower the private per-executor cap.
 */
/* The saved-word arena's bytes for each cache set. A block is at most 256
 * bytes of words, and most are a few words. */
inline constexpr std::size_t saved_guest_word_bytes_per_set = 192U;

enum class JitCacheTier {
	legacy,
	tiny_linkless,
	compact,
	production,
};

struct JitCacheGeometry final {
	std::size_t cache_sets{};
	std::size_t block_links{};
	std::size_t indirect_links{};
	std::size_t arena_bytes{};
	std::size_t tracked_store_arena_bytes{};
	/* The saved-word arena's bytes for each cache set: the constant above,
	 * and more for a geometry that the v2 backend rebalanced. */
	std::size_t saved_word_bytes_per_set{saved_guest_word_bytes_per_set};
	/* The private cap after the AOT charge and split among executors. */
	std::size_t allowance{};
	JitCacheTier tier{JitCacheTier::legacy};

	[[nodiscard]] bool linkless() const noexcept
	{
		return tier == JitCacheTier::tiny_linkless;
	}

	[[nodiscard]] bool operator==(const JitCacheGeometry &) const noexcept =
		default;
	[[nodiscard]] bool valid() const noexcept;
	/* The saved-word arena: the guest words each cached block keeps to be
	 * validated exactly after an unrelated code change. It holds the words
	 * of the blocks translated since the cache was last cleared, so it
	 * scales with the cache's sets, not with their ways. */
	[[nodiscard]] std::size_t saved_guest_word_bytes() const noexcept;
	[[nodiscard]] std::size_t total_bytes() const noexcept;
	/* The executable memory one executor of this geometry keeps: its code,
	 * tracked-store and single-instruction arenas, each in whole 16 KiB
	 * granules. A region that must hold every executor's arenas is this
	 * times the executor count; total_bytes() already charges the same
	 * mappings to the budget. */
	[[nodiscard]] std::size_t executable_bytes() const noexcept;
};

inline constexpr unsigned maximum_jit_cache_executors = 64;

/* The storage an executor keeps for the containers of its compilations
 * (CompileArena): charged to every executor's geometry, so it comes out of
 * the code arena and the budget stays what it was. A compilation that needs
 * more takes transient heap storage for the excess. */
inline constexpr std::size_t compile_arena_bytes = 64U * 1024U;

/* The compile arena of an executor of the v2 backend: the legacy executor's
 * less what the runtime context of the backend has grown by since the
 * budgets were derived (v2::funded_context_bytes), so that the executor is
 * accounted at the bytes it always was (jit_v2_total_bytes). The legacy
 * backend and AArch32 compile in it; a compilation that outgrows it takes
 * heap storage for the excess, as for the legacy executor's. */
[[nodiscard]] std::size_t jit_v2_compile_arena_bytes() noexcept;

/* An executor's complete retained geometry, not merely the block lookup
 * array, is capped at 256 MiB.
 */
inline constexpr std::size_t default_jit_cache_budget_per_executor =
	256U * 1024U * 1024U;

/* The host-only override may lower an executor's cache for diagnosis. It
 * cannot grow one executor beyond the production 256 MiB ceiling.
 */
inline constexpr std::size_t maximum_jit_cache_budget_per_executor =
	256U * 1024U * 1024U;

/* Publishes one indivisible whole-process budget and executor-count pair.
 * Called during startup, before any executor exists. The first valid pair wins,
 * an identical repeat succeeds, and a different later pair fails so a new run
 * cannot silently reuse geometry derived for another configuration. Invalid
 * values fail without publishing anything. Constructing an executor before
 * explicit publication claims the documented fallback pair.
 */
[[nodiscard]] bool set_jit_cache_budget(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept;

/* Whether a whole-process pair can still be published: none has been, or the
 * published one is this one. The test set_jit_cache_budget applies, without
 * publishing. */
[[nodiscard]] bool jit_cache_budget_publishable(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept;

/* What a JIT run with ahead-of-time code (cpu/arm64/aot) takes out of the
 * budget before the executors' caches are derived from the rest: every
 * executor's tables and the process's verdict table, which the component
 * keeps in memory. It is a function of the build (the component's capacities)
 * and of the pair alone, whatever a run selects, so the geometry stays valid
 * across restarts and a device region prepared once fits every run. Zero in a
 * build without the component, and zero where the budget cannot fund both:
 * what the charge leaves would not give every executor a usable cache. The
 * geometry is then the JIT's alone, and the launch does not select the
 * component. */
[[nodiscard]] std::size_t jit_cache_aot_charge(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept;

/* Whether the pair funds the component's tables (a nonzero charge): the one
 * decision that device preparation (the region it wires), the launch (the
 * choice of the component) and the geometry all take. */
[[nodiscard]] inline bool jit_cache_funds_aot(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept
{
	return jit_cache_aot_charge(total_bytes, executors,
		per_executor_bytes) != 0;
}

/* Pure geometry derivation used by the published process configuration and by
 * budget-accounting tests. total_bytes is the whole-process JIT budget; the
 * charge above comes out of it first.
 */
[[nodiscard]] JitCacheGeometry derive_jit_cache_geometry(
	std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept;

/* Smallest accounted per-executor payload that can construct usable cache and
 * arena resources. A whole-process budget must provide at least this much to
 * every executor.
 */
[[nodiscard]] std::size_t
minimum_jit_cache_budget_per_executor() noexcept;

/* Exact minimum whole-process budget: every executor's minimum. */
[[nodiscard]] std::size_t
minimum_jit_cache_budget(unsigned executors) noexcept;

/* The v2 backend's tables of units and of links between them, which it keeps
 * in proportion to its code arena; its table of indirect targets is a fixed
 * size. */
struct JitV2Tables final {
	std::size_t units{};
	std::size_t edges{};
};
[[nodiscard]] JitV2Tables jit_v2_tables(std::size_t arena_bytes) noexcept;

/* What an executor of the v2 backend retains with `geometry`: its total
 * bytes, the v2 tables (the site table at its capacity) and its runtime
 * context. */
[[nodiscard]] std::size_t jit_v2_total_bytes(
	const JitCacheGeometry &geometry) noexcept;

/* The previous v2 geometry, which caps the charge of the tiered geometry
 * where it funded v2. An invalid result means that budget previously ran
 * the legacy geometry. */
[[nodiscard]] JitCacheGeometry rebalance_jit_cache_geometry_for_v2(
	const JitCacheGeometry &legacy) noexcept;

/* Funds v2 at every admitted legacy allowance. The preceding active
 * geometry caps the total charge and the legacy geometry caps executable
 * memory, including when A32 starts after A64 has filled the cache. */
[[nodiscard]] JitCacheGeometry tiered_jit_cache_geometry_for_v2(
	const JitCacheGeometry &legacy) noexcept;

/* The per-executor geometry derived from the published budget. */
[[nodiscard]] JitCacheGeometry jit_cache_geometry() noexcept;

/* An executor lease is acquired before any cache or arena allocation. At
 * most the configured executor count may be live. Managed emulator runs keep
 * those leases in a session-owned pool and borrow them across lightweight task
 * wrappers. Standalone diagnostic and embedding executors use the public
 * lease path only outside a managed session; the pool uses a private tagged
 * path only while such a session is active. A rejected lease carries invalid
 * geometry and allocates no JIT-owned backing resources.
 */
class JitCacheExecutorLease final {
public:
	JitCacheExecutorLease() noexcept;
	~JitCacheExecutorLease();
	JitCacheExecutorLease(JitCacheExecutorLease &&other) noexcept;

	JitCacheExecutorLease(const JitCacheExecutorLease &) = delete;
	JitCacheExecutorLease &operator=(const JitCacheExecutorLease &) = delete;
	JitCacheExecutorLease &operator=(JitCacheExecutorLease &&) = delete;

	[[nodiscard]] bool admitted() const noexcept { return admitted_; }
	[[nodiscard]] const JitCacheGeometry &geometry() const noexcept
	{
		return geometry_;
	}

private:
	friend class JitExecutor;
	enum class Admission {
		standalone,
		managed_pool,
	};
	explicit JitCacheExecutorLease(Admission admission) noexcept;

	JitCacheGeometry geometry_{};
	bool admitted_{};
};

/* Emulator runs take a process-wide session before entering a JIT-capable
 * kernel. This activates the bounded executor pool and prevents two identical
 * configurations from splitting it and partially starting two guests.
 */
class JitCacheRunSession final {
public:
	JitCacheRunSession() noexcept;
	~JitCacheRunSession();

	JitCacheRunSession(const JitCacheRunSession &) = delete;
	JitCacheRunSession &operator=(const JitCacheRunSession &) = delete;

	[[nodiscard]] bool admitted() const noexcept { return admitted_; }

private:
	bool admitted_{};
};

[[nodiscard]] bool acquire_jit_cache_run_session() noexcept;
void release_jit_cache_run_session() noexcept;

#if UML_JIT_RUNTIME_DIAGNOSTICS
using JitCacheRunSessionReservedHook = void (*)(void *) noexcept;
/* Pauses diagnostic activation after the registry reserves the managed run but
 * before the executor pool publishes its session token. */
[[nodiscard]] bool acquire_jit_cache_run_session_after_reservation_for_test(
	JitCacheRunSessionReservedHook hook, void *context) noexcept;
#endif

} // namespace uml::cpu::arm64

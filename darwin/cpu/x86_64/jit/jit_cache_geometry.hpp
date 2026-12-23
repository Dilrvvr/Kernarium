// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* How much memory the bounded x86-64 JIT may keep and how it divides
 * it, where one blessed executable region is a fixed budget and every FEXCore
 * structure must fit the process's cache budget (runtime/guest_memory_budget.hpp,
 * x86_jit_cache_budget). The budget is one whole-process figure; each vCPU's
 * engine takes an equal share, which holds at most
 * `spaces_per_executor` address-space contexts, each with a code buffer of a
 * fixed size that starts over in place when it fills, a software TLB, a
 * lookup cache of a bounded first level and the metadata of its translations.
 * Every figure the derivation takes is a named limit below, and the engine
 * enforces each one (fex_engine.hpp: FexEngineOptions).
 *
 * The iOS device takes the region and the macOS x86-64 product takes the same
 * plan on its write window. Any other build that keeps a window (the unit
 * trees') runs FEXCore's own sizes and takes from the plan only whether to
 * fund a translated-code store. */

#include <array>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>

namespace uml::cpu::x86_64::jit {

/* The granule an iOS device serves executable memory in: the host page
 * (jit_memory::host_page_bytes). */
inline constexpr std::size_t executable_granule_bytes = 16U * 1024U;

/* The most vCPUs, and so engines, a budget is divided among: the guest
 * kernel's CONFIG_NR_CPUS. */
inline constexpr unsigned maximum_executors = 64;

/* The address-space contexts one vCPU's engine keeps translations for: the
 * most it holds at once, and the fewest a budget too small for the most is
 * divided into. An engine that needs one more releases the least recently
 * used. */
inline constexpr std::size_t maximum_spaces_per_executor = 4;
inline constexpr std::size_t minimum_spaces_per_executor = 2;

/* The bytes of one context's code buffer, a multiple of the granule: the
 * least that is worth a context and the most a buffer takes however large the
 * budget (FEXCore reaches every block of a buffer with a direct branch). The
 * derivation prefers the most spaces whose buffers are each at least
 * preferred_code_buffer_bytes. */
inline constexpr std::size_t minimum_code_buffer_bytes = 512U * 1024U;
inline constexpr std::size_t preferred_code_buffer_bytes = 2U * 1024U * 1024U;
inline constexpr std::size_t maximum_code_buffer_bytes = 32U * 1024U * 1024U;

/* What a context holds beside its code buffer, charged to the budget: the
 * dispatcher FEXCore emits for it (executable, whole granules), its software
 * TLB (FEXCore::Core::EMBEDDER_TLB_BITS entries, all dirty), the resident part
 * of its call-return stack and its lookup cache's first level. */
inline constexpr std::size_t dispatcher_bytes = 32U * 1024U;
inline constexpr std::size_t software_tlb_bytes = 512U * 1024U;
inline constexpr std::size_t call_return_resident_bytes = 32U * 1024U;
inline constexpr std::size_t lookup_entry_bytes = 16;

/* The first level of the lookup cache holds a power of two entries, from
 * FEXCore's smallest to a cap, and is sized from the code buffer: about one
 * entry for every code_bytes_per_lookup_entry bytes of it. The cap is what the
 * largest buffer asks for, so it never binds (a static_assert in
 * jit_cache_geometry.cpp ties the two). */
inline constexpr std::size_t minimum_lookup_l1_entries = 8U * 1024U;
inline constexpr std::size_t maximum_lookup_l1_entries = 128U * 1024U;
inline constexpr std::size_t code_bytes_per_lookup_entry = 256;

/* The metadata FEXCore keeps for the translations of a buffer (the block
 * list and links) is charged as 1 / this much of the buffer. */
inline constexpr std::size_t code_metadata_divisor = 8;

/* The guest pages a context holds code for are counted in its address space's
 * registry (cpu/x86_64/code_page_registry.hpp). The registry's fixed storage,
 * its membership bits and counts, is charged to every context; its entries
 * and the context's own set of the pages it counted are charged for the most
 * pages a context may count, one for every code_bytes_per_tracked_page of its
 * code buffer, each at tracked_page_entry_bytes. A context that counts more
 * drops everything it translated at the next dispatch, and so does one whose
 * buffer started over, so the entries do not outlive the translations
 * (fex_engine.hpp, FexEngine::code_page_storage). */
inline constexpr std::size_t code_page_registry_bytes = 288U * 1024U;
inline constexpr std::size_t code_bytes_per_tracked_page = 512;
inline constexpr std::size_t tracked_page_entry_bytes = 128;

/* The most pages a context with a code buffer of `buffer_bytes` counts. */
[[nodiscard]] constexpr std::size_t maximum_tracked_pages_for(
	std::size_t buffer_bytes) noexcept
{
	return buffer_bytes / code_bytes_per_tracked_page;
}

/* The most one vCPU's engine takes whatever the budget: the arm64 JIT's
 * private cap, which the launch may lower (--jit-executor-cache-budget=). */
inline constexpr std::size_t default_cache_budget_per_executor =
	256U * 1024U * 1024U;

/* The sizes one budget gives every engine. */
struct JitCacheGeometry final {
	unsigned executors{};
	std::size_t spaces_per_executor{};
	std::size_t code_buffer_bytes{};
	std::size_t lookup_l1_entries{};

	[[nodiscard]] bool operator==(const JitCacheGeometry &) const noexcept =
		default;
	[[nodiscard]] bool valid() const noexcept;

	/* The executable memory one context keeps: its code buffer and its
	 * dispatcher, each in whole granules. */
	[[nodiscard]] std::size_t executable_bytes_per_space() const noexcept;
	/* Every byte one context holds, executable or not, that the budget is
	 * charged for. */
	[[nodiscard]] std::size_t retained_bytes_per_space() const noexcept;
	/* The region the process must prepare: every context of every engine. */
	[[nodiscard]] std::size_t executable_bytes() const noexcept;
	/* What the geometry charges the budget: at most the budget it was
	 * derived from. */
	[[nodiscard]] std::size_t total_bytes() const noexcept;
};

/* The first-level lookup cache's entries for a code buffer of `buffer_bytes`. */
[[nodiscard]] std::size_t lookup_l1_entries_for(std::size_t buffer_bytes) noexcept;

/* The geometry of the whole-process budget `total_bytes` over `executors`
 * engines, each taking at most `per_executor_bytes`: invalid where the budget
 * leaves an engine too little for the fewest spaces of the least buffers. A
 * pure function of its arguments, bounded by the executable-region
 * ceiling. */
[[nodiscard]] JitCacheGeometry derive_jit_cache_geometry(
	std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes = default_cache_budget_per_executor) noexcept;

class TranslatedCodeStore;
struct TranslatedFilesConfig;

struct JitCachePlan final {
	JitCacheGeometry geometry;
	std::size_t store_bytes{};
	std::size_t observer_bytes{};
};

[[nodiscard]] JitCachePlan plan_jit_cache(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes, bool use_store = true,
	std::size_t observer_bytes_per_executor = 0) noexcept;

[[nodiscard]] JitCachePlan process_jit_cache_plan(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept;

/* The published budget and its geometry. A prepared region supplies
 * region_bytes at commitment, whereupon both stay fixed across runs. */
struct JitCommittedBudget final {
	std::size_t region_bytes{};
	std::size_t total_bytes{};
	unsigned executors{};
	std::size_t per_executor_bytes{};
	JitCacheGeometry geometry;
	std::size_t store_bytes{};
	std::size_t observer_bytes{};
};

/* The figures a budget gives, as one line: the budget, the address spaces and
 * code buffers it takes, the executable region, the lookup cache, the pages a
 * space may track and the translated store. A run on the region route states
 * it at its start, on every system. */
[[nodiscard]] std::array<char, 256> describe_jit_cache(
	const JitCommittedBudget &budget) noexcept;

/* A prepared region fixes native geometry across runs. A window that takes the
 * plan of its budget (`bounded_mac`, the macOS x86-64 product) fixes it for a
 * run; any other macOS window keeps FEXCore's sizing and the launch plan
 * selects only whether to fund a translated store. */
class JitCacheRegistry final {
public:
	explicit JitCacheRegistry(bool region_route, bool bounded_mac = false) noexcept;
	~JitCacheRegistry();

	/* Publishes the whole-process budget over executors, each taking at
	 * most per_executor_bytes. On the prepared-region route, and on a
	 * window that takes the plan, the first valid budget wins and only an
	 * identical repeat succeeds; a window's budget lasts one run. Any other
	 * window records only whether this launch funds a store. */
	[[nodiscard]] bool publish(std::size_t total_bytes, unsigned executors,
		std::size_t per_executor_bytes) noexcept;
	/* Whether publish would succeed, without publishing. */
	[[nodiscard]] bool publishable(std::size_t total_bytes, unsigned executors,
		std::size_t per_executor_bytes) const noexcept;
	/* Commits the pair with the region_bytes that serve it. A mismatched
	 * budget or a region too small for the geometry fails. An identical
	 * repeat succeeds and changes nothing. */
	[[nodiscard]] bool commit(std::size_t region_bytes, std::size_t total_bytes,
		unsigned executors, std::size_t per_executor_bytes) noexcept;
	/* A region-route budget appears only when its region is ready. */
	[[nodiscard]] std::optional<JitCommittedBudget> committed() const noexcept;
	/* An engine acquires before creating its first context and releases
	 * when it ends. The region, and a window that takes the plan, admit at
	 * most the committed executor count; the region admits none before
	 * commitment. Any other window admits all. */
	[[nodiscard]] bool acquire() noexcept;
	void release() noexcept;
	void end_run() noexcept;
	/* Where the next run's store keeps translations across app starts
	 * (translated_code_files.hpp); null keeps none. It applies to a store
	 * not yet made and is dropped with the run. */
	void set_code_files(std::unique_ptr<TranslatedFilesConfig> files) noexcept;
	/* An admitted executor keeps this borrow until it returns its slot. */
	[[nodiscard]] TranslatedCodeStore *store() noexcept;

private:
	void retire_store() noexcept;
	const bool region_route_;
	const bool bounded_mac_;
	mutable std::mutex mutex_;
	std::optional<JitCommittedBudget> budget_;
	bool mac_store_funded_{};
	bool store_retiring_{};
	bool store_attempted_{};
	unsigned live_executors_{};
	std::unique_ptr<TranslatedFilesConfig> code_files_;
	std::unique_ptr<TranslatedCodeStore> store_;
};

/* The process's registry selects its region route through the executable
 * memory owner. */
[[nodiscard]] JitCacheRegistry &process_jit_cache_registry() noexcept;

/* Publishes before engines exist. On the prepared-region route and on a
 * window that takes the plan, the first valid budget wins; on the region,
 * engine sizing and admission also wait for the commit. On any other window
 * this selects store funding alone. */
[[nodiscard]] bool set_jit_cache_budget(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes = default_cache_budget_per_executor) noexcept;
/* Whether set_jit_cache_budget would succeed without publishing. */
[[nodiscard]] bool jit_cache_budget_publishable(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes = default_cache_budget_per_executor) noexcept;
/* The geometry of the committed budget, if present. */
[[nodiscard]] std::optional<JitCacheGeometry> published_jit_cache_geometry() noexcept;
[[nodiscard]] bool acquire_jit_executor() noexcept;
void release_jit_executor() noexcept;

} // namespace uml::cpu::x86_64::jit

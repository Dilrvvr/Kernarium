// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_cache_geometry.hpp"

#include "jit_cache.hpp"
#include "jit_executor_pool.hpp"
#include "jit_linking.hpp"
#include "jit_runtime_contract.hpp"
#include "v2/v2_fixups.hpp"
#include "v2/v2_indirect.hpp"
#include "v2/v2_links.hpp"
#include "v2/v2_patch_table.hpp"
#include "v2/v2_runtime.hpp"
#include "memory/tlb.hpp"
#if UML_AOT
#include "cpu/arm64/aot/aot_runtime.hpp"
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>

namespace uml::cpu::arm64 {

namespace {

/* Used when nothing published a budget: unit tests, embedders that never call
 * the setter, and any path that creates an executor before startup has parsed
 * the guest's memory size. Generous enough that a single executor still holds
 * a real working set, small enough that a forgotten setter cannot reach the
 * multi-gigabyte totals this type exists to prevent.
 */
constexpr std::size_t default_total_bytes = 512U * 1024U * 1024U;
constexpr unsigned default_executors = 1;

/* Shares of the per-executor budget. The block cache and its saved guest words
 * decide how much of the working set stays resident, the arena decides how
 * much translated code survives before a reset discards the cache, and the
 * link tables only have to cover the blocks the cache can hold. A set costs a
 * CacheSet and its words' share, so the lookup share keeps the set counts the
 * cache had when each set carried a fixed record of 1 KiB.
 */
constexpr std::size_t share_denominator = 100;
constexpr std::size_t lookup_share = 13;
constexpr std::size_t arena_share = 45;
constexpr std::size_t tracked_store_share = 8;

constexpr std::size_t minimum_cache_sets = 1;
constexpr std::size_t maximum_cache_sets = 131072;
constexpr std::size_t minimum_arena_bytes = 16U * 1024U;
constexpr std::size_t maximum_arena_bytes = 512U * 1024U * 1024U;
constexpr std::size_t minimum_tracked_store_bytes = 16U * 1024U;
constexpr std::size_t maximum_tracked_store_bytes = 32U * 1024U * 1024U;
/* Each registered target consumes a stable data record and reverse-index
 * storage, while a useful linked source also consumes code and alignment.
 * This stride funds both within the private budget: one record for every 400
 * bytes of arena, which a boot, a launch and a 32-bit application's start
 * fill to about three quarters when the arena is full, so the arena is the
 * limit and no table recycles the cache first. Records are keyed by address
 * space and reclaimed with the whole cache, so a workload that reaches the
 * table capacity first recycles the cache as a full arena does (in an
 * executor of the v2 backend it stores the block unlinked instead).
 */
constexpr std::size_t direct_link_record_budget_stride = 400U;

/* The v2 backend's tables are sized from the code arena: a unit for each
 * v2_unit_budget_stride bytes of it (a superblock's words, with its exits and
 * stubs, are about 200 bytes on average, so the table of units holds the
 * arena's units when it is nine tenths full), and v2_edges_per_unit_x2 halves
 * of a link for each unit (a unit has up to seven exits that link, and the
 * ones a run takes average about one and a quarter). The
 * legacy records the executor keeps are for the blocks the legacy backend
 * still compiles, a fraction of what an all-legacy executor needs. */
constexpr std::size_t v2_unit_budget_stride = 224U;
constexpr std::size_t v2_edges_per_unit_x2 = 4U;
constexpr std::size_t v2_legacy_record_divisor = 4U;
/* The direct-link records are kept at a half of the legacy count rather than a
 * quarter: the AArch32 executor's blocks fill them, and the blocks stored
 * after they are full run unlinked, so at a quarter a session that starts
 * 32-bit applications leaves more of its blocks without a chain. The arena
 * gives back what the table takes, within the bytes a quarter accounted. */
constexpr std::size_t v2_block_link_divisor = 2U;
/* The saved words of a v2 executor's blocks. A unit is a superblock of up to
 * 64 instructions, so it keeps more words than a legacy block, and the words of
 * a set run out sooner. */
constexpr std::size_t v2_saved_guest_word_bytes_per_set = 384U;
/* The v2 ceiling charges half the legacy tracked-store arena, with a
 * minimum of one mapping granule. */
constexpr std::size_t v2_tracked_store_divisor = 2U;

/* Darwin supports 4 KiB and 16 KiB host pages. Charging every mapping at the
 * larger granule plus one granule of VM/allocation metadata keeps the policy
 * independent of the host on which pure geometry tests execute.
 */
constexpr std::size_t mapping_granule = 16U * 1024U;
constexpr std::size_t mapping_allocation_allowance = mapping_granule;
constexpr std::size_t allocation_allowance = 64U;
/* Besides non-TLB inline Implementation state, this covers the owning heap
 * block and the admitted executor's share of the small process publication
 * registry backing that is populated during construction.
 */
constexpr std::size_t executor_state_allocation_allowance = 64U * 1024U;

struct JitCacheBudget final {
	std::size_t total_bytes{};
	unsigned executors{};
	std::size_t per_executor_bytes{};

	[[nodiscard]] bool operator==(const JitCacheBudget &) const noexcept =
		default;
};

struct JitCacheBudgetRegistry final {
	std::mutex mutex;
	std::optional<JitCacheBudget> published;
	unsigned live_executors{};
	bool run_session_active{};
	bool run_session_release_pending{};
};

[[nodiscard]] JitCacheBudgetRegistry &budget_registry() noexcept
{
	static JitCacheBudgetRegistry registry;
	return registry;
}

[[nodiscard]] std::size_t share_of(
	std::size_t value, std::size_t numerator) noexcept
{
	return (value / share_denominator) * numerator +
		((value % share_denominator) * numerator) / share_denominator;
}

[[nodiscard]] std::size_t rounded_mapping_bytes(
	std::size_t bytes) noexcept
{
	if (bytes > std::numeric_limits<std::size_t>::max() -
			(mapping_granule - 1U) - mapping_allocation_allowance)
		return std::numeric_limits<std::size_t>::max();
	return ((bytes + mapping_granule - 1U) & ~(mapping_granule - 1U)) +
		mapping_allocation_allowance;
}

bool checked_add(
	std::size_t &total, std::size_t value) noexcept
{
	if (value > std::numeric_limits<std::size_t>::max() - total) {
		total = std::numeric_limits<std::size_t>::max();
		return false;
	}
	total += value;
	return true;
}

bool checked_add_product(
	std::size_t &total, std::size_t count, std::size_t element) noexcept
{
	if (count != 0 &&
	    element > (std::numeric_limits<std::size_t>::max() - total) / count) {
		total = std::numeric_limits<std::size_t>::max();
		return false;
	}
	total += count * element;
	return true;
}

[[nodiscard]] JitCacheBudget published_budget_locked(
	JitCacheBudgetRegistry &registry) noexcept
{
	if (!registry.published)
		registry.published = JitCacheBudget{
			default_total_bytes, default_executors,
			default_jit_cache_budget_per_executor};
	return *registry.published;
}

[[nodiscard]] JitCacheGeometry minimum_geometry() noexcept
{
	return {.cache_sets = minimum_cache_sets,
		.block_links =
			minimum_arena_bytes / direct_link_record_budget_stride,
		.indirect_links = minimum_cache_sets * cache_ways,
		.arena_bytes = minimum_arena_bytes,
		.tracked_store_arena_bytes = minimum_tracked_store_bytes};
}

} // namespace

bool JitCacheGeometry::valid() const noexcept
{
	return std::has_single_bit(cache_sets) &&
		arena_bytes >= minimum_arena_bytes &&
		tracked_store_arena_bytes >= minimum_tracked_store_bytes &&
		(linkless() ? block_links == 0 && indirect_links == 0
			    : block_links != 0 && indirect_links != 0);
}

std::size_t JitCacheGeometry::saved_guest_word_bytes() const noexcept
{
	return cache_sets * saved_word_bytes_per_set;
}

std::size_t JitCacheGeometry::total_bytes() const noexcept
{
	std::size_t total = 0;
	/* JitExecutor::Implementation is itself one eager allocation. Tlb is its
	 * dominant inline payload; the fixed allowance covers every other inline
	 * field, the unique allocation's bookkeeping, and ordinary layout growth.
	 */
	checked_add(total, sizeof(::uml::memory::Tlb));
	checked_add(total, executor_state_allocation_allowance);
	/* BlockCache's owning object and vector backing are distinct allocations. */
	checked_add(total, sizeof(BlockCache) + allocation_allowance);
	checked_add_product(total, cache_sets, sizeof(CacheSet));
	checked_add(total, allocation_allowance);
	/* The saved-word arena is one allocation. */
	checked_add(total, saved_guest_word_bytes());
	checked_add(total, allocation_allowance);
	/* Direct and indirect records and their indexes occupy writable data.
	 * Activation lists are intrusive; their context heads are inline state.
	 */
	checked_add(total, JitBlockLinkTable::allocation_bytes(block_links));
	checked_add(total,
		JitIndirectLinkTable::allocation_bytes(indirect_links));
	/* The indirect-target table, which A64 and AArch32 code share, is one
	 * allocation, made when the executor first runs either, apart from the
	 * indirect-site table above. */
	if (!linkless()) {
		checked_add(total, jit_indirect_target_bytes + allocation_allowance);
		checked_add(total, compile_arena_bytes + allocation_allowance);
	}
	checked_add(total, rounded_mapping_bytes(arena_bytes));
	checked_add(total, rounded_mapping_bytes(tracked_store_arena_bytes));
	checked_add(total,
		rounded_mapping_bytes(single_instruction_arena_size));
	return total;
}

JitV2Tables jit_v2_tables(std::size_t arena_bytes) noexcept
{
	JitV2Tables tables;
	tables.units = std::max<std::size_t>(
		arena_bytes / v2_unit_budget_stride,
		::uml::cpu::arm64::jit::v2::maximum_unit_instructions);
	tables.edges = (tables.units * v2_edges_per_unit_x2 + 1U) / 2U;
	return tables;
}

std::size_t jit_v2_total_bytes(const JitCacheGeometry &geometry) noexcept
{
	const auto tables = jit_v2_tables(geometry.arena_bytes);
	auto total = geometry.total_bytes();
	/* The link state is one allocation, and holds the table of units and the
	 * table of links (two arrays) and the table of indirect targets (four:
	 * its entries, owners, dirty list and listed bits). */
	checked_add(total, sizeof(::uml::cpu::arm64::jit::v2::LinkState));
	checked_add(total, ::uml::cpu::arm64::jit::v2::PatchTable::
			allocation_bytes(tables.units, tables.edges));
	checked_add(total, ::uml::cpu::arm64::jit::v2::IndirectTable::
			allocation_bytes());
	/* The context the units reach through the frame is one allocation (the
	 * builder the compiles lower into among its members), and the table of
	 * the cold stubs' records another, which holds at most site_capacity of
	 * them and is grown up to that, and the index that finds a straddle
	 * member's record a third. */
	const auto sites =
		::uml::cpu::arm64::jit::v2::site_capacity(geometry.arena_bytes);
	checked_add(total, sizeof(::uml::cpu::arm64::jit::v2::RuntimeContext));
	checked_add_product(total, sites,
		sizeof(::uml::cpu::arm64::jit::v2::MemSite));
	checked_add(total,
		::uml::cpu::arm64::jit::v2::SiteTable::index_bytes(sites));
	checked_add(total, 10U * allocation_allowance);
	/* The executor's compile arena is smaller than the legacy executor's by
	 * what the context has grown (jit_v2_compile_arena_bytes): total_bytes()
	 * charged it whole. */
	if (!geometry.linkless() && total != std::numeric_limits<std::size_t>::max())
		total -= compile_arena_bytes - jit_v2_compile_arena_bytes();
	return total;
}

std::size_t jit_v2_compile_arena_bytes() noexcept
{
	constexpr auto growth = sizeof(::uml::cpu::arm64::jit::v2::RuntimeContext) -
		::uml::cpu::arm64::jit::v2::funded_context_bytes;
	/* A later stage that grows the context past this is a decision about the
	 * compile arena that this does not make: half of it stays. */
	static_assert(growth <= compile_arena_bytes / 2U,
		"the context has outgrown what the compile arena can pay");
	return compile_arena_bytes - growth;
}

JitCacheGeometry rebalance_jit_cache_geometry_for_v2(
	const JitCacheGeometry &legacy) noexcept
{
	if (!legacy.valid())
		return {};
	const auto with_arena = [&](std::size_t arena,
				    std::size_t block_link_divisor) noexcept {
		auto geometry = legacy;
		geometry.arena_bytes = arena;
		geometry.block_links = std::max<std::size_t>(
			minimum_arena_bytes / direct_link_record_budget_stride,
			arena / (direct_link_record_budget_stride *
				 block_link_divisor));
		/* The two halves go together: the saved words cost what a set's
		 * indirect records freed, and then a little less. A legacy block
		 * that finds the records full leaves unlinked, which is correct. */
		geometry.indirect_links = std::max<std::size_t>(
			1U, legacy.indirect_links / v2_legacy_record_divisor);
		geometry.saved_word_bytes_per_set =
			v2_saved_guest_word_bytes_per_set;
		geometry.tracked_store_arena_bytes = std::max(
			minimum_tracked_store_bytes,
			legacy.tracked_store_arena_bytes / v2_tracked_store_divisor);
		return geometry;
	};
	/* The largest arena whose geometry accounts `ceiling` bytes at most; none
	 * when not even the smallest does. */
	const auto largest = [&](std::size_t ceiling,
				 std::size_t block_link_divisor) noexcept {
		auto low = minimum_arena_bytes;
		auto high = legacy.arena_bytes;
		if (low > high)
			low = high;
		if (jit_v2_total_bytes(with_arena(low, block_link_divisor)) >
		    ceiling)
			return JitCacheGeometry{};
		while (low < high) {
			const auto candidate = low + (high - low + 1U) / 2U;
			if (jit_v2_total_bytes(with_arena(
				    candidate, block_link_divisor)) <= ceiling)
				low = candidate;
			else
				high = candidate - 1U;
		}
		return with_arena(low, block_link_divisor);
	};
	/* The previous v2 charge: the largest arena that fit where the legacy
	 * geometry did, with a quarter of its link records. Smaller budgets
	 * use the legacy charge as the ceiling for tiered funding. */
	const auto quarter = largest(legacy.total_bytes(), v2_legacy_record_divisor);
	if (!quarter.valid())
		return {};
	/* The records are kept at a half of the legacy count in the bytes the
	 * quarter accounts, never past them: the slack that a mapping granule
	 * leaves there is not the arena's to spend. */
	const auto accounted = jit_v2_total_bytes(quarter);
	const auto geometry = largest(accounted, v2_block_link_divisor);
	return geometry.valid() && jit_v2_total_bytes(geometry) <= accounted
		? geometry : quarter;
}

JitCacheGeometry tiered_jit_cache_geometry_for_v2(
	const JitCacheGeometry &legacy) noexcept
{
	if (!legacy.valid())
		return {};

	const auto previous = rebalance_jit_cache_geometry_for_v2(legacy);
	const auto ceiling = previous.valid() ? jit_v2_total_bytes(previous)
					      : legacy.total_bytes();
	const auto executable_ceiling = legacy.executable_bytes();
	const auto &previous_active = previous.valid() ? previous : legacy;
	constexpr std::size_t mib = 1024U * 1024U;
	const auto fits = [&](const JitCacheGeometry &geometry) noexcept {
		return geometry.executable_bytes() <= executable_ceiling &&
		       jit_v2_total_bytes(geometry) <= ceiling;
	};

	/* A tracked variant and the steps still share these arenas across both
	 * ISAs. An unfunded linked tier can run with dispatch-only legacy code. */
	struct Tier final {
		std::size_t allowance;
		JitCacheTier id;
	};
	constexpr std::array tiers{
		Tier{16U * mib, JitCacheTier::production},
		Tier{4U * mib, JitCacheTier::compact},
		Tier{0, JitCacheTier::tiny_linkless},
	};
	for (const auto &tier : tiers) {
		if (legacy.allowance < tier.allowance)
			continue;
		const bool linked = tier.id != JitCacheTier::tiny_linkless;
		const auto tracked = linked ? previous_active.tracked_store_arena_bytes
					    : minimum_tracked_store_bytes;
		const auto with_arena = [&](std::size_t sets, std::size_t arena) noexcept {
			constexpr auto stride = direct_link_record_budget_stride *
						v2_block_link_divisor;
			return JitCacheGeometry{
				.cache_sets = sets,
				.block_links = linked
					? std::max(minimum_arena_bytes / stride, arena / stride)
					: 0U,
				.indirect_links = linked ? previous_active.indirect_links : 0U,
				.arena_bytes = arena,
				.tracked_store_arena_bytes = tracked,
				.saved_word_bytes_per_set = v2_saved_guest_word_bytes_per_set,
				.allowance = legacy.allowance,
				.tier = tier.id,
			};
		};
		if (!fits(with_arena(minimum_cache_sets, minimum_arena_bytes)))
			continue;
		/* Keep the legacy lookup capacity wherever the smallest arena
		 * still fits under both ceilings. */
		auto sets = legacy.cache_sets;
		while (!fits(with_arena(sets, minimum_arena_bytes)))
			sets /= 2U;
		auto low = minimum_arena_bytes;
		auto high = executable_ceiling - tracked - single_instruction_arena_size;
		while (low < high) {
			const auto middle = low + (high - low + 1U) / 2U;
			if (fits(with_arena(sets, middle)))
				low = middle;
			else
				high = middle - 1U;
		}
		return with_arena(sets, low);
	}
	return {};
}

std::size_t JitCacheGeometry::executable_bytes() const noexcept
{
	const auto granules = [](std::size_t bytes) noexcept {
		return (bytes + mapping_granule - 1U) / mapping_granule;
	};
	return (granules(arena_bytes) + granules(tracked_store_arena_bytes) +
		granules(single_instruction_arena_size)) * mapping_granule;
}

bool jit_cache_budget_publishable(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	if (!derive_jit_cache_geometry(
			total_bytes, executors, per_executor_bytes).valid())
		return false;
	auto &registry = budget_registry();
	std::lock_guard lock{registry.mutex};
	return !registry.published ||
		*registry.published ==
			JitCacheBudget{total_bytes, executors, per_executor_bytes};
}

bool set_jit_cache_budget(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	if (!derive_jit_cache_geometry(
			total_bytes, executors, per_executor_bytes).valid())
		return false;
	auto &registry = budget_registry();
	std::lock_guard lock{registry.mutex};
	const JitCacheBudget requested{
		total_bytes, executors, per_executor_bytes};
	if (!registry.published) {
		registry.published = requested;
		return true;
	}
	return *registry.published == requested;
}

namespace {

/* The geometry of `total_bytes` for the JIT alone. */
[[nodiscard]] JitCacheGeometry derive_geometry(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept;

} // namespace

std::size_t jit_cache_aot_charge(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
#if UML_AOT
	if (executors == 0 || executors > maximum_jit_cache_executors)
		return 0;
	const auto footprint = ::uml::cpu::arm64::aot::footprint();
	if (footprint.per_executor >
	    (std::numeric_limits<std::size_t>::max() - footprint.process) /
		executors)
		return 0;
	const auto charge = footprint.per_executor * executors + footprint.process;
	/* Both engines' storage must be funded: what the charge leaves must
	 * still give every executor a cache the JIT can run with. A budget that
	 * cannot is the JIT's alone, and the component is not selected for it. */
	if (charge >= total_bytes ||
	    !derive_geometry(total_bytes - charge, executors, per_executor_bytes)
		     .valid())
		return 0;
	return charge;
#else
	(void)total_bytes;
	(void)executors;
	(void)per_executor_bytes;
	return 0;
#endif
}

JitCacheGeometry derive_jit_cache_geometry(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	return derive_geometry(total_bytes -
		jit_cache_aot_charge(total_bytes, executors, per_executor_bytes),
		executors, per_executor_bytes);
}

namespace {

JitCacheGeometry derive_geometry(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	if (total_bytes == 0 || executors == 0 ||
	    executors > maximum_jit_cache_executors || per_executor_bytes == 0 ||
	    per_executor_bytes > maximum_jit_cache_budget_per_executor)
		return {};
	const auto minimum = minimum_jit_cache_budget_per_executor();
	/* The caches take the whole budget up to their cap. */
	const auto available = total_bytes / executors;
	if (minimum > per_executor_bytes || minimum > available)
		return {};
	const auto budget = std::min(per_executor_bytes, available);

	const auto per_set = sizeof(CacheSet) + saved_guest_word_bytes_per_set;
	const auto lookup_bytes = share_of(budget, lookup_share);
	auto sets = std::clamp(
		std::bit_floor(lookup_bytes / per_set),
		minimum_cache_sets, maximum_cache_sets);

	auto arena = std::clamp(share_of(budget, arena_share),
		minimum_arena_bytes, maximum_arena_bytes);
	auto tracked_store = std::clamp(
		share_of(budget, tracked_store_share),
		minimum_tracked_store_bytes, maximum_tracked_store_bytes);

	auto geometry = JitCacheGeometry{
		.cache_sets = sets,
		/* Bound stable records in proportion to code capacity. Exhaustion
		 * recycles the cache like a full arena.
		 */
		.block_links = arena / direct_link_record_budget_stride,
		.indirect_links = sets * cache_ways,
		.arena_bytes = arena,
		.tracked_store_arena_bytes = tracked_store,
		.allowance = budget};
	/* Link indexes and mappings are deliberately outside lookup_share. Should
	 * they make a rounded
	 * set-count step exceed the budget, retain a usable smaller cache rather
	 * than publishing an over-budget geometry.
	 */
	while (geometry.total_bytes() > budget && sets > minimum_cache_sets) {
		sets /= 2U;
		geometry.cache_sets = sets;
		geometry.indirect_links = sets * cache_ways;
	}
	if (geometry.total_bytes() > budget && arena > minimum_arena_bytes) {
		const auto excess = geometry.total_bytes() - budget;
		/* total_bytes() charges the mapped, page-rounded size. Reducing the
		 * requested byte count by exactly excess can remain in the same page
		 * and therefore reduce the accounted size by nothing. Include one
		 * granule less of rounding slack so this single adjustment really
		 * removes at least excess whenever the arena has enough room.
		 */
		const auto rounded_excess =
			excess > std::numeric_limits<std::size_t>::max() -
				(mapping_granule - 1U)
			? std::numeric_limits<std::size_t>::max()
			: excess + mapping_granule - 1U;
		arena -= std::min(
			rounded_excess, arena - minimum_arena_bytes);
		geometry.arena_bytes = arena;
		geometry.block_links =
			arena / direct_link_record_budget_stride;
	}
	if (geometry.total_bytes() > budget &&
	    tracked_store > minimum_tracked_store_bytes) {
		const auto excess = geometry.total_bytes() - budget;
		const auto rounded_excess =
			excess > std::numeric_limits<std::size_t>::max() -
				(mapping_granule - 1U)
			? std::numeric_limits<std::size_t>::max()
			: excess + mapping_granule - 1U;
		tracked_store -= std::min(rounded_excess,
			tracked_store - minimum_tracked_store_bytes);
		geometry.tracked_store_arena_bytes = tracked_store;
	}
	if (geometry.total_bytes() > budget)
		return {};

	/* The fixed shares choose the relative lookup and tracked-store sizes.
	 * Give every remaining byte in the selected private cap to the ordinary
	 * code arena and its link records. An early arena reset discards the
	 * complete private block cache.
	 */
	auto low = geometry.arena_bytes;
	auto high = maximum_arena_bytes;
	while (low < high) {
		const auto candidate = low + (high - low + 1U) / 2U;
		auto expanded = geometry;
		expanded.arena_bytes = candidate;
		expanded.block_links =
			candidate / direct_link_record_budget_stride;
		if (expanded.total_bytes() <= budget)
			low = candidate;
		else
			high = candidate - 1U;
	}
	geometry.arena_bytes = low;
	geometry.block_links = low / direct_link_record_budget_stride;

	/* The link index grows in powers of two, so one more record can cost more
	 * than the budget has left while the arena alone still fits. Keep the
	 * records and give the rest of the budget to the arena.
	 */
	high = maximum_arena_bytes;
	while (low < high) {
		const auto candidate = low + (high - low + 1U) / 2U;
		auto expanded = geometry;
		expanded.arena_bytes = candidate;
		if (expanded.total_bytes() <= budget)
			low = candidate;
		else
			high = candidate - 1U;
	}
	geometry.arena_bytes = low;
	return geometry;
}

} // namespace

std::size_t minimum_jit_cache_budget_per_executor() noexcept
{
	return minimum_geometry().total_bytes();
}

std::size_t minimum_jit_cache_budget(unsigned executors) noexcept
{
	if (executors == 0 || executors > maximum_jit_cache_executors)
		return 0;
	const auto per_executor = minimum_jit_cache_budget_per_executor();
	if (per_executor >
	    std::numeric_limits<std::size_t>::max() / executors)
		return 0;
	return per_executor * executors;
}

JitCacheGeometry jit_cache_geometry() noexcept
{
	auto &registry = budget_registry();
	std::lock_guard lock{registry.mutex};
	const auto budget = published_budget_locked(registry);
	return derive_jit_cache_geometry(
		budget.total_bytes, budget.executors, budget.per_executor_bytes);
}

JitCacheExecutorLease::JitCacheExecutorLease() noexcept
	: JitCacheExecutorLease{Admission::standalone}
{
}

JitCacheExecutorLease::JitCacheExecutorLease(Admission admission) noexcept
{
	auto &registry = budget_registry();
	{
		std::lock_guard lock{registry.mutex};
		const auto budget = published_budget_locked(registry);
		if (admission == Admission::managed_pool) {
			if (!registry.run_session_active ||
			    registry.run_session_release_pending)
				return;
		} else if (registry.run_session_active ||
			   registry.run_session_release_pending) {
			return;
		}
		if (registry.live_executors >= budget.executors)
			return;
		geometry_ = derive_jit_cache_geometry(
			budget.total_bytes, budget.executors,
			budget.per_executor_bytes);
		if (!geometry_.valid())
			return;
		++registry.live_executors;
		admitted_ = true;
	}
}

JitCacheExecutorLease::~JitCacheExecutorLease()
{
	if (!admitted_)
		return;
	auto &registry = budget_registry();
	std::lock_guard lock{registry.mutex};
	if (registry.live_executors != 0)
		--registry.live_executors;
	/* A composition bug may release the owning run session before its final
	 * executor. Keep admission closed while any executor remains, then recover
	 * automatically instead of poisoning every later run in the process.
	 */
	if (registry.live_executors == 0 &&
	    registry.run_session_release_pending) {
		registry.run_session_release_pending = false;
		registry.run_session_active = false;
	}
}

JitCacheExecutorLease::JitCacheExecutorLease(
	JitCacheExecutorLease &&other) noexcept
	: geometry_{other.geometry_}, admitted_{other.admitted_}
{
	other.geometry_ = {};
	other.admitted_ = false;
}

JitCacheRunSession::JitCacheRunSession() noexcept
	: admitted_{acquire_jit_cache_run_session()}
{
}

JitCacheRunSession::~JitCacheRunSession()
{
	if (admitted_)
		release_jit_cache_run_session();
}

namespace {

[[nodiscard]] bool acquire_jit_cache_run_session_impl(
#if UML_JIT_RUNTIME_DIAGNOSTICS
	JitCacheRunSessionReservedHook reserved_hook,
	void *reserved_hook_context
#endif
	) noexcept
{
	auto &registry = budget_registry();
	unsigned executors = 0;
	{
		std::lock_guard lock{registry.mutex};
		const auto budget = published_budget_locked(registry);
		if (registry.run_session_active ||
		    registry.run_session_release_pending ||
		    registry.live_executors != 0)
			return false;
		registry.run_session_active = true;
		executors = budget.executors;
	}
#if UML_JIT_RUNTIME_DIAGNOSTICS
	if (reserved_hook != nullptr)
		reserved_hook(reserved_hook_context);
#endif
	/* Pool activation allocates no executor, but it has its own lifecycle lock.
	 * Never nest that lock with the budget registry: pooled executor teardown
	 * destroys a lease, whose destructor returns here for the registry lock.
	 */
	if (activate_jit_executor_pool(executors))
		return true;
	std::lock_guard lock{registry.mutex};
	if (registry.live_executors == 0) {
		registry.run_session_active = false;
		registry.run_session_release_pending = false;
	} else {
		/* Pool activation allocates nothing, and its private construction
		 * authority is unreachable before activation. Preserve fail-closed
		 * recovery if that invariant is ever violated instead of reopening
		 * standalone admission around a live managed lease.
		 */
		registry.run_session_release_pending = true;
	}
	return false;
}

} // namespace

bool acquire_jit_cache_run_session() noexcept
{
#if UML_JIT_RUNTIME_DIAGNOSTICS
	return acquire_jit_cache_run_session_impl(nullptr, nullptr);
#else
	return acquire_jit_cache_run_session_impl();
#endif
}

#if UML_JIT_RUNTIME_DIAGNOSTICS
bool acquire_jit_cache_run_session_after_reservation_for_test(
	JitCacheRunSessionReservedHook hook, void *context) noexcept
{
	return acquire_jit_cache_run_session_impl(hook, context);
}
#endif

void release_jit_cache_run_session() noexcept
{
	auto &registry = budget_registry();
	{
		std::lock_guard lock{registry.mutex};
		if (!registry.run_session_active)
			return;
	}
	/* The normal path destroys every idle pooled executor synchronously. An
	 * explicitly misordered active borrow remains owned by its fixed slot and
	 * retires itself after run() returns. Do not hold the registry lock while
	 * either path destroys a lease.
	 */
	drain_jit_executor_pool();
	{
		std::lock_guard lock{registry.mutex};
		if (!registry.run_session_active)
			return;
		if (registry.live_executors == 0) {
			registry.run_session_active = false;
			registry.run_session_release_pending = false;
		} else {
			/* Fail closed until the final old executor lease retires. Publishing a
			 * new session while those mappings remain would recreate the cross-run
			 * multiplication this gate exists to prevent.
			 */
			registry.run_session_release_pending = true;
		}
	}
}

} // namespace uml::cpu::arm64

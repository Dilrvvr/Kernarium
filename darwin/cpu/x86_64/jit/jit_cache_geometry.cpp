// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_cache_geometry.hpp"
#include "translated_code_files.hpp"
#include "translated_code_store.hpp"

#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/x86_64/code_page_registry.hpp"

#include <FEXCore/Core/EmbedderCodePool.h>

#include <algorithm>
#include <bit>
#include <cstdio>
#include <limits>
#include <mutex>

#ifndef UML_X86_JIT_DEVICE_SIZES
#define UML_X86_JIT_DEVICE_SIZES 0
#endif

namespace uml::cpu::x86_64::jit {

static_assert(executable_granule_bytes == ::uml::cpu::jit_memory::host_page_bytes);
static_assert(dispatcher_bytes % executable_granule_bytes == 0);
static_assert(minimum_code_share_bytes % executable_granule_bytes == 0 &&
	preferred_code_share_bytes % executable_granule_bytes == 0 &&
	maximum_code_share_bytes % executable_granule_bytes == 0 &&
	code_pool_segment_bytes % executable_granule_bytes == 0);
static_assert(minimum_code_share_bytes <= preferred_code_share_bytes &&
	preferred_code_share_bytes <= maximum_code_share_bytes);
static_assert(minimum_awake_spaces_per_executor >= 1 &&
	minimum_awake_spaces_per_executor <= maximum_awake_spaces_per_executor);
static_assert(maximum_awake_spaces_per_executor * maximum_code_share_bytes <=
	FEXCore::Context::EmbedderCodePool::MaximumBytes,
	"a pool never exceeds what a branch reaches across");
static_assert(minimum_awake_spaces_per_executor * minimum_code_share_bytes >=
	4 * code_pool_segment_bytes, "the least pool holds four segments");
static_assert(code_page_registry_bytes >= CodePageRegistry::fixed_bytes,
	"the registry's fixed storage is charged to every context");
static_assert(std::has_single_bit(minimum_lookup_l1_entries) &&
	std::has_single_bit(maximum_lookup_l1_entries) &&
	minimum_lookup_l1_entries <= maximum_lookup_l1_entries);
static_assert(std::bit_floor(
		maximum_code_share_bytes / code_bytes_per_lookup_entry) ==
		maximum_lookup_l1_entries,
	"the cap on the lookup cache is what the largest share asks for");

namespace {

[[nodiscard]] constexpr std::size_t round_up(std::size_t bytes) noexcept
{
	return (bytes + executable_granule_bytes - 1U) /
		executable_granule_bytes * executable_granule_bytes;
}

/* What a context would hold with code of its own of `share` bytes: the unit
 * in which a budget is divided. */
[[nodiscard]] std::size_t retained_for(std::size_t share) noexcept
{
	return share + dispatcher_bytes + software_tlb_bytes +
		call_return_resident_bytes +
		lookup_l1_entries_for(share) * lookup_entry_bytes +
		share / code_metadata_divisor + code_page_registry_bytes +
		maximum_tracked_pages_for(share) * tracked_page_entry_bytes;
}

[[nodiscard]] std::size_t table_bytes(std::size_t pool) noexcept
{
	return FEXCore::Context::EmbedderCodePool::TableBytes(pool);
}

/* What one engine holds with a pool of `pool` bytes and `awake` contexts with
 * a first level of `l1_entries`. */
[[nodiscard]] std::size_t engine_retained(std::size_t pool, std::size_t awake,
	std::size_t l1_entries) noexcept
{
	return pool + table_bytes(pool) +
		maximum_tracked_pages_for(pool) * tracked_page_entry_bytes +
		call_return_resident_bytes +
		awake * (software_tlb_bytes + l1_entries * lookup_entry_bytes) +
		awake * kept_spaces_per_awake_space *
			(dispatcher_bytes + code_page_registry_bytes);
}

[[nodiscard]] std::size_t engine_executable(std::size_t pool,
	std::size_t spaces) noexcept
{
	return pool + spaces * round_up(dispatcher_bytes);
}

/* The longest pool of whole segments that, with its tables, takes no more than
 * the code and block metadata of `awake` shares of `share` bytes, leaves the
 * engine within what `awake` contexts of that share would take and fits
 * `executors` engines in the region; zero where even four segments do not. */
[[nodiscard]] std::size_t pool_for(std::size_t share, std::size_t awake,
	unsigned executors) noexcept
{
	const auto code = awake * (share + share / code_metadata_divisor);
	const auto limit = awake * retained_for(share);
	const auto fits = [&](std::size_t pool) {
		return pool + table_bytes(pool) <= code &&
			engine_retained(pool, awake, lookup_l1_entries_for(share)) <= limit &&
			executors * engine_executable(pool,
				awake * kept_spaces_per_awake_space) <=
				::uml::cpu::jit_memory::maximum_executable_region_bytes;
	};
	/* Every condition only grows with the pool. */
	std::size_t low = 3;
	std::size_t high = code / code_pool_segment_bytes;
	while (low < high) {
		const auto middle = (low + high + 1) / 2;
		if (fits(middle * code_pool_segment_bytes))
			low = middle;
		else
			high = middle - 1;
	}
	return low >= 4 ? low * code_pool_segment_bytes : 0;
}

[[nodiscard]] bool pair_valid(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
	return total_bytes != 0 && per_executor_bytes != 0 && executors != 0 &&
		executors <= maximum_executors;
}

} // namespace

std::size_t lookup_l1_entries_for(std::size_t share_bytes) noexcept
{
	const auto wanted = share_bytes / code_bytes_per_lookup_entry;
	if (wanted < minimum_lookup_l1_entries)
		return minimum_lookup_l1_entries;
	return std::bit_floor(wanted);
}

bool JitCacheGeometry::valid() const noexcept
{
	return executors != 0 && executors <= maximum_executors &&
		awake_spaces_per_executor >= minimum_awake_spaces_per_executor &&
		awake_spaces_per_executor <= maximum_awake_spaces_per_executor &&
		spaces_per_executor ==
			awake_spaces_per_executor * kept_spaces_per_awake_space &&
		code_share_bytes >= minimum_code_share_bytes &&
		code_share_bytes <= maximum_code_share_bytes &&
		code_share_bytes % executable_granule_bytes == 0 &&
		code_pool_bytes >= 4 * code_pool_segment_bytes &&
		code_pool_bytes <= FEXCore::Context::EmbedderCodePool::MaximumBytes &&
		code_pool_bytes % code_pool_segment_bytes == 0 &&
		std::has_single_bit(lookup_l1_entries) &&
		lookup_l1_entries >= minimum_lookup_l1_entries &&
		lookup_l1_entries <= maximum_lookup_l1_entries;
}

std::size_t JitCacheGeometry::executable_bytes_per_executor() const noexcept
{
	return valid() ? engine_executable(code_pool_bytes, spaces_per_executor) : 0;
}

std::size_t JitCacheGeometry::retained_bytes_per_executor() const noexcept
{
	return valid() ? engine_retained(code_pool_bytes, awake_spaces_per_executor,
		lookup_l1_entries) : 0;
}

std::size_t JitCacheGeometry::executable_bytes() const noexcept
{
	return executors * executable_bytes_per_executor();
}

std::size_t JitCacheGeometry::total_bytes() const noexcept
{
	return executors * retained_bytes_per_executor();
}

JitCacheGeometry derive_jit_cache_geometry(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	if (!pair_valid(total_bytes, executors, per_executor_bytes))
		return {};
	const auto each = std::min(per_executor_bytes, total_bytes / executors);
	for (auto awake = maximum_awake_spaces_per_executor;
	     awake >= minimum_awake_spaces_per_executor; awake /= 2) {
		const auto context = each / awake;
		/* The largest share a context's part holds: retained_for only grows
		 * with the share, so the shares that fit are a prefix of the
		 * granules. */
		if (retained_for(minimum_code_share_bytes) > context)
			continue;
		std::size_t low = minimum_code_share_bytes / executable_granule_bytes;
		std::size_t high = maximum_code_share_bytes / executable_granule_bytes;
		while (low < high) {
			const auto middle = (low + high + 1) / 2;
			if (retained_for(middle * executable_granule_bytes) <= context)
				low = middle;
			else
				high = middle - 1;
		}
		auto share = low * executable_granule_bytes;
		if (share < preferred_code_share_bytes &&
		    awake / 2 >= minimum_awake_spaces_per_executor)
			continue;
		/* Keep the context count selected by the budget and leave room
		 * for each dispatcher inside the executable-region ceiling. */
		share = std::min(share,
			::uml::cpu::jit_memory::maximum_executable_region_bytes /
					(executors * awake) / executable_granule_bytes *
					executable_granule_bytes -
				dispatcher_bytes);
		const auto pool = pool_for(share, awake, executors);
		if (pool == 0)
			return {};
		return {.executors = executors,
			.spaces_per_executor = awake * kept_spaces_per_awake_space,
			.awake_spaces_per_executor = awake,
			.code_share_bytes = share,
			.code_pool_bytes = pool,
			.lookup_l1_entries = lookup_l1_entries_for(share)};
	}
	return {};
}

JitCachePlan plan_jit_cache(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes, bool use_store, std::size_t observer_bytes_per_executor) noexcept
{
	if (!pair_valid(total_bytes, executors, per_executor_bytes))
		return {};
	const auto effective = per_executor_bytes > total_bytes / executors ?
		total_bytes : per_executor_bytes * executors;
	if (observer_bytes_per_executor > effective / executors)
		return {};
	const auto observer = observer_bytes_per_executor * executors;
	const auto native = effective - observer;
	const auto stock = derive_jit_cache_geometry(native, executors, per_executor_bytes);
	const auto reserve = translated_store_bytes + translated_store_carrier_bytes * executors;
	constexpr std::size_t minimum_store_class = 272U * 1024U * 1024U;
	if (use_store && effective >= minimum_store_class && native > reserve) {
		const auto geometry = derive_jit_cache_geometry(native - reserve, executors, per_executor_bytes);
		// A carrier count can leave too little native code even in a
		// funded class. Keep at least 70% of its stock executable room.
		if (geometry.valid() && geometry.executable_bytes() * 10 >= stock.executable_bytes() * 7)
			return {geometry, reserve, observer};
	}
	return {stock, 0, observer};
}

JitCachePlan process_jit_cache_plan(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
#if UML_X86_TRANSLATED_CODE_MEASUREMENT
	return plan_jit_cache(total_bytes, executors, per_executor_bytes,
		UmlX86CodeStoreMeasurementEnabled(), 16U * 1024U);
#else
	return plan_jit_cache(total_bytes, executors, per_executor_bytes);
#endif
}

std::array<char, 256> describe_jit_cache(const JitCommittedBudget &budget) noexcept
{
	const auto &geometry = budget.geometry;
	std::array<char, 256> line{};
	(void)std::snprintf(line.data(), line.size(),
		"cache budget %zu MiB over %u vCPUs: %zu address spaces each (%zu awake), "
		"code pools of %zu KiB (%zu KiB executable in all), lookup %zu entries, "
		"%zu tracked pages, translated store %zu KiB",
		budget.total_bytes >> 20U, budget.executors,
		geometry.spaces_per_executor, geometry.awake_spaces_per_executor,
		geometry.code_pool_bytes >> 10U, geometry.executable_bytes() >> 10U,
		geometry.lookup_l1_entries,
		maximum_tracked_pages_for(geometry.code_pool_bytes),
		budget.store_bytes >> 10U);
	return line;
}

JitCacheRegistry::JitCacheRegistry(bool region_route, bool bounded_mac) noexcept
	: region_route_{region_route}, bounded_mac_{bounded_mac}
{
}

JitCacheRegistry::~JitCacheRegistry() = default;

static bool matches_budget(const JitCommittedBudget &budget, std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	return budget.total_bytes == total_bytes && budget.executors == executors &&
		budget.per_executor_bytes == per_executor_bytes;
}

bool JitCacheRegistry::publish(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
	if (!pair_valid(total_bytes, executors, per_executor_bytes))
		return false;
	const auto plan = process_jit_cache_plan(total_bytes, executors, per_executor_bytes);
	std::lock_guard lock{mutex_};
	if (!region_route_ && !bounded_mac_) {
		mac_store_funded_ = plan.store_bytes != 0;
#if UML_X86_TRANSLATED_CODE_MEASUREMENT
		UmlX86CodeStoreMeasurementPlan({0, total_bytes, executors, per_executor_bytes,
			{}, plan.store_bytes, plan.observer_bytes});
#endif
		return true;
	}
	if (!plan.geometry.valid())
		return false;
	if (budget_ && !matches_budget(*budget_, total_bytes, executors, per_executor_bytes))
		return false;
	if (!budget_)
		budget_ = {0, total_bytes, executors, per_executor_bytes,
			plan.geometry, plan.store_bytes, plan.observer_bytes};
#if UML_X86_TRANSLATED_CODE_MEASUREMENT
	UmlX86CodeStoreMeasurementPlan(*budget_);
#endif
	return true;
}

bool JitCacheRegistry::publishable(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) const noexcept
{
	if (!pair_valid(total_bytes, executors, per_executor_bytes))
		return false;
	if (!region_route_ && !bounded_mac_)
		return true;
	const auto plan = process_jit_cache_plan(total_bytes, executors, per_executor_bytes);
	std::lock_guard lock{mutex_};
	return plan.geometry.valid() &&
		(!budget_ || matches_budget(*budget_, total_bytes, executors, per_executor_bytes));
}

bool JitCacheRegistry::commit(std::size_t region_bytes, std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	if (!region_route_)
		return pair_valid(total_bytes, executors, per_executor_bytes);
	const auto plan = process_jit_cache_plan(total_bytes, executors, per_executor_bytes);
	if (!plan.geometry.valid() || region_bytes < plan.geometry.executable_bytes())
		return false;
	std::lock_guard lock{mutex_};
	if (budget_ && !matches_budget(*budget_, total_bytes, executors, per_executor_bytes))
		return false;
	if (budget_ && budget_->region_bytes != 0)
		return true;
	budget_ = {region_bytes, total_bytes, executors, per_executor_bytes,
		plan.geometry, plan.store_bytes, plan.observer_bytes};
	return true;
}

std::optional<JitCommittedBudget> JitCacheRegistry::committed() const noexcept
{
	std::lock_guard lock{mutex_};
	return budget_ && (!region_route_ || budget_->region_bytes != 0) ? budget_ : std::nullopt;
}

bool JitCacheRegistry::acquire() noexcept
{
	std::lock_guard lock{mutex_};
	if ((region_route_ && (!budget_ || budget_->region_bytes == 0)) ||
	    (budget_ && live_executors_ >= budget_->executors))
		return false;
	++live_executors_;
	return true;
}

void JitCacheRegistry::retire_store() noexcept
{
#if UML_X86_TRANSLATED_CODE_REFERENCE
	if (store_)
		UmlX86CodeStoreReferenceReport();
#endif
	store_.reset();
	code_files_.reset();
	store_attempted_ = false;
	store_retiring_ = false;
	if (bounded_mac_)
		budget_.reset();
}

void JitCacheRegistry::end_run() noexcept
{
	std::lock_guard lock{mutex_};
	if (live_executors_ == 0)
		retire_store();
	else
		store_retiring_ = true;
}

void JitCacheRegistry::release() noexcept
{
	std::lock_guard lock{mutex_};
	if (live_executors_ != 0)
		--live_executors_;
	if (store_retiring_ && live_executors_ == 0)
		retire_store();
}

void JitCacheRegistry::set_code_files(std::unique_ptr<TranslatedFilesConfig> files) noexcept
{
	std::lock_guard lock{mutex_};
	code_files_ = std::move(files);
}

TranslatedCodeStore *JitCacheRegistry::store() noexcept
{
	std::lock_guard lock{mutex_};
	if (!(budget_ ? budget_->store_bytes != 0 : mac_store_funded_))
		return nullptr;
	if (!store_attempted_) {
		store_attempted_ = true;
		store_.reset(new (std::nothrow) TranslatedCodeStore{code_files_.get()});
		/* The writer holds its own subkeys. */
		code_files_.reset();
		if (store_ && !store_->available())
			store_.reset();
	}
	return store_.get();
}

/* Whether a launch on a write window takes the plan of its budget as its
 * geometry, as a prepared region does. */
static bool window_takes_plan() noexcept
{
#if UML_X86_TRANSLATED_CODE_MEASUREMENT
	if (UmlX86CodeStoreMeasurementBounded())
		return true;
#endif
	return UML_X86_JIT_DEVICE_SIZES != 0;
}

JitCacheRegistry &process_jit_cache_registry() noexcept
{
	[[clang::no_destroy]] static JitCacheRegistry value{
		::uml::cpu::jit_memory::debugger_route(),
		!::uml::cpu::jit_memory::debugger_route() && window_takes_plan()};
	return value;
}

bool set_jit_cache_budget(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
	return process_jit_cache_registry().publish(
		total_bytes, executors, per_executor_bytes);
}

bool jit_cache_budget_publishable(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
	return process_jit_cache_registry().publishable(
		total_bytes, executors, per_executor_bytes);
}

std::optional<JitCacheGeometry> published_jit_cache_geometry() noexcept
{
	if (const auto committed = process_jit_cache_registry().committed(); committed && committed->geometry.valid())
		return committed->geometry;
	return std::nullopt;
}

bool acquire_jit_executor() noexcept
{
	return process_jit_cache_registry().acquire();
}

void release_jit_executor() noexcept
{
	process_jit_cache_registry().release();
}

} // namespace uml::cpu::x86_64::jit

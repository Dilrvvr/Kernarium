// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT's cache geometry and the preparation of the executable
 * memory it needs on an iOS device: what one whole-process budget gives every
 * engine, each named limit holding at its edges, the budget published once,
 * the engines admitted to the region's capacity, and the region a debugger
 * prepares sized from the geometry. The same source runs on the macOS route,
 * which retains FEXCore sizing without preparing a region, and
 * (UML_X86_JIT_REGION)
 * on the owner's region route, which a host test reaches without a debugger
 * and which takes the process's one region from the test. */
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"
#include "cpu/x86_64/jit/jit_memory_preparation.hpp"
#include "platform/apple/host_features.hpp"
#include "runtime/guest_memory_budget.hpp"
#include "runtime/x86_jit_device.hpp"

#include <FEXCore/Core/EmbedderCodePool.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace {

namespace jit = uml::cpu::x86_64::jit;
namespace owner = uml::cpu::jit_memory;
namespace budget = uml::runtime::guest_memory;

constexpr std::size_t kib = 1024;
constexpr std::size_t mib = kib * kib;

int failures;

void expect(bool condition, const std::string &what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what.c_str());
	++failures;
}

/* What a context would take with `share` bytes of code of its own, which is
 * what a budget is divided by: its code, dispatcher, software TLB, call-return
 * stack, first lookup level, block metadata and pages. A vCPU's pool and the
 * contexts that share it take no more. */
std::size_t context_of_its_own(std::size_t share, std::size_t l1)
{
	return share + jit::dispatcher_bytes + jit::software_tlb_bytes +
		jit::call_return_resident_bytes + l1 * jit::lookup_entry_bytes +
		share / jit::code_metadata_divisor + jit::code_page_registry_bytes +
		jit::maximum_tracked_pages_for(share) * jit::tracked_page_entry_bytes;
}

std::size_t pool_tables(std::size_t pool)
{
	return FEXCore::Context::EmbedderCodePool::TableBytes(pool);
}

/* Whether the pool and its tables are more than the code and block metadata of
 * the awake contexts' shares, or the whole more than those contexts would
 * take, or the region past the ceiling. */
bool past_its_contexts(const jit::JitCacheGeometry &geometry)
{
	const auto awake = geometry.awake_spaces_per_executor;
	return geometry.code_pool_bytes + pool_tables(geometry.code_pool_bytes) >
			awake * (geometry.code_share_bytes +
					geometry.code_share_bytes /
						jit::code_metadata_divisor) ||
		geometry.retained_bytes_per_executor() >
			awake * context_of_its_own(geometry.code_share_bytes,
				geometry.lookup_l1_entries) ||
		geometry.executable_bytes() > owner::maximum_executable_region_bytes;
}

/* What every valid geometry holds, whatever budget it came from. */
void expect_well_formed(const jit::JitCacheGeometry &geometry, std::size_t total,
	unsigned executors, std::size_t cap, const std::string &what)
{
	expect(geometry.valid(), what + ": valid");
	expect(geometry.executors == executors, what + ": executors");
	expect(geometry.awake_spaces_per_executor == jit::maximum_awake_spaces_per_executor ||
			geometry.awake_spaces_per_executor ==
				jit::maximum_awake_spaces_per_executor / 2,
		what + ": awake spaces");
	expect(geometry.awake_spaces_per_executor >=
				jit::minimum_awake_spaces_per_executor &&
			geometry.spaces_per_executor ==
				geometry.awake_spaces_per_executor * jit::kept_spaces_per_awake_space,
		what + ": spaces");
	expect(geometry.code_share_bytes >= jit::minimum_code_share_bytes &&
			geometry.code_share_bytes <= jit::maximum_code_share_bytes &&
			geometry.code_share_bytes % jit::executable_granule_bytes == 0,
		what + ": a share is whole granules within the limits");
	expect(geometry.code_pool_bytes >= 4 * jit::code_pool_segment_bytes &&
			geometry.code_pool_bytes % jit::code_pool_segment_bytes == 0,
		what + ": the pool is at least four whole segments");
	expect(geometry.lookup_l1_entries >= jit::minimum_lookup_l1_entries &&
			geometry.lookup_l1_entries <= jit::maximum_lookup_l1_entries &&
			(geometry.lookup_l1_entries & (geometry.lookup_l1_entries - 1)) == 0,
		what + ": the first level is a power of two within the limits");
	expect(geometry.lookup_l1_entries ==
			jit::lookup_l1_entries_for(geometry.code_share_bytes),
		what + ": the first level follows the share");
	const auto each = std::min(cap, total / executors);
	expect(geometry.retained_bytes_per_executor() <= each,
		what + ": an engine fits its share of the budget");
	expect(geometry.total_bytes() <= total,
		what + ": the geometry charges no more than the budget");
	expect(!past_its_contexts(geometry),
		what + ": no more than its awake contexts would take by themselves");
	expect(geometry.executable_bytes() <= geometry.total_bytes(),
		what + ": the region is part of what is charged");
	expect(geometry.executable_bytes() % jit::executable_granule_bytes == 0 &&
			geometry.executable_bytes() ==
				executors * geometry.executable_bytes_per_executor() &&
			geometry.executable_bytes_per_executor() ==
				geometry.code_pool_bytes +
					geometry.spaces_per_executor * jit::dispatcher_bytes,
		what + ": the region is every pool and dispatcher in whole granules");
	/* The pool is the longest: one more segment would not fit. */
	auto longer = geometry;
	longer.code_pool_bytes += jit::code_pool_segment_bytes;
	expect(past_its_contexts(longer), what + ": a longer pool would not fit");
}

void the_geometry_of_a_budget_obeys_every_named_limit()
{
	const std::size_t caps[] = {jit::default_cache_budget_per_executor,
		64 * mib, 8 * mib};
	for (const auto cap : caps)
		for (unsigned executors = 1; executors <= jit::maximum_executors;
		     executors += executors < 8 ? 1 : 7)
			for (std::size_t total = 8 * mib; total <= 2048 * mib;
			     total += total < 64 * mib ? 8 * mib : 56 * mib) {
				const auto geometry =
					jit::derive_jit_cache_geometry(total, executors, cap);
				const auto what = std::to_string(total / mib) + " MiB over " +
					std::to_string(executors) + " capped at " +
					std::to_string(cap / mib);
				if (geometry.valid())
					expect_well_formed(geometry, total, executors, cap, what);
				else
					expect(geometry == jit::JitCacheGeometry{},
						what + ": an invalid geometry is empty");
			}
}

/* A budget that leaves an engine less than the fewest contexts of the least
 * buffers has no geometry, and one more byte per engine gives one. */
void a_budget_below_the_least_geometry_has_none()
{
	const auto least = [](unsigned executors) {
		/* The least budget that has a geometry: found by search, since the
		 * answer is a function of the limits alone. */
		std::size_t low = 0;
		std::size_t high = 4096 * mib;
		while (low + 1 < high) {
			const auto middle = low + (high - low) / 2;
			if (jit::derive_jit_cache_geometry(middle, executors).valid())
				high = middle;
			else
				low = middle;
		}
		return high;
	};
	for (const unsigned executors : {1U, 2U, 6U, 8U, 64U}) {
		const auto smallest = least(executors);
		expect(jit::derive_jit_cache_geometry(smallest, executors).valid(),
			"the least budget has a geometry");
		expect(!jit::derive_jit_cache_geometry(smallest - 1, executors).valid(),
			"a byte under the least budget has none");
		const auto geometry = jit::derive_jit_cache_geometry(smallest, executors);
		expect(geometry.awake_spaces_per_executor ==
					jit::minimum_awake_spaces_per_executor &&
				geometry.code_share_bytes < 2 * jit::minimum_code_share_bytes,
			"the least budget is the fewest spaces of about the least shares");
	}
	expect(!jit::derive_jit_cache_geometry(0, 4).valid() &&
			!jit::derive_jit_cache_geometry(512 * mib, 0).valid() &&
			!jit::derive_jit_cache_geometry(512 * mib, 4, 0).valid() &&
			!jit::derive_jit_cache_geometry(
				512 * mib, jit::maximum_executors + 1).valid(),
		"an invalid pair has a geometry");
	expect(jit::jit_memory_region_bytes(0, 4) == 0 &&
			jit::jit_memory_region_bytes(512 * mib, 0) == 0,
		"an invalid pair has a region");
}

void more_budget_never_makes_a_smaller_pool_and_fewer_spaces()
{
	for (const unsigned executors : {1U, 2U, 4U, 6U, 8U}) {
		std::size_t pool = 0;
		std::size_t spaces = 0;
		for (std::size_t total = 16 * mib; total <= 1024 * mib; total += 8 * mib) {
			const auto geometry = jit::derive_jit_cache_geometry(total, executors);
			if (!geometry.valid())
				continue;
			/* Halving the awake spaces to give each a larger share is the
			 * one step down in the count, and the pool may shrink with it
			 * only by the tables the fewer contexts leave. */
			expect(geometry.spaces_per_executor >= spaces ||
					geometry.code_pool_bytes >= pool,
				"a larger budget took away both");
			if (geometry.spaces_per_executor == spaces)
				expect(geometry.code_pool_bytes >= pool,
					"a larger budget shrank the pool");
			pool = geometry.code_pool_bytes;
			spaces = geometry.spaces_per_executor;
		}
	}
}

/* The private per-executor cap bounds an engine whatever the budget, and the
 * share's own limit bounds a pool: a budget far past both stops growing. */
void the_per_executor_cap_and_the_share_limit_stop_a_large_budget()
{
	const auto capped = jit::derive_jit_cache_geometry(
		4096 * mib, 2, 64 * mib);
	const auto bigger = jit::derive_jit_cache_geometry(
		8192 * mib, 2, 64 * mib);
	expect(capped == bigger, "a budget beyond the executors' caps changed a geometry");
	expect(capped.total_bytes() <= 2 * 64 * mib,
		"the executors' caps were exceeded");
	const auto huge = jit::derive_jit_cache_geometry(
		4096 * mib, 1, jit::default_cache_budget_per_executor);
	expect(huge.code_share_bytes == jit::maximum_code_share_bytes,
		"a share passed its limit");
	expect(huge.awake_spaces_per_executor == jit::maximum_awake_spaces_per_executor,
		"a large budget took more spaces than the limit");
	expect(huge.code_pool_bytes <= FEXCore::Context::EmbedderCodePool::MaximumBytes,
		"a pool longer than a branch reaches across");
	expect(huge.total_bytes() <= jit::default_cache_budget_per_executor,
		"the default per-executor cap was exceeded");
}

/* The device classes of the memory table (runtime/guest_memory_budget.hpp)
 * under the named step: the region each needs fits the budget the class
 * gives without shrinking its shares. */
struct Device {
	std::uint32_t limit_mib;
	unsigned vcpus;
	std::size_t guest_mib;
	std::size_t awake;
	std::size_t share_kib;
	std::size_t pool_kib;
};

constexpr Device devices[] = {
	{2867, 6, 1536, 4, 7616, 27264},
	{4096, 6, 2560, 4, 7616, 27264},
	{4608, 6, 3072, 4, 7616, 27264},
	{5632, 6, 3584, 4, 11408, 41344},
	{6144, 6, 4096, 4, 11408, 41344},
	{6144, 8, 4096, 4, 9040, 32640},
	{8192, 6, 4096, 4, 15376, 56832},
	{8192, 8, 4096, 4, 12032, 43904},
	{12288, 8, 4096, 4, 12032, 43904},
};

void every_device_class_has_a_geometry_inside_its_budget()
{
	for (const auto &device : devices) {
		const std::uint64_t limit = std::uint64_t{device.limit_mib} * mib;
		const auto total = budget::x86_jit_cache_budget(
			device.guest_mib * mib, static_cast<std::size_t>(limit),
			device.vcpus);
		const auto geometry =
			jit::derive_jit_cache_geometry(total, device.vcpus);
		const auto what = std::to_string(device.limit_mib) + " MiB limit, " +
			std::to_string(device.guest_mib) + " MiB guest, " +
			std::to_string(device.vcpus) + " vCPUs";
		expect_well_formed(geometry, total, device.vcpus,
			jit::default_cache_budget_per_executor, what);
		expect(geometry.awake_spaces_per_executor == device.awake,
			what + ": awake spaces");
		expect(geometry.code_share_bytes == device.share_kib * kib,
			what + ": share");
		std::printf("%s: share %zu KiB, pool %zu KiB, tables %zu KiB\n", what.c_str(),
			geometry.code_share_bytes / kib, geometry.code_pool_bytes / kib,
			pool_tables(geometry.code_pool_bytes) / kib);
		expect(geometry.code_pool_bytes == device.pool_kib * kib,
			what + ": pool");
		expect(geometry.executable_bytes() < total,
			what + ": the region is under the whole budget");
		/* What FEXCore is given is the geometry's: the engine's first
		 * level and the pages its spaces may count are the figures the
		 * budget charged for, whatever the route's default would be. */
		const jit::FexEngine engine{
			uml::platform::apple::probed_host_capabilities(),
			jit::engine_options_for(geometry)};
		expect(engine.lookup_l1_entries() == geometry.lookup_l1_entries &&
				geometry.lookup_l1_entries < 64 * kib,
			what + ": the first level FEXCore is given");
		expect(engine.maximum_tracked_pages() ==
				jit::maximum_tracked_pages_for(geometry.code_pool_bytes),
			what + ": the pages the spaces may count");
	}
}

/* A device derives its budget from its limit
 * (runtime::jit_cache_budget_for), a macOS run told to be it from the same
 * class (runtime/x86_jit_device.hpp), and every figure of the two plans is the
 * same: one region, one set of sizes. */
void a_mac_told_to_be_a_device_plans_its_figures()
{
	namespace x86_device = uml::runtime::x86_jit_device;
	const auto plans_match = [](std::size_t device_total,
				       std::size_t mac_total, unsigned vcpus,
				       const std::string &what) {
		expect(mac_total == device_total, what + ": budget");
		const auto device = jit::plan_jit_cache(
			device_total, vcpus, jit::default_cache_budget_per_executor);
		const auto mac = jit::plan_jit_cache(
			mac_total, vcpus, jit::default_cache_budget_per_executor);
		expect(mac.geometry == device.geometry &&
				mac.store_bytes == device.store_bytes,
			what + ": plan");
		expect(mac.geometry.valid() &&
				mac.geometry.executable_bytes() <=
					owner::maximum_executable_region_bytes,
			what + ": a region the owner can prepare");
	};
	for (const auto &device : devices) {
		const auto limit = static_cast<std::size_t>(device.limit_mib * mib);
		const auto guest = static_cast<std::size_t>(device.guest_mib * mib);
		plans_match(budget::jit_cache_budget(
				    guest, limit, device.vcpus, true),
			x86_device::cache_budget(guest, nullptr, limit, device.vcpus),
			device.vcpus,
			std::to_string(device.limit_mib) + " MiB limit, " +
				std::to_string(device.vcpus) + " vCPUs");
	}
	for (const auto &named : x86_device::devices) {
		const auto limit = static_cast<std::size_t>(named.limit_mib * mib);
		const auto guest = static_cast<std::size_t>(4096 * mib);
		plans_match(budget::jit_cache_budget(
				    guest, limit, named.vcpus, true),
			x86_device::cache_budget(guest, &named, 0, named.vcpus),
			named.vcpus, std::string{named.name});
	}
	/* The default device's figures, which a macOS run takes by itself. */
	const auto &standard = x86_device::default_device;
	const auto total = x86_device::cache_budget(
		static_cast<std::size_t>(4096 * mib), nullptr, 0, standard.vcpus);
	const auto plan = jit::plan_jit_cache(
		total, standard.vcpus, jit::default_cache_budget_per_executor);
	std::array<char, 256> line = jit::describe_jit_cache(
		{plan.geometry.executable_bytes(), total, standard.vcpus,
			jit::default_cache_budget_per_executor, plan.geometry,
			plan.store_bytes, plan.observer_bytes});
	std::printf("default device: %s\n", line.data());
}

/* The macOS x86-64 product's registry: its window takes the plan of its budget
 * as the engines' geometry, as a prepared region does, for one run at a
 * time. */
void a_window_that_takes_the_plan_runs_by_the_devices_rules()
{
	const auto &device = uml::runtime::x86_jit_device::default_device;
	const auto total = uml::runtime::x86_jit_device::cache_budget(
		std::size_t{8192} * mib, &device, 0, device.vcpus);
	const auto per = jit::default_cache_budget_per_executor;
	const auto plan = jit::plan_jit_cache(total, device.vcpus, per);
	jit::JitCacheRegistry registry{false, true};
	expect(!registry.publish(2 * mib, 8, per) &&
			!registry.publishable(2 * mib, 8, per) && !registry.committed(),
		"a budget with no plan was published");
	expect(registry.publishable(total, device.vcpus, per) &&
			registry.publish(total, device.vcpus, per),
		"the device's budget was not published");
	const auto committed = registry.committed();
	expect(committed && committed->geometry == plan.geometry &&
			committed->store_bytes == plan.store_bytes &&
			committed->region_bytes == 0,
		"the window's geometry is not the device's plan");
	expect(!registry.publish(total - mib, device.vcpus, per),
		"a second budget replaced the first within a run");
	unsigned admitted = 0;
	for (unsigned engine = 0; engine < device.vcpus + 1; ++engine)
		admitted += registry.acquire();
	expect(admitted == device.vcpus, "the window admitted past the plan's executors");
	for (unsigned engine = 0; engine < admitted; ++engine)
		registry.release();
	registry.end_run();
	expect(!registry.committed() && registry.publish(total - mib, device.vcpus, per),
		"the next run could not take a budget of its own");
}

void application_planning_budgets_stay_below_the_ceiling()
{
	/* A shape reaching the ceiling means the memory budget must count its
	 * clamped size. Cover every positive planning limit and guest RAM step
	 * by sweeping the interval that contains all their budgets. A geometry
	 * can change only at a whole multiple of the per-context charge quantum. */
	constexpr std::size_t quantum = 2 * kib;
	for (auto share = jit::minimum_code_share_bytes;
	     share <= jit::maximum_code_share_bytes;
	     share += jit::executable_granule_bytes)
		expect(context_of_its_own(share, jit::lookup_l1_entries_for(share)) %
					quantum == 0,
			"the sweep quantum must divide every context's charge");
	std::size_t maximum = 0;
	for (unsigned vcpus = 1; vcpus <= budget::measured_vcpu_maximum; ++vcpus) {
		const auto minimum = budget::x86_jit_cache_budget(
			budget::guest_memory_minimum_mib * mib, 1, vcpus);
		const auto largest = budget::gadget_cache_cap(vcpus) +
			budget::x86_jit_cache_extra(budget::guest_memory_range_maximum_mib * mib);
		for (auto total = minimum / quantum * quantum; total <= largest;
		     total += quantum) {
			const auto geometry = jit::derive_jit_cache_geometry(total, vcpus);
			maximum = std::max(maximum, geometry.executable_bytes());
			/* A share the ceiling capped would show the budget as one the
			 * region cannot use. */
			expect(!geometry.valid() ||
					vcpus * geometry.awake_spaces_per_executor *
							(geometry.code_share_bytes + jit::dispatcher_bytes) <
						owner::maximum_executable_region_bytes,
				"an x86-64 application budget can fund a region at the ceiling");
		}
	}
	std::printf("Largest x86-64 application region with a planning limit: %zu KiB\n",
		maximum / kib);
	expect(maximum != 0 && maximum < owner::maximum_executable_region_bytes,
		"an x86-64 application shape reached the executable-region ceiling");
}

void explicit_vcpus_fit_the_ceiling_at_its_edges()
{
	/* 16 vCPUs, past the budgets the ceiling can serve: each context's share
	 * is capped, and every vCPU's pool and dispatchers fit the region. */
	const auto ample = jit::derive_jit_cache_geometry(16 * 1024 * mib, 16);
	expect_well_formed(ample, 16 * 1024 * mib, 16,
		jit::default_cache_budget_per_executor, "explicit 16 vCPUs");
	expect(ample.awake_spaces_per_executor == jit::maximum_awake_spaces_per_executor &&
			ample.code_share_bytes == owner::maximum_executable_region_bytes /
				(16 * jit::maximum_awake_spaces_per_executor) - jit::dispatcher_bytes,
		"16-vCPU geometry at the ceiling");

	const auto crowded = jit::derive_jit_cache_geometry(16 * 1024 * mib, 64);
	expect_well_formed(crowded, 16 * 1024 * mib, 64,
		jit::default_cache_budget_per_executor, "64 vCPUs");
	expect(crowded.awake_spaces_per_executor == jit::maximum_awake_spaces_per_executor &&
			crowded.code_share_bytes == 1568 * kib,
		"64 vCPUs retain four usable contexts at the ceiling");
}

void the_published_options_are_the_geometrys()
{
	const auto geometry = jit::derive_jit_cache_geometry(272 * mib, 6);
	const auto options = jit::engine_options_for(geometry);
	expect(options.code_pool_bytes == geometry.code_pool_bytes &&
			options.lookup_l1_entries == geometry.lookup_l1_entries &&
			options.maximum_spaces == geometry.spaces_per_executor &&
			options.awake_spaces == geometry.awake_spaces_per_executor &&
			options.generation_live == nullptr,
		"the engine's options are not the geometry");
}

#if !UML_X86_JIT_REGION

void macos_leaves_fex_geometry_and_admission_unchanged()
{
	expect(!owner::debugger_route(), "this variant has the route");
	expect(jit::prepare_jit_memory(272 * mib, 6) ==
				jit::JitMemoryStatus::unsupported,
		"macOS prepared a debugger region");
	expect(jit::set_jit_cache_budget(88 * mib, 6) &&
			!jit::published_jit_cache_geometry() &&
			jit::process_jit_cache_registry().store() == nullptr,
		"an unfunded class changed Mac geometry or allocated the store");
	expect(!jit::jit_memory_prepared_for(88 * mib, 6), "macOS has a prepared region");
	unsigned admitted = 0;
	for (unsigned engine = 0; engine < 7; ++engine)
		admitted += jit::acquire_jit_executor();
	expect(admitted == 7, "Mac launch did not admit 7 of 7 executors");
	jit::process_jit_cache_registry().end_run();
	for (unsigned engine = 0; engine < admitted; ++engine)
		jit::release_jit_executor();
	/* The macOS window is JIT memory as soon as it can be mapped. */
	expect(jit::jit_memory_ready() == owner::available(),
		"readiness is the owner's on the macOS route");
	const auto &host = uml::platform::apple::probed_host_capabilities();
	expect(jit::fex_engine_available(host) ==
			(jit::fex_engine_host_supported(host) && owner::available()),
		"availability is the host's and the memory's");
}

#else

/* One process, one region, prepared once and never taken back: everything
 * below runs in this order. */
void the_region_route_publishes_prepares_and_admits()
{
	expect(owner::debugger_route(), "this variant has no route");
	const auto &host = uml::platform::apple::probed_host_capabilities();
	constexpr std::size_t total = 16 * mib;
	constexpr unsigned executors = 1;
	const auto geometry = jit::derive_jit_cache_geometry(total, executors);
	expect(geometry.valid(), "the test's budget has no geometry");

	/* Nothing prepared, nothing published. */
	expect(!owner::available() && !jit::jit_memory_ready() &&
			!jit::fex_engine_available(host),
		"a process with no region is ready");
	expect(!jit::published_jit_cache_geometry().has_value(),
		"a geometry was published before a budget was set");
	expect(!jit::acquire_jit_executor(),
		"an engine was admitted before a budget was published");
	expect(!jit::jit_memory_prepared_for(total, executors),
		"an unprepared process answered yes");
	expect(jit::jit_cache_budget_publishable(total, executors) &&
			!jit::jit_cache_budget_publishable(0, executors) &&
			!jit::jit_cache_budget_publishable(total, 0) &&
			!jit::jit_cache_budget_publishable(
				total, jit::maximum_executors + 1) &&
			!jit::jit_cache_budget_publishable(2 * mib, 8),
		"publishable, before anything is published");
	expect(!jit::set_jit_cache_budget(0, executors) &&
			!jit::set_jit_cache_budget(2 * mib, 8),
		"an invalid budget was published");
	expect(!jit::published_jit_cache_geometry().has_value(),
		"an invalid budget published a geometry");

	/* A region that is smaller than the budget needs: the owner prepares it
	 * for the first request and cannot grow it. The region is ready, and the
	 * process is not: the engines' sizes come from a published budget, and
	 * none is. */
	expect(owner::prepare_debugger_region(geometry.executable_bytes() / 2) ==
			owner::RegionStatus::ready,
		"the owner's region was not prepared");
	expect(owner::available() && jit::fex_engine_available(host) ==
			jit::fex_engine_host_supported(host),
		"the owner is not ready with its region");
	expect(!jit::jit_memory_ready(),
		"a region with no published budget is ready for an engine");
	/* A budget published on its own over a region too small for it is not a
	 * prepared process: the sizes and the admission of the engines wait for
	 * the commit of the budget with its region. */
	expect(jit::set_jit_cache_budget(total, executors),
		"the budget was not published");
	expect(!jit::jit_memory_ready() &&
			!jit::published_jit_cache_geometry().has_value() &&
			!jit::acquire_jit_executor() &&
			!jit::jit_memory_prepared_for(total, executors),
		"a budget over a region too small for it is ready");
	expect(jit::prepare_jit_memory(total, executors) ==
			jit::JitMemoryStatus::failed,
		"a region smaller than the budget needs served it");
	expect(!jit::jit_memory_ready() &&
			!jit::published_jit_cache_geometry().has_value() &&
			!jit::jit_memory_prepared_for(total, executors),
		"a refused preparation left something behind");
	expect(jit::prepare_jit_memory(0, executors) ==
			jit::JitMemoryStatus::failed,
		"an invalid budget was prepared for");
}

#endif

} // namespace

int main()
{
	the_geometry_of_a_budget_obeys_every_named_limit();
	a_budget_below_the_least_geometry_has_none();
	more_budget_never_makes_a_smaller_pool_and_fewer_spaces();
	the_per_executor_cap_and_the_share_limit_stop_a_large_budget();
	every_device_class_has_a_geometry_inside_its_budget();
	a_mac_told_to_be_a_device_plans_its_figures();
	a_window_that_takes_the_plan_runs_by_the_devices_rules();
	application_planning_budgets_stay_below_the_ceiling();
	explicit_vcpus_fit_the_ceiling_at_its_edges();
	the_published_options_are_the_geometrys();
#if UML_X86_JIT_REGION
	the_region_route_publishes_prepares_and_admits();
#else
	macos_leaves_fex_geometry_and_admission_unchanged();
#endif
	if (failures != 0) {
		std::printf("%d failures\n", failures);
		return 1;
	}
	std::puts("x86-64 JIT geometry: ok");
	return 0;
}

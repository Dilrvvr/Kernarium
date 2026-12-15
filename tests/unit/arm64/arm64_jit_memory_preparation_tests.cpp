// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_memory_preparation.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/granule_set.hpp"
#include "runtime/guest_memory_budget.hpp"
#include "arm64_jit_budget_fixture.hpp"
#include "require.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <set>
#include <utility>
#include <vector>

/* The executable memory an iOS device's debugger prepares is sized from the
 * geometry the executors allocate from, inside the budget the gadget cache
 * would have had, so the memory a guest side holds does not change with the
 * engine. This host has no debugger route: the preparation says so and
 * publishes nothing. The region itself, filled by real executors, is the
 * region test's. */
namespace {

namespace arm64 = ::uml::cpu::arm64;
namespace guest_memory = ::uml::runtime::guest_memory;
using uml::testing::require;

constexpr std::size_t kib = 1024U;
constexpr std::size_t mib = kib * kib;
constexpr std::size_t granule = 16U * kib;

[[nodiscard]] constexpr std::size_t whole_granules(std::size_t bytes) noexcept
{
	return (bytes + granule - 1U) / granule * granule;
}

/* The three arenas one executor of a published pair allocates: its lease's
 * geometry (derive_jit_cache_geometry), tiered as the executor tiers it, with
 * each arena in whole granules as jit_memory serves it. */
struct Arenas final {
	std::size_t code{};
	std::size_t tracked{};
	std::size_t single{};

	[[nodiscard]] std::size_t bytes() const noexcept
	{
		return code + tracked + single;
	}
};

[[nodiscard]] Arenas executor_arenas(std::size_t total, unsigned vcpus,
	std::size_t cap = arm64::default_jit_cache_budget_per_executor)
{
	const auto geometry = arm64::tiered_jit_cache_geometry_for_v2(
		arm64::derive_jit_cache_geometry(total, vcpus, cap));
	if (!geometry.valid())
		return {};
	return {whole_granules(geometry.arena_bytes),
		whole_granules(geometry.tracked_store_arena_bytes),
		whole_granules(16U * kib)};
}

/* Whether every executor can be made, whatever order the pool makes and ends
 * them in: the region's own first-fit allocator (GranuleSet) over `region`
 * bytes, each executor taking its arenas in the order its members are
 * declared, one executor at a time (the pool holds its mutex to construct and
 * to destroy one). Every layout that creating and ending executors can reach
 * is visited. */
[[nodiscard]] bool every_order_fits(
	const Arenas &arenas, unsigned vcpus, std::size_t region)
{
	constexpr auto capacity =
		uml::cpu::jit_memory::maximum_executable_region_bytes / granule;
	using Set = uml::cpu::jit_memory::GranuleSet<capacity>;
	const std::array<std::size_t, 3> sizes{arenas.code / granule,
		arenas.tracked / granule, arenas.single / granule};
	const auto limit = region / granule;
	/* A live executor is the first granule of each of its arenas. */
	using Executor = std::array<std::size_t, 3>;
	std::set<std::vector<Executor>> visited{{}};
	std::vector<std::vector<Executor>> open{{}};
	while (!open.empty()) {
		const auto live = open.back();
		open.pop_back();
		const auto visit = [&](std::vector<Executor> next) {
			std::sort(next.begin(), next.end());
			if (visited.insert(next).second)
				open.push_back(std::move(next));
		};
		for (std::size_t index = 0; index < live.size(); ++index) {
			auto next = live;
			next.erase(next.begin() + static_cast<std::ptrdiff_t>(index));
			visit(std::move(next));
		}
		if (live.size() == vcpus)
			continue;
		Set used;
		for (const auto &executor : live)
			for (std::size_t arena = 0; arena < sizes.size(); ++arena)
				used.mark(executor[arena], sizes[arena], true);
		Executor made{};
		for (std::size_t arena = 0; arena < sizes.size(); ++arena) {
			made[arena] = used.find(sizes[arena], limit);
			if (made[arena] == Set::none)
				return false;
			used.mark(made[arena], sizes[arena], true);
		}
		auto next = live;
		next.push_back(made);
		visit(std::move(next));
	}
	return true;
}

/* The grid's rows: every pair the geometry tests pin and every pair the
 * product can publish. */
struct Shape final {
	std::size_t total{};
	unsigned vcpus{};
};

[[nodiscard]] std::vector<Shape> pinned_and_product_shapes()
{
	std::set<std::pair<std::size_t, unsigned>> pairs;
	const auto add = [&pairs](std::size_t total, unsigned vcpus) {
		pairs.emplace(total, vcpus);
	};
	/* the_phone_geometry_is_pinned_per_executor_count */
	constexpr std::array<std::size_t, 8> per_count{
		160U, 192U, 224U, 256U, 272U, 272U, 304U, 304U};
	for (unsigned vcpus = 1; vcpus <= 8; ++vcpus) {
		add(uml::testing::jit_budget_for_aot_fixture(272U * mib, vcpus), vcpus);
		add(uml::testing::jit_budget_for_aot_fixture(
			    per_count[vcpus - 1U] * mib, vcpus), vcpus);
	}
	/* the_v2_link_table_accounts_no_more_than_the_quarter_did: the tiers
	 * with the ahead-of-time tables charged and without. */
	for (const std::size_t tier : {160U, 192U, 224U, 256U, 272U, 304U}) {
		for (unsigned vcpus = 1; vcpus <= 8; ++vcpus) {
			add(tier * mib, vcpus);
			add(tier * mib +
				arm64::jit_cache_aot_charge(4096U * mib, vcpus), vcpus);
		}
	}
	/* Every memory limit, vCPU count and guest size of a device. */
	for (const std::size_t limit_mib :
	     {2867U, 3376U, 3584U, 3862U, 4096U, 4608U, 5632U, 6144U,
	      8192U, 12288U, 16384U, 24576U}) {
		for (unsigned vcpus = 1; vcpus <= guest_memory::measured_vcpu_maximum;
		     ++vcpus) {
			for (auto guest = guest_memory::guest_memory_minimum_mib;
			     guest <= guest_memory::device_window_guest_memory_maximum_mib;
			     guest += guest_memory::guest_memory_step_mib) {
				add(guest_memory::gadget_cache_budget(
					    guest * mib, limit_mib * mib, vcpus), vcpus);
			}
		}
	}
	std::vector<Shape> shapes;
	for (const auto &[total, vcpus] : pairs)
		shapes.push_back({total, vcpus});
	return shapes;
}

void the_region_is_exactly_what_the_executors_allocate()
{
	const auto shapes = pinned_and_product_shapes();
	std::size_t exact = 0;
	for (const auto &[total, vcpus] : shapes) {
		const auto arenas = executor_arenas(total, vcpus);
		require(arenas.bytes() != 0, "a shape has no executor geometry");
		const auto region = arm64::jit_memory_region_bytes(total, vcpus);
		require(region == arenas.bytes() * vcpus,
			"the region is not what the executors allocate");
		const auto legacy = arm64::derive_jit_cache_geometry(total, vcpus);
		require(region <= legacy.executable_bytes() * vcpus,
			"the region grew");
		require(every_order_fits(arenas, vcpus, region),
			"an order of making and ending executors does not fit");
		require(!every_order_fits(arenas, vcpus, region - granule),
			"a region one granule smaller held every executor");
		++exact;
	}
	std::printf("Exact-fit grid: %zu/%zu pairs\n", exact, shapes.size());

	/* The phone at four vCPUs, from its 256 MiB cache budget. */
	const auto total = uml::testing::jit_budget_for_aot_fixture(256U * mib, 4);
	std::printf("Region at four vCPUs: %zu bytes (was %zu)\n",
		arm64::jit_memory_region_bytes(total, 4),
		arm64::derive_jit_cache_geometry(total, 4).executable_bytes() * 4U);
}

/* A lowered per-executor cap shapes the region as it shapes the executors. */
void a_private_cap_sizes_the_region_the_same_way()
{
	for (const std::size_t cap : {32U * mib, 64U * mib, 128U * mib}) {
		for (unsigned vcpus = 1; vcpus <= 8; ++vcpus) {
			const auto arenas = executor_arenas(272U * mib, vcpus, cap);
			require(arenas.bytes() != 0 &&
					arm64::jit_memory_region_bytes(272U * mib, vcpus, cap) ==
						arenas.bytes() * vcpus,
				"a lowered cap's region is not what its executors allocate");
		}
	}
}

void an_executors_arenas_are_whole_granules()
{
	for (const auto budget : {96U * mib, 128U * mib, 160U * mib, 272U * mib}) {
		const auto geometry = arm64::derive_jit_cache_geometry(budget, 1);
		require(geometry.valid(), "a budget of the gadget cache had no geometry");
		const auto bytes = geometry.executable_bytes();
		require(bytes % granule == 0, "arenas are not whole granules");
		require(bytes ==
				whole_granules(geometry.arena_bytes) +
					whole_granules(geometry.tracked_store_arena_bytes) +
					whole_granules(16U * kib),
			"the executable bytes are not the three arenas");
		require(bytes >= geometry.arena_bytes +
				geometry.tracked_store_arena_bytes,
			"the arenas do not fit their bytes");
	}
	require(!arm64::derive_jit_cache_geometry(0, 1).valid() &&
			arm64::jit_memory_region_bytes(0, 1) == 0 &&
			arm64::jit_memory_region_bytes(mib, 0) == 0,
		"an invalid pair has a region size");
}

void the_region_fits_the_gadget_budget_of_every_device_setting()
{
	/* An iPad mini 6 (2867 MiB), an iPhone with 6 GiB and a device with no
	 * limit measured: every vCPU count and every guest size the settings
	 * offer. */
	for (const std::size_t limit : {std::size_t{2867} * mib,
		     std::size_t{4096} * mib, std::size_t{6144} * mib}) {
		for (unsigned vcpus = 1; vcpus <= guest_memory::measured_vcpu_maximum;
		     ++vcpus) {
			for (std::size_t guest = 1536; guest <= 4096; guest += 512) {
				const auto budget = guest_memory::gadget_cache_budget(
					guest * mib, limit, vcpus);
				const auto region =
					arm64::jit_memory_region_bytes(budget, vcpus);
				require(region != 0 && region % granule == 0,
					"a setting has no region");
				require(region < budget,
					"the region exceeds the gadget cache's budget");
				const auto geometry =
					arm64::derive_jit_cache_geometry(budget, vcpus);
				require(region <= geometry.total_bytes() * vcpus,
					"the region exceeds what the geometry charges");
				/* The device's budget is below the executors' caps, so
				 * their caches take all of it that the component's tables
				 * (a build that has it) do not. */
				const auto charge =
					arm64::jit_cache_aot_charge(budget, vcpus);
				require(budget - charge - geometry.total_bytes() * vcpus <
						vcpus * 64U * kib,
					"a device setting left budget unspent");
			}
		}
	}
}

void the_ceiling_preserves_the_arm64_device_geometries()
{
	/* These bounds also cover intermediate device limits: the gadget
	 * budget is monotone in the limit and plateaus at the vCPU cap. */
	for (const std::size_t limit_mib :
	     {2867U, 3376U, 3584U, 3862U, 4096U, 4608U, 5632U, 6144U,
	      8192U, 12288U, 16384U, 24576U}) {
		for (unsigned vcpus = 1; vcpus <= guest_memory::measured_vcpu_maximum;
		     ++vcpus) {
			for (auto guest = guest_memory::guest_memory_minimum_mib;
			     guest <= guest_memory::device_window_guest_memory_maximum_mib;
			     guest += guest_memory::guest_memory_step_mib) {
				const auto budget = guest_memory::gadget_cache_budget(
					guest * mib, limit_mib * mib, vcpus);
				const auto arenas = executor_arenas(budget, vcpus);
				require(arenas.bytes() != 0,
					"an arm64 device geometry is invalid");
				require(arm64::jit_memory_region_bytes(budget, vcpus) ==
						arenas.bytes() * vcpus,
					"the ceiling changed an arm64 device region");
			}
		}
	}
}

void application_planning_budgets_stay_below_the_ceiling()
{
	/* A shape reaching the ceiling means the memory budget must count its
	 * clamped size. Positive limits bound the whole cache by cap(v), which
	 * is itself below the ceiling and covers fractional-MiB budgets between
	 * the samples. Sweep the budgets from whole-MiB limits for both builds. */
	std::size_t with_aot = 0;
	std::size_t without_aot = 0;
	std::size_t checked = 0;
	for (unsigned vcpus = 1; vcpus <= guest_memory::measured_vcpu_maximum; ++vcpus) {
		const auto cap = guest_memory::gadget_cache_cap(vcpus);
		require(cap < uml::cpu::jit_memory::maximum_executable_region_bytes,
			"an arm64 application cache reached the executable-region ceiling");
		const auto minimum = guest_memory::gadget_cache_budget(
			guest_memory::guest_memory_minimum_mib * mib, 1, vcpus);
		const auto aot_charge = arm64::jit_cache_aot_charge(512 * mib, vcpus);
		for (auto budget = minimum; budget <= cap; budget += mib / 8) {
			const auto verify = [vcpus, &checked](std::size_t total) {
				const auto arenas = executor_arenas(total, vcpus);
				require(arenas.bytes() != 0,
					"an arm64 application geometry is invalid");
				const auto bytes = arenas.bytes() * vcpus;
				require(bytes <= total, "an arm64 region exceeds its cache budget");
				require(arm64::jit_memory_region_bytes(total, vcpus) == bytes,
					"an arm64 application region changed");
				++checked;
				return bytes;
			};
			with_aot = std::max(with_aot, verify(budget));
			/* Give back the build's charge so that the JIT's allowance is
			 * exactly the original budget, as in a build without AOT. */
			const auto funded = budget + aot_charge;
			require(arm64::jit_cache_aot_charge(funded, vcpus) == aot_charge,
				"the compensated budget did not keep the AOT charge");
			without_aot = std::max(without_aot, verify(funded));
		}
	}
	std::printf("Largest arm64 application regions with a planning limit: "
		"%zu KiB as built, %zu KiB without AOT charge (%zu budgets)\n",
		with_aot / kib, without_aot / kib, checked);
}

void a_budget_is_publishable_until_another_is_published()
{
	require(arm64::jit_cache_budget_publishable(160U * mib, 2),
		"nothing was published, yet a valid pair was refused");
	require(!arm64::jit_cache_budget_publishable(0, 2) &&
			!arm64::jit_cache_budget_publishable(160U * mib, 0),
		"an invalid pair was publishable");
	require(arm64::prepare_jit_memory(160U * mib, 2) ==
			arm64::JitMemoryStatus::unsupported,
		"a host without the route prepared JIT memory");
	require(!arm64::jit_debugger_attached(),
		"a host without the route reports a debugger");
	arm64::release_jit_debugger();
	require(arm64::jit_cache_budget_publishable(256U * mib, 4),
		"the unsupported preparation published a budget");

	require(arm64::set_jit_cache_budget(160U * mib, 2),
		"a valid pair was not published");
	require(arm64::jit_cache_budget_publishable(160U * mib, 2),
		"the published pair is not publishable again");
	require(!arm64::jit_cache_budget_publishable(160U * mib, 3) &&
			!arm64::jit_cache_budget_publishable(256U * mib, 2),
		"another pair was publishable after one was published");
	require(!arm64::jit_cache_budget_publishable(
			160U * mib, 2, 32U * mib),
		"another private cap was publishable");
}

/* The status line asks whether a start would find the memory ready. This host
 * has no debugger route, so no region is ever prepared and the query stays no,
 * whatever budget is published; the decision it makes once a region exists is
 * tested apart from the region (the route's own test prepares one without a
 * debugger, and has no cache geometry to size a budget from). */
void the_query_is_no_without_a_region_and_changes_nothing()
{
	require(!arm64::jit_memory_prepared_for(160U * mib, 2),
		"a process with no region answered yes");
	require(arm64::set_jit_cache_budget(160U * mib, 2),
		"a valid pair was not published");
	require(!arm64::jit_memory_prepared_for(160U * mib, 2),
		"a published budget without a region answered yes");
	require(!arm64::jit_memory_prepared_for(0, 2) &&
			!arm64::jit_memory_prepared_for(160U * mib, 0),
		"an invalid pair answered yes");
	require(arm64::jit_cache_budget_publishable(160U * mib, 2) &&
			!arm64::jit_cache_budget_publishable(160U * mib, 3),
		"the query changed what is publishable");
	require(arm64::prepared_jit_region_bytes() == 0,
		"the query prepared a region");
}

void a_region_serves_the_budgets_it_holds_that_may_be_published()
{
	constexpr auto serves = arm64::jit_prepared_region_serves;
	static_assert(serves(96 * mib, 96 * mib, true));
	static_assert(serves(96 * mib, 64 * mib, true));
	static_assert(!serves(0, 64 * mib, true), "no region serves nothing");
	static_assert(!serves(96 * mib, 128 * mib, true), "a smaller region");
	static_assert(!serves(96 * mib, 0, true), "an invalid budget");
	static_assert(!serves(96 * mib, 64 * mib, false), "another budget");

	/* The gadget cache's budget stops growing with the guest's memory, so a
	 * region prepared for one guest serves every guest whose budget is the
	 * same one: a change of memory alone at six vCPUs between 1.5 and 6 GiB,
	 * on the limits of the devices the settings are measured on. It does not
	 * serve another vCPU count, whose budget differs (and, at a count above
	 * the prepared one, whose region is larger). */
	for (const std::size_t limit : {std::size_t{2867} * mib,
		     std::size_t{4096} * mib, std::size_t{6144} * mib}) {
		const auto budget = [limit](std::size_t guest_mib, unsigned vcpus) {
			return guest_memory::gadget_cache_budget(
				guest_mib * mib, limit, vcpus);
		};
		const auto prepared = arm64::jit_memory_region_bytes(budget(2048, 6), 6);
		require(prepared != 0, "the prepared guest has no region");
		for (std::size_t guest = 1536; guest <= 6144; guest += 512) {
			const auto same = budget(guest, 6) == budget(2048, 6);
			require(same,
				"the budget moved with the guest's memory at six vCPUs");
			require(arm64::jit_prepared_region_serves(prepared,
					arm64::jit_memory_region_bytes(budget(guest, 6), 6),
					same),
				"a guest with the prepared budget was not served");
		}
		for (const unsigned vcpus : {1U, 2U, 4U, 8U}) {
			require(budget(2048, vcpus) != budget(2048, 6),
				"another vCPU count has the prepared budget");
			require(!arm64::jit_prepared_region_serves(prepared,
					arm64::jit_memory_region_bytes(budget(2048, vcpus), vcpus),
					budget(2048, vcpus) == budget(2048, 6)),
				"another vCPU count was served");
		}
	}
}

} // namespace

/* The query reads one value that a finished preparation publishes: the
 * region's bytes and the budget together. Before it, a region alone or a
 * budget alone answers no, so the interval between the two being published
 * is never seen, and a value once published never changes. */
void a_snapshot_serves_nothing_until_both_are_in_place_and_never_changes()
{
	constexpr auto per_executor = arm64::default_jit_cache_budget_per_executor;
	const auto region = arm64::jit_memory_region_bytes(256U * mib, 4);
	require(region != 0 && arm64::jit_memory_region_bytes(160U * mib, 2) != 0,
		"the budgets of the test have no region");

	arm64::JitPreparedSnapshot snapshot;
	require(!snapshot.serves(256U * mib, 4) && !snapshot.serves(160U * mib, 2) &&
			!snapshot.serves(0, 4),
		"an unpublished snapshot served a budget");

	snapshot.publish(region, 256U * mib, 4, per_executor);
	require(snapshot.serves(256U * mib, 4),
		"the published budget is not served");
	require(!snapshot.serves(256U * mib, 3) && !snapshot.serves(256U * mib, 5) &&
			!snapshot.serves(160U * mib, 4) &&
			!snapshot.serves(256U * mib, 4, 32U * mib),
		"another vCPU count, budget or private cap was served");
	require(!snapshot.serves(0, 4) && !snapshot.serves(256U * mib, 0),
		"an invalid budget was served");

	/* A second publication is ignored: the value never changes. */
	snapshot.publish(region * 2, 160U * mib, 2, per_executor);
	require(snapshot.serves(256U * mib, 4) && !snapshot.serves(160U * mib, 2),
		"a later publication changed the snapshot");

	/* A region smaller than the budget needs serves nothing. */
	arm64::JitPreparedSnapshot small;
	small.publish(region - granule, 256U * mib, 4, per_executor);
	require(!small.serves(256U * mib, 4), "a smaller region served a budget");
}

int main()
{
	try {
		an_executors_arenas_are_whole_granules();
		the_region_is_exactly_what_the_executors_allocate();
		a_private_cap_sizes_the_region_the_same_way();
		the_region_fits_the_gadget_budget_of_every_device_setting();
		the_ceiling_preserves_the_arm64_device_geometries();
		application_planning_budgets_stay_below_the_ceiling();
		a_budget_is_publishable_until_another_is_published();
		the_query_is_no_without_a_region_and_changes_nothing();
		a_region_serves_the_budgets_it_holds_that_may_be_published();
		a_snapshot_serves_nothing_until_both_are_in_place_and_never_changes();
		std::puts("JIT memory preparation tests passed");
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		return std::fprintf(stderr, "JIT memory preparation test failed: %s\n",
			error.what()), EXIT_FAILURE;
	}
}

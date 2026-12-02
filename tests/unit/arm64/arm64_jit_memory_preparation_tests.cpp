// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_memory_preparation.hpp"
#include "runtime/guest_memory_budget.hpp"
#include "require.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>

/* The executable memory an iOS device's debugger prepares is sized from the
 * JIT's cache geometry, inside the budget the gadget cache would have had, so
 * the memory a guest side holds does not change with the engine. This host
 * has no debugger route: the preparation says so and publishes nothing. */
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
		the_region_fits_the_gadget_budget_of_every_device_setting();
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

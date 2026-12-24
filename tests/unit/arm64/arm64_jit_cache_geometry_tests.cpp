// SPDX-License-Identifier: GPL-2.0-or-later
#include "arm64_jit_budget_fixture.hpp"
#include "cpu/arm64/jit/jit_cache.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_arena.hpp"
#include "cpu/arm64/jit/jit_linking.hpp"
#include "cpu/arm64/jit/v2/v2_fixups.hpp"
#include "cpu/arm64/jit/v2/v2_indirect.hpp"
#include "cpu/arm64/jit/v2/v2_links.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"
#include "cpu/arm64/jit/v2/v2_runtime.hpp"
#include "require.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace {

namespace arm64 = ::uml::cpu::arm64;

constexpr std::size_t mib = std::size_t{1024} * 1024U;
constexpr std::size_t gib = mib * 1024U;

using uml::testing::require;
using uml::testing::jit_budget_for_aot_fixture;

void geometry_respects_every_supported_executor_count()
{
	const auto per_executor_minimum =
		arm64::minimum_jit_cache_budget_per_executor();
	const auto minimum = arm64::minimum_jit_cache_budget(1);
	/* The minimum funds every executor's minimum and nothing else. */
	require(per_executor_minimum != 0 && minimum == per_executor_minimum,
		"the minimum budget is not the executors' minimum");
	require(!arm64::derive_jit_cache_geometry(minimum - 1U, 1).valid(),
		"a budget below the true one-executor minimum was accepted");
	const auto exact = arm64::derive_jit_cache_geometry(minimum, 1);
	require(exact.valid() && exact.total_bytes() <= minimum,
		"the exact one-executor minimum did not fit");

	const auto minimum_for_64 = arm64::minimum_jit_cache_budget(
		arm64::maximum_jit_cache_executors);
	const auto exact_64 = arm64::derive_jit_cache_geometry(
		minimum_for_64, arm64::maximum_jit_cache_executors);
	require(exact_64.valid() &&
		minimum_for_64 ==
			per_executor_minimum * arm64::maximum_jit_cache_executors &&
		exact_64.total_bytes() * arm64::maximum_jit_cache_executors <=
			minimum_for_64,
		"the exact 64-executor minimum did not fit each executor");
	require(!arm64::derive_jit_cache_geometry(minimum_for_64 - 1U,
			arm64::maximum_jit_cache_executors).valid(),
		"a budget below the true 64-executor minimum was accepted");
	require(!arm64::derive_jit_cache_geometry(minimum_for_64, 0).valid(),
		"zero executors were accepted");
	require(!arm64::derive_jit_cache_geometry(
		minimum_for_64, arm64::maximum_jit_cache_executors + 1U).valid(),
		"an executor count above CONFIG_NR_CPUS was accepted");

	/* The default 256 MiB guest yields a 128 MiB whole-process JIT budget.
	 * It must remain usable even when all 64 configured CPUs are effective.
	 */
	const auto default_64 = arm64::derive_jit_cache_geometry(
		128U * mib, arm64::maximum_jit_cache_executors);
	require(default_64.valid() &&
		default_64.total_bytes() * arm64::maximum_jit_cache_executors <=
			128U * mib,
		"default guest memory cannot fund 64 JIT executors");

	const auto extreme = arm64::derive_jit_cache_geometry(
		std::numeric_limits<std::size_t>::max(),
		arm64::maximum_jit_cache_executors);
	require(extreme.valid() &&
		extreme.total_bytes() <=
			std::numeric_limits<std::size_t>::max() /
			arm64::maximum_jit_cache_executors,
		"extreme budget overflowed its per-executor share");
}

void representative_geometry_remains_stable_and_bounded()
{
	constexpr std::array guest_sizes{4U * gib, 8U * gib, 16U * gib};
	for (const auto executors : std::array{4U, 10U}) {
		std::optional<arm64::JitCacheGeometry> expected_geometry;
		for (const auto guest_bytes : guest_sizes) {
			const auto total = guest_bytes / 2U;
			const auto geometry =
				arm64::derive_jit_cache_geometry(total, executors);
			require(geometry.valid(), "representative geometry was rejected");
			require(geometry.total_bytes() <=
					arm64::default_jit_cache_budget_per_executor,
				"executor geometry exceeded its fixed cap");
			if (total >= executors *
					arm64::default_jit_cache_budget_per_executor) {
				if (expected_geometry)
					require(geometry == *expected_geometry,
						"fully funded geometry grew with guest memory");
				else
					expected_geometry = geometry;
			}
			require(geometry.total_bytes() * executors <= total,
				"representative geometry exceeded its executor budget");
		}
	}

	std::optional<arm64::JitCacheGeometry> preceding_geometry;
	for (const auto cap :
	     std::array{16U * mib, 32U * mib, 48U * mib, 64U * mib,
		128U * mib, 256U * mib}) {
		const auto geometry = arm64::derive_jit_cache_geometry(
			4U * gib, 10, cap);
		require(geometry.valid() && geometry.total_bytes() <= cap,
			"tuning cap was not respected");
		if (preceding_geometry) {
			require(geometry.cache_sets >= preceding_geometry->cache_sets &&
				geometry.arena_bytes >= preceding_geometry->arena_bytes,
				"larger cap reduced geometry");
		}
		preceding_geometry = geometry;
	}
	require(!arm64::derive_jit_cache_geometry(
		4U * gib, 10,
		arm64::maximum_jit_cache_budget_per_executor + 1U).valid(),
		"a cap above the production ceiling was accepted");
}

/* The split of a whole-process budget at every executor count: each executor
 * takes min(cap, budget / executors), and a budget beyond the caps is not
 * allocated. Nothing in it names a platform.
 */
void saved_words_are_charged_by_set_and_the_arena_takes_the_rest()
{
	/* The device budget: 256 MiB over four vCPUs. */
	const auto geometry = arm64::derive_jit_cache_geometry(256U * mib, 4);
	require(geometry.valid() && geometry.total_bytes() <= 64U * mib,
		"device geometry was rejected");
	require(geometry.saved_guest_word_bytes() ==
			geometry.cache_sets * arm64::saved_guest_word_bytes_per_set,
		"saved words were not charged for every set");
	/* The sets stay what a fixed record of 1 KiB a way gave (8192 at 64 MiB)
	 * and the arena has the bytes those records no longer take. */
	require(geometry.cache_sets == 8192,
		"device geometry changed its set count");
	/* In a build with ahead-of-time code the process's budget gives what the
	 * AOT tables take first (the charge, zero without them); the arena takes
	 * at least 42/64 of the rest, which is more than 42 MiB at 64 MiB. */
	const auto budget_after_the_charge =
		(256U * mib - arm64::jit_cache_aot_charge(256U * mib, 4)) / 4U;
	require(geometry.arena_bytes * 64U > budget_after_the_charge * 42U,
		"the arena did not take what the saved words left");
	/* Every set the geometry adds is charged for its cache set and its saved
	 * words. */
	auto doubled = geometry;
	doubled.cache_sets *= 2;
	require(doubled.total_bytes() - geometry.total_bytes() >=
			geometry.cache_sets *
				(sizeof(arm64::CacheSet) +
				 arm64::saved_guest_word_bytes_per_set),
		"a set was not charged for its saved words");
	/* Every set count the budgets reach keeps its saved words charged. */
	for (const auto executors : std::array{1U, 2U, 3U, 4U, 8U}) {
		const auto spread =
			arm64::derive_jit_cache_geometry(256U * mib, executors);
		require(spread.valid() &&
				spread.saved_guest_word_bytes() ==
					spread.cache_sets *
						arm64::saved_guest_word_bytes_per_set &&
				spread.total_bytes() <= 256U * mib / executors,
			"saved words were not charged at an executor count");
	}
}

/* An executor allocates its indirect-target table, which A64 and AArch32 code
 * share, when it first runs (4,096 records of 16 bytes), apart from the
 * cache's tables, so the budget carries it per executor. The smallest budget one executor
 * accepts is what the README quotes; it moves by the table's bytes if the
 * charge is dropped, and the README moves with it. */
void the_indirect_target_table_is_charged()
{
	require(arm64::jit_indirect_target_bytes == 4096U * 16U,
		"the indirect-target table changed size");
	require(arm64::minimum_jit_cache_budget_per_executor() == 825944U,
		"the smallest one-executor budget is not the README's");
}

void the_budget_splits_by_executor_count_alone()
{
	constexpr auto cap = arm64::default_jit_cache_budget_per_executor;

	/* Below the cap every byte of the budget is the executors': what
	 * rounding leaves of it is less than a mapping granule each, at any
	 * executor count. This is the budget of an iOS device (the gadget cache's
	 * cap, 160 to 304 MiB, at 1 to 8 vCPUs) and of a small Mac guest. */
	constexpr std::array device{160U, 192U, 224U, 256U, 272U, 272U, 304U, 304U};
	for (unsigned executors = 1; executors <= device.size(); ++executors) {
		const auto total = device[executors - 1U] * mib;
		const auto geometry = arm64::derive_jit_cache_geometry(total, executors);
		/* What a build with the component keeps for its tables is out of
		 * what the executors share. */
		const auto charge = arm64::jit_cache_aot_charge(total, executors);
		require(geometry.valid() &&
			geometry.total_bytes() <= (total - charge) / executors,
			"a device budget had no geometry");
		require(total - charge - geometry.total_bytes() * executors <
				executors * 64U * 1024U,
			"the executors left budget unspent");
	}
	/* An executor's share is all it sees: the same geometry as a budget with
	 * only that executor's share. */
	for (const auto executors : {2U, 4U, 8U}) {
		const auto total = 256U * mib;
		/* Where the component's tables are charged the executors share what
		 * is left; the one executor's budget is its share and its own
		 * tables. */
		const auto charge = arm64::jit_cache_aot_charge(total, executors);
		const auto share = (total - charge) / executors;
		const auto own = arm64::jit_cache_aot_charge(2U * gib, 1);
		const auto process = 2U * own -
			arm64::jit_cache_aot_charge(2U * gib, 2);
		require(arm64::derive_jit_cache_geometry(total, executors) ==
				arm64::derive_jit_cache_geometry(
					share + (charge != 0 ? own : 0U), 1) &&
			(charge == 0 || own > process),
			"an executor's geometry depended on the others");
	}

	/* Above the budget that funds every executor to its cap (and, in a build
	 * with the component, the tables it takes first), geometry does not
	 * move. */
	for (const auto executors : {2U, 3U, 4U, 8U, 64U}) {
		const auto charge = arm64::jit_cache_aot_charge(
			executors * cap + 2U * gib, executors);
		const auto full = executors * cap + charge;
		const auto geometry = arm64::derive_jit_cache_geometry(full, executors);
		require(geometry.valid() &&
			geometry.total_bytes() * executors <= full &&
			geometry == arm64::derive_jit_cache_geometry(
				full + 768U * mib, executors) &&
			geometry == arm64::derive_jit_cache_geometry(
				full + 64U * 768U * mib, executors),
			"the geometry moved above its cap");
	}

	/* The Mac's default: half of a 4 GiB guest at four and eight vCPUs, and
	 * of an 8 GiB guest at eight. */
	const auto capped = arm64::derive_jit_cache_geometry(
		cap + arm64::jit_cache_aot_charge(cap + 2U * gib, 1), 1);
	require(arm64::derive_jit_cache_geometry(2U * gib, 4) == capped &&
		arm64::derive_jit_cache_geometry(4U * gib, 8) == capped,
		"the Mac default did not give each executor its capped geometry");
	/* Half of a 4 GiB guest at eight vCPUs is exactly eight caps, so the
	 * tables the component takes first leave each executor a little under its
	 * cap: the same lookup sets and an arena about one percent smaller. */
	const auto eight = arm64::derive_jit_cache_geometry(2U * gib, 8);
	require(eight.valid() && eight.cache_sets == capped.cache_sets &&
		eight.total_bytes() <= capped.total_bytes() &&
		eight.total_bytes() >= capped.total_bytes() / 100U * 98U,
		"eight caps' worth of budget lost more than the tables' share");
}

/* The tables of ahead-of-time code (cpu/arm64/aot) come out of the budget
 * before the executors' caches are derived, for every executor and once for
 * the process, in a build that has the component; a budget that cannot fund
 * both is the JIT's alone, so that the JIT still starts, and the one decision
 * is what device preparation, the launch and the geometry all ask. */
void the_aot_tables_are_charged_only_where_the_budget_funds_them()
{
	constexpr auto cap = arm64::default_jit_cache_budget_per_executor;
	/* One executor's tables and the process's, from two charges at a budget
	 * that funds them. Zero in a build without the component. */
	const auto one = arm64::jit_cache_aot_charge(4U * gib, 1);
	const auto two = arm64::jit_cache_aot_charge(4U * gib, 2);
	const bool component = one != 0;
	require(component == (two != 0), "the charge came and went with the count");
	const auto per = two - one;
	const auto process = one - per;
	require(!component || (per > 1U * mib && per < 16U * mib &&
		process == mib),
		"the charge is not the tables of an executor and the verdicts");
	for (const auto executors : {1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 16U, 32U, 64U}) {
		/* A formula of the pair, the same at every budget that funds it. */
		for (const auto total : {1U * gib, 2U * gib, 8U * gib}) {
			const auto charge = arm64::jit_cache_aot_charge(total, executors);
			require(charge == (component ? per * executors + process : 0U),
				"the charge was not per executor plus the process's");
			const auto geometry =
				arm64::derive_jit_cache_geometry(total, executors);
			require(geometry.valid() &&
				geometry.total_bytes() * executors + charge <= total,
				"the executors and the tables did not fit the budget");
			require(arm64::jit_cache_funds_aot(total, executors) == component,
				"funding and the charge disagree");
		}
	}
	if (!component) {
		require(arm64::jit_cache_aot_charge(128U * mib, 64) == 0 &&
			!arm64::jit_cache_funds_aot(128U * mib, 64),
			"a build without the component was charged for it");
		return;
	}

	/* Where the charge is paid the executors share the rest, and a cap that
	 * the rest still funds leaves the geometry what it was. */
	for (const auto executors : {2U, 4U, 8U}) {
		const auto geometry = arm64::derive_jit_cache_geometry(
			executors * cap + 4U * gib, executors);
		require(geometry == arm64::derive_jit_cache_geometry(
			executors * cap + 8U * gib, executors),
			"the geometry moved above its cap");
	}
	/* The default 256 MiB guest at four vCPUs pays the tables out of the
	 * 128 MiB budget. */
	const auto four = arm64::derive_jit_cache_geometry(128U * mib, 4);
	require(arm64::jit_cache_funds_aot(128U * mib, 4) &&
		four.total_bytes() * 4U + 4U * per + process <= 128U * mib &&
		four.total_bytes() * 4U + 4U * per + process > 128U * mib - 4U * 64U * 1024U,
		"four executors did not pay for their tables out of the default budget");

	/* N1: the 256 MiB guest with 64 vCPUs has a 128 MiB budget; the tables of
	 * 64 executors would leave the JIT less than it can run on, so the budget
	 * is the JIT's alone and the component is not selected for the run. */
	const auto many = arm64::derive_jit_cache_geometry(
		128U * mib, arm64::maximum_jit_cache_executors);
	require(!arm64::jit_cache_funds_aot(
			128U * mib, arm64::maximum_jit_cache_executors) &&
		arm64::jit_cache_aot_charge(
			128U * mib, arm64::maximum_jit_cache_executors) == 0 &&
		many.valid() &&
		many.total_bytes() * arm64::maximum_jit_cache_executors <=
			128U * mib &&
		arm64::jit_cache_budget_publishable(128U * mib,
			arm64::maximum_jit_cache_executors),
		"the 64-vCPU default guest did not keep a JIT-only budget");
	/* The edge: the least budget that funds both is funded, the one byte
	 * below it is not and keeps the JIT-only geometry (itself whole), and the
	 * charge never leaves the JIT less than its own minimum. */
	for (const auto executors : {1U, 2U, 8U, 32U, 64U}) {
		const auto minimum = arm64::minimum_jit_cache_budget(executors);
		std::size_t low = minimum, high = 4U * gib;
		require(arm64::jit_cache_funds_aot(high, executors));
		while (low < high) {
			const auto middle = low + (high - low) / 2U;
			if (arm64::jit_cache_funds_aot(middle, executors))
				high = middle;
			else
				low = middle + 1U;
		}
		const auto edge = high;
		const auto charge = arm64::jit_cache_aot_charge(edge, executors);
		require(charge == per * executors + process &&
			edge - charge >= minimum &&
			arm64::derive_jit_cache_geometry(edge, executors).valid(),
			"the least funded budget left the JIT below its minimum");
		require(!arm64::jit_cache_funds_aot(edge - 1U, executors) &&
			arm64::derive_jit_cache_geometry(edge - 1U, executors).valid() ==
				(edge - 1U >= minimum),
			"a budget one byte below the edge was charged or lost its JIT geometry");
	}
}

void publication_is_an_atomic_first_valid_pair()
{
	const auto minimum = arm64::minimum_jit_cache_budget(1);
	require(!arm64::set_jit_cache_budget(0, 1),
		"zero-byte publication succeeded");
	require(!arm64::set_jit_cache_budget(minimum - 1U, 1),
		"below-minimum publication succeeded");
	require(!arm64::set_jit_cache_budget(minimum, 0),
		"zero-executor publication succeeded");

	struct Configuration final {
		std::size_t total;
		unsigned executors;
	};
	constexpr Configuration first{512U * mib, 1};
	constexpr Configuration second{512U * mib, 64};
	std::atomic<unsigned> ready{};
	std::atomic<bool> start{};
	bool first_accepted = false;
	bool second_accepted = false;
	const auto publish = [&](Configuration configuration, bool &accepted) {
		ready.fetch_add(1, std::memory_order_release);
		while (!start.load(std::memory_order_acquire))
			std::this_thread::yield();
		accepted = arm64::set_jit_cache_budget(
			configuration.total, configuration.executors);
	};
	std::thread first_thread{publish, first, std::ref(first_accepted)};
	std::thread second_thread{publish, second, std::ref(second_accepted)};
	while (ready.load(std::memory_order_acquire) != 2U)
		std::this_thread::yield();
	start.store(true, std::memory_order_release);
	first_thread.join();
	second_thread.join();
	require(first_accepted != second_accepted,
		"concurrent incompatible pairs did not choose exactly one winner");

	const auto winner = first_accepted ? first : second;
	const auto loser = first_accepted ? second : first;
	const auto expected = arm64::derive_jit_cache_geometry(
		winner.total, winner.executors);
	require(arm64::jit_cache_geometry() == expected,
		"published geometry combined fields from different pairs");
	require(arm64::set_jit_cache_budget(winner.total, winner.executors),
		"an identical sequential publication was rejected");
	require(!arm64::set_jit_cache_budget(loser.total, loser.executors),
		"an incompatible sequential publication was silently accepted");
	require(!arm64::set_jit_cache_budget(
		winner.total, winner.executors, 32U * mib),
		"an incompatible private cap was silently accepted");
	require(arm64::jit_cache_geometry() == expected,
		"a rejected pair changed the published geometry");

	/* The winning pair is also the process-wide live-executor ceiling. Hold
	 * every contender until all threads have attempted admission so released
	 * slots cannot be recycled within this observation.
	 */
	const auto contenders = winner.executors + 8U;
	std::atomic<unsigned> lease_ready{};
	std::atomic<unsigned> lease_admitted{};
	std::atomic<bool> release_leases{};
	std::vector<std::thread> lease_threads;
	lease_threads.reserve(contenders);
	for (unsigned index = 0; index < contenders; ++index) {
		lease_threads.emplace_back([&] {
			arm64::JitCacheExecutorLease lease;
			lease_admitted.fetch_add(
				lease.admitted(), std::memory_order_relaxed);
			lease_ready.fetch_add(1, std::memory_order_release);
			while (!release_leases.load(std::memory_order_acquire))
				std::this_thread::yield();
		});
	}
	while (lease_ready.load(std::memory_order_acquire) != contenders)
		std::this_thread::yield();
	require(lease_admitted.load(std::memory_order_relaxed) ==
			winner.executors,
		"concurrent executors exceeded the published count");
	release_leases.store(true, std::memory_order_release);
	for (auto &thread : lease_threads)
		thread.join();
	arm64::JitCacheExecutorLease recycled;
	require(recycled.admitted(),
		"a released executor slot could not be reused");
}

void one_jit_run_session_is_admitted_at_a_time()
{
	constexpr unsigned contenders = 12;
	std::atomic<unsigned> ready{};
	std::atomic<unsigned> admitted{};
	std::atomic<bool> release{};
	std::array<std::thread, contenders> threads;
	for (auto &thread : threads) {
		thread = std::thread{[&] {
			arm64::JitCacheRunSession session;
			admitted.fetch_add(session.admitted(),
				std::memory_order_relaxed);
			ready.fetch_add(1, std::memory_order_release);
			while (!release.load(std::memory_order_acquire))
				std::this_thread::yield();
		}};
	}
	while (ready.load(std::memory_order_acquire) != contenders)
		std::this_thread::yield();
	require(admitted.load(std::memory_order_relaxed) == 1,
		"multiple concurrent JIT run sessions were admitted");
	release.store(true, std::memory_order_release);
	for (auto &thread : threads)
		thread.join();
	arm64::JitCacheRunSession retry;
	require(retry.admitted(), "a completed JIT session was not reusable");
}

void a_standalone_executor_lease_is_excluded_by_a_managed_session()
{
	{
		arm64::JitCacheRunSession session;
		require(session.admitted(), "the lifecycle test session was rejected");
		arm64::JitCacheExecutorLease standalone;
		require(!standalone.admitted(),
			"a standalone lease entered an active managed session");
	}
	{
		arm64::JitCacheExecutorLease standalone;
		require(standalone.admitted(),
			"standalone admission did not recover after managed teardown");
	}
	arm64::JitCacheRunSession recovered;
	require(recovered.admitted(),
		"managed admission did not recover after standalone teardown");
}

void fixed_link_tables_are_stable_bounded_and_reusable()
{
	arm64::JitBlockLink empty{.guest_pc = 1};
	arm64::JitBlockLinkTable direct{3};
	arm64::JitIndirectLinkTable indirect{3, &empty};
	require(direct.capacity() == 3 && indirect.capacity() == 3,
		"fixed link-table capacity changed");
	require(arm64::JitBlockLinkTable::allocation_bytes(3) >
			3 * sizeof(arm64::JitBlockLink),
		"direct-link records and index were not charged");
	require(arm64::JitIndirectLinkTable::allocation_bytes(3) >
			3 * sizeof(arm64::JitIndirectLink),
		"indirect-link index/allocation bytes were not charged");
	auto *first = direct.find_or_create(0x1000);
	require(first != nullptr && direct.find(0x1000) == first &&
		direct.find_or_create(0x1000) == first,
		"direct-link address was not stable");
	require(direct.find_or_create(0x2000) != nullptr &&
		direct.find_or_create(0x3000) != nullptr &&
		direct.find_or_create(0x4000) == nullptr && direct.size() == 3,
		"direct-link table did not stop at fixed capacity");
	auto *site = indirect.find_or_create(0x5000);
	require(site != nullptr && indirect.find(0x5000) == site &&
		indirect.find_or_create(0x5000) == site,
		"indirect-link address was not stable");
	require(indirect.find_or_create(0x6000) != nullptr &&
		indirect.find_or_create(0x7000) != nullptr &&
		indirect.find_or_create(0x8000) == nullptr && indirect.size() == 3,
		"indirect-link table did not stop at fixed capacity");
	direct.clear();
	indirect.clear();
	require(direct.size() == 0 && indirect.size() == 0 &&
		direct.find_or_create(0x9000) != nullptr &&
		indirect.find_or_create(0xa000) != nullptr,
		"fixed link tables could not reuse storage after clear");
}

void direct_link_records_are_writable_outside_the_code_arena()
{
	constexpr std::uint64_t pc = 0x1000;
	constexpr std::uint64_t target = 0x2000;
	constexpr std::array<std::uint32_t, 2> words{};
	constexpr std::array relocations{
		arm64::JitRelocation{
			.word = 0,
			.key = target,
			.kind = arm64::JitRelocationKind::direct_link,
		},
	};
	arm64::JitBlockLinkTable links{4};
	arm64::JitBlockLink empty{.guest_pc = 1};
	arm64::jit::detail::ExecutableArena arena{16U * 1024U};
	require(arena.valid(), "the JIT arena could not be allocated");
	const auto stored =
		arena.store_block(pc, words, relocations, {}, links, empty);
	auto *direct_link = links.find(target);
	require(static_cast<bool>(stored) && stored.target_link != nullptr &&
		direct_link != nullptr,
		"code publication did not resolve its private link records");
	const auto code_address = reinterpret_cast<std::uintptr_t>(stored.code);
	const auto link_address = reinterpret_cast<std::uintptr_t>(stored.target_link);
	require(link_address < code_address ||
		link_address >= code_address + 16U * 1024U,
		"mutable link state still occupies executable storage");
	stored.target_link->allowed_selectors = 3;
	require(stored.target_link->allowed_selectors == 3,
		"link state could not be updated after executable publication");
	std::uint64_t patched{};
	std::memcpy(&patched, stored.code, sizeof(patched));
	require(patched == reinterpret_cast<std::uintptr_t>(direct_link),
		"the direct-link literal does not point to its private record");
	arm64::JitBlockLinkActivation activation{
		.instruction_count = 3,
		.internal_entry = 0x1234,
		.allowed_selectors = 1,
		.epoch = 9,
	};
	arena.activate_link(*direct_link, activation);
	require(direct_link->instruction_count == 3 &&
		direct_link->internal_entry == 0x1234 &&
		direct_link->allowed_selectors == 1 &&
		direct_link->activation_epoch == 9,
		"the reverse index did not activate the adjacent target anchor");
	const auto repeated =
		arena.store_block(0x3000, words, relocations, {}, links, empty);
	require(static_cast<bool>(repeated),
		"the repeated-target code block was not stored");
	std::uint64_t repeated_patch{};
	std::memcpy(&repeated_patch, repeated.code, sizeof(repeated_patch));
	require(repeated_patch == reinterpret_cast<std::uintptr_t>(direct_link) &&
		links.find(target) == direct_link && links.size() == 3,
		"a repeated target allocated duplicate mutable activation state");
}

/* A table that holds records but has no room for a block's fails the store,
 * and a caller that allows unlinked blocks has it stored with the records
 * that fit, the block's own first: an exit that has no record points at the
 * empty one, which no chain can enter. */
void a_full_table_fails_the_store_unless_unlinked_blocks_are_allowed()
{
	constexpr std::uint64_t held = 0x9000;
	constexpr std::array<std::uint32_t, 4> words{};
	const auto relocations = [](std::uint64_t first, std::uint64_t second) {
		return std::array{
			arm64::JitRelocation{
				.word = 0,
				.key = first,
				.kind = arm64::JitRelocationKind::direct_link,
			},
			arm64::JitRelocation{
				.word = 2,
				.key = second,
				.kind = arm64::JitRelocationKind::direct_link,
			},
		};
	};
	const auto literal = [](const arm64::jit::detail::ExecutableArena::StoredBlock
					&stored, std::size_t index) {
		std::uint64_t value{};
		std::memcpy(&value,
			    static_cast<const std::byte *>(stored.code) + 8U * index,
			    sizeof(value));
		return value;
	};
	arm64::JitBlockLinkTable links{3};
	arm64::JitBlockLink empty{.guest_pc = 1};
	arm64::jit::detail::ExecutableArena arena{16U * 1024U};
	require(arena.valid(), "the JIT arena could not be allocated");
	auto *record = links.find_or_create(held);
	require(record != nullptr);
	/* A block of two exits needs three records, and two are free: refused. */
	const auto exits = relocations(0x2000, 0x3000);
	const auto refused = arena.store_block(0x1000, words, exits, {}, links, empty);
	require(!refused && refused.links_exhausted && links.size() == 1,
		"a table without room for a block's records stored it");
	/* Allowed, it is stored: its own record first, then the first target's;
	 * the second target has none and the exit leaves through the empty one. */
	const auto unlinked = arena.store_block(
		0x1000, words, exits, {}, links, empty, 0, true);
	require(static_cast<bool>(unlinked) && !unlinked.links_exhausted &&
			links.size() == 3,
		"an unlinked block was not stored");
	require(unlinked.target_link == links.find(0x1000) &&
			unlinked.target_link != nullptr,
		"the block's own record was not the first one made");
	require(literal(unlinked, 0) ==
			reinterpret_cast<std::uintptr_t>(links.find(0x2000)) &&
			links.find(0x2000) != nullptr,
		"an exit that had room did not take its record");
	require(literal(unlinked, 1) == reinterpret_cast<std::uintptr_t>(&empty) &&
			links.find(0x3000) == nullptr &&
			unlinked.direct_link_refusals == 1,
		"an exit without room did not leave through the empty record");
	/* The table is full: a block takes no record, keeps the ones that
	 * exist, and the rest leave through the empty record. */
	const auto exits_again = relocations(held, 0x4000);
	const auto bare = arena.store_block(
		0x5000, words, exits_again, {}, links, empty, 0, true);
	require(static_cast<bool>(bare) && bare.target_link == nullptr &&
			bare.direct_link_refusals == 1 && links.size() == 3,
		"a block that found the table full was not stored without a record");
	require(literal(bare, 0) == reinterpret_cast<std::uintptr_t>(record) &&
			literal(bare, 1) == reinterpret_cast<std::uintptr_t>(&empty),
		"an exit to a record that exists was not linked to it");
	/* Recycling the table is what makes room again. */
	links.clear();
	const auto again = arena.store_block(
		0x5000, words, exits_again, {}, links, empty, 0, true);
	require(static_cast<bool>(again) && again.target_link != nullptr &&
			again.direct_link_refusals == 0 && links.size() == 3,
		"a recycled table did not take the block's records");
}

/* An executor of the v2 backend has the legacy geometry of its budget less
 * what its own tables and runtime context cost (the table of the stubs'
 * records at its capacity), taken out of the code arena and the legacy link
 * records: the total never grows and falls short of the legacy total by no
 * more than the step of the arena (a granule), the lookup and tracked-store
 * storage stay, and the tables are charged. The legacy geometry carries none
 * of them.
 * The rows of the table are printed: budget, then the arena and records
 * before and after, the v2 tables, and the total bytes of each. */
void the_v2_geometry_keeps_the_total_and_leaves_the_legacy_geometry_alone()
{
	namespace v2 = ::uml::cpu::arm64::jit::v2;
	struct Budget final {
		std::size_t total;
		unsigned executors;
		std::size_t cap;
	};
	/* The legacy geometry of a budget is what it was: the v2 geometry is its
	 * own function of it, and the derivation changed nothing. */
	{
		const auto total = jit_budget_for_aot_fixture(2U * gib, 8);
		const auto pinned = arm64::derive_jit_cache_geometry(
			total, 8, 256U * mib);
		require(pinned.arena_bytes == 175744U * 1024U &&
				pinned.block_links == 449904U,
			"the legacy geometry of 2 GiB over 8 executors changed");
	}
	std::printf("v2 geometry per executor: budget (total/executors/cap) -> "
		    "arena before/after, legacy records before/after, v2 "
		    "units/edges/sites, total bytes before/after\n");
	for (const auto budget : {Budget{2U * gib, 8, 256U * mib},
				  Budget{4U * gib, 10, 256U * mib},
				  Budget{2U * gib, 4, 256U * mib},
				  Budget{1U * gib, 6, 256U * mib},
				  Budget{4U * gib, 10, 64U * mib},
				  Budget{512U * mib, 2, 256U * mib},
				  Budget{4U * gib, 10, 32U * mib}}) {
		const auto legacy = arm64::derive_jit_cache_geometry(
			budget.total, budget.executors, budget.cap);
		require(legacy.valid(), "the budget has no geometry");
		const auto v2_geometry = arm64::rebalance_jit_cache_geometry_for_v2(legacy);
		require(v2_geometry.valid(), "the v2 geometry is invalid");
		const auto tables = arm64::jit_v2_tables(v2_geometry.arena_bytes);
		const auto v2_total = arm64::jit_v2_total_bytes(v2_geometry);
		std::printf("  %zu MiB/%u/%zu MiB: arena %zu -> %zu KiB, records %zu "
			    "-> %zu, v2 %zu units %zu edges %zu sites, total %zu "
			    "-> %zu KiB\n",
			    budget.total / mib, budget.executors, budget.cap / mib,
			    legacy.arena_bytes / 1024U, v2_geometry.arena_bytes / 1024U,
			    legacy.block_links, v2_geometry.block_links,
			    tables.units, tables.edges,
			    v2::site_capacity(v2_geometry.arena_bytes),
			    legacy.total_bytes() / 1024U, v2_total / 1024U);
		require(v2_total <= legacy.total_bytes(),
			"the v2 geometry grew the executor's memory");
		/* The same total: the arena takes all that the tables leave, to
		 * the steps that the granule of a mapping makes it (one at the
		 * quarter of the records, one under the bytes that accounted). */
		require(legacy.total_bytes() - v2_total < 36U * 1024U,
			"the v2 geometry leaves budget unused");
		require(v2_geometry.executable_bytes() <= legacy.executable_bytes(),
			"the v2 geometry grew the executor's executable memory");
		require(v2_geometry.arena_bytes <= legacy.arena_bytes &&
				v2_geometry.arena_bytes >= legacy.arena_bytes / 2U,
			"the v2 arena is not within the legacy arena and half of it");
		require(v2_geometry.cache_sets == legacy.cache_sets,
			"the v2 geometry changed the lookup");
		/* The tracked-store arena is half the legacy's (the legacy
		 * compiler's variants for a held reservation), never below the
		 * minimum. */
		require(v2_geometry.tracked_store_arena_bytes ==
				std::max<std::size_t>(16U * 1024U,
					legacy.tracked_store_arena_bytes / 2U),
			"the v2 tracked store is not half the legacy one");
		require(tables.units >= v2::maximum_unit_instructions &&
				tables.edges >= tables.units,
			"the v2 tables are too small to hold a unit's links");
		/* The tables are charged: what an executor of the backend retains is
		 * what the geometry costs and at least their allocations. */
		require(v2_total - v2_geometry.total_bytes() >=
				v2::PatchTable::allocation_bytes(tables.units, tables.edges) +
					v2::IndirectTable::allocation_bytes() +
					v2::site_capacity(v2_geometry.arena_bytes) *
						sizeof(v2::MemSite) +
					v2::SiteTable::index_bytes(
						v2::site_capacity(v2_geometry.arena_bytes)) +
					v2::funded_context_bytes,
			"the v2 tables are not charged");
	}
}

/* At no budget does an executor of the v2 backend retain more than the legacy
 * geometry of the same budget: where the v2 tables cannot be funded the
 * rebalance gives no geometry (the executor runs the legacy backend, which
 * needs none). Scanned from the minimum budget up, for every executor count,
 * under the ordinary cap and a tight one. */
void the_v2_geometry_is_funded_at_every_budget_or_there_is_none()
{
	constexpr std::size_t kib = 1024U;
	std::size_t funded = 0;
	std::size_t fallbacks = 0;
	for (const unsigned executors : {1U, 2U, 4U, 6U, 8U, 10U}) {
		const auto minimum = arm64::minimum_jit_cache_budget(executors);
		for (std::size_t total = minimum;
		     total <= minimum + executors * 64U * mib;
		     total += executors * 16U * kib) {
			for (const std::size_t cap : {256U * mib, 32U * mib}) {
				const auto legacy =
					arm64::derive_jit_cache_geometry(total, executors, cap);
				if (!legacy.valid())
					continue;
				const auto v2_geometry =
					arm64::rebalance_jit_cache_geometry_for_v2(legacy);
				if (!v2_geometry.valid()) {
					++fallbacks;
					continue;
				}
				++funded;
				require(arm64::jit_v2_total_bytes(v2_geometry) <=
						legacy.total_bytes(),
					"a v2 geometry exceeds the legacy total of its budget");
			}
		}
	}
	/* Both outcomes occur in the range: it starts below where v2 is funded
	 * and ends well above it. */
	require(fallbacks != 0 && funded != 0,
		"the scan did not cross the budget where v2 becomes funded");
}

/* What the units reach through the frame is charged: the context (the builder
 * the compiles lower into, and the entries), and the table of the cold stubs'
 * records and its index at the capacity the arena allows it. The total of an
 * arena grows by the legacy parts', the tables', the records' and the index's
 * bytes, and by nothing else. */
void the_v2_total_charges_the_context_and_the_stub_records()
{
	namespace v2 = ::uml::cpu::arm64::jit::v2;
	const auto legacy = arm64::derive_jit_cache_geometry(4096U * mib, 10, 64U * mib);
	auto small = legacy;
	auto large = legacy;
	small.arena_bytes = 32U * mib;
	large.arena_bytes = 48U * mib;
	const auto tables_small = arm64::jit_v2_tables(small.arena_bytes);
	const auto tables_large = arm64::jit_v2_tables(large.arena_bytes);
	const auto records = (v2::site_capacity(large.arena_bytes) -
			      v2::site_capacity(small.arena_bytes)) *
			     sizeof(v2::MemSite);
	const auto index =
		v2::SiteTable::index_bytes(v2::site_capacity(large.arena_bytes)) -
		v2::SiteTable::index_bytes(v2::site_capacity(small.arena_bytes));
	require(records > mib, "the stubs' records are charged at a size worth a row");
	require(index > 0, "the records' index is charged at a size worth a row");
	const auto grown = (large.total_bytes() - small.total_bytes()) +
			   (v2::PatchTable::allocation_bytes(tables_large.units,
							     tables_large.edges) -
			    v2::PatchTable::allocation_bytes(tables_small.units,
							     tables_small.edges)) +
			   records + index;
	require(arm64::jit_v2_total_bytes(large) -
				arm64::jit_v2_total_bytes(small) == grown,
		"the v2 total does not grow with the arena by the records' and index's bytes");
	/* And the context is in it, whatever the arena. */
	require(arm64::jit_v2_total_bytes(small) - small.total_bytes() >=
			v2::funded_context_bytes +
				v2::site_capacity(small.arena_bytes) *
					sizeof(v2::MemSite) +
				v2::SiteTable::index_bytes(
					v2::site_capacity(small.arena_bytes)),
		"the context and the table of the stubs' records are not charged");
}

/* The edges of the budgets that fund v2, in bytes, for one executor under the
 * ordinary cap: the smallest, the window where the legacy geometry's cache
 * takes a step and leaves no arena for the tables, and the budget from which
 * every one is funded. */
void the_budgets_that_fund_v2_are_pinned_in_bytes()
{
	namespace v2 = ::uml::cpu::arm64::jit::v2;
	/* The budgets below include the executor's context as it was funded and
	 * the record of a stub; a change of either moves them, and they are
	 * pinned again then. The context has grown since, and the executor's
	 * compile arena pays for it, so no budget moved. */
	static_assert(v2::funded_context_bytes == 13'512U &&
			      sizeof(v2::MemSite) == 24U,
		      "the pinned budgets depend on these sizes");
	const auto funded = [](std::size_t total) {
		const auto legacy = arm64::derive_jit_cache_geometry(
			jit_budget_for_aot_fixture(total, 1), 1, 256U * mib);
		return legacy.valid() &&
		       arm64::rebalance_jit_cache_geometry_for_v2(legacy).valid();
	};
	constexpr std::size_t smallest = 985'432U;
	constexpr std::size_t window_begins = 3'643'992U;
	constexpr std::size_t funded_from = 3'803'480U;
	require(arm64::minimum_jit_cache_budget(1) == 825'944U,
		"the legacy minimum budget moved");
	require(!funded(smallest - 1U) && funded(smallest),
		"the smallest budget that funds v2 moved");
	require(funded(window_begins - 1U) && !funded(window_begins),
		"the window with no v2 geometry begins elsewhere");
	require(!funded(funded_from - 1U) && funded(funded_from),
		"the budget from which v2 is always funded moved");
	for (std::size_t total = funded_from; total < funded_from + 16U * mib;
	     total += 4096U)
		require(funded(total), "a budget above the window is not funded");
	/* At the smallest budget the arena is at its floor, and the total is
	 * within the legacy executor's. */
	const auto legacy = arm64::derive_jit_cache_geometry(smallest, 1, 256U * mib);
	const auto v2_geometry = arm64::rebalance_jit_cache_geometry_for_v2(legacy);
	require(legacy.total_bytes() == 985'432U && legacy.arena_bytes == 98'304U &&
			v2_geometry.arena_bytes == 16'384U &&
			arm64::jit_v2_total_bytes(v2_geometry) <= legacy.total_bytes(),
		"the geometry at the smallest funded budget moved");
}

/* A unit of the most words a builder holds, and the records of the most stubs
 * it holds, are placed in the least arena a v2 geometry has, beside its slab's
 * copy of the thunks: a unit no arena could hold would be refused on every
 * attempt, and would recycle the cache each time. */
void the_largest_unit_fits_the_least_v2_arena()
{
	namespace v2 = ::uml::cpu::arm64::jit::v2;
	const auto legacy = arm64::derive_jit_cache_geometry(985'432U, 1, 256U * mib);
	const auto v2_geometry = arm64::rebalance_jit_cache_geometry_for_v2(legacy);
	require(v2_geometry.valid() && v2_geometry.arena_bytes == 16'384U,
		"the least v2 arena moved");
	const auto thunk = (v2::thunk_words().size_bytes() + 15U) & ~std::size_t{15};
	require(thunk + v2::UnitBuilder::capacity_words * sizeof(std::uint32_t) <=
			v2_geometry.arena_bytes,
		"a unit of the most words does not fit the least arena");
	require(v2::site_capacity(v2_geometry.arena_bytes) >= v2::UnitBuilder::maximum_sites,
		"the least table does not hold one unit's records");
}

/* One tight ordinary cap, in bytes: ten executors of 4 GiB under 32 MiB each,
 * where the v2 total is the legacy total to within a mapping granule. */
void a_tight_cap_is_pinned_in_bytes()
{
	const auto legacy = arm64::derive_jit_cache_geometry(4096U * mib, 10, 32U * mib);
	const auto v2_geometry = arm64::rebalance_jit_cache_geometry_for_v2(legacy);
	const auto tables = arm64::jit_v2_tables(v2_geometry.arena_bytes);
	require(legacy.total_bytes() == 33'551'896U &&
			legacy.arena_bytes == 22'085'632U && legacy.block_links == 55'214U,
		"the legacy geometry of the tight cap moved");
	require(v2_geometry.arena_bytes == 14'188'544U &&
			v2_geometry.block_links == 17'735U && tables.units == 63'341U &&
			tables.edges == 126'682U &&
			arm64::jit_v2_total_bytes(v2_geometry) == 33'540'804U,
		"the v2 geometry of the tight cap moved");
}

/* The geometry of a phone's budget for one to eight executors, in bytes: the
 * legacy geometry and the legacy executable memory (the ceiling of each
 * executor's own) are the ones the legacy backend always had, and the v2
 * geometry gives the arena what its trims leave. The two halves of the v2
 * rebalance go together: the indirect-link records of a set are three records
 * of 72 bytes with their indexes, which pay the doubled saved words of the set
 * and more, and neither half alone fits the bytes the legacy geometry had. */
/* The context of the v2 backend has grown past the bytes the budgets were
 * derived with (v2::funded_context_bytes): what the units' builder holds for
 * a prefix re-lower and the records of a stage's pointers. The v2 executor's
 * compile arena is smaller by that much and the accounted bytes, the arena,
 * the tables and the region are what they were at every budget. */
void the_context_growth_is_paid_by_the_compile_arena()
{
	namespace v2 = ::uml::cpu::arm64::jit::v2;
	constexpr auto growth =
		sizeof(v2::RuntimeContext) - v2::funded_context_bytes;
	require(arm64::jit_v2_compile_arena_bytes() ==
			arm64::compile_arena_bytes - growth,
		"the v2 compile arena is not the legacy one less the growth");
	require(arm64::jit_v2_compile_arena_bytes() >=
			arm64::compile_arena_bytes / 2U,
		"the context growth takes more than half of the compile arena");
	constexpr std::size_t allowance = 64U;
	std::size_t checked = 0;
	for (unsigned executors = 1; executors <= 8; ++executors) {
		for (const std::size_t cap : {256U * mib, 32U * mib}) {
			const auto minimum = arm64::minimum_jit_cache_budget(executors);
			for (std::size_t total = minimum;
			     total <= minimum + executors * 48U * mib;
			     total += executors * 4093U * 16U) {
				const auto legacy = arm64::derive_jit_cache_geometry(
					total, executors, cap);
				if (!legacy.valid())
					continue;
				const auto v2_geometry =
					arm64::rebalance_jit_cache_geometry_for_v2(legacy);
				if (!v2_geometry.valid())
					continue;
				++checked;
				/* The context counts as it was funded, whole. */
				const auto tables =
					arm64::jit_v2_tables(v2_geometry.arena_bytes);
				require(arm64::jit_v2_total_bytes(v2_geometry) ==
						v2_geometry.total_bytes() +
							sizeof(v2::LinkState) +
							v2::PatchTable::allocation_bytes(
								tables.units, tables.edges) +
							v2::IndirectTable::allocation_bytes() +
							v2::funded_context_bytes +
							v2::site_capacity(v2_geometry.arena_bytes) *
								sizeof(v2::MemSite) +
							v2::SiteTable::index_bytes(
								v2::site_capacity(v2_geometry.arena_bytes)) +
							10U * allowance,
					"a v2 executor is accounted for more than its funded bytes");
			}
		}
	}
	require(checked > 100, "the scan checked too few budgets");
}

void the_phone_geometry_is_pinned_per_executor_count()
{
	struct Row final {
		unsigned executors;
		std::size_t total_mib;
		std::size_t legacy_total;
		std::size_t legacy_executable;
		std::size_t v2_arena;
		/* What the v2 executor is accounted at: unchanged by the growth
		 * of its context, which its compile arena pays. */
		std::size_t v2_total;
	};
	/* One whole budget of 272 MiB. */
	const std::array<Row, 8> whole{{
		{1u, 272u, 268'424'344U, 202'964'992U, 116'792'927U, 268'423'072U},
		{2u, 272u, 140'312'536U, 106'479'616U, 61'201'663U, 140'306'488U},
		{3u, 272u, 92'951'832U, 65'126'400U, 37'847'040U, 92'921'488U},
		{4u, 272u, 69'269'656U, 52'133'888U, 29'917'184U, 69'253'620U},
		{5u, 272u, 55'047'000U, 39'714'816U, 22'969'983U, 55'046'964U},
		{6u, 272u, 45'588'888U, 31'457'280U, 18'251'776U, 45'588'544U},
		{7u, 272u, 38'816'408U, 29'392'896U, 16'810'751U, 38'816'404U},
		{8u, 272u, 33'739'288U, 24'952'832U, 14'270'464U, 33'714'928U},
	}};
	/* The budget each executor count has on the phone. */
	const std::array<Row, 8> per_count{{
		{1u, 160u, 164'945'624U, 114'425'856U, 65'728'383U, 164'939'716U},
		{2u, 192u, 98'355'160U, 69'844'992U, 40'549'823U, 98'353'460U},
		{3u, 224u, 76'174'616U, 58'163'200U, 33'374'208U, 76'169'664U},
		{4u, 256u, 65'067'480U, 48'463'872U, 27'820'032U, 65'037'012U},
		{5u, 272u, 55'047'000U, 39'714'816U, 22'969'983U, 55'046'964U},
		{6u, 272u, 45'588'888U, 31'457'280U, 18'251'776U, 45'588'544U},
		{7u, 304u, 43'618'840U, 29'736'960U, 17'268'736U, 43'614'484U},
		{8u, 304u, 37'941'464U, 28'622'848U, 16'368'383U, 37'932'288U},
	}};
	for (const auto *table : {&whole, &per_count}) {
		for (const auto &row : *table) {
			const auto total = jit_budget_for_aot_fixture(
				row.total_mib * mib, row.executors);
			const auto legacy = arm64::derive_jit_cache_geometry(
				total, row.executors);
			require(legacy.total_bytes() == row.legacy_total &&
					legacy.executable_bytes() == row.legacy_executable,
				"the legacy geometry of a phone budget moved");
			const auto v2_geometry = arm64::rebalance_jit_cache_geometry_for_v2(legacy);
			require(v2_geometry.valid() && v2_geometry.arena_bytes == row.v2_arena,
				"the v2 arena of a phone budget moved");
			/* The accounted bytes are what they were before the context
			 * grew: its compile arena pays for the growth. */
			require(arm64::jit_v2_total_bytes(v2_geometry) == row.v2_total,
				"the accounted bytes of a v2 executor moved");
			/* Net memory is zero or less, in the accounted bytes and in the
			 * executable memory. */
			require(arm64::jit_v2_total_bytes(v2_geometry) <= legacy.total_bytes(),
				"the v2 geometry grew the executor's memory");
			require(v2_geometry.executable_bytes() <= legacy.executable_bytes(),
				"the v2 geometry grew the executor's executable memory");
			/* Both halves, and only in the v2 geometry. */
			require(v2_geometry.saved_word_bytes_per_set ==
					2U * arm64::saved_guest_word_bytes_per_set &&
					legacy.saved_word_bytes_per_set ==
						arm64::saved_guest_word_bytes_per_set &&
					v2_geometry.indirect_links ==
						std::max<std::size_t>(1U, legacy.indirect_links / 4U),
				"the v2 geometry's saved words or indirect links moved");
			/* The tracked store is the legacy's half in the v2 geometry
			 * (the legacy compiler's variants of the units that run under
			 * a reservation), and the legacy geometry keeps all of it. */
			require(v2_geometry.tracked_store_arena_bytes ==
					std::max<std::size_t>(16U * 1024U,
						legacy.tracked_store_arena_bytes / 2U) &&
					legacy.tracked_store_arena_bytes >=
						2U * v2_geometry.tracked_store_arena_bytes - 1U,
				"the v2 geometry's tracked store is not half the legacy one");
			/* What the trim frees pays for the words, in the records. */
			const auto freed =
				arm64::JitIndirectLinkTable::allocation_bytes(legacy.indirect_links) -
				arm64::JitIndirectLinkTable::allocation_bytes(v2_geometry.indirect_links);
			const auto added =
				v2_geometry.saved_guest_word_bytes() - legacy.saved_guest_word_bytes();
			require(freed >= added, "the saved words cost more than the trim frees");
			/* Neither half alone fits: the words without the trim take the
			 * arena's bytes at the arena's size. */
			auto words_only = v2_geometry;
			words_only.indirect_links = legacy.indirect_links;
			require(arm64::jit_v2_total_bytes(words_only) > legacy.total_bytes(),
				"the saved words alone fit the legacy bytes");
		}
	}
}

/* The v2 geometry keeps a direct-link record for each 800 bytes of its arena
 * (a half of the legacy geometry's count at the same arena): the AArch32
 * executor's blocks fill the table, and a table that fills first recycles the
 * whole cache. The records are paid for by the arena, within what the
 * executor accounted when they were a quarter of the legacy count: at every
 * budget tier of the phone, for one to eight executors, with the
 * ahead-of-time tables charged and without, the accounted bytes are at most
 * the figure below and within a mapping granule of it, or one record short of
 * passing it. A split that took the legacy ceiling for its own spent the
 * slack of a granule the quarter left. */
void the_v2_link_table_accounts_no_more_than_the_quarter_did()
{
	constexpr std::array<std::size_t, 6> tiers{160U, 192U, 224U, 256U, 272U, 304U};
	/* [without the tables][tier][executors - 1]: jit_v2_total_bytes of the v2
	 * geometry when the records were a quarter of the legacy count. */
	constexpr std::size_t quarter[2][6][8] = {
		{
			{164939716U, 81562756U, 53789388U, 39897856U, 31560812U, 25997092U, 22035120U, 19058580U},
			{198490356U, 98353552U, 64989812U, 48284224U, 38280900U, 31598768U, 26831824U, 23248948U},
			{232041060U, 115130976U, 76174608U, 56679484U, 44972528U, 37189312U, 31634128U, 27451092U},
			{265610248U, 131919376U, 87350432U, 65051680U, 51704848U, 42782600U, 36415364U, 31653752U},
			{268423092U, 140306496U, 92936464U, 69269636U, 55046984U, 45588868U, 38816408U, 33723204U},
			{268423092U, 157066340U, 104135368U, 77633332U, 61764368U, 51178032U, 43618784U, 37932304U},
		},
		{
			{167759716U, 83884808U, 55908088U, 41924244U, 33551888U, 27958952U, 23960624U, 20952448U},
			{201318084U, 100658740U, 67078992U, 50311536U, 40253876U, 33551888U, 28736484U, 25161552U},
			{234872520U, 117439892U, 78280116U, 58705800U, 46968992U, 39144068U, 33551888U, 29339636U},
			{268423092U, 134215824U, 89470356U, 67078992U, 53670464U, 44724968U, 38319216U, 33551888U},
			{268423092U, 142597220U, 95070748U, 71295948U, 57035392U, 47520212U, 40732580U, 35651440U},
			{268423092U, 159357168U, 106255620U, 79687240U, 63752856U, 53112692U, 45530196U, 39829476U},
		},
	};
	/* Whether the build has the tables: the second half of the figures is
	 * the budget without them, which a build that has none derives too. */
	const bool component = arm64::jit_cache_funds_aot(4096U * mib, 1);
	std::size_t walked = 0;
	for (std::size_t without = 0; without < 2; ++without) {
		if (without == 0 && !component)
			continue;
		for (std::size_t tier = 0; tier < tiers.size(); ++tier) {
			for (unsigned executors = 1; executors <= 8; ++executors) {
				const auto total = tiers[tier] * mib;
				auto legacy = arm64::derive_jit_cache_geometry(total, executors);
				if (without == 1) {
					/* The geometry of the budget with the tables left
					 * out: the one a build without them derives. */
					const auto charge =
						arm64::jit_cache_aot_charge(4096U * mib, executors);
					require(arm64::jit_cache_aot_charge(total + charge,
							executors) == charge,
						"the charge changed with the budget");
					legacy = arm64::derive_jit_cache_geometry(
						total + charge, executors);
				}
				require(legacy.valid(), "a phone budget has no geometry");
				const auto v2_geometry =
					arm64::rebalance_jit_cache_geometry_for_v2(legacy);
				require(v2_geometry.valid(), "a phone budget has no v2 geometry");
				const auto before = quarter[without][tier][executors - 1U];
				const auto now = arm64::jit_v2_total_bytes(v2_geometry);
				require(now <= before,
					"the v2 link table grew the executor's accounted bytes");
				/* The record index doubles at a power of two,
				 * and a budget that ends just under one has no
				 * arena for one record more. */
				auto one_record_more = v2_geometry;
				++one_record_more.block_links;
				one_record_more.arena_bytes =
					one_record_more.block_links * 800U;
				require(before - now < 16U * 1024U ||
						arm64::jit_v2_total_bytes(
							one_record_more) > before,
					"the v2 link table leaves more than a mapping unused");
				require(v2_geometry.executable_bytes() <= legacy.executable_bytes(),
					"the v2 link table grew the executable memory");
				require(v2_geometry.block_links ==
						std::max<std::size_t>(16U * 1024U / 400U,
							v2_geometry.arena_bytes / 800U),
					"the v2 link table does not hold a record for 800 bytes");
				++walked;
			}
		}
	}
	require(walked == (component ? 96U : 48U), "a combination was not walked");
}

void shipping_pairs_keep_the_previous_cache_capacity()
{
	constexpr std::array budgets{160U, 192U, 224U, 256U, 272U, 272U, 304U, 304U};
	constexpr std::array sets{32768U, 16384U, 8192U, 8192U, 8192U, 8192U, 8192U, 4096U};
	bool matches = true;
	for (unsigned executors = 1; executors <= budgets.size(); ++executors) {
		const auto budget = budgets[executors - 1U] * mib;
		const auto charge = arm64::jit_cache_aot_charge(budget, executors);
		const auto aot_budget = jit_budget_for_aot_fixture(budget, executors);
		for (const bool aot : {false, true}) {
			/* Select the allowance with or without the component's
			 * tables, even when this binary has only one build profile. */
			const auto total = aot ? aot_budget : budget + charge;
			const auto legacy = arm64::derive_jit_cache_geometry(total, executors);
			const auto previous = arm64::rebalance_jit_cache_geometry_for_v2(legacy);
			const auto current = arm64::tiered_jit_cache_geometry_for_v2(legacy);
			const auto expected = sets[executors - 1U];
			require(previous.cache_sets == expected, "the previous set count changed");
			if (current.cache_sets != expected) {
				std::fprintf(stderr, "%u vCPUs, %zu MiB, AOT %s: "
					"cache sets %zu, expected %u\n", executors,
					budget / mib, aot ? "on" : "off",
					current.cache_sets, expected);
				matches = false;
			}
			if (current.indirect_links != previous.indirect_links ||
			    current.tracked_store_arena_bytes != previous.tracked_store_arena_bytes) {
				std::fprintf(stderr, "%u vCPUs, %zu MiB, AOT %s: "
					"legacy indirect sites %zu, expected %zu; "
					"tracked arena %zu B, expected %zu B\n", executors,
					budget / mib, aot ? "on" : "off",
					current.indirect_links, previous.indirect_links,
					current.tracked_store_arena_bytes,
					previous.tracked_store_arena_bytes);
				matches = false;
			}
		}
	}
	require(matches, "shipping legacy and v2 cache capacities changed");
}

void every_admitted_tier_funds_v2_within_the_previous_charge()
{
	constexpr auto kib = 1024U;
	using Tier = arm64::JitCacheTier;
	const auto check = [&](const arm64::JitCacheGeometry &legacy) {
		const auto previous = arm64::rebalance_jit_cache_geometry_for_v2(legacy);
		const auto ceiling = previous.valid() ? arm64::jit_v2_total_bytes(previous)
						      : legacy.total_bytes();
		const auto current = arm64::tiered_jit_cache_geometry_for_v2(legacy);
		require(current.valid(), "an admitted budget has no v2 tier");
		const auto allowance = legacy.allowance;
		const auto wanted = allowance < 4U * mib ? Tier::tiny_linkless
			: allowance < 16U * mib ? Tier::compact : Tier::production;
		require(current.tier == wanted, "the allowance selected the wrong tier");
		require(arm64::jit_v2_total_bytes(current) <= ceiling,
			"the tier grew the admitted backend's charge");
		require(current.executable_bytes() <= legacy.executable_bytes(),
			"the tier exceeds the prepared executable region");
		require(!previous.valid() || current.cache_sets == previous.cache_sets,
			"the tier reduced the previously funded cache set count");
		const auto tracked = current.tracked_store_arena_bytes;
		const auto &previous_active = previous.valid() ? previous : legacy;
		switch (current.tier) {
		case Tier::tiny_linkless:
			require(current.block_links == 0 && current.indirect_links == 0 &&
					tracked == 16U * kib,
				"the tiny tier keeps legacy link storage");
			break;
		case Tier::compact:
		case Tier::production:
			require(current.block_links ==
					std::max<std::size_t>(20, current.arena_bytes / 800) &&
					current.indirect_links == previous_active.indirect_links &&
					tracked == previous_active.tracked_store_arena_bytes,
				"the linked tier has the wrong funding");
			break;
		case Tier::legacy:
			require(false, "v2 selected legacy geometry");
		}
	};
	const auto minimum = arm64::minimum_jit_cache_budget_per_executor();
	constexpr std::array endings{
		4U * mib - 1U, 4U * mib, 16U * mib - 1U, 16U * mib,
	};
	for (unsigned executors = 1; executors <= 8; ++executors) {
		const auto charge = arm64::jit_cache_aot_charge(256U * mib, executors);
		const auto check_allowance = [&](std::size_t allowance) {
			check(arm64::derive_jit_cache_geometry(
				allowance * executors, executors, allowance));
			const auto charged = arm64::derive_jit_cache_geometry(
				charge + allowance * executors, executors, allowance);
			require(charged.allowance == allowance, "AOT changed the intended share");
			check(charged);
		};
		for (auto allowance = minimum; allowance < 256U * mib;
		     allowance += 64U * kib)
			check_allowance(allowance);
		check_allowance(256U * mib);
		for (const auto allowance : endings)
			check(arm64::derive_jit_cache_geometry(
				charge + allowance * executors, executors));
		for (const auto total : {160U, 192U, 224U, 256U, 272U, 304U}) {
			check(arm64::derive_jit_cache_geometry(total * mib, executors));
			check(arm64::derive_jit_cache_geometry(total * mib + charge, executors));
		}
	}
}

} // namespace

int main()
{
	try {
		the_context_growth_is_paid_by_the_compile_arena();
		shipping_pairs_keep_the_previous_cache_capacity();
		every_admitted_tier_funds_v2_within_the_previous_charge();
		geometry_respects_every_supported_executor_count();
		representative_geometry_remains_stable_and_bounded();
		saved_words_are_charged_by_set_and_the_arena_takes_the_rest();
		the_indirect_target_table_is_charged();
		the_v2_geometry_keeps_the_total_and_leaves_the_legacy_geometry_alone();
		the_v2_geometry_is_funded_at_every_budget_or_there_is_none();
		the_v2_total_charges_the_context_and_the_stub_records();
		the_budgets_that_fund_v2_are_pinned_in_bytes();
		a_tight_cap_is_pinned_in_bytes();
		the_largest_unit_fits_the_least_v2_arena();
		the_phone_geometry_is_pinned_per_executor_count();
		the_v2_link_table_accounts_no_more_than_the_quarter_did();
		the_budget_splits_by_executor_count_alone();
		the_aot_tables_are_charged_only_where_the_budget_funds_them();
		publication_is_an_atomic_first_valid_pair();
		one_jit_run_session_is_admitted_at_a_time();
		a_standalone_executor_lease_is_excluded_by_a_managed_session();
		fixed_link_tables_are_stable_bounded_and_reusable();
		direct_link_records_are_writable_outside_the_code_arena();
		a_full_table_fails_the_store_unless_unlinked_blocks_are_allowed();
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		return std::fprintf(stderr, "JIT cache geometry test failed: %s\n",
			error.what()), EXIT_FAILURE;
	}
}

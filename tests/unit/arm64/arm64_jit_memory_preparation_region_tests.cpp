// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_executor_pool.hpp"
#include "cpu/arm64/jit/jit_memory_preparation.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/executable_memory_testing.hpp"
#include "require.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <memory>
#include <numeric>
#include <thread>
#include <vector>

/* The preparation seam over the test region in place of the macOS window: the
 * size refusal, and, for one published pair per process (a region is prepared
 * once), the pool's own executors filling a region of exactly the prepared
 * size, in the orders it can make and end them. */
namespace {

namespace arm64 = uml::cpu::arm64;
namespace jit_memory = uml::cpu::jit_memory;
using uml::testing::require;
constexpr std::size_t mib = 1024 * 1024;

[[nodiscard]] constexpr std::size_t whole_granules(std::size_t bytes) noexcept
{
	return (bytes + jit_memory::host_page_bytes - 1) /
		jit_memory::host_page_bytes * jit_memory::host_page_bytes;
}

void an_oversized_region_fails_before_preparation()
{
	const auto large = arm64::tiered_jit_cache_geometry_for_v2(
		arm64::derive_jit_cache_geometry(2048 * mib, 8));
	require(large.valid() && large.executable_bytes() * 8 >
			uml::cpu::jit_memory::maximum_executable_region_bytes,
		"the oversized budget does not exercise the ceiling");
	require(arm64::jit_memory_region_bytes(2048 * mib, 8) == 0,
		"the arm64 preparation geometry accepted an oversized region");
	uml::cpu::jit_memory::testing::set_traced_probe([]() noexcept { return false; });
	require(arm64::prepare_jit_memory(2048 * mib, 8) ==
			arm64::JitMemoryStatus::failed,
		"the oversized arm64 request did not fail before the debugger check");
	require(!arm64::jit_memory_prepared_for(2048 * mib, 8) &&
			arm64::prepared_jit_region_bytes() == 0 &&
			arm64::jit_cache_budget_publishable(160 * mib, 2),
		"the oversized arm64 request left a region or a published budget");
	require(arm64::prepare_jit_memory(160 * mib, 2) ==
			arm64::JitMemoryStatus::no_debugger,
		"a later in-range request did not reach the debugger check");
}

using Borrows = std::vector<std::unique_ptr<arm64::JitExecutorPoolBorrow>>;

/* One run of the guest: a session in which the pool makes its executors, one
 * after another or from as many threads at once, and ends them. */
void one_session(unsigned vcpus, std::size_t each, std::size_t region,
	bool concurrent, bool session_first, const std::vector<unsigned> &order)
{
	require(arm64::acquire_jit_cache_run_session(),
		"the run session was not admitted");
	const auto session = arm64::active_jit_executor_pool_session();
	require(session != 0 &&
			arm64::bind_jit_executor_pool_configuration(session, {}),
		"the pool did not take the configuration");

	Borrows borrows(vcpus);
	const auto borrow = [session](Borrows::value_type &slot) {
		slot = std::make_unique<arm64::JitExecutorPoolBorrow>(
			arm64::borrow_jit_executor(session));
	};
	if (concurrent) {
		std::vector<std::thread> threads;
		for (auto &slot : borrows)
			threads.emplace_back([&borrow, &slot] { borrow(slot); });
		for (auto &thread : threads)
			thread.join();
	} else {
		for (unsigned index = 0; index < vcpus; ++index) {
			borrow(borrows[index]);
			/* Each executor takes its three arenas, all of them: an
			 * arena the region refused would leave the count short. */
			require(jit_memory::testing::used_region_bytes() ==
					(index + 1U) * each,
				"an executor did not take its three arenas");
		}
	}
	for (const auto &borrowed : borrows)
		require(borrowed && *borrowed && borrowed->executor().budget_admitted(),
			"the pool did not make an executor");
	require(jit_memory::testing::used_region_bytes() == region,
		"the executors do not fill the region exactly");
	require(jit_memory::allocate(16 * 1024) == nullptr,
		"the region has memory the executors did not take");

	/* The pool ends a free executor when the session ends and a borrowed
	 * one when it is returned. */
	if (session_first)
		arm64::release_jit_cache_run_session();
	for (const auto index : order)
		borrows[index].reset();
	if (!session_first)
		arm64::release_jit_cache_run_session();
	require(jit_memory::testing::used_region_bytes() == 0,
		"an ended session kept memory of the region");
}

/* Every order of ending `vcpus` executors, or for more than four the forward,
 * reverse and rotated ones and every other one first. */
[[nodiscard]] std::vector<std::vector<unsigned>> ending_orders(unsigned vcpus)
{
	std::vector<unsigned> order(vcpus);
	std::iota(order.begin(), order.end(), 0U);
	std::vector<std::vector<unsigned>> orders;
	if (vcpus <= 4) {
		do {
			orders.push_back(order);
		} while (std::next_permutation(order.begin(), order.end()));
		return orders;
	}
	orders.push_back(order);
	orders.emplace_back(order.rbegin(), order.rend());
	auto rotated = order;
	std::rotate(rotated.begin(), rotated.begin() + vcpus / 2, rotated.end());
	orders.push_back(rotated);
	std::vector<unsigned> alternating;
	for (unsigned parity = 0; parity < 2; ++parity)
		for (unsigned index = parity; index < vcpus; index += 2)
			alternating.push_back(index);
	orders.push_back(alternating);
	return orders;
}

void the_pool_fills_the_region_exactly(std::size_t total, unsigned vcpus)
{
	const auto geometry = arm64::tiered_jit_cache_geometry_for_v2(
		arm64::derive_jit_cache_geometry(total, vcpus));
	require(geometry.valid(), "the pair has no executor geometry");
	/* What one executor takes: its code, tracked-store and
	 * single-instruction arenas, each in whole granules. Taken from the
	 * geometry and not from the region, so a region of another size is
	 * seen even with one executor, whose refused arena shows nowhere else. */
	const auto each = whole_granules(geometry.arena_bytes) +
		whole_granules(geometry.tracked_store_arena_bytes) +
		whole_granules(arm64::single_instruction_arena_size);
	const auto region = arm64::jit_memory_region_bytes(total, vcpus);
	require(region == each * vcpus,
		"the region is not the executors' arenas");

	require(arm64::prepare_jit_memory(total, vcpus) ==
			arm64::JitMemoryStatus::ready,
		"the region was not prepared");
	require(arm64::prepared_jit_region_bytes() == region,
		"the prepared region is not the size asked for");

	/* What the preparation answers is what the status line asks: only the
	 * prepared pair, whatever another would need of the region. */
	require(arm64::jit_memory_prepared_for(total, vcpus) &&
			arm64::prepare_jit_memory(total, vcpus) ==
				arm64::JitMemoryStatus::ready,
		"the prepared pair is not served again");
	struct Other final {
		std::size_t total;
		unsigned vcpus;
		std::size_t cap;
	};
	constexpr auto cap = arm64::default_jit_cache_budget_per_executor;
	for (const auto &other : {
		     Other{total + 16 * mib, vcpus, cap},
		     Other{total - 16 * mib, vcpus, cap},
		     Other{total, vcpus + 1, cap},
		     Other{total, vcpus == 1 ? 2 : vcpus - 1, cap},
		     Other{total, vcpus, 32 * mib},
	     }) {
		require(!arm64::jit_memory_prepared_for(
				other.total, other.vcpus, other.cap),
			"another pair was served");
		require(arm64::prepare_jit_memory(
				other.total, other.vcpus, other.cap) ==
				arm64::JitMemoryStatus::other_settings,
			"another pair was prepared");
	}

	unsigned sessions = 0;
	const auto orders = ending_orders(vcpus);
	for (const auto &order : orders) {
		for (const bool session_first : {false, true}) {
			one_session(vcpus, each, region, false, session_first, order);
			++sessions;
		}
	}
	for (unsigned round = 0; round < 4; ++round) {
		one_session(vcpus, each, region, true, (round & 1U) != 0,
			orders[round % orders.size()]);
		++sessions;
	}
	std::printf("ARM64 prepared region: %u executors, %zu bytes, "
		"%u sessions filled it exactly\n", vcpus, region, sessions);
}

} // namespace

int main(int argc, char **argv)
{
	try {
		if (argc == 1) {
			an_oversized_region_fails_before_preparation();
			std::puts("ARM64 debugger preparation ceiling: ok");
		} else {
			require(argc == 3, "usage: [<total MiB> <vCPUs>]");
			const auto total = std::strtoull(argv[1], nullptr, 10) * mib;
			const auto vcpus = static_cast<unsigned>(
				std::strtoul(argv[2], nullptr, 10));
			require(total != 0 && vcpus != 0, "the pair is not valid");
			the_pool_fills_the_region_exactly(total, vcpus);
		}
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		std::fprintf(stderr, "%s\n", error.what());
		return EXIT_FAILURE;
	}
}

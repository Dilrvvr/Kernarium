// SPDX-License-Identifier: GPL-2.0-or-later
#include "arm64_gadget_runtime_test_support.hpp"
#include "runtime_test_route.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <string_view>
#include <thread>

using namespace uml::emulator::tests::gadget_runtime;
using uml::emulator::tests::JitBacking;
using uml::emulator::tests::JitMapping;
using uml::emulator::tests::require;
namespace stress = uml::cpu::arm64::gadgets::stress;

namespace {

constexpr unsigned long first_generation = 940;
constexpr std::size_t blocks = 128;
constexpr std::size_t kept = blocks / 2;

void run_blocks(Vcpu &vcpu, unsigned long generation, std::size_t first,
	std::size_t end)
{
	for (auto block = first; block < end; ++block) {
		require(run_to_system_call(vcpu.executor, vcpu.memory, generation,
			vcpu.cpu, code_base + 8 * block) == 2);
		require(vcpu.cpu.registers[0] == block);
	}
}

void put_blocks(JitBacking &backing, std::size_t count)
{
	for (std::size_t block = 0; block < count; ++block) {
		backing.put32(block * 8, move_immediate(0, block));
		backing.put32(block * 8 + 4, system_call);
	}
}

template <std::size_t Workers>
void retire_shared_space(unsigned long generation, bool count_locks)
{
	const auto alive = stress::live_spaces();
	const auto charged = uml::cpu::gadget_cache::ledger_state().total;
	{
		JitBacking backing{1};
		put_blocks(backing, blocks);
		JitMapping mapping{generation, code_base, backing, 1};
		OtherSpaces others;
		for (unsigned long index = 1; index <= UML_GADGET_RESIDENT_GENERATIONS;
		     ++index)
			others.add(generation + index);

		// Keep half the bodies in use and the shared space open through trim.
		const auto keeper = std::make_unique<Vcpu>();
		run_blocks(*keeper, generation, 0, kept);
		const auto keeper_bytes = stress::open_space_bytes(generation).held;
		require(keeper_bytes != 0);
		const auto pushes = stress::limbo_pushes();
		std::mutex mutex;
		std::condition_variable change;
		std::size_t ready = 0;
		bool trim = false;
		std::array<std::size_t, Workers> acquisitions{};
		std::array<std::unique_ptr<Vcpu>, Workers> executors;
		std::array<std::thread, Workers> workers;
		for (std::size_t worker = 0; worker < Workers; ++worker) {
			workers[worker] = std::thread([&, worker] {
				auto &vcpu = executors[worker];
				vcpu = std::make_unique<Vcpu>();
				run_blocks(*vcpu, generation, 0, blocks);
				for (unsigned long offset = 1;
				     offset < UML_GADGET_RESIDENT_GENERATIONS; ++offset)
					require(run_to_system_call(vcpu->executor,
						vcpu->memory, generation + offset,
						vcpu->cpu, code_base) == 4);
				{
					std::unique_lock lock{mutex};
					++ready;
					change.notify_all();
					require(change.wait_for(lock, std::chrono::seconds{10},
						[&] { return trim; }), "trim was not released");
				}
				const auto before = stress::release_locks();
				require(run_to_system_call(vcpu->executor, vcpu->memory,
					generation + UML_GADGET_RESIDENT_GENERATIONS,
					vcpu->cpu, code_base) == 4);
				acquisitions[worker] = stress::release_locks() - before;
			});
		}
		{
			std::unique_lock lock{mutex};
			require(change.wait_for(lock, std::chrono::seconds{10},
				[&] { return ready == Workers; }), "workers did not fill their windows");
			const auto filled = stress::open_space_bytes(generation);
			require(filled.spaces == 1 && filled.held > keeper_bytes);
			require(stress::limbo_pushes() == pushes, "setup evicted a body");
			// The shared generation is oldest and idle at every trim.
			let_activity_lapse();
			trim = true;
		}
		change.notify_all();
		for (auto &worker : workers)
			worker.join();

		if (count_locks) {
			for (auto locks : acquisitions)
				require(locks == 8, "retire must acquire each occupied shard once");
		}
		const auto left = stress::open_space_bytes(generation);
		require(left.spaces == 1 && left.held == keeper_bytes,
			"retirement changed the bodies held by the remaining executor");
		require(stress::limbo_pushes() - pushes == blocks - kept,
			"each body without a holder must reach limbo once");
		const auto translated = keeper->executor.cache_diagnostics().translations;
		run_blocks(*keeper, generation, 0, kept);
		require(keeper->executor.cache_diagnostics().translations == translated);
		run_blocks(*keeper, generation, kept, blocks);
		require(keeper->executor.cache_diagnostics().translations ==
			translated + blocks - kept, "released bodies must be rebuilt");
	}
	require(stress::live_spaces() == alive);
	require(uml::cpu::gadget_cache::ledger_state().total == charged);
}

enum class Shape { sparse, duplicate, overflow };

void retire_slot_list(Shape shape)
{
	// Same-generation replacements repeat slot indices. The duplicate
	// fixture stops below the stress variant's 1024-entry list limit.
	constexpr std::size_t stress_slots = 1024;
	const bool overflow = shape == Shape::overflow;
	const bool sparse = shape == Shape::sparse;
	const auto count = sparse ? 2U : overflow ? 1536U : 900U;
	const auto keeper_count = sparse ? 1U : 16U;
	const auto pages = pages_for(count * 8);
	JitBacking backing{pages};
	put_blocks(backing, count);
	JitMapping mapping{first_generation, code_base, backing, pages};
	OtherSpaces others;

	const auto keeper = std::make_unique<Vcpu>();
	const auto retiring = std::make_unique<Vcpu>();
	run_blocks(*keeper, first_generation, 0, keeper_count);
	const auto keeper_bytes = stress::open_space_bytes(first_generation).held;
	require(keeper_bytes != 0 && keeper_bytes % keeper_count == 0);
	const auto pushes = stress::limbo_pushes();
	run_blocks(*retiring, first_generation, sparse ? 1 : 0, count);
	require((stress::limbo_pushes() > pushes) == !sparse,
		"fixture must exercise its expected same-generation replacements");

	for (unsigned long offset = 1; offset <= UML_GADGET_RESIDENT_GENERATIONS;
	     ++offset) {
		others.add(first_generation + offset);
		if (offset < UML_GADGET_RESIDENT_GENERATIONS)
			require(run_to_system_call(retiring->executor, retiring->memory,
				first_generation + offset, retiring->cpu, code_base) == 4);
	}
	const auto before_trim = stress::limbo_pushes();
	const auto evicted = before_trim - pushes;
	require(evicted < count - keeper_count);
	const auto unshared = count - keeper_count - evicted;
	const auto filled = stress::open_space_bytes(first_generation);
	require(filled.spaces == 1 &&
		filled.held == keeper_bytes + unshared * (keeper_bytes / keeper_count));

	let_activity_lapse();
	const auto before_locks = stress::release_locks();
	(void)stress::take_retirement_scan();
	require(run_to_system_call(retiring->executor, retiring->memory,
		first_generation + UML_GADGET_RESIDENT_GENERATIONS,
		retiring->cpu, code_base) == 4);
	const auto scan = stress::take_retirement_scan();
	require(scan.locked_slots == 0, "retire scanned cache slots under a shard lock");
	require(scan.slots == (overflow ? stress_slots : 0),
		"retire must rebuild an overflowed list in one slab walk");
	const auto acquired = stress::release_locks() - before_locks;
	if (overflow) {
		const auto occupied = static_cast<std::size_t>(std::popcount(scan.shards));
		require(occupied != 0 && acquired == occupied,
			"overflow retirement must acquire each occupied shard once");
	} else if (sparse) {
		require(acquired == 1, "one retiring body must acquire exactly one shard");
	}
	const auto left = stress::open_space_bytes(first_generation);
	require(left.spaces == 1 && left.held == keeper_bytes,
		"retirement changed the keeper's held bytes");
	require(stress::limbo_pushes() - before_trim == unshared,
		"each newly unheld body must reach limbo once");
	const auto translated = keeper->executor.cache_diagnostics().translations;
	run_blocks(*keeper, first_generation, 0, keeper_count);
	require(keeper->executor.cache_diagnostics().translations == translated);
	if (shape == Shape::duplicate) {
		// Rebuild a released block to drive reclamation of the queued bodies.
		run_blocks(*keeper, first_generation, keeper_count, keeper_count + 1);
		require(keeper->executor.cache_diagnostics().translations == translated + 1);
	}
}

} // namespace

int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	require(setenv("DARWIN_UML_GADGET_SHARED_BODIES", "1", 1) == 0);
	stress::set_renewal_period(0);
	stress::set_renewal_floor(std::numeric_limits<std::size_t>::max());
	const auto mode = argc == 2 ? std::string_view{argv[1]} : std::string_view{};
	if (mode == "overflow" || mode == "sparse" || mode == "duplicate") {
		retire_slot_list(mode == "overflow" ? Shape::overflow :
			mode == "sparse" ? Shape::sparse : Shape::duplicate);
		std::printf("gadget retirement %s: ok\n", argv[1]);
	} else if (mode == "locks") {
		retire_shared_space<1>(first_generation, true);
		std::puts("gadget retirement shard lock bound: ok");
	} else {
		require(argc == 1);
		for (unsigned round = 0; round < 4; ++round)
			retire_shared_space<4>(first_generation +
				round * (UML_GADGET_RESIDENT_GENERATIONS + 1), false);
		std::puts("concurrent shared gadget retirement: ok");
	}
}

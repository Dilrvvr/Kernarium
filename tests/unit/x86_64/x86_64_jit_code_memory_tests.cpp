// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT's executable memory on the region route, between FEXCore and
 * the owner (code_memory.hpp): the written pages an engine gives back, the
 * blocks it keeps for its next context, and an engine whose geometry came from
 * a published budget staying inside the region the process prepared for it.
 *
 * The first half runs on a fake owner, so each limit is exceeded and each
 * decision seen on its own. The second prepares the process's one region
 * through the preparation (jit_memory_preparation.hpp) for a budget that
 * gives one engine four contexts, then runs engines whose address spaces and
 * translations exceed every figure of the geometry: more address spaces than
 * contexts, more code than a buffer holds, more blocks than the first level
 * of the lookup cache has entries. A region too small, a write outside the
 * alias or a block the engine failed to keep stops the process. The engines'
 * counts for the session record are read in the same scenes. */
#include "cpu/execution_types.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#if UML_X86_JIT_REGION
#include "cpu/jit_memory/executable_memory_testing.hpp"
#endif
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/code_memory.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"
#include "cpu/x86_64/jit/jit_memory_preparation.hpp"
#if UML_X86_JIT_REGION
#include "cpu/x86_64/jit/translated_code_store.hpp"
#endif
#include "platform/apple/host_features.hpp"
#include "platform/x86_jit_figures.hpp"

#include "jit_flat_memory.hpp"
#include "jit_region_wiring.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
namespace jit = uml::cpu::x86_64::jit;
namespace owner = uml::cpu::jit_memory;

constexpr std::size_t kib = 1024;
constexpr std::size_t mib = kib * kib;
constexpr std::uintptr_t granule = jit::executable_granule_bytes;

int failures;

void expect(bool condition, const std::string &what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what.c_str());
	++failures;
}

/* An owner that serves what a test asks for from a heap array and records
 * every call. */
struct FakeOwner final {
	struct Range {
		std::uintptr_t begin;
		std::size_t size;
	};
	alignas(16384) static inline std::byte arena[4 * mib + granule]{};
	static inline std::size_t next = 0;
	static inline std::vector<Range> released;
	static inline std::vector<Range> retired;
	static inline std::size_t allocations = 0;

	static void reset()
	{
		next = 0;
		released.clear();
		retired.clear();
		allocations = 0;
	}

	[[nodiscard]] static std::uintptr_t base() noexcept
	{
		return (reinterpret_cast<std::uintptr_t>(arena) + granule - 1) &
			~(granule - 1);
	}

	[[nodiscard]] static void *allocate(std::size_t size) noexcept
	{
		const auto rounded = (size + granule - 1) & ~(granule - 1);
		void *const block = reinterpret_cast<void *>(base() + next);
		next += rounded;
		++allocations;
		return block;
	}

	static void release(void *block, std::size_t size)
	{
		released.push_back({reinterpret_cast<std::uintptr_t>(block), size});
	}

	static void retire(void *block, std::size_t size)
	{
		retired.push_back({reinterpret_cast<std::uintptr_t>(block), size});
	}

	[[nodiscard]] static jit::CodeMemoryOwner owner() noexcept
	{
		return {&allocate, &release, &retire};
	}
};

[[nodiscard]] std::uintptr_t granule_at(std::size_t index) noexcept
{
	return FakeOwner::base() + index * granule;
}

void written_pages_merge_and_round_to_granules()
{
	jit::WrittenPages pages;
	const auto at = granule_at(4);
	expect(pages.note(at + 5, 1) && pages.count() == 1 && pages.bytes() == granule,
		"a byte notes its granule");
	expect(pages.note(at + 100, 8) && pages.count() == 1 && pages.bytes() == granule,
		"the same granule notes nothing more");
	expect(pages.note(at + granule - 1, 2) && pages.count() == 1 &&
			pages.bytes() == 2 * granule,
		"a write across a granule edge takes both");
	expect(pages.note(granule_at(7), granule) && pages.count() == 2 &&
			pages.bytes() == 3 * granule,
		"a range of its own");
	expect(pages.note(granule_at(6), 1) && pages.count() == 1 &&
			pages.bytes() == 4 * granule,
		"the granule between two ranges joins them");
	expect(pages.range(0).begin == granule_at(4) &&
			pages.range(0).end == granule_at(8),
		"the joined range");
	expect(pages.note(granule_at(20), 0) && pages.count() == 1,
		"no bytes note nothing");
	expect(pages.note(granule_at(0), 40 * granule) && pages.count() == 1 &&
			pages.bytes() == 40 * granule,
		"one range swallows the others");
	pages.clear();
	expect(pages.count() == 0 && pages.bytes() == 0, "clear");
}

void written_pages_hold_a_bounded_number_of_ranges()
{
	jit::WrittenPages pages;
	for (std::size_t index = 0; index != jit::written_page_ranges; ++index)
		expect(pages.note(granule_at(2 * index), 1), "a range within the bound");
	expect(pages.count() == jit::written_page_ranges, "the ranges are all there");
	/* One more range of its own has no room: the caller gives back first. */
	expect(!pages.note(granule_at(2 * jit::written_page_ranges), 1),
		"a range past the bound found room");
	expect(pages.count() == jit::written_page_ranges &&
			pages.bytes() == jit::written_page_ranges * granule,
		"a refused note changed the ranges");
	/* A write beside a range joins it with no room needed. */
	expect(pages.note(granule_at(1), 1) && pages.count() ==
			jit::written_page_ranges - 1,
		"a note that joins needs no room");
	/* The ranges stay in ascending order, and never touch. */
	for (std::size_t index = 1; index < pages.count(); ++index)
		expect(pages.range(index - 1).end < pages.range(index).begin,
			"the ranges are out of order or touch");
}

void written_pages_drop_the_granules_of_a_block()
{
	jit::WrittenPages pages;
	expect(pages.note(granule_at(10), 8 * granule), "a range to cut");
	pages.drop(granule_at(12), 2 * granule);
	expect(pages.count() == 2 && pages.bytes() == 6 * granule &&
			pages.range(0).begin == granule_at(10) &&
			pages.range(0).end == granule_at(12) &&
			pages.range(1).begin == granule_at(14) &&
			pages.range(1).end == granule_at(18),
		"a drop in the middle leaves both ends");
	pages.drop(granule_at(8), 3 * granule);
	expect(pages.count() == 2 && pages.range(0).begin == granule_at(11),
		"a drop across the start leaves the rest");
	pages.drop(granule_at(0), 64 * granule);
	expect(pages.count() == 0 && pages.bytes() == 0, "a drop of everything");
	pages.drop(granule_at(0), 0);
	/* With no room to split, the part after the cut is forgotten and never
	 * retired: a charge left, no write to a block another thread has. */
	for (std::size_t index = 0; index != jit::written_page_ranges - 1; ++index)
		expect(pages.note(granule_at(100 + 2 * index), 1), "fill");
	expect(pages.note(granule_at(10), 8 * granule) &&
			pages.count() == jit::written_page_ranges,
		"the last range");
	pages.drop(granule_at(12), 2 * granule);
	std::size_t sum = 0;
	for (std::size_t index = 0; index < pages.count(); ++index)
		sum += pages.range(index).end - pages.range(index).begin;
	expect(sum == pages.bytes(), "the bytes disagree with the ranges");
	for (std::size_t index = 0; index < pages.count(); ++index)
		expect(pages.range(index).end <= granule_at(12) ||
				pages.range(index).begin >= granule_at(14),
			"a dropped granule is still noted");
}

void a_block_released_is_kept_and_served_again()
{
	FakeOwner::reset();
	{
		jit::CodeMemory memory{2, FakeOwner::owner()};
		void *const buffer = memory.allocate(96 * kib);
		void *const dispatcher = memory.allocate(32 * kib);
		expect(buffer != nullptr && dispatcher != nullptr && buffer != dispatcher &&
				FakeOwner::allocations == 2,
			"two blocks from the owner");
		memory.release(buffer, 96 * kib);
		memory.release(dispatcher, 32 * kib);
		expect(FakeOwner::released.empty() && memory.kept_block_count() == 2,
			"a released block went back to the owner within the limit");
		/* The next context asks for the same sizes, in any order. */
		expect(memory.allocate(32 * kib) == dispatcher &&
				memory.allocate(96 * kib) == buffer,
			"a block of the size was not served from the kept ones");
		expect(FakeOwner::allocations == 2, "the owner was asked again");
		void *const other = memory.allocate(96 * kib);
		expect(other != buffer && FakeOwner::allocations == 3,
			"a block of a size none is kept for came from nowhere");
		/* The limit: two blocks kept, the third released is the owner's. */
		memory.release(buffer, 96 * kib);
		memory.release(dispatcher, 32 * kib);
		memory.release(other, 96 * kib);
		expect(memory.kept_block_count() == 2 && FakeOwner::released.size() == 1 &&
				FakeOwner::released[0].begin ==
					reinterpret_cast<std::uintptr_t>(other),
			"a block past the limit was kept");
		const auto counters = memory.counters();
		expect(counters.owner_allocations == 3 && counters.reused_blocks == 2 &&
				counters.kept_blocks == 4 && counters.returned_blocks == 1,
			"the counters of the blocks");
	}
	/* An engine that ends gives back the blocks it kept. */
	expect(FakeOwner::released.size() == 3, "the kept blocks were not returned");
}

void written_pages_are_given_back_once_enough_are_written()
{
	FakeOwner::reset();
	jit::CodeMemory memory{4, FakeOwner::owner()};
	/* Fifteen granules are under the threshold. */
	static_assert(jit::written_page_retire_bytes == 16 * granule);
	memory.written(reinterpret_cast<void *>(granule_at(0)), 15 * granule);
	memory.flush();
	expect(FakeOwner::retired.empty() && memory.written_bytes() == 15 * granule,
		"written pages were given back under the threshold");
	/* A write of one byte in a sixteenth granule reaches it. */
	memory.written(reinterpret_cast<void *>(granule_at(15) + 7), 1);
	memory.flush();
	expect(FakeOwner::retired.size() == 1 &&
			FakeOwner::retired[0].begin == granule_at(0) &&
			FakeOwner::retired[0].size == 16 * granule &&
			memory.written_bytes() == 0,
		"the written pages were not given back at the threshold");
	/* A flush that is forced gives back what there is, and nothing twice. */
	memory.written(reinterpret_cast<void *>(granule_at(30)), 1);
	memory.flush();
	expect(FakeOwner::retired.size() == 1, "a single granule was given back");
	memory.flush(true);
	expect(FakeOwner::retired.size() == 2 &&
			FakeOwner::retired[1].begin == granule_at(30) &&
			FakeOwner::retired[1].size == granule,
		"a forced flush");
	memory.flush(true);
	expect(FakeOwner::retired.size() == 2, "a flush with nothing written retired");
	/* A full list gives back first, and notes the write that found it full. */
	for (std::size_t index = 0; index != jit::written_page_ranges; ++index)
		memory.written(reinterpret_cast<void *>(granule_at(100 + 2 * index)), 1);
	expect(FakeOwner::retired.size() == 2, "a full list was not yet given back");
	memory.written(reinterpret_cast<void *>(granule_at(200)), 1);
	expect(FakeOwner::retired.size() == 2 + jit::written_page_ranges &&
			memory.written_bytes() == granule,
		"a write that found the list full");
	expect(memory.counters().retired_ranges == FakeOwner::retired.size(),
		"the counter of ranges given back");
}

void a_block_the_owner_takes_back_is_no_longer_given_back()
{
	FakeOwner::reset();
	jit::CodeMemory memory{0, FakeOwner::owner()};
	void *const block = memory.allocate(64 * kib);
	memory.written(block, 64 * kib);
	expect(memory.written_bytes() == 64 * kib, "the block was written");
	/* The engine keeps none: the owner may serve the block to another
	 * thread, so no page of it may be retired from here. */
	memory.release(block, 64 * kib);
	expect(memory.written_bytes() == 0, "a block returned kept its pages");
	memory.flush(true);
	expect(FakeOwner::retired.empty() && FakeOwner::released.size() == 1,
		"a block returned to the owner was retired as well");
	/* A kept block keeps its pages: the engine that kept it gives them back. */
	jit::CodeMemory keeping{1, FakeOwner::owner()};
	void *const kept = keeping.allocate(64 * kib);
	keeping.written(kept, 64 * kib);
	keeping.release(kept, 64 * kib);
	expect(keeping.written_bytes() == 64 * kib, "a kept block lost its pages");
	keeping.flush(true);
	expect(FakeOwner::retired.size() == 1 &&
			FakeOwner::retired[0].begin == reinterpret_cast<std::uintptr_t>(kept),
		"a kept block's pages were not given back");
	/* When an engine ends and gives its blocks back, the pages it had left to
	 * give back are forgotten with them: the owner may serve the blocks to
	 * another thread at once. */
	void *ending_block = nullptr;
	{
		jit::CodeMemory ending{1, FakeOwner::owner()};
		ending_block = ending.allocate(64 * kib);
		ending.written(ending_block, 64 * kib);
		ending.release(ending_block, 64 * kib);
	}
	expect(FakeOwner::retired.size() == 1 && !FakeOwner::released.empty() &&
			FakeOwner::released.back().begin ==
				reinterpret_cast<std::uintptr_t>(ending_block),
		"an engine that ended retired the pages of the blocks it gave back");
}

#if UML_X86_JIT_REGION

/* Engines under a published budget. One executor and 16 MiB give four
 * contexts of 2256 KiB: the region is exactly their blocks. */
constexpr std::size_t budget_bytes = 16 * mib;
constexpr unsigned budget_executors = 1;

std::atomic<bool> every_generation_live{true};

bool generation_live(unsigned long) noexcept
{
	return every_generation_live.load();
}

struct Program final {
	uml::testing::FlatMemory memory;
	std::size_t blocks{};
};

constexpr std::uint64_t code_base = 0x100000;
constexpr std::size_t block_bytes = 16;

/* `blocks` blocks of `add eax, 1; jmp next`, each its own FEXCore block, the
 * last ending in `syscall`. */
void build_chain(Program &program, std::size_t blocks)
{
	program.blocks = blocks;
	std::byte *const code = program.memory.add_region(
		code_base, (blocks * block_bytes + 4095) / 4096 * 4096, true);
	for (std::size_t block = 0; block != blocks; ++block) {
		std::byte *const at = code + block * block_bytes;
		std::memset(at, 0x90, block_bytes);
		const std::uint8_t add[] = {0x83, 0xc0, 0x01};
		std::memcpy(at, add, sizeof add);
		if (block + 1 == blocks) {
			const std::uint8_t end[] = {0x0f, 0x05};
			std::memcpy(at + 3, end, sizeof end);
		} else {
			const std::uint8_t jump[] = {0xe9, 0x08, 0x00, 0x00, 0x00};
			std::memcpy(at + 3, jump, sizeof jump);
		}
	}
}

/* Runs the chain in `generation` to its system call, and returns EAX. */
std::uint64_t run_chain(jit::FexEngine &engine, Program &program,
	unsigned long generation, bool &finished)
{
	std::uint64_t seen_mapping = 0;
	std::uint64_t seen_code = 0;
	if (!engine.consumed_sequences(generation, x86_64::ExecutionMode::long64,
		seen_mapping, seen_code))
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::cpu::InterruptToken interrupt{};
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	finished = false;
	for (std::size_t runs = 0; runs != program.blocks + 4; ++runs) {
		const auto result = engine.run(cpu, program.memory, {
			.generation = generation,
			.instruction_budget = 30000,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		});
		if (result.execution.reason == uml::cpu::ExitReason::system_call) {
			finished = true;
			break;
		}
		if (result.execution.reason !=
			uml::cpu::ExitReason::instruction_budget)
			break;
	}
	return cpu.gpr(x86_64::Register::rax);
}

/* What the engines have counted for the session record since `start`. */
uml::platform::X86JitFigures counted_since(
	const uml::platform::X86JitFigures &start)
{
	const auto now = uml::platform::x86JitReading().figures;
	return {now.made - start.made, now.placed - start.placed,
		now.evicted - start.evicted, now.wrapped - start.wrapped,
		now.lost - start.lost, now.timedNs - start.timedNs,
		now.kept - start.kept};
}

void a_published_budget_prepares_the_region_and_admits_its_engines()
{
	const auto &host = uml::platform::apple::probed_host_capabilities();
	const auto geometry =
		jit::derive_jit_cache_geometry(budget_bytes, budget_executors);
	expect(geometry.valid() && geometry.awake_spaces_per_executor == 4 &&
			geometry.spaces_per_executor == 12 &&
			geometry.code_share_bytes == 2256 * kib &&
			geometry.code_pool_bytes == 6784 * kib &&
			geometry.executable_bytes() == (6784 + 12 * 32) * kib,
		"the geometry of the test's budget");
	expect(!owner::available() && !jit::jit_memory_ready() &&
			!jit::jit_memory_prepared_for(budget_bytes, budget_executors),
		"a process that prepared nothing is ready");
	expect(jit::prepare_jit_memory(budget_bytes, budget_executors) ==
			jit::JitMemoryStatus::ready,
		"the region was not prepared");
	expect(owner::available() && jit::jit_memory_ready() &&
			(jit::fex_engine_available(host) ==
				jit::fex_engine_host_supported(host)),
		"a prepared process is not ready");
	expect(owner::prepared_region_bytes() == geometry.executable_bytes(),
		"the region is not the bytes the geometry needs");
	expect(jit::published_jit_cache_geometry() == geometry,
		"the published geometry is not the budget's");
	/* The preparation is repeatable for its own pair, and only for it. */
	expect(jit::jit_memory_prepared_for(budget_bytes, budget_executors) &&
			!jit::jit_memory_prepared_for(budget_bytes + 1, budget_executors) &&
			!jit::jit_memory_prepared_for(budget_bytes, budget_executors + 1) &&
			!jit::jit_memory_prepared_for(budget_bytes, budget_executors,
				budget_bytes / 2) &&
			!jit::jit_memory_prepared_for(2 * budget_bytes, budget_executors) &&
			!jit::jit_memory_prepared_for(0, budget_executors),
		"the prepared region serves another budget");
	expect(jit::prepare_jit_memory(budget_bytes, budget_executors) ==
			jit::JitMemoryStatus::ready,
		"a second preparation of the same pair");
	expect(jit::prepare_jit_memory(budget_bytes, budget_executors + 1) ==
			jit::JitMemoryStatus::other_settings,
		"another pair was prepared for");
	expect(jit::set_jit_cache_budget(budget_bytes, budget_executors) &&
			!jit::set_jit_cache_budget(budget_bytes + 1, budget_executors) &&
			!jit::set_jit_cache_budget(budget_bytes, budget_executors + 1) &&
			jit::jit_cache_budget_publishable(budget_bytes, budget_executors) &&
			!jit::jit_cache_budget_publishable(
				budget_bytes, budget_executors + 1),
		"the published pair");
	/* The region holds the engines the budget has executors for. */
	expect(jit::acquire_jit_executor() && !jit::acquire_jit_executor(),
		"admission past the executors");
	jit::release_jit_executor();
	expect(jit::acquire_jit_executor(), "a place was not given back");
	jit::release_jit_executor();
}

/* More address spaces than contexts: an engine keeps as many as the geometry
 * says and releases the least recently used for every one after, and the
 * blocks of a released context are the next one's. */
void an_engine_keeps_no_more_contexts_than_the_geometry_allows()
{
	const auto geometry = *jit::published_jit_cache_geometry();
	Program program;
	build_chain(program, 3);
	every_generation_live = true;
	auto options = jit::engine_options_for(geometry);
	options.generation_live = &generation_live;
	const auto start = uml::platform::x86JitReading().figures;
	jit::FexEngine engine{uml::platform::apple::probed_host_capabilities(), options};
	const unsigned long generations = 2 * geometry.spaces_per_executor;
	for (unsigned long generation = 1; generation <= generations; ++generation) {
		bool finished = false;
		expect(run_chain(engine, program, generation, finished) == 3 && finished,
			"a chain of three blocks in generation " + std::to_string(generation));
		expect(engine.space_count() <= geometry.spaces_per_executor,
			"an engine holds more contexts than the geometry allows");
	}
	expect(engine.space_count() == geometry.spaces_per_executor,
		"the engine's contexts");
	expect(engine.evicted_spaces() == generations - geometry.spaces_per_executor,
		"the engine released a context for every address space past the limit");
	const auto counters = engine.code_memory_counters();
	/* The pool, a dispatcher for each context, and none after: every later
	 * context was served the dispatcher of one released. */
	expect(counters.owner_allocations == geometry.spaces_per_executor + 1,
		"the engine asked the owner for more blocks than its contexts need: " +
			std::to_string(counters.owner_allocations));
	expect(counters.reused_blocks ==
			generations - geometry.spaces_per_executor,
		"every released context's blocks serve the next one's");
	auto counted = counted_since(start);
	expect(counted.made == 3 * generations &&
			counted.evicted == generations - geometry.spaces_per_executor &&
			counted.placed == 0 && counted.wrapped == 0 && counted.lost == 0 &&
			counted.timedNs == 0,
		"the counts of an engine that released contexts");
	/* A gone address space's context is made over, not released. */
	every_generation_live = false;
	for (unsigned long generation = 100; generation != 110; ++generation) {
		bool finished = false;
		expect(run_chain(engine, program, generation, finished) == 3 && finished,
			"a chain in a gone address space's context");
	}
	expect(engine.space_count() <= geometry.spaces_per_executor,
		"recycling grew the engine");
	counted = counted_since(start);
	expect(counted.made == 3 * (generations + 10) &&
			counted.evicted == generations - geometry.spaces_per_executor &&
			counted.lost == 0,
		"a recycled context was counted as evicted or lost");
	every_generation_live = true;
}

/* More code than the pool holds, and more blocks than the first level of the
 * lookup cache has entries, under the geometry's own pool: segments are given
 * up as often as it fills, the results are the program's, and the pages
 * written are given back as it goes. */
void an_engine_runs_more_code_than_its_pool_and_lookup_cache_hold()
{
	const auto geometry = *jit::published_jit_cache_geometry();
	constexpr std::size_t blocks = 40000;
	expect(blocks > geometry.lookup_l1_entries,
		"the program has fewer blocks than the geometry's lookup cache");
	Program program;
	build_chain(program, blocks);
	every_generation_live = true;
	auto options = jit::engine_options_for(geometry);
	options.generation_live = &generation_live;
	const auto start = uml::platform::x86JitReading().figures;
	jit::FexEngine engine{uml::platform::apple::probed_host_capabilities(), options};
	/* The count FEXCore received, not the one asked for: the workload above
	 * is measured against it. */
	expect(engine.lookup_l1_entries() == geometry.lookup_l1_entries,
		"FEXCore got a first level other than the geometry's");
	expect(blocks > engine.lookup_l1_entries(),
		"the program has fewer blocks than the lookup cache FEXCore got");
	const auto retired_before = owner::testing::retirement_attempts();
	for (unsigned pass = 0; pass != 3; ++pass) {
		bool finished = false;
		expect(run_chain(engine, program, 1, finished) == blocks && finished,
			"pass " + std::to_string(pass) + " of the long chain");
	}
	expect(engine.code_buffer_wraps() > 0,
		"the chain did not fill the geometry's pool");
	expect(engine.code_buffer_restarts() == 0,
		"a pool of a fixed size has no restarts");
	expect(uml::testing::retirement_follows_the_wire(retired_before,
			owner::testing::retirement_attempts()),
		"no written page of the compiled code was given back");
	const auto counters = engine.code_memory_counters();
	std::printf("long chain: %llu segments given up, %llu ranges of written pages given back "
		"in %u calls\n",
		static_cast<unsigned long long>(engine.code_buffer_wraps()),
		static_cast<unsigned long long>(counters.retired_ranges),
		owner::testing::retirement_attempts() - retired_before);
	expect(counters.retired_ranges > 0, "no range of written pages was retired");
	/* The pages whose every unit went with a segment are counted no more. */
	expect(engine.code_page_storage().released_pages > 0,
		"segments were given up and no pages were given back");
	/* What it wrote is mostly given back: at most the threshold, and a page
	 * of each range, waits. */
	expect(engine.space_count() == 1, "one address space, one context");
	/* A dispatch counts the wraps before it, so one more that stops at the
	 * second instruction counts every wrap there has been. */
	const auto wraps = engine.code_buffer_wraps();
	uml::cpu::InterruptToken interrupt{};
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	(void)engine.run(cpu, program.memory, {
		.generation = 1,
		.instruction_budget = 2,
		.execution_context = nullptr,
		.interrupt = &interrupt,
		.orders_stores = false,
	});
	const auto counted = counted_since(start);
	expect(engine.code_buffer_wraps() == wraps && counted.wrapped == wraps &&
			counted.made >= blocks && counted.evicted == 0 && counted.lost == 0,
		"the counts of an engine whose buffer started over: " +
			std::to_string(counted.wrapped) + " of " + std::to_string(wraps) +
			" wraps");
}

/* `pages` blocks of `add eax, 1; jmp next`, each on a page of its own, the
 * last ending in `syscall`: every block makes its engine count one more guest
 * page. */
void build_page_chain(Program &program, std::size_t pages)
{
	program.blocks = pages;
	constexpr std::size_t page = 4096;
	std::byte *const code = program.memory.add_region(code_base, pages * page, true);
	for (std::size_t block = 0; block != pages; ++block) {
		std::byte *const at = code + block * page;
		const std::uint8_t add[] = {0x83, 0xc0, 0x01};
		std::memcpy(at, add, sizeof add);
		if (block + 1 == pages) {
			const std::uint8_t end[] = {0x0f, 0x05};
			std::memcpy(at + 3, end, sizeof end);
		} else {
			/* To the next page: 4096 - (3 + 5) bytes past the jump. */
			const std::uint8_t jump[] = {0xe9, 0xf8, 0x0f, 0x00, 0x00};
			std::memcpy(at + 3, jump, sizeof jump);
		}
	}
}

/* The most a run of the page chain held at a dispatch boundary. */
struct ChainStorage final {
	bool finished{};
	std::size_t limit{};
	std::size_t dispatch_pages{};
	std::size_t most_pages{};
	std::size_t most_entries{};
	jit::FexEngine::CodePageStorage last{};
	std::uint64_t wraps{};
	/* The full invalidations applied, and what the engine counted for the
	 * session record. */
	std::uint64_t invalidations{};
	uml::platform::X86JitFigures counted{};
};

/* Runs the chain of 20000 pages, a page for each block, in dispatches of 2000
 * instructions to its system call, and measures what the engine holds for the
 * pages at every boundary. With `invalidate` the guest changes code between
 * the dispatches in a way the bounded change history cannot name (a program
 * that keeps rewriting its own code), so the space drops every translation
 * (apply_changes with all_code) before each. */
ChainStorage run_page_chain(bool invalidate)
{
	const auto geometry = *jit::published_jit_cache_geometry();
	constexpr std::size_t pages = 20000;
	constexpr std::size_t dispatch_instructions = 2000;
	ChainStorage chain;
	/* A dispatch of this many instructions counts at most one page for each
	 * block it runs: two instructions. */
	chain.dispatch_pages = dispatch_instructions / 2 + 2;
	chain.limit = jit::maximum_tracked_pages_for(geometry.code_pool_bytes);
	expect(chain.limit != 0 && chain.limit + chain.dispatch_pages < pages,
		"the chain has no more pages than a context may count");
	Program program;
	build_page_chain(program, pages);
	every_generation_live = true;
	auto options = jit::engine_options_for(geometry);
	options.generation_live = &generation_live;
	const auto start = uml::platform::x86JitReading().figures;
	jit::FexEngine engine{uml::platform::apple::probed_host_capabilities(), options};
	expect(engine.maximum_tracked_pages() == chain.limit,
		"the engine's limit is not the geometry's");
	std::uint64_t code_sequence = 1;
	engine.apply_changes(1, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = code_sequence}, false);
	const auto measure = [&] {
		const auto storage = engine.code_page_storage();
		chain.most_pages = std::max(chain.most_pages, storage.space_pages);
		chain.most_entries = std::max(chain.most_entries, storage.registry_entries);
	};
	uml::cpu::InterruptToken interrupt{};
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	for (std::size_t runs = 0; runs != pages; ++runs) {
		const auto result = engine.run(cpu, program.memory, {
			.generation = 1,
			.instruction_budget = dispatch_instructions,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		});
		measure();
		if (result.execution.reason == uml::cpu::ExitReason::system_call) {
			chain.finished = true;
			break;
		}
		if (result.execution.reason != uml::cpu::ExitReason::instruction_budget)
			break;
		if (invalidate) {
			engine.apply_changes(1, x86_64::ExecutionMode::long64,
				{.mapping_sequence = 1, .code_sequence = ++code_sequence,
					.all_code = true}, false);
			++chain.invalidations;
			measure();
		}
	}
	chain.finished = chain.finished && cpu.gpr(x86_64::Register::rax) == pages;
	chain.last = engine.code_page_storage();
	chain.wraps = engine.code_buffer_wraps();
	chain.counted = counted_since(start);
	return chain;
}

/* More guest pages than a context may count, through many dispatches: the
 * pages the contexts count and the entries their registries keep stay under
 * the limit the geometry charges (one dispatch's worth over it), because a
 * context that counts more drops everything it translated at the next
 * dispatch and gives its pages back. (The buffer does not start over in this
 * chain; the row that wraps it is the long chain above.) */
void an_engine_gives_back_the_pages_it_counted_past_its_limit()
{
	const auto chain = run_page_chain(false);
	std::printf("page chain: limit %zu; most counted %zu, most registry "
		"entries %zu, %llu gave-backs, %llu buffer wraps\n",
		chain.limit, chain.most_pages, chain.most_entries,
		static_cast<unsigned long long>(chain.last.reclaims),
		static_cast<unsigned long long>(chain.wraps));
	expect(chain.finished, "the page chain ran to its system call");
	expect(chain.last.reclaims > 0, "no space ever gave its pages back");
	/* Each time it gave them back it lost its translations, with them the
	 * block it had compiled last and not yet run, which was made again. */
	expect(chain.wraps == 0 && chain.counted.lost == chain.last.reclaims &&
			chain.counted.wrapped == 0 &&
			chain.counted.made == 20000 + chain.counted.lost,
		"the counts of an engine past its page limit: " +
			std::to_string(chain.counted.lost) + " lost, " +
			std::to_string(chain.counted.made) + " made");
	expect(chain.most_pages <= chain.limit + chain.dispatch_pages,
		"a space counted more pages than the limit its buffer is charged for");
	expect(chain.most_entries <= chain.limit + chain.dispatch_pages,
		"a registry kept more entries than the limit its buffer is charged for");
	expect(chain.last.space_pages <= chain.limit + chain.dispatch_pages &&
			chain.last.registry_entries <= chain.limit + chain.dispatch_pages,
		"the storage at the end is over the limit");
}

/* A chain whose blocks are each on a page of their own and translate to more
 * than the pool's bytes for a tracked page, in the smallest pool: segment
 * turns give the pages back before the limit above is reached, and the
 * registry gives back the entries they leave idle then. */
void an_engine_trims_its_registry_as_its_pool_turns()
{
	constexpr std::size_t pages = 2000;
	constexpr std::size_t page = 4096;
	constexpr std::size_t loads = 16;
	constexpr std::uint32_t data = 0x2000000;
	constexpr std::size_t dispatch_instructions = 500;
	Program program;
	program.blocks = pages;
	std::byte *const code = program.memory.add_region(code_base, pages * page, true);
	program.memory.add_region(data, page, false);
	for (std::size_t block = 0; block != pages; ++block) {
		std::byte *at = code + block * page;
		for (std::size_t load = 0; load != loads; ++load) {
			const std::uint8_t mov[] = {0x8b, 0x1c, 0x25}; /* mov ebx, [data] */
			std::memcpy(at, mov, sizeof mov);
			std::memcpy(at + sizeof mov, &data, sizeof data);
			at += sizeof mov + sizeof data;
		}
		const std::uint8_t add[] = {0x83, 0xc0, 0x01};
		std::memcpy(at, add, sizeof add);
		at += sizeof add;
		if (block + 1 == pages) {
			const std::uint8_t end[] = {0x0f, 0x05};
			std::memcpy(at, end, sizeof end);
		} else {
			const auto distance = static_cast<std::uint32_t>(
				page - (loads * 7 + sizeof add + 5));
			*at = std::byte{0xe9};
			std::memcpy(at + 1, &distance, sizeof distance);
		}
	}
	every_generation_live = true;
	auto options = jit::engine_options_for(*jit::published_jit_cache_geometry());
	options.generation_live = &generation_live;
	options.code_pool_bytes = options.code_pool_start_bytes = 64U * 1024U;
	jit::FexEngine engine{uml::platform::apple::probed_host_capabilities(), options};
	const auto limit = jit::maximum_tracked_pages_for(options.code_pool_bytes);
	engine.apply_changes(1, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::cpu::InterruptToken interrupt{};
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	bool finished = false;
	std::size_t most_entries = 0;
	for (std::size_t runs = 0; runs != pages && !finished; ++runs) {
		const auto result = engine.run(cpu, program.memory, {
			.generation = 1,
			.instruction_budget = dispatch_instructions,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		});
		most_entries = std::max(most_entries, engine.code_page_storage().registry_entries);
		finished = result.execution.reason == uml::cpu::ExitReason::system_call;
		if (!finished && result.execution.reason != uml::cpu::ExitReason::instruction_budget)
			break;
	}
	const auto storage = engine.code_page_storage();
	std::printf("turning page chain: limit %zu; most registry entries %zu, %llu pages "
		"given back, %llu segments given up\n",
		limit, most_entries, static_cast<unsigned long long>(storage.released_pages),
		static_cast<unsigned long long>(engine.code_buffer_wraps()));
	expect(finished && cpu.gpr(x86_64::Register::rax) == pages,
		"the turning page chain ran to its system call");
	expect(storage.reclaims == 0 && storage.released_pages > pages / 2,
		"the pages left with the segments, not by the limit");
	/* The entries the trim leaves: up to its share of each stripe, the pages
	 * the pool still holds, and what one boundary adds. */
	expect(most_entries <= 3 * limit,
		"a registry kept an entry for the pages whose code is gone: " +
			std::to_string(most_entries));
}

/* The same chain under a guest that changes code past the bounded history
 * before every dispatch: each full invalidation gives the pages the space
 * counted back, so the space never counts more than the limit and the
 * reclaim above never fires. The registry's entries for the pages go idle at
 * that boundary and are given back there, or they would grow with every page
 * the guest ever ran. */
void an_engine_trims_its_registry_across_full_code_invalidations()
{
	const auto chain = run_page_chain(true);
	std::printf("page chain with full invalidations: limit %zu; most counted "
		"%zu, most registry entries %zu, %llu gave-backs\n",
		chain.limit, chain.most_pages, chain.most_entries,
		static_cast<unsigned long long>(chain.last.reclaims));
	expect(chain.finished, "the page chain ran to its system call");
	/* Every invalidation found translations to lose, the block compiled
	 * last among them. */
	expect(chain.invalidations != 0 &&
			chain.counted.lost == chain.invalidations &&
			chain.counted.made == 20000 + chain.counted.lost,
		"the counts of an engine whose code changed past the history: " +
			std::to_string(chain.counted.lost) + " lost of " +
			std::to_string(chain.invalidations) + ", " +
			std::to_string(chain.counted.made) + " made");
	expect(chain.most_pages <= chain.limit + chain.dispatch_pages,
		"a space counted more pages than the limit its buffer is charged for");
	expect(chain.most_entries <= chain.limit + chain.dispatch_pages,
		"full invalidations left the registry more entries than the limit its "
		"buffer is charged for");
	expect(chain.last.registry_entries <= chain.limit + chain.dispatch_pages,
		"the registry at the end is over the limit");
}

/* An engine with a translated code store times one in 64 of its requests to
 * it. This memory holds no frame, so nothing is placed and every
 * block is a request. */
void an_engine_times_its_store_requests()
{
	const auto geometry = *jit::published_jit_cache_geometry();
	constexpr std::size_t blocks = 320;
	Program program;
	build_chain(program, blocks);
	every_generation_live = true;
	jit::TranslatedCodeStore store;
	auto options = jit::engine_options_for(geometry);
	options.generation_live = &generation_live;
	options.translated_store = &store;
	const auto start = uml::platform::x86JitReading().figures;
	jit::FexEngine engine{uml::platform::apple::probed_host_capabilities(), options};
	bool finished = false;
	expect(run_chain(engine, program, 1, finished) == blocks && finished,
		"the chain with a store");
	const auto counted = counted_since(start);
	expect(uml::platform::x86JitReading().timed && counted.made == blocks &&
			counted.placed == 0 && counted.timedNs != 0,
		"the counts of an engine with a store: " + std::to_string(counted.made) +
			" made, " + std::to_string(counted.timedNs) + " ns");
}

/* The region's blocks are the engine's until it ends, and then the next
 * engine's: a second engine runs the same program under the same budget. */
void a_second_engine_takes_the_blocks_the_first_gave_back()
{
	const auto geometry = *jit::published_jit_cache_geometry();
	Program program;
	build_chain(program, 3);
	every_generation_live = true;
	for (unsigned engine_number = 0; engine_number != 3; ++engine_number) {
		expect(jit::acquire_jit_executor(), "the engine was not admitted");
		{
			auto options = jit::engine_options_for(geometry);
			options.generation_live = &generation_live;
			jit::FexEngine engine{
				uml::platform::apple::probed_host_capabilities(), options};
			for (unsigned long generation = 1; generation <= 9; ++generation) {
				bool finished = false;
				expect(run_chain(engine, program, generation, finished) == 3 &&
						finished,
					"a chain under the budget's region");
			}
		}
		jit::release_jit_executor();
	}
}

#endif

} // namespace

int main()
{
	written_pages_merge_and_round_to_granules();
	written_pages_hold_a_bounded_number_of_ranges();
	written_pages_drop_the_granules_of_a_block();
	a_block_released_is_kept_and_served_again();
	written_pages_are_given_back_once_enough_are_written();
	a_block_the_owner_takes_back_is_no_longer_given_back();
#if UML_X86_JIT_REGION
	a_published_budget_prepares_the_region_and_admits_its_engines();
	an_engine_keeps_no_more_contexts_than_the_geometry_allows();
	an_engine_runs_more_code_than_its_pool_and_lookup_cache_hold();
	an_engine_gives_back_the_pages_it_counted_past_its_limit();
	an_engine_trims_its_registry_across_full_code_invalidations();
	an_engine_trims_its_registry_as_its_pool_turns();
	an_engine_times_its_store_requests();
	a_second_engine_takes_the_blocks_the_first_gave_back();
#endif
	if (failures != 0) {
		std::printf("%d failures\n", failures);
		return 1;
	}
	std::puts("x86-64 JIT code memory: ok");
	return 0;
}

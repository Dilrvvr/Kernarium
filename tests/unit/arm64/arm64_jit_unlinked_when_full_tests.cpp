// SPDX-License-Identifier: GPL-2.0-or-later
/* What the JIT executor does when its table of link records (or of indirect
 * sites) cannot take the block it is about to store:
 *
 * - an executor of the second A64 backend (v2), whose tables the geometry
 *   divides because its legacy blocks leave unlinked when they are full,
 *   stores the block with the records that fit and runs it through the
 *   dispatcher where they do not, in the A32 and T32 entries. No record is
 *   made later: records go only with the cache. A full table alone recycles
 *   nothing, the direct table's and the indirect one's, nor does the block
 *   that asks for the most records a block can. It takes warm entries into
 *   the blocks the direct table left without a record to recycle the cache,
 *   as many as the limit, counted anew after every clear of it;
 * - the native v2 A64 entry recovers using its own table and arena;
 * - an executor of the legacy backend alone recycles the whole cache and
 *   counts the reset as the table's, whichever entry ran into it;
 * - a full arena recycles the cache, whatever the tables hold.
 *
 * A program is a chain of blocks, each a few instructions and a direct (or an
 * indirect) branch to the next, so every block asks the table for a record
 * of its own and one for its target. The tables are capped through the
 * diagnostics options, which is how a test fills them. */
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "platform/jit_link_figures.hpp"
#include "memory/static_guest_memory.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace key = uml::cpu::arm64::aarch32;
using uml::cpu::EngineEvent;
using arm64::JitExecutor;
using arm64::JitExecutorDiagnosticsOptions;
using arm64::JitExecutorOptions;
using uml::memory::StaticGuestMemory;

constexpr std::uint32_t code_base = 0x00f0'0000U;
constexpr std::uint32_t data_base = 0x00f8'0000U;
/* A block holds at most five words, so the chain's blocks lie 32 bytes
 * apart and a branch to the next one is a fixed distance. */
constexpr std::uint32_t stride = 32;
constexpr std::size_t blocks = 20;
enum class Isa { a64, a32, t32 };
/* How a block leaves: a direct branch to the next block, or an indirect one
 * whose target a register advances by a stride each time. An exclusive chain
 * (A32) has every third block begin with a load-exclusive and end its run at
 * the store-exclusive that follows, then leave by a direct branch. */
enum class Flavor { direct, indirect, exclusive };

[[nodiscard]] const char *name(Isa isa) noexcept
{
	return isa == Isa::a64 ? "A64" : isa == Isa::a32 ? "A32" : "T32";
}


/* The code of the chain, in a generation of its own. Every block adds one
 * to r0 (x0), and the last ends with a system call. */
class Chain final {
public:
	Chain(unsigned long generation, Isa isa, Flavor flavor,
	      std::size_t count = blocks)
		: generation_{generation}, isa_{isa}, flavor_{flavor}, count_{count},
		  backing_{(count * stride + DARWIN_UML_GUEST_PAGE_SIZE - 1) /
			   DARWIN_UML_GUEST_PAGE_SIZE},
		  mapping_{generation, code_base, backing_,
			   (count * stride + DARWIN_UML_GUEST_PAGE_SIZE - 1) /
				   DARWIN_UML_GUEST_PAGE_SIZE}
	{
		if (flavor_ == Flavor::exclusive) {
			data_backing_.emplace(1);
			data_mapping_.emplace(generation, data_base, *data_backing_, 1,
					      PROT_READ | PROT_WRITE, false);
		}
		for (std::size_t index = 0; index < count_; ++index)
			write_block(index, 1);
	}

	/* Block `index` with its add adding `step`, a change to guest code that
	 * the address space publishes. */
	void write_block(std::size_t index, std::uint32_t step)
	{
		const auto words = block_words(index, step);
		const auto address = std::size_t{stride} * index;
		for (std::size_t word = 0; word < words.size(); ++word) {
			if (isa_ == Isa::t32) {
				const auto half = static_cast<std::uint16_t>(words[word]);
				backing_.put(address + 2U * word,
					     std::as_bytes(std::span{&half, 1}));
			} else {
				backing_.put32(address + 4U * word, words[word]);
			}
		}
		require(darwin_uml_static_vm_invalidate_code_generation(
				generation_, code_base + address, stride) == 0);
	}

	/* The guest instructions block `index` retires on its way out. */
	[[nodiscard]] std::size_t retired(std::size_t index) const
	{
		return block_words(index, 1).size();
	}

	/* Whether block `index` is a fused exclusive run. */
	[[nodiscard]] bool exclusive_run(std::size_t index) const
	{
		return flavor_ == Flavor::exclusive && index + 1 != count_ &&
		       index % 3 == 1;
	}

	[[nodiscard]] arm64::CpuState task() const
	{
		arm64::CpuState cpu{};
		cpu.registers[6] = data_base;
		if (isa_ == Isa::a64) {
			cpu.pc = code_base;
			cpu.registers[5] = code_base;
			return cpu;
		}
		cpu.a32 = 1;
		if (isa_ == Isa::t32) {
			cpu.pc = key::t32_key(code_base);
			cpu.registers[5] = code_base | 1U;
		} else {
			cpu.pc = key::a32_key(code_base);
			cpu.registers[5] = code_base;
		}
		return cpu;
	}

	/* The word the exclusive runs count in. */
	[[nodiscard]] std::uint32_t counter() const
	{
		std::uint32_t value = 0;
		data_backing_->get(0, std::as_writable_bytes(std::span{&value, 1}));
		return value;
	}
	void reset_counter() { data_backing_->put32(0, 0); }

	[[nodiscard]] Isa isa() const noexcept { return isa_; }
	[[nodiscard]] Flavor flavor() const noexcept { return flavor_; }
	[[nodiscard]] std::size_t count() const noexcept { return count_; }
	[[nodiscard]] unsigned long generation() const noexcept
	{
		return generation_;
	}

private:
	/* The instructions of a block: words, or halfwords for T32. */
	[[nodiscard]] std::vector<std::uint32_t> block_words(
		std::size_t index, std::uint32_t step) const
	{
		const bool last = index + 1 == count_;
		std::vector<std::uint32_t> words;
		switch (isa_) {
		case Isa::a64:
			words.push_back(0xd503'201fU); // nop
			words.push_back(0x9100'0000U | (step << 10)); // add x0, x0, #step
			if (last) {
				words.push_back(0xd400'0001U); // svc #0
			} else if (flavor_ == Flavor::direct) {
				words.push_back(0x1400'0006U); // b +24
			} else {
				words.push_back(0x9100'80a5U); // add x5, x5, #32
				words.push_back(0xd61f'00a0U); // br x5
			}
			break;
		case Isa::a32:
			if (exclusive_run(index)) {
				/* An increment that retries when its store fails, as a
				 * guest's does: a TLB refill between the two ends the
				 * host's monitor. */
				words.push_back(0xe196'2f9fU); // ldrex r2, [r6]
				words.push_back(0xe282'2001U); // add r2, r2, #1
				words.push_back(0xe186'3f92U); // strex r3, r2, [r6]
				words.push_back(0xe353'0000U); // cmp r3, #0
				words.push_back(0x1aff'fffaU); // bne -24 (the ldrex)
			}
			words.push_back(0xe280'0000U | step); // add r0, r0, #step
			if (last) {
				words.push_back(0xef00'0000U); // svc #0
			} else if (flavor_ == Flavor::indirect) {
				words.push_back(0xe285'5020U); // add r5, r5, #32
				words.push_back(0xe12f'ff15U); // bx r5
			} else if (exclusive_run(index)) {
				words.push_back(0xea00'0000U); // b +0
			} else {
				words.push_back(0xea00'0005U); // b +20
			}
			break;
		case Isa::t32:
			words.push_back(0x3000U | step); // adds r0, #step
			if (last) {
				words.push_back(0xdf00U); // svc #0
			} else if (flavor_ == Flavor::direct) {
				words.push_back(0xe00dU); // b +26
			} else {
				words.push_back(0x3520U); // adds r5, #32
				words.push_back(0x4728U); // bx r5
			}
			break;
		}
		return words;
	}

	unsigned long generation_;
	Isa isa_;
	Flavor flavor_;
	std::size_t count_;
	JitBacking backing_;
	JitMapping mapping_;
	std::optional<JitBacking> data_backing_;
	std::optional<GenerationMapping> data_mapping_;
};

[[nodiscard]] JitExecutor make_executor(
	std::optional<std::size_t> direct_links,
	std::optional<std::size_t> indirect_links = std::nullopt,
	std::size_t arena = 0)
{
	return JitExecutor{
		JitExecutorOptions{},
		JitExecutorDiagnosticsOptions{
			.code_arena_size = arena,
			.direct_link_capacity = direct_links,
			.indirect_link_capacity = indirect_links,
		}};
}

/* The entries one pass takes: how many guest instructions each retired. */
struct Pass final {
	std::vector<std::size_t> entries;
	EngineEvent event{};
	std::uint64_t pc{};
};

/* A run of the executor: the entries of one pass belong to it, as the
 * entries of a vCPU's run do, so that a pending indirect branch trains its
 * site at the next entry. */
class Execution final {
public:
	Execution(JitExecutor &executor, unsigned long generation,
		  const arm64::CpuState &cpu)
		: executor_{executor}
	{
		require(executor_.begin_execution(generation, cpu.pc));
	}
	Execution(JitExecutor &executor, const Chain &chain,
		  const arm64::CpuState &cpu)
		: Execution{executor, chain.generation(), cpu}
	{
	}
	~Execution() { executor_.end_execution(); }
	Execution(const Execution &) = delete;
	Execution &operator=(const Execution &) = delete;

private:
	JitExecutor &executor_;
};

/* One entry into `executor`, through the A64 or the AArch32 block entry the
 * chain's ISA selects. */
[[nodiscard]] std::size_t enter(JitExecutor &executor,
	StaticGuestMemory &memory, const Chain &chain, arm64::CpuState &cpu,
	EngineEvent &event)
{
	std::size_t executed = 0;
	event = chain.isa() == Isa::a64 ?
		executor.run_block(cpu, memory, chain.generation(), executed) :
		executor.run_a32_block(cpu, memory, chain.generation(), executed);
	return executed;
}

/* The chain from its first block to its system call; `added` is what r0 (x0)
 * holds at the end. */
[[nodiscard]] Pass run_pass(JitExecutor &executor, StaticGuestMemory &memory,
	Chain &chain, std::uint64_t added = 0)
{
	if (added == 0)
		added = chain.count();
	Pass pass;
	auto cpu = chain.task();
	if (chain.flavor() == Flavor::exclusive)
		chain.reset_counter();
	const Execution execution{executor, chain, cpu};
	for (std::size_t entry = 0; entry < 8U * chain.count(); ++entry) {
		const auto executed = enter(executor, memory, chain, cpu, pass.event);
		pass.entries.push_back(executed);
		if (pass.event == EngineEvent::system_call) {
			require(cpu.registers[0] == added,
				"the chain computed another value");
			pass.pc = cpu.pc;
			return pass;
		}
		require(pass.event == EngineEvent::continued);
	}
	require(false, "a chain did not reach its system call");
	return pass;
}


/* The entries of a warm pass when `linked` blocks chain from the first and
 * the rest are entered one by one: the table that ran out of records leaves
 * every later block (its exit, its own record, or both) unlinked. */
[[nodiscard]] std::vector<std::size_t> entries_with(const Chain &chain,
	std::size_t linked)
{
	std::vector<std::size_t> entries{0};
	for (std::size_t index = 0; index < linked; ++index)
		entries.front() += chain.retired(index);
	for (std::size_t index = linked; index < chain.count(); ++index)
		entries.push_back(chain.retired(index));
	return entries;
}

/* A pass over a chain whose blocks nothing has compiled: each entry compiles
 * the block it reaches and runs it, since the successor's record has no
 * entry yet. */
void require_cold(const Pass &pass, const Chain &chain)
{
	require(pass.entries.size() == chain.count(),
		"a cold chain took other entries than one for each block");
	for (std::size_t index = 0; index < chain.count(); ++index)
		require(pass.entries[index] == chain.retired(index),
			"a cold entry ran other instructions than its block");
}

/* The table of records is full: the blocks that find no room for their
 * records are stored all the same, run through the dispatcher, and are never
 * linked later, while the records the table has go on serving the blocks
 * that hold them. */
void a_full_link_table_stores_blocks_unlinked(Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	Chain chain{generation, isa, Flavor::direct};
	auto executor = make_executor(capacity);
	StaticGuestMemory memory;
	const auto check_aarch32_pc = [isa](const Pass &pass) {
		const auto terminal = code_base + (blocks - 1U) * stride;
		if (isa == Isa::a64)
			return;
		const auto expected = isa == Isa::t32 ?
			key::t32_key(terminal + 4U) : key::a32_key(terminal + 8U);
		require(pass.pc == expected, "linkless AArch32 did not resume after its SVC");
	};
	const auto first = run_pass(executor, memory, chain);
	require_cold(first, chain);
	check_aarch32_pc(first);
	const auto cold = executor.cache_validation_diagnostics();
	require(cold.translations == blocks, "a block was translated again");
	require(cold.link_table_resets == 0 && cold.arena_resets == 0,
		"a full link table recycled the cache");
	/* The first eight keys have records, and a block's exit needs the record
	 * of the next one: the exit of the eighth block and every later block
	 * have none, and the blocks after the eighth have none of their own. */
	require(cold.target_link_refusals == blocks - capacity,
		"the blocks without a record of their own were not counted");
	require(cold.direct_link_refusals == blocks - capacity,
		"the exits without a record were not counted");
	require(cold.direct_link_table_high_water == capacity);
	for (unsigned round = 0; round < 3; ++round) {
		const auto pass = run_pass(executor, memory, chain);
		require(pass.entries == entries_with(chain, capacity),
			"the chain did not end where the records ran out");
		check_aarch32_pc(pass);
	}
	const auto warm = executor.cache_validation_diagnostics();
	require(warm.translations == blocks && warm.link_table_resets == 0 &&
			warm.arena_resets == 0 &&
			warm.target_link_refusals == cold.target_link_refusals,
		"a warm pass made links or recycled the cache");
	std::printf("a full link table stores %s blocks unlinked\n", name(isa));
}

[[nodiscard]] JitExecutor make_limited_executor(std::size_t direct_links,
	std::uint64_t limit)
{
	return JitExecutor{JitExecutorOptions{},
		JitExecutorDiagnosticsOptions{
			.direct_link_capacity = direct_links,
			.a32_unlinked_hit_limit = limit,
		}};
}

/* Every warm entry into a block without a record is a round trip through the
 * dispatcher. Below the limit nothing changes; the entry that reaches it
 * recycles the cache, which stores the block again, and the entries count
 * anew from there, so that the next recycle is as far away as the first. */
void warm_unlinked_blocks_recycle_the_cache(Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	/* A warm pass enters the blocks past the table's records one by one,
	 * all but the first entry into a block without one. */
	constexpr std::uint64_t per_pass = blocks - capacity;
	constexpr std::uint64_t limit = 3 * per_pass;
	Chain chain{generation, isa, Flavor::direct};
	auto executor = make_limited_executor(capacity, limit);
	StaticGuestMemory memory;
	const auto before = uml::platform::jitLinkFigures();
	const auto recycles = [&] {
		return executor.cache_validation_diagnostics().link_table_resets;
	};
	require_cold(run_pass(executor, memory, chain), chain);
	for (unsigned round = 0; round < 2; ++round) {
		const auto pass = run_pass(executor, memory, chain);
		require(pass.entries == entries_with(chain, capacity),
			"the chain did not end where the records ran out");
		require(recycles() == 0 &&
				executor.cache_validation_diagnostics().translations ==
					blocks,
			"the cache was recycled before the limit");
	}
	require(run_pass(executor, memory, chain).entries ==
			entries_with(chain, capacity),
		"the pass that reaches the limit ran other entries");
	require(recycles() == 1 &&
			executor.cache_validation_diagnostics().translations ==
				blocks + 1,
		"the entry that reached the limit did not recycle the cache once");
	auto figures = uml::platform::jitLinkFigures();
	require(figures.recycles - before.recycles == 1 &&
			figures.unlinkedHits - before.unlinkedHits == limit,
		"the process's totals did not count the recycle and its entries");
	/* The blocks translate again, after the one that was retried: its
	 * record is the table's first, so the table runs out a block earlier,
	 * and the last block, which has one, is entered from the block before
	 * it. */
	require(run_pass(executor, memory, chain).event ==
			EngineEvent::system_call,
		"the recycled cache did not run the chain");
	const auto warm = run_pass(executor, memory, chain);
	require(warm.entries.size() == per_pass + 1,
		"the recycled cache did not hand out its records again");
	require(recycles() == 1, "the cache was recycled again at once");
	require(run_pass(executor, memory, chain).event ==
			EngineEvent::system_call &&
		recycles() == 1,
		"the cache was recycled before the limit again");
	require(run_pass(executor, memory, chain).event ==
			EngineEvent::system_call &&
		recycles() == 2,
		"the second limit did not recycle the cache");
	figures = uml::platform::jitLinkFigures();
	require(figures.recycles - before.recycles == 2 &&
			figures.unlinkedHits - before.unlinkedHits == 2 * limit,
		"the process's totals did not count the second recycle");
	require(executor.cache_validation_diagnostics().arena_resets == 0,
		"the arena was full");
	std::printf("warm unlinked %s blocks recycle the cache at the limit\n",
		name(isa));
}

/* Runs warm passes of `chain`, whose records ran out, until `hits` more
 * entries have gone into blocks without one: every entry of a warm pass but
 * the first, which runs the linked blocks. The last pass may end early. */
void enter_unlinked(JitExecutor &executor, StaticGuestMemory &memory,
	Chain &chain, std::uint64_t hits)
{
	while (hits != 0) {
		auto cpu = chain.task();
		const Execution execution{executor, chain, cpu};
		EngineEvent event{};
		(void)enter(executor, memory, chain, cpu, event);
		require(event == EngineEvent::continued,
			"the first entry of a warm pass ran the whole chain");
		for (; hits != 0 && event != EngineEvent::system_call; --hits)
			(void)enter(executor, memory, chain, cpu, event);
	}
}

/* The process's totals follow the entries a batch at a time, and a recycle
 * of the cache, whatever caused it, adds the rest and starts the count
 * anew. */
void unlinked_entries_are_published_and_counted_anew(
	Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	constexpr std::uint64_t batch = 4096;
	/* One entry past a batch, and a limit a little further off. */
	constexpr std::uint64_t counted = batch + 1;
	constexpr std::uint64_t limit = counted + 1000;
	Chain filler{generation, isa, Flavor::direct, 240};
	Chain chain{generation + 1, isa, Flavor::direct};
	auto executor = JitExecutor{JitExecutorOptions{},
		JitExecutorDiagnosticsOptions{
			.code_arena_size = 16U * 1024U,
			.direct_link_capacity = capacity,
			.a32_unlinked_hit_limit = limit,
		}};
	StaticGuestMemory memory;
	const auto before = uml::platform::jitLinkFigures();
	const auto published = [&] {
		return uml::platform::jitLinkFigures().unlinkedHits -
		       before.unlinkedHits;
	};
	const auto recycles = [&] {
		return executor.cache_validation_diagnostics().link_table_resets;
	};
	require_cold(run_pass(executor, memory, chain), chain);
	enter_unlinked(executor, memory, chain, counted);
	require(published() == batch,
		"the totals did not take the first batch of entries alone");

	/* Another address space runs until the arena fills. */
	auto cpu = filler.task();
	EngineEvent event{};
	{
		const Execution execution{executor, filler, cpu};
		for (std::size_t entry = 0;
		     executor.cache_validation_diagnostics().arena_resets == 0;
		     ++entry) {
			require(entry < 8U * filler.count(), "the arena never filled");
			(void)enter(executor, memory, filler, cpu, event);
			require(event == EngineEvent::continued,
				"the filler's blocks ended other than by a branch");
		}
	}
	require(published() == counted && recycles() == 0 &&
			uml::platform::jitLinkFigures().recycles == before.recycles,
		"the arena's recycle did not add the rest of the entries");

	require_cold(run_pass(executor, memory, chain), chain);
	enter_unlinked(executor, memory, chain, limit - 1);
	require(recycles() == 0,
		"the entries from before the arena filled still counted");
	enter_unlinked(executor, memory, chain, 1);
	require(recycles() == 1 && published() == counted + limit &&
			uml::platform::jitLinkFigures().recycles -
					before.recycles == 1,
		"a whole limit after the arena filled did not recycle the cache");
	require(executor.cache_validation_diagnostics().arena_resets == 1,
		"the arena filled again");
	std::printf("unlinked %s entries are published and counted anew\n",
		name(isa));
}

/* Entries into blocks that have their records count for nothing, and neither
 * do those of a table that holds no record at all (the linkless tiers). */
void entries_the_table_cannot_help_recycle_nothing(
	Isa isa, unsigned long generation)
{
	for (const std::size_t capacity : {std::size_t{64}, std::size_t{0}}) {
		Chain chain{generation, isa, Flavor::direct};
		auto executor = make_limited_executor(capacity, 1);
		StaticGuestMemory memory;
		const auto before = uml::platform::jitLinkFigures();
		require_cold(run_pass(executor, memory, chain), chain);
		for (unsigned round = 0; round < 3; ++round)
			(void)run_pass(executor, memory, chain);
		const auto cache = executor.cache_validation_diagnostics();
		const auto after = uml::platform::jitLinkFigures();
		require(cache.translations == blocks &&
				cache.link_table_resets == 0 && cache.arena_resets == 0 &&
				after.recycles == before.recycles &&
				after.unlinkedHits == before.unlinkedHits,
			"entries the table cannot help recycled the cache");
		generation += 1;
	}
	std::printf("%s entries the table cannot help recycle nothing\n",
		name(isa));
}

/* A block that opens with a load-exclusive it cannot fuse is never a link
 * target, record or not: the dispatcher enters it either way, so its entries
 * count for nothing. The table's two records go to the block at the start and
 * its target, the system call, which leaves the exclusive block before it
 * without one. */
void entries_into_a_block_nothing_links_to_recycle_nothing(
	unsigned long generation)
{
	JitBacking backing{1};
	JitMapping mapping{generation, code_base, backing, 1};
	backing.put32(0, 0xea00'0007U); // b +36, to the svc
	backing.put32(32, 0xe196'2f9fU); // ldrex r2, [r6], which falls through
	backing.put32(36, 0xef00'0000U); // svc #0
	require(darwin_uml_static_vm_invalidate_code_generation(
			generation, code_base, DARWIN_UML_GUEST_PAGE_SIZE) == 0);
	JitBacking data{1};
	GenerationMapping data_mapping{generation, data_base, data, 1,
		PROT_READ | PROT_WRITE, false};
	auto executor = make_limited_executor(2, 1);
	StaticGuestMemory memory;
	const auto run = [&](std::uint32_t from) {
		arm64::CpuState cpu{};
		cpu.a32 = 1;
		cpu.registers[6] = data_base;
		cpu.pc = key::a32_key(from);
		const Execution execution{executor, generation, cpu};
		EngineEvent event{};
		for (std::size_t entry = 0;
		     entry < 8 && event != EngineEvent::system_call; ++entry) {
			std::size_t executed = 0;
			event = executor.run_a32_block(cpu, memory, generation,
						       executed);
		}
		require(event == EngineEvent::system_call,
			"the program did not reach its system call");
	};
	for (unsigned round = 0; round < 4; ++round) {
		run(code_base);
		run(code_base + 32);
	}
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.translations == 3 && cache.link_table_resets == 0 &&
			cache.target_link_refusals == 1,
		"a block nothing links to recycled the cache");
	std::printf("a block nothing links to recycles nothing\n");
}

/* An indirect branch whose site found no room runs as an unlinked exit: the
 * dispatcher takes the target, whose block is never entered through the
 * site. */
void a_full_indirect_table_stores_blocks_unlinked(
	Isa isa, unsigned long generation)
{
	constexpr std::size_t sites = 3;
	Chain chain{generation, isa, Flavor::indirect};
	auto executor = make_executor(std::nullopt, sites);
	StaticGuestMemory memory;
	require_cold(run_pass(executor, memory, chain), chain);
	const auto cold = executor.cache_validation_diagnostics();
	require(cold.translations == blocks);
	require(cold.link_table_resets == 0 && cold.arena_resets == 0,
		"a full table of indirect sites recycled the cache");
	require(cold.indirect_link_refusals == blocks - 1 - sites,
		"the refused sites were not counted");
	const auto table = executor.indirect_link_diagnostics();
	require(table.table_high_water == sites && table.capacity_refusals >= 1);
	/* The three sites that were made chain into the block after them. */
	for (unsigned round = 0; round < 3; ++round)
		require(run_pass(executor, memory, chain).entries ==
				entries_with(chain, sites + 1),
			"the chain did not end at the first refused site");
	std::printf("a full table of indirect sites stores %s blocks unlinked\n",
		name(isa));
}

/* A chain of indirect branches asks the direct table only for each block's
 * own record. The blocks past the table's records have none: they run through
 * the dispatcher, and no site leads into them. */
void an_indirect_chain_runs_with_a_full_direct_link_table(
	Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	Chain chain{generation, isa, Flavor::indirect};
	auto executor = make_executor(capacity);
	StaticGuestMemory memory;
	require_cold(run_pass(executor, memory, chain), chain);
	const auto cold = executor.cache_validation_diagnostics();
	require(cold.translations == blocks && cold.link_table_resets == 0 &&
			cold.arena_resets == 0,
		"a full direct link table recycled the cache");
	/* The first eight blocks have a record each, so their sites chain; the
	 * blocks after them have none, and the site of the eighth block leaves
	 * for the dispatcher, as do all the later ones. */
	require(cold.target_link_refusals == blocks - capacity &&
			cold.direct_link_refusals == 0 &&
			cold.indirect_link_refusals == 0,
		"the blocks without a record of their own were not counted");
	for (unsigned round = 0; round < 3; ++round)
		require(run_pass(executor, memory, chain).entries ==
				entries_with(chain, capacity),
			"the indirect chain did not end where the records ran out");
	const auto warm = executor.cache_validation_diagnostics();
	require(warm.translations == blocks && warm.link_table_resets == 0 &&
			warm.arena_resets == 0,
		"a warm pass translated again or recycled the cache");
	std::printf("an indirect %s chain runs with a full direct link table\n",
		name(isa));
}

/* A full arena recycles the cache whatever the tables hold, and the
 * recycled executor goes on. */
void a_full_arena_still_recycles_the_cache(Isa isa, unsigned long generation)
{
	Chain chain{generation, isa, Flavor::direct, 240};
	auto executor = make_executor(std::nullopt, std::nullopt,
				      16U * 1024U);
	StaticGuestMemory memory;
	for (unsigned round = 0; round < 3; ++round)
		require(run_pass(executor, memory, chain).event ==
			EngineEvent::system_call);
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.arena_resets >= 1, "the arena did not fill");
	require(cache.link_table_resets == 0,
		"a link table recycled the cache that the arena had to");
	std::printf("a full arena recycles the %s cache (%llu resets)\n",
		name(isa), static_cast<unsigned long long>(cache.arena_resets));
}

/* The records free up with the cache and not before: the cache recycled by
 * a full arena has an empty table, and the blocks stored after it link
 * again, up to the records it holds. */
void a_recycled_cache_links_again(Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	Chain filler{generation, isa, Flavor::direct, 240};
	Chain chain{generation + 1, isa, Flavor::direct};
	auto executor = make_executor(capacity, std::nullopt,
				      16U * 1024U);
	StaticGuestMemory memory;
	/* Another address space runs until the arena fills and is recycled; the
	 * block that caused it holds a record of its own and its target's. */
	auto cpu = filler.task();
	EngineEvent event{};
	{
		const Execution execution{executor, filler, cpu};
		for (std::size_t entry = 0;
		     executor.cache_validation_diagnostics().arena_resets == 0;
		     ++entry) {
			require(entry < 8U * filler.count(), "the arena never filled");
			(void)enter(executor, memory, filler, cpu, event);
			require(event == EngineEvent::continued,
				"the filler's blocks ended other than by a branch");
		}
	}
	require(executor.cache_validation_diagnostics().link_table_resets == 0,
		"a full link table recycled the cache");
	constexpr std::size_t held = 2;
	require_cold(run_pass(executor, memory, chain), chain);
	require(run_pass(executor, memory, chain).entries ==
			entries_with(chain, capacity - held),
		"the recycled cache did not hand out its records again");
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.arena_resets == 1 && cache.link_table_resets == 0,
		"the cache was recycled again");
	std::printf("a recycled %s cache links again\n", name(isa));
}

/* Code rewritten under a block, linked or not, is found: the block is
 * translated again, with the record it had or none. */
void changed_code_runs_whether_or_not_its_blocks_are_linked(
	Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	Chain chain{generation, isa, Flavor::direct};
	auto executor = make_executor(capacity);
	StaticGuestMemory memory;
	require_cold(run_pass(executor, memory, chain), chain);
	require(run_pass(executor, memory, chain).entries ==
			entries_with(chain, capacity),
		"the chain did not end where the records ran out");
	/* Block 3 has its record and block 12 has none. */
	chain.write_block(3, 5);
	chain.write_block(12, 7);
	for (unsigned round = 0; round < 2; ++round)
		(void)run_pass(executor, memory, chain, blocks + 4 + 6);
	require(run_pass(executor, memory, chain, blocks + 4 + 6).entries ==
			entries_with(chain, capacity),
		"the links did not form again after the rewrite");
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.translations == blocks + 2 && cache.link_table_resets == 0 &&
			cache.arena_resets == 0,
		"the rewrite translated other blocks than the two it changed");
	std::printf("rewritten %s code runs with a full link table\n", name(isa));
}

/* Guest code unmapped under a block that has no record is not run: the block
 * was stored unlinked, so only the dispatcher reaches it, and the fetch of
 * the unmapped page faults there. The blocks of the page that stays run on,
 * linked or not. */
void unmapped_code_is_not_run_whether_or_not_its_block_is_linked(
	Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	constexpr std::size_t page_blocks = DARWIN_UML_GUEST_PAGE_SIZE / stride;
	Chain chain{generation, isa, Flavor::direct, page_blocks + 12};
	auto executor = make_executor(capacity);
	StaticGuestMemory memory;
	require_cold(run_pass(executor, memory, chain), chain);
	for (unsigned round = 0; round < 2; ++round)
		require(run_pass(executor, memory, chain).entries ==
				entries_with(chain, capacity),
			"the chain did not end where the records ran out");
	const auto stored = executor.cache_validation_diagnostics();
	require(darwin_uml_static_vm_unmap_generation(generation,
		reinterpret_cast<void *>(code_base + DARWIN_UML_GUEST_PAGE_SIZE),
		DARWIN_UML_GUEST_PAGE_SIZE) == 0);
	auto cpu = chain.task();
	EngineEvent event{};
	std::vector<std::size_t> entries;
	{
		const Execution execution{executor, chain, cpu};
		do {
			require(entries.size() < 8U * chain.count());
			entries.push_back(enter(executor, memory, chain, cpu, event));
		} while (event == EngineEvent::continued);
	}
	/* The linked blocks run as one entry, the unlinked ones of the page that
	 * stays one by one, and the fetch of the unmapped page ends the run
	 * before it retires anything. */
	std::size_t instructions = 0;
	for (std::size_t index = 0; index < page_blocks; ++index)
		instructions += chain.retired(index);
	require(event == EngineEvent::memory_fault && entries.back() == 0 &&
			entries.size() == page_blocks - capacity + 2U &&
			std::accumulate(entries.begin(), entries.end(),
					std::size_t{0}) == instructions,
		"the unmapped block ran or the stored blocks ran otherwise");
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.translations == stored.translations &&
			cache.link_table_resets == 0 && cache.arena_resets == 0,
		"the unmap translated a block or recycled the cache");
	std::printf("unmapped %s code is not run beside a full link table\n",
		name(isa));
}

/* A single step runs one instruction at a time, linked block or not. */
void single_steps_run_with_a_full_link_table(Isa isa, unsigned long generation)
{
	constexpr std::size_t capacity = 8;
	Chain chain{generation, isa, Flavor::direct};
	auto executor = make_executor(capacity);
	StaticGuestMemory memory;
	require_cold(run_pass(executor, memory, chain), chain);
	executor.set_single_step(true);
	const auto stepped = run_pass(executor, memory, chain);
	executor.set_single_step(false);
	std::size_t instructions = 0;
	for (std::size_t index = 0; index < chain.count(); ++index)
		instructions += chain.retired(index);
	require(stepped.entries == std::vector<std::size_t>(instructions, 1),
		"a step retired other than one instruction");
	require(run_pass(executor, memory, chain).entries ==
			entries_with(chain, capacity),
		"the steps changed the links the chain had");
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.link_table_resets == 0 && cache.arena_resets == 0,
		"a full link table recycled the cache");
	std::printf("%s single steps run with a full link table\n", name(isa));
}

/* The A64 variants exercise the native v2 capacities. The AArch32
 * variants above continue to use the shared legacy link tables. */
void a64_capacity_row(std::string_view row, unsigned long generation)
{
	const bool small_arena = row == "arena" || row == "recycled";
	constexpr std::size_t page_blocks = DARWIN_UML_GUEST_PAGE_SIZE / stride;
	const auto count = small_arena ? 400U :
		row == "unmap" ? page_blocks + 12U : blocks;
	const auto flavor = row == "indirect" || row == "indirect-direct"
				    ? Flavor::indirect : Flavor::direct;
	Chain chain{generation, Isa::a64, flavor, count};
	JitExecutorDiagnosticsOptions options;
	if (small_arena)
		options.code_arena_size = 16U * 1024U;
	else
		options.v2_unit_capacity = 8;
	if (row == "table")
		options.v2_edge_capacity = 3;
	JitExecutor executor{JitExecutorOptions{},
			     options};
	StaticGuestMemory memory;
	const auto check_pass = [&](const Pass &pass) {
		require(pass.event == EngineEvent::system_call);
		std::size_t instructions = 0;
		for (std::size_t index = 0; index < count; ++index)
			instructions += chain.retired(index);
		require(std::accumulate(pass.entries.begin(), pass.entries.end(),
					std::size_t{0}) == instructions,
			"the A64 chain miscounted retirement under capacity pressure");
		require(pass.pc == code_base + (count - 1U) * stride + 12U);
	};
	check_pass(run_pass(executor, memory, chain));
	const auto cold = executor.cache_validation_diagnostics();
	require(cold.v2_units >= count);
	require(small_arena ? cold.arena_resets > 0
			    : cold.v2_unit_pool_resets + cold.v2_edge_pool_resets > 0,
		"the A64 capacity row never filled its chosen resource");

	if (row == "table")
		require(cold.v2_edge_pool_resets > 0, "the A64 edge cap never bit");

	if (row == "unmap") {
		require(darwin_uml_static_vm_unmap_generation(generation,
			reinterpret_cast<void *>(code_base + DARWIN_UML_GUEST_PAGE_SIZE),
			DARWIN_UML_GUEST_PAGE_SIZE) == 0);
		auto cpu = chain.task();
		const Execution execution{executor, chain, cpu};
		EngineEvent event{};
		std::size_t retired = 0;
		for (std::size_t entry = 0; entry < count; ++entry) {
			retired += enter(executor, memory, chain, cpu, event);
			if (event != EngineEvent::continued)
				break;
		}
		require(event == EngineEvent::memory_fault &&
			retired == 3U * page_blocks &&
			cpu.pc == code_base + DARWIN_UML_GUEST_PAGE_SIZE &&
			executor.fault_address() == cpu.pc,
			"the A64 chain executed stale code from the unmapped page");
		return;
	}
	if (row == "step") {
		executor.set_single_step(true);
		const auto stepped = run_pass(executor, memory, chain);
		check_pass(stepped);
		require(stepped.entries ==
				std::vector<std::size_t>(3U * count, 1),
			"an A64 step retired other than one word");
		executor.set_single_step(false);
	} else if (row == "rewrite") {
		chain.write_block(3, 5);
		chain.write_block(12, 7);
		check_pass(run_pass(executor, memory, chain, count + 4 + 6));
		return;
	}
	check_pass(run_pass(executor, memory, chain));
	if (row == "recycled")
		require(executor.cache_validation_diagnostics().v2_links_made >
			cold.v2_links_made, "the recycled A64 cache did not link again");
}

/* Fused exclusive runs with their predecessors and successors linked or not:
 * every run counts once whatever the table held when it was stored. */
void exclusive_runs_run_beside_unlinked_blocks(unsigned long generation,
	std::size_t capacity)
{
	Chain chain{generation, Isa::a32, Flavor::exclusive};
	auto executor = make_executor(capacity);
	StaticGuestMemory memory;
	std::uint32_t runs = 0;
	for (std::size_t index = 0; index < chain.count(); ++index)
		runs += chain.exclusive_run(index);
	require(runs >= 5, "the chain has few exclusive runs");
	/* A run that retries enters again, so the entries of any pass are at
	 * least a block's apiece. */
	require(run_pass(executor, memory, chain).entries.size() >= chain.count());
	require(chain.counter() == runs, "an exclusive run did not store");
	const auto cold = executor.cache_validation_diagnostics().translations;
	for (unsigned round = 0; round < 3; ++round) {
		const auto pass = run_pass(executor, memory, chain);
		require(chain.counter() == runs, "an exclusive run did not store");
		require(pass.entries.size() > chain.count() - capacity,
			"the blocks past the table's records were chained");
		/* The first block has a record for the run that follows it: that
		 * entry goes on into the run, the instructions of which it
		 * retires beside the block's own. */
		require(chain.exclusive_run(1) &&
				pass.entries.front() >=
					chain.retired(0) + chain.retired(1),
			"a linked block did not enter the exclusive run after it");
	}
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.translations == cold && cache.link_table_resets == 0 &&
			cache.arena_resets == 0,
		"a full link table recycled the cache or translated again");
	std::printf("exclusive runs beside a table of %zu records\n", capacity);
}

/* The most a block asks of the table: the most instructions, each a
 * conditional branch to a target of its own, and the fall-through after the
 * last, with the block's own record, which is one more record than it has
 * instructions and a branch's worth beyond that. The branches are not taken,
 * so the block runs through to the system call that follows it. Such a block
 * is stored whatever the table holds: on a table that takes every record, and
 * on a full one, where the records that do not fit are left unmade. */
void a_block_of_taken_exits_is_stored_whatever_the_table_holds(
	std::optional<std::size_t> capacity, unsigned long generation)
{
	constexpr std::size_t branches = arm64::maximum_block_instructions;
	constexpr std::uint32_t beq_far = 0x0a00'0062U; // beq, 98 words ahead
	constexpr std::uint32_t svc = 0xef00'0000U;
	JitBacking backing{1};
	JitMapping mapping{generation, code_base, backing, 1};
	for (std::size_t index = 0; index < branches; ++index)
		backing.put32(4U * index, beq_far);
	backing.put32(4U * branches, svc);
	require(darwin_uml_static_vm_invalidate_code_generation(
			generation, code_base, DARWIN_UML_GUEST_PAGE_SIZE) == 0);
	auto executor = make_executor(capacity);
	StaticGuestMemory memory;
	const auto pass = [&] {
		std::vector<std::size_t> entries;
		arm64::CpuState cpu{};
		cpu.a32 = 1;
		cpu.pc = key::a32_key(code_base);
		const Execution execution{executor, generation, cpu};
		for (std::size_t entry = 0; entry < 4; ++entry) {
			std::size_t executed = 0;
			const auto event =
				executor.run_a32_block(cpu, memory, generation, executed);
			entries.push_back(executed);
			if (event == EngineEvent::system_call)
				return entries;
			require(event == EngineEvent::continued);
		}
		require(false, "the block did not reach its system call");
		return entries;
	};
	const std::vector<std::size_t> cold{branches, 1};
	require(pass() == cold, "the block's first run retired other instructions");
	const auto stored = executor.cache_validation_diagnostics();
	require(stored.translations == 2, "the block was not stored once");
	require(stored.link_table_resets == 0 && stored.arena_resets == 0,
		"a block of the most exits recycled the cache");
	std::vector<std::size_t> warm;
	for (unsigned round = 0; round < 3; ++round)
		warm = pass();
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.translations == 2 && cache.link_table_resets == 0 &&
			cache.arena_resets == 0,
		"the block was translated again or the cache recycled");
	const auto retired =
		std::accumulate(warm.begin(), warm.end(), std::size_t{0});
	require(retired == branches + 1, "the warm run retired other instructions");
	if (capacity) {
		/* The table makes `capacity` records, the block's own and the
		 * rest for its exits; the exits that find none stay unlinked. */
		require(cache.direct_link_refusals == branches + 2 - *capacity,
			"the exits without a record were not left unlinked");
	} else {
		require(cache.direct_link_refusals == 0,
			"a table of the production size refused a record");
		require(warm == std::vector<std::size_t>{branches + 1},
			"the block's fall-through was not linked");
	}
	std::printf("a block of %zu taken exits is stored with %s records\n",
		branches, capacity ? "a full table's" : "a fresh table's");
}

} // namespace

int main(int argc, char **argv)
{
	/* A row's name selects it alone; no name runs them all. */
	const auto selected = [&](const char *row) {
		return argc < 2 || std::strcmp(argv[1], row) == 0;
	};
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	unsigned long generation = 0x30b3'4000UL;
	const auto next = [&] { return generation += 4; };
	for (const auto isa : {Isa::a64, Isa::a32, Isa::t32}) {
		if (isa == Isa::a64) {
			for (const char *row : {"table", "indirect", "indirect-direct",
						"arena", "recycled", "rewrite", "unmap", "step"})
				if (selected(row))
					a64_capacity_row(row, next());
			continue;
		}
		if (selected("table"))
			a_full_link_table_stores_blocks_unlinked(isa, next());
		if (selected("warm"))
			warm_unlinked_blocks_recycle_the_cache(isa, next());
		if (selected("counted"))
			unlinked_entries_are_published_and_counted_anew(isa, next());
		if (selected("unhelped"))
			entries_the_table_cannot_help_recycle_nothing(isa, next());
		if (selected("indirect"))
			a_full_indirect_table_stores_blocks_unlinked(isa, next());
		if (selected("indirect-direct"))
				an_indirect_chain_runs_with_a_full_direct_link_table(
					isa, next());
			if (selected("arena"))
			a_full_arena_still_recycles_the_cache(isa, next());
		if (selected("recycled"))
			a_recycled_cache_links_again(isa, next());
		if (selected("rewrite"))
			changed_code_runs_whether_or_not_its_blocks_are_linked(
				isa, next());
		if (selected("unmap"))
				unmapped_code_is_not_run_whether_or_not_its_block_is_linked(
					isa, next());
			if (selected("step"))
			single_steps_run_with_a_full_link_table(isa, next());
	}
	if (selected("unlinkable"))
		entries_into_a_block_nothing_links_to_recycle_nothing(next());
	if (selected("exclusive"))
		for (const std::size_t capacity : {4U, 5U, 9U})
			exclusive_runs_run_beside_unlinked_blocks(next(), capacity);
	if (selected("exits"))
		for (const std::optional<std::size_t> capacity :
		     {std::optional<std::size_t>{}, std::optional<std::size_t>{8}})
			a_block_of_taken_exits_is_stored_whatever_the_table_holds(
				capacity, next());
	return 0;
}

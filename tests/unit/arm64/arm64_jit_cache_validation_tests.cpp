// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "cpu/arm64/jit/jit_cache.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace jit_test = uml::cpu::arm64::jit::testing;
using uml::cpu::arm64::JitCacheValidationDiagnostics;
using uml::cpu::arm64::JitExecutor;
using uml::cpu::arm64::JitExecutorDiagnosticsOptions;
using uml::cpu::arm64::JitExecutorOptions;
using uml::memory::StaticGuestMemory;

constexpr std::uint32_t system_call = 0xd400'0001U;

static_assert(sizeof(arm64::CacheSet) ==
              arm64::cache_ways * sizeof(arm64::CompiledBlock));

[[nodiscard]] constexpr std::uint32_t
move_immediate(unsigned destination, unsigned immediate) noexcept
{
	return 0xd280'0000U | ((immediate & 0xffffU) << 5U) |
		(destination & 31U);
}

[[nodiscard]] constexpr std::uint32_t
branch(std::uint64_t source, std::uint64_t target) noexcept
{
	const auto displacement = (static_cast<std::int64_t>(target) -
		static_cast<std::int64_t>(source)) / 4;
	return 0x1400'0000U |
		(static_cast<std::uint32_t>(displacement) & 0x03ff'ffffU);
}

[[nodiscard]] constexpr std::uint32_t
branch_register(unsigned source) noexcept
{
	return 0xd61f'0000U | ((source & 31U) << 5U);
}

struct Run final {
	::uml::cpu::EngineEvent event{};
	std::size_t executed{};
};

[[nodiscard]] Run run_once(JitExecutor &executor, StaticGuestMemory &memory,
	unsigned long generation, arm64::CpuState &cpu)
{
	require(executor.begin_execution(generation, cpu.pc));
	std::size_t executed = 0;
	const auto event = executor.run_block(cpu, memory, generation, executed);
	executor.end_execution();
	return {event, executed};
}

void write_mapped32(unsigned long generation, std::uint64_t address,
	std::uint32_t value)
{
	void *destination = nullptr;
	require(darwin_uml_static_vm_translate(
		generation, address, DARWIN_UML_STATIC_WRITE, &destination) ==
		DARWIN_UML_STATIC_TRANSLATED);
	std::memcpy(destination, &value, sizeof(value));
}

void unrelated_page_change_reuses_exact_block()
{
	constexpr unsigned long generation = 8101;
	constexpr std::uint64_t base = 0x90'0000;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	JitBacking backing{2};
	backing.put32(0, move_immediate(0, 1));
	backing.put32(4, system_call);
	JitMapping mapping{generation, base, backing, 2};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	cpu.pc = base;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 2);
	require(cpu.registers[0] == 1);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 1);

	darwin_uml_static_vm_invalidate_code(base + page);
	cpu.pc = base;
	cpu.registers[0] = 0;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 2);
	require(cpu.registers[0] == 1);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 1);
	require(diagnostics.validation_attempts == 1);
	require(diagnostics.validation_hits == 1);
	require(diagnostics.validation_mismatches == 0);
	require(diagnostics.validation_faults == 0);
}

void in_block_change_rejects_saved_words()
{
	constexpr unsigned long generation = 8102;
	constexpr std::uint64_t base = 0x91'0000;
	JitBacking backing{1};
	backing.put32(0, move_immediate(0, 1));
	backing.put32(4, system_call);
	JitMapping mapping{generation, base, backing, 1};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	cpu.pc = base;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	write_mapped32(generation, base, move_immediate(0, 2));
	darwin_uml_static_vm_invalidate_code(base);

	cpu.pc = base;
	cpu.registers[0] = 0;
	const auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 2);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 2);
	require(diagnostics.validation_attempts == 1);
	require(diagnostics.validation_hits == 0);
	require(diagnostics.validation_mismatches == 1);
}

void executable_permission_change_rejects_saved_block()
{
	constexpr unsigned long generation = 8103;
	constexpr std::uint64_t base = 0x92'0000;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	JitBacking backing{1};
	backing.put32(0, move_immediate(0, 3));
	backing.put32(4, system_call);
	JitMapping mapping{generation, base, backing, 1};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	cpu.pc = base;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	require(darwin_uml_static_vm_protect(
		reinterpret_cast<void *>(base), page,
		PROT_READ | PROT_WRITE) == 0);

	cpu.pc = base;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::memory_fault);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 1);
	require(diagnostics.validation_attempts == 1);
	require(diagnostics.validation_faults == 1);
	require(diagnostics.validation_hits == 0);

	require(darwin_uml_static_vm_protect(
		reinterpret_cast<void *>(base), page,
		PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
	cpu.pc = base;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 2);
	require(diagnostics.validation_hits == 0);
}

void remapped_code_is_refetched_from_the_current_mapping()
{
	constexpr unsigned long generation = 8111;
	constexpr std::uint64_t base = 0x93'0000;
	JitBacking original{1};
	JitBacking replacement{1};
	original.put32(0, move_immediate(0, 3));
	original.put32(4, system_call);
	replacement.put32(0, move_immediate(0, 6));
	replacement.put32(4, system_call);
	JitMapping mapping{generation, base, original, 1};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	cpu.pc = base;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 3);
	mapping.replace_page(base, replacement);

	cpu.pc = base;
	cpu.registers[0] = 0;
	const auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 6);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 2);
	require(diagnostics.validation_attempts == 1);
	require(diagnostics.validation_mismatches == 1);
	require(diagnostics.validation_hits == 0);
}

void cross_page_block_is_validated_completely()
{
	constexpr unsigned long generation = 8104;
	constexpr std::uint64_t base = 0x94'0000;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	const auto start = base + page - sizeof(std::uint32_t);
	JitBacking backing{3};
	backing.put32(page - sizeof(std::uint32_t), move_immediate(0, 4));
	backing.put32(page, system_call);
	JitMapping mapping{generation, base, backing, 3};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	cpu.pc = start;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 2);
	require(cpu.registers[0] == 4);

	darwin_uml_static_vm_invalidate_code(base + 2 * page);
	cpu.pc = start;
	cpu.registers[0] = 0;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 2);
	require(cpu.registers[0] == 4);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 1);
	require(diagnostics.validation_attempts == 1);
	require(diagnostics.validation_hits == 1);

	/* The changed word is on the second executable page. */
	write_mapped32(generation, base + page, move_immediate(0, 5));
	write_mapped32(generation, base + page + 4U, system_call);
	darwin_uml_static_vm_invalidate_code(base + page);
	cpu.pc = start;
	cpu.registers[0] = 0;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 3);
	require(cpu.registers[0] == 5);
	const auto changed = executor.cache_validation_diagnostics();
	require(changed.translations == 2);
	require(changed.validation_attempts == 2);
	require(changed.validation_hits == 1);
	require(changed.validation_mismatches == 1);
}

/* The three blocks of the ranged invalidation tests: `first` branches to
 * `second`, which adds one and branches to `third`, which adds two and
 * makes the system call. Each is on a page of its own. */
struct ThreeBlocks final {
	static constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	static constexpr std::uint64_t base = 0x98'0000;
	static constexpr auto first = base;
	static constexpr auto second = base + page;
	static constexpr auto third = base + 2 * page;
	static constexpr auto unrelated = base + 3 * page;
	JitBacking backing{4};
	JitMapping mapping;
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	unsigned long generation;

	explicit ThreeBlocks(unsigned long generation_)
		: backing{4}
		, mapping{generation_, base, backing, 4}
		, generation{generation_}
	{
		backing.put32(0, branch(first, second));
		backing.put32(page, 0x9100'0400U); // add x0, x0, #1
		backing.put32(page + 4, branch(second + 4, third));
		backing.put32(2 * page, 0x9100'0800U); // add x0, x0, #2
		backing.put32(2 * page + 4, system_call);
		backing.put32(3 * page, system_call);
	}

	/* Runs from the first block, following each stop to the next block, until
	 * one call runs all five instructions. */
	void link_up()
	{
		for (int attempt = 0; attempt < 8; ++attempt) {
			cpu.pc = first;
			cpu.registers[0] = 0;
			const auto call = run_once(executor, memory, generation, cpu);
			auto run = call;
			while (run.event == ::uml::cpu::EngineEvent::continued)
				run = run_once(executor, memory, generation, cpu);
			require(run.event == ::uml::cpu::EngineEvent::system_call);
			if (call.event == ::uml::cpu::EngineEvent::system_call &&
			    call.executed == 5) {
				require(cpu.registers[0] == 3);
				return;
			}
		}
		require(false);
	}

	[[nodiscard]] Run run_chain()
	{
		cpu.pc = first;
		cpu.registers[0] = 0;
		return run_once(executor, memory, generation, cpu);
	}

	/* Rewrites the add of the third block and tells the address space. */
	void change_third(unsigned immediate)
	{
		write_mapped32(generation, third,
			0x9100'0000U | (immediate << 10U));
		darwin_uml_static_vm_invalidate_code(third);
	}
};

/* A change to a page no translation was made from takes no chain apart. */
void unrelated_change_keeps_the_chains()
{
	ThreeBlocks blocks{8105};
	blocks.link_up();
	const auto before = blocks.executor.cache_validation_diagnostics();

	darwin_uml_static_vm_invalidate_code(ThreeBlocks::unrelated);
	auto run = blocks.run_chain();
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 5);
	require(blocks.cpu.registers[0] == 3);
	run = blocks.run_chain();
	require(run.executed == 5);

	const auto after = blocks.executor.cache_validation_diagnostics();
	require(after.translations == before.translations);
	/* Only the block the call starts at is looked up, and so validated. */
	require(after.validation_attempts == before.validation_attempts + 1);
	require(after.validation_hits == before.validation_hits + 1);
	require(after.link_ranged_passes == before.link_ranged_passes + 1);
	require(after.link_wipes == before.link_wipes);
	require(after.link_records_retired == before.link_records_retired);
	require(after.link_ranged_misses == 0);
}

/* A change to the third block's page takes that block out of its chain, and
 * only that block: the first two still run without a lookup. */
void related_change_retires_only_the_blocks_it_touches()
{
	ThreeBlocks blocks{8106};
	blocks.link_up();
	const auto before = blocks.executor.cache_validation_diagnostics();

	blocks.change_third(7);
	auto run = blocks.run_chain();
	/* The first and second block, then the chain leaves for the third. */
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 3);
	require(blocks.cpu.pc == ThreeBlocks::third);
	require(blocks.cpu.registers[0] == 1);
	run = run_once(blocks.executor, blocks.memory, blocks.generation,
		blocks.cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(blocks.cpu.registers[0] == 8);

	/* The translation of the new code is a chain target as the old one was. */
	run = blocks.run_chain();
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 5);
	require(blocks.cpu.registers[0] == 8);

	const auto after = blocks.executor.cache_validation_diagnostics();
	require(after.link_ranged_passes == before.link_ranged_passes + 1);
	require(after.link_wipes == before.link_wipes);
	require(after.link_records_retired == before.link_records_retired + 1);
	/* The third block was looked up once, found changed, and translated. */
	require(after.validation_mismatches == before.validation_mismatches + 1);
	require(after.translations == before.translations + 1);
	require(after.link_ranged_misses == 0);
}

/* The same three blocks in A32 or T32, which a record's extent and key address
 * are computed differently for: the units are words or halfwords. */
void aarch32_change_retires_only_the_blocks_it_touches(bool thumb)
{
	const unsigned long generation = thumb ? 8113 : 8112;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::uint32_t base = 0x470'0000U;
	constexpr auto first = base;
	constexpr auto second = base + page;
	constexpr auto third = base + 2 * page;
	JitBacking backing{4};
	const auto put16 = [&](std::uint32_t address, std::uint16_t value) {
		backing.put(address - base, std::as_bytes(std::span{&value, 1}));
	};
	/* b.w to `target` from the halfword at `source`, offsets below 4 MiB. */
	const auto thumb_branch = [&](std::uint32_t source, std::uint32_t target) {
		const auto offset = target - (source + 4U);
		put16(source, static_cast<std::uint16_t>(0xf000U | (offset >> 12U & 0x3ffU)));
		put16(source + 2U, static_cast<std::uint16_t>(0xb800U | (offset >> 1U & 0x7ffU)));
	};
	const auto set_third = [&](unsigned immediate) {
		if (thumb)
			put16(third, static_cast<std::uint16_t>(0x3000U | immediate));
		else
			backing.put32(third - base, 0xe280'0000U | immediate);
	};
	if (thumb) {
		thumb_branch(first, second);
		put16(second, 0x3001); // adds r0, #1
		thumb_branch(second + 2U, third);
		put16(third + 2U, 0xdf00); // svc #0
	} else {
		backing.put32(0, 0xea00'0000U |
			((second - (first + 8U)) / 4U & 0x00ff'ffffU));
		backing.put32(page, 0xe280'0001U); // add r0, r0, #1
		backing.put32(page + 4U, 0xea00'0000U |
			((third - (second + 4U + 8U)) / 4U & 0x00ff'ffffU));
		backing.put32(2 * page + 4U, 0xef00'0000U); // svc #0
	}
	set_third(2);
	JitMapping mapping{generation, base, backing, 4};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.a32 = 1;
	const auto call = [&] {
		require(executor.begin_execution(generation, cpu.pc));
		std::size_t executed = 0;
		const auto event =
			executor.run_a32_block(cpu, memory, generation, executed);
		executor.end_execution();
		return Run{event, executed};
	};
	const auto entry = [&](std::uint32_t address) {
		return thumb ? arm64::aarch32::t32_key(address) :
			       arm64::aarch32::a32_key(address);
	};
	const auto chain = [&] {
		cpu.pc = entry(first);
		cpu.registers[0] = 0;
		return call();
	};
	const auto link_up = [&](unsigned expected) {
		for (int attempt = 0; attempt < 8; ++attempt) {
			const auto head = chain();
			auto run = head;
			while (run.event == ::uml::cpu::EngineEvent::continued)
				run = call();
			require(run.event == ::uml::cpu::EngineEvent::system_call);
			if (head.event == ::uml::cpu::EngineEvent::system_call &&
			    head.executed == 5) {
				require(cpu.registers[0] == expected);
				return;
			}
		}
		require(false);
	};
	link_up(3);
	const auto before = executor.cache_validation_diagnostics();

	/* A page no block is on changes nothing. */
	darwin_uml_static_vm_invalidate_code(base + 3 * page);
	auto run = chain();
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 5);
	require(cpu.registers[0] == 3);

	/* The third block's page: only that block leaves its chain. */
	set_third(7);
	darwin_uml_static_vm_invalidate_code(third);
	run = chain();
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 3);
	require(cpu.registers[0] == 1);
	run = call();
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 8);
	link_up(8);

	const auto after = executor.cache_validation_diagnostics();
	require(after.link_wipes == before.link_wipes);
	require(after.link_ranged_passes == before.link_ranged_passes + 2);
	require(after.link_records_retired == before.link_records_retired + 1);
	require(after.link_ranged_misses == 0);
}

/* A page flushed with the code it held takes its blocks out of their chains
 * until each has been looked up and found unchanged; then they run linked
 * again. */
void flushed_page_with_the_same_code_links_again()
{
	ThreeBlocks blocks{8110};
	blocks.link_up();
	const auto before = blocks.executor.cache_validation_diagnostics();

	darwin_uml_static_vm_invalidate_code(ThreeBlocks::third);
	auto run = blocks.run_chain();
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 3);
	run = run_once(blocks.executor, blocks.memory, blocks.generation,
		blocks.cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(blocks.cpu.registers[0] == 3);
	run = blocks.run_chain();
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 5);

	const auto after = blocks.executor.cache_validation_diagnostics();
	require(after.translations == before.translations);
	require(after.validation_mismatches == before.validation_mismatches);
	require(after.link_ranged_misses == 0);
}

/* A flush of the whole address space, and more changes than the history query
 * takes, are what the ranges cannot name: every record goes, as before. */
void unnamed_changes_wipe_every_record()
{
	ThreeBlocks blocks{8107};
	blocks.link_up();
	auto before = blocks.executor.cache_validation_diagnostics();

	for (unsigned change = 0; change < 40; ++change)
		darwin_uml_static_vm_invalidate_code(ThreeBlocks::unrelated);
	auto run = blocks.run_chain();
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 1);
	auto after = blocks.executor.cache_validation_diagnostics();
	require(after.link_wipes == before.link_wipes + 1);
	require(after.link_ranged_passes == before.link_ranged_passes);
	blocks.link_up();

	before = blocks.executor.cache_validation_diagnostics();
	require(darwin_uml_static_vm_flush_generation(blocks.generation) == 0);
	require(darwin_uml_static_vm_activate(blocks.generation) == 0);
	require(darwin_uml_static_vm_map(
		reinterpret_cast<void *>(ThreeBlocks::base),
		blocks.backing.descriptor(), 0, 4 * ThreeBlocks::page,
		PROT_READ | PROT_WRITE | PROT_EXEC, 1, 1) == 0);
	run = blocks.run_chain();
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 1);
	after = blocks.executor.cache_validation_diagnostics();
	require(after.link_wipes == before.link_wipes + 1);
	require(after.link_ranged_passes == before.link_ranged_passes);
	blocks.link_up();
}

/* A block that begins on one page and ends on the next is made from both: a
 * change to either takes it out of its chain. */
void cross_page_block_is_retired_by_either_page()
{
	constexpr unsigned long generation = 8108;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::uint64_t base = 0x9c'0000;
	/* The caller at base; the straddling block at the end of the next page,
	 * which adds one, adds two across the boundary and makes the call. */
	constexpr auto straddle = base + 2 * page - 4;
	JitBacking backing{4};
	backing.put32(0, branch(base, straddle));
	backing.put32(2 * page - 4, 0x9100'0400U); // add x0, x0, #1
	backing.put32(2 * page, 0x9100'0800U);     // add x0, x0, #2
	backing.put32(2 * page + 4, system_call);
	JitMapping mapping{generation, base, backing, 4};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	const auto chain = [&] {
		cpu.pc = base;
		cpu.registers[0] = 0;
		return run_once(executor, memory, generation, cpu);
	};
	const auto link_up = [&](unsigned expected) {
		for (int attempt = 0; attempt < 8; ++attempt) {
			const auto call = chain();
			auto run = call;
			while (run.event == ::uml::cpu::EngineEvent::continued)
				run = run_once(executor, memory, generation, cpu);
			require(run.event == ::uml::cpu::EngineEvent::system_call);
			if (call.event == ::uml::cpu::EngineEvent::system_call &&
			    call.executed == 4) {
				require(cpu.registers[0] == expected);
				return;
			}
		}
		require(false);
	};
	link_up(3);

	/* The page the block ends on. */
	write_mapped32(generation, base + 2 * page, 0x9100'1c00U); // add x0, x0, #7
	darwin_uml_static_vm_invalidate_code(base + 2 * page);
	auto run = chain();
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 1);
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 8);
	link_up(8);

	/* The page it starts on. */
	write_mapped32(generation, straddle, 0x9100'0c00U); // add x0, x0, #3
	darwin_uml_static_vm_invalidate_code(straddle);
	run = chain();
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 1);
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 10);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.link_ranged_misses == 0);
	require(diagnostics.link_wipes == 0);
}

/* A record refreshed by a translation that is not a chain target can be
 * refreshed by one that is, in the same epoch; and the ranged passes that
 * follow must still find it. */
void record_refreshed_without_selectors_is_listed_later()
{
	constexpr unsigned long generation = 8109;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::uint64_t base = 0xa0'0000;
	constexpr auto target = base + page;
	constexpr auto data = base + 2 * page;
	/* A load-exclusive begins a block that is no chain target (the helper
	 * that establishes a reservation cannot run in a published chain). */
	constexpr std::uint32_t load_exclusive = 0xc85f'7c00U | (2U << 5U) | 1U;
	require(jit_test::compile_block(target,
		std::array<std::uint32_t, 2>{load_exclusive, system_call})
			.link_target_safe == false);
	require(jit_test::compile_block(target,
		std::array<std::uint32_t, 2>{move_immediate(0, 1), system_call})
			.link_target_safe == true);
	JitBacking backing{3};
	backing.put32(0, branch(base, target));
	JitMapping mapping{generation, base, backing, 3};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	const auto version = [&](std::uint32_t first, std::uint32_t second) {
		write_mapped32(generation, target, first);
		write_mapped32(generation, target + 4, second);
		darwin_uml_static_vm_invalidate_code(target);
	};
	const auto run_from_base = [&] {
		cpu.registers[0] = 0;
		cpu.registers[1] = 0;
		cpu.registers[2] = data;
		cpu.pc = base;
		auto run = run_once(executor, memory, generation, cpu);
		while (run.event == ::uml::cpu::EngineEvent::continued)
			run = run_once(executor, memory, generation, cpu);
		require(run.event == ::uml::cpu::EngineEvent::system_call);
		return run;
	};

	version(move_immediate(0, 1), system_call);
	run_from_base();
	require(cpu.registers[0] == 1);
	/* Not a chain target now: the record is refreshed without selectors. */
	version(load_exclusive, system_call);
	run_from_base();
	run_from_base();
	/* A chain target again, in the same epoch. */
	version(move_immediate(0, 3), system_call);
	run_from_base();
	run_from_base();
	require(cpu.registers[0] == 3);
	cpu.pc = base;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 3);
	/* Changed once more, the record must go with its page. */
	version(move_immediate(0, 4), system_call);
	cpu.registers[0] = 0;
	cpu.pc = base;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 1);
	run_from_base();
	require(cpu.registers[0] == 4);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.link_ranged_misses == 0);
}

void process_switches_retain_only_their_own_validated_links()
{
	constexpr unsigned long first_generation = 8300;
	constexpr std::uint64_t base = 0xec'0000;
	constexpr auto target = base + 8;
	// Exceed the bounded context directory as well as exercising a warm return.
	constexpr std::size_t contexts = 66;
	std::array<std::unique_ptr<JitBacking>, contexts> backings;
	std::array<std::unique_ptr<JitMapping>, contexts> mappings;
	for (std::size_t index = 0; index < contexts; ++index) {
		backings[index] = std::make_unique<JitBacking>(1);
		backings[index]->put32(0, branch(base, target));
		backings[index]->put32(8, move_immediate(0, index + 1));
		backings[index]->put32(12, system_call);
		mappings[index] = std::make_unique<JitMapping>(
			first_generation + index, base, *backings[index], 1);
	}
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	const auto run = [&](std::size_t index, bool linked, unsigned expected) {
		const auto generation = first_generation + index;
		require(darwin_uml_static_vm_activate(generation) == 0);
		cpu.pc = base;
		cpu.registers[0] = 0;
		auto result = run_once(executor, memory, generation, cpu);
		if (linked) {
			require(result.event == ::uml::cpu::EngineEvent::system_call);
			require(result.executed == 3);
		} else {
			require(result.event == ::uml::cpu::EngineEvent::continued);
			require(result.executed == 1);
			require(cpu.pc == target);
			result = run_once(executor, memory, generation, cpu);
			require(result.event == ::uml::cpu::EngineEvent::system_call);
			require(result.executed == 2);
		}
		require(cpu.registers[0] == expected);
	};
	run(0, false, 1);
	run(1, false, 2);
	run(0, true, 1);
	run(1, true, 2);

	// Publishing to an inactive context must revoke its old successor before
	// that context can be entered again. The other context remains intact.
	require(darwin_uml_static_vm_activate(first_generation) == 0);
	write_mapped32(first_generation, target, move_immediate(0, 99));
	darwin_uml_static_vm_invalidate_code(target);
	run(1, true, 2);
	run(0, false, 99);
	run(0, true, 99);
	for (std::size_t index = 2; index < contexts; ++index)
		run(index, false, index + 1);
	// Evicted context anchors must be inactive, even while their native code
	// remains resident in the larger block cache.
	run(0, false, 99);
	run(0, true, 99);
}

/* Link records are keyed by address space, so each short-lived process
 * leaves its records behind. Many more processes than the tables hold must
 * still get linked blocks: a full table recycles the cache instead of
 * publishing unlinked exits.
 */
void link_many_short_lived_address_spaces(
	JitExecutorDiagnosticsOptions diagnostics, unsigned long first_generation)
{
	constexpr std::uint64_t base = 0x158'0000;
	constexpr auto direct_target = base + 8;
	constexpr auto indirect_source = base + 0x100;
	constexpr auto indirect_target = base + 0x108;
	// Each process needs four direct records and one indirect site.
	constexpr std::size_t processes = 24;
	JitExecutor executor{legacy_jit_backend(), diagnostics};
	StaticGuestMemory memory;
	for (std::size_t index = 0; index < processes; ++index) {
		const auto generation = first_generation + index;
		const auto value = static_cast<unsigned>(index + 1);
		JitBacking backing{1};
		backing.put32(0, branch(base, direct_target));
		backing.put32(direct_target - base, move_immediate(0, value));
		backing.put32(direct_target - base + 4, system_call);
		backing.put32(indirect_source - base, branch_register(5));
		backing.put32(indirect_target - base, move_immediate(1, value));
		backing.put32(indirect_target - base + 4, system_call);
		JitMapping mapping{generation, base, backing, 1};
		arm64::CpuState cpu{};
		/* The cold pass stops at the uncompiled target and runs it in the
		 * same execution, where a pending indirect site trains; the next
		 * pass from the source must run as one linked chain. */
		const auto cold_then_linked = [&](std::uint64_t source) {
			cpu.pc = source;
			require(executor.begin_execution(generation, cpu.pc));
			std::size_t executed = 0;
			require(executor.run_block(cpu, memory, generation,
					executed) ==
				::uml::cpu::EngineEvent::continued);
			require(executed == 1);
			require(executor.run_block(cpu, memory, generation,
					executed) ==
				::uml::cpu::EngineEvent::system_call);
			require(executed == 2);
			executor.end_execution();
			cpu.pc = source;
			cpu.registers[0] = 0;
			cpu.registers[1] = 0;
			const auto linked =
				run_once(executor, memory, generation, cpu);
			require(linked.event ==
				::uml::cpu::EngineEvent::system_call);
			require(linked.executed == 3);
		};

		cold_then_linked(base);
		require(cpu.registers[0] == value);
		cpu.registers[5] = indirect_target;
		cold_then_linked(indirect_source);
		require(cpu.registers[1] == value);
	}
	const auto cache = executor.cache_validation_diagnostics();
	require(cache.link_table_resets != 0);
	require(cache.arena_resets == 0);
	require(cache.target_link_refusals == 0);
	require(cache.direct_link_refusals == 0);
	require(executor.indirect_link_diagnostics().trains == processes);
}

void exited_address_spaces_do_not_exhaust_link_tables()
{
	// Eight direct records hold two processes; four sites hold four.
	link_many_short_lived_address_spaces(
		{.direct_link_capacity = 8}, 8400);
	link_many_short_lived_address_spaces(
		{.indirect_link_capacity = 4}, 8500);
}

void cache_replacement_keeps_validation_metadata_bounded()
{
	constexpr unsigned long generation = 8106;
	constexpr std::uint64_t base = 0xa0'0000;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	/* Five offsets that land in one cache set, so they contend for four
	 * ways. The set count is chosen at runtime from the cache budget, so
	 * these are searched for rather than written down.
	 */
	const auto sets = arm64::jit_cache_geometry().cache_sets;
	std::array<std::size_t, 5> offsets{};
	{
		const auto target = arm64::cache_index(generation, base, sets);
		std::size_t found = 1;
		for (std::size_t offset = 4; found < offsets.size();
		     offset += 4) {
			require(offset < (std::size_t{1} << 30U));
			if (arm64::cache_index(generation, base + offset,
				    sets) == target)
				offsets[found++] = offset;
		}
	}
	const std::size_t pages = offsets.back() / page + 1U;

	JitBacking backing{pages};
	for (const auto offset : offsets)
		backing.put32(offset, system_call);
	JitMapping mapping{generation, base, backing, pages};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	for (const auto offset : offsets) {
		cpu.pc = base + offset;
		const auto run = run_once(executor, memory, generation, cpu);
		require(run.event == ::uml::cpu::EngineEvent::system_call);
		require(run.executed == 1);
	}
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == offsets.size());
	require(diagnostics.cache_replacements == 1);

	darwin_uml_static_vm_invalidate_code(base + page - 4U);
	cpu.pc = base + offsets.back();
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.validation_attempts == 1);
	require(diagnostics.validation_hits == 1);

	const auto translations = diagnostics.translations;
	cpu.pc = base + offsets.front();
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.validation_attempts == 1);
	require(diagnostics.translations == translations + 1U);
}

void arena_reset_discards_saved_validation_words()
{
	constexpr unsigned long generation = 8107;
	constexpr std::uint64_t base = 0xa4'0000;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	std::vector<std::uint32_t> instructions(page / sizeof(std::uint32_t),
		system_call);
	JitBacking backing{1};
	backing.put(0, std::as_bytes(std::span{instructions}));
	JitMapping mapping{generation, base, backing, 1};
	JitExecutor executor{
		legacy_jit_backend(),
		JitExecutorDiagnosticsOptions{
			.reuse_validated_stale_blocks = true,
			.code_arena_size = 16U * 1024U,
			.saved_word_capacity = 4,
		}};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	std::size_t compiled = 0;
	for (; compiled < instructions.size(); ++compiled) {
		cpu.pc = base + compiled * sizeof(std::uint32_t);
		require(run_once(executor, memory, generation, cpu).event ==
			::uml::cpu::EngineEvent::system_call);
		if (executor.cache_validation_diagnostics().arena_resets != 0)
			break;
	}
	require(compiled < instructions.size());
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.arena_resets == 1);
	const auto translations = diagnostics.translations;
	const auto attempts = diagnostics.validation_attempts;
	/* The arena held four words, so the blocks before the reset ran out of
	 * them; the block that triggered the reset is the first after it. */
	const auto shortfalls = diagnostics.saved_word_shortfalls;
	require(shortfalls > 0);

	for (std::size_t block = 0; block < 3; ++block) {
		cpu.pc = base + block * sizeof(std::uint32_t);
		require(run_once(executor, memory, generation, cpu).event ==
			::uml::cpu::EngineEvent::system_call);
	}
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == translations + 3U);
	require(diagnostics.validation_attempts == attempts);
	/* The saved words of the discarded blocks went with them: the four
	 * blocks since the reset fill the arena exactly, so none of them ran
	 * out of words. An arena that kept its words across the reset would
	 * refuse them all. */
	require(diagnostics.saved_word_shortfalls == shortfalls);
}

void full_saved_word_arena_runs_blocks_unvalidated()
{
	constexpr unsigned long generation = 8112;
	constexpr std::uint64_t base = 0xa8'0000;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	/* Three one-instruction blocks on the first page; the arena holds the
	 * words of two. The unrelated change below is on the second page. */
	JitBacking backing{2};
	for (std::size_t block = 0; block < 3; ++block)
		backing.put32(block * 4U, system_call);
	JitMapping mapping{generation, base, backing, 2};
	JitExecutor executor{
		legacy_jit_backend(),
		JitExecutorDiagnosticsOptions{.saved_word_capacity = 2}};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	const auto run_block = [&](std::size_t block) {
		cpu.pc = base + block * 4U;
		const auto run = run_once(executor, memory, generation, cpu);
		require(run.event == ::uml::cpu::EngineEvent::system_call);
		require(run.executed == 1);
	};
	for (std::size_t block = 0; block < 3; ++block)
		run_block(block);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 3);
	require(diagnostics.saved_word_shortfalls == 1);

	darwin_uml_static_vm_invalidate_code(base + page);
	run_block(0);
	run_block(1);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 3);
	require(diagnostics.validation_attempts == 2);
	require(diagnostics.validation_hits == 2);

	/* A block with no saved words cannot be proved unchanged, so the stale
	 * lookup translates it again, exactly as for a changed block. */
	run_block(2);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 4);
	require(diagnostics.validation_attempts == 3);
	require(diagnostics.validation_hits == 2);
	require(diagnostics.validation_mismatches == 1);
	require(diagnostics.saved_word_shortfalls == 2);
	/* The unrelated change kept every link, but nothing was compared for
	 * this block: its mismatch is no ranged miss. */
	require(diagnostics.link_ranged_misses == 0);
}

void arena_reset_recompiles_link_descriptors()
{
	constexpr unsigned long generation = 8112;
	constexpr std::uint64_t base = 0xb4'0000;
	constexpr auto target =
		base + DARWIN_UML_GUEST_PAGE_SIZE - sizeof(std::uint32_t);
	constexpr std::size_t sources = 512;
	JitBacking backing{1};
	for (std::size_t index = 0; index < sources; ++index) {
		const auto source = base + index * sizeof(std::uint32_t);
		backing.put32(index * sizeof(std::uint32_t),
			branch(source, target));
	}
	backing.put32(target - base, system_call);
	JitMapping mapping{generation, base, backing, 1};
	JitExecutor executor{
		legacy_jit_backend(),
		JitExecutorDiagnosticsOptions{.code_arena_size = 4096}};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	cpu.pc = target;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	std::uint64_t reset_source = 0;
	for (std::size_t index = 0; index < sources; ++index) {
		cpu.pc = base + index * sizeof(std::uint32_t);
		const auto run = run_once(executor, memory, generation, cpu);
		if (executor.cache_validation_diagnostics().arena_resets != 0) {
			reset_source = base + index * sizeof(std::uint32_t);
			require(run.event == ::uml::cpu::EngineEvent::continued);
			require(cpu.pc == target);
			break;
		}
		require(run.event == ::uml::cpu::EngineEvent::system_call);
		require(run.executed == 2);
	}
	require(reset_source != 0);
	require(executor.cache_validation_diagnostics().arena_resets == 1);

	cpu.pc = target;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	cpu.pc = reset_source;
	const auto linked = run_once(executor, memory, generation, cpu);
	require(linked.event == ::uml::cpu::EngineEvent::system_call);
	require(linked.executed == 2);
}

void reordered_words_cannot_hide_behind_a_digest_collision()
{
	constexpr unsigned long generation = 8108;
	constexpr std::uint64_t base = 0xa8'0000;
	constexpr auto first = move_immediate(0, 1);
	constexpr std::uint32_t second = 0x9100'0800U; // add x0, x0, #2
	static_assert((first ^ second) == (second ^ first));
	static_assert(static_cast<std::uint32_t>(first + second) ==
		static_cast<std::uint32_t>(second + first));
	JitBacking backing{1};
	backing.put32(0, first);
	backing.put32(4, second);
	backing.put32(8, system_call);
	JitMapping mapping{generation, base, backing, 1};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	cpu.pc = base;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 3);

	write_mapped32(generation, base, second);
	write_mapped32(generation, base + 4, first);
	darwin_uml_static_vm_invalidate_code(base);
	cpu.pc = base;
	cpu.registers[0] = 0;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);
	require(cpu.registers[0] == 1);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 2);
	require(diagnostics.validation_mismatches == 1);
	require(diagnostics.validation_hits == 0);
}

struct Timing final {
	std::chrono::nanoseconds elapsed{};
	JitCacheValidationDiagnostics diagnostics{};
};

[[nodiscard]] Timing repeated_unrelated_changes(
	bool reuse, unsigned long generation, std::uint64_t base)
{
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::size_t iterations = 128;
	JitBacking backing{2};
	backing.put32(0, move_immediate(0, 7));
	backing.put32(4, system_call);
	JitMapping mapping{generation, base, backing, 2};
	JitExecutor executor{
		legacy_jit_backend(),
		JitExecutorDiagnosticsOptions{
			.reuse_validated_stale_blocks = reuse,
		}};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = base;
	require(run_once(executor, memory, generation, cpu).event ==
		::uml::cpu::EngineEvent::system_call);

	const auto start = std::chrono::steady_clock::now();
	for (std::size_t iteration = 0; iteration < iterations; ++iteration) {
		darwin_uml_static_vm_invalidate_code(base + page);
		cpu.pc = base;
		require(run_once(executor, memory, generation, cpu).event ==
			::uml::cpu::EngineEvent::system_call);
	}
	const auto end = std::chrono::steady_clock::now();
	const auto diagnostics = executor.cache_validation_diagnostics();
	if (reuse) {
		require(diagnostics.translations == 1);
		require(diagnostics.validation_hits == iterations);
	} else {
		require(diagnostics.translations == iterations + 1U);
		require(diagnostics.validation_attempts == 0);
	}
	return {
		.elapsed =
			std::chrono::duration_cast<std::chrono::nanoseconds>(end - start),
		.diagnostics = diagnostics,
	};
}

void stale_sequence_control_reports_avoided_translation_work()
{
	const auto reused = repeated_unrelated_changes(true, 8109, 0xac'0000);
	const auto control = repeated_unrelated_changes(false, 8110, 0xb0'0000);
	std::fprintf(stderr,
		"JIT exact cache validation: reused=%llu ns/%llu translations "
		"control=%llu ns/%llu translations\n",
		static_cast<unsigned long long>(reused.elapsed.count()),
		static_cast<unsigned long long>(reused.diagnostics.translations),
		static_cast<unsigned long long>(control.elapsed.count()),
		static_cast<unsigned long long>(control.diagnostics.translations));
}

/* An executor's cache is a bounded working set. Fill half of its configured
 * entry population and require it to remain useful on a second pass.
 */
void private_cache_retains_its_bounded_working_set()
{
	constexpr unsigned long generation = 8111;
	constexpr std::uint64_t base = 0x100'0000;
	const auto geometry = arm64::jit_cache_geometry();
	require(geometry.total_bytes() <=
		arm64::default_jit_cache_budget_per_executor);
	/* Consecutive two-instruction blocks vary PC in eight-byte steps, so this
	 * pattern exercises one eighth of the low-bit-indexed sets before the
	 * higher-bit mix changes. Fill all four ways of that effective set range.
	 */
	const auto blocks = std::min<std::size_t>(
		geometry.cache_sets * arm64::cache_ways / 8U, 16384U);
	const auto pages =
		blocks * 8U / DARWIN_UML_GUEST_PAGE_SIZE;
	require(blocks != 0 &&
		blocks * 8U % DARWIN_UML_GUEST_PAGE_SIZE == 0);

	JitBacking backing{pages};
	for (std::size_t block = 0; block < blocks; ++block) {
		backing.put32(block * 8U,
			move_immediate(0, static_cast<unsigned>(block & 0xffffU)));
		backing.put32(block * 8U + 4U, system_call);
	}
	JitMapping mapping{generation, base, backing, pages};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};

	for (std::size_t block = 0; block < blocks; ++block) {
		cpu.pc = base + block * 8U;
		const auto run = run_once(executor, memory, generation, cpu);
		require(run.event == ::uml::cpu::EngineEvent::system_call);
	}
	const auto filled = executor.cache_validation_diagnostics().translations;
	require(filled == blocks);

	for (std::size_t block = 0; block < blocks; ++block) {
		cpu.pc = base + block * 8U;
		const auto run = run_once(executor, memory, generation, cpu);
		require(run.event == ::uml::cpu::EngineEvent::system_call);
	}
	const auto retranslated =
		executor.cache_validation_diagnostics().translations - filled;
	std::fprintf(stderr,
		"JIT private cache capacity: %zu blocks filled, %llu retranslated "
		"on the second pass\n",
		blocks, static_cast<unsigned long long>(retranslated));
	/* Set-associative collisions evict a small tail. The former capacity
	 * would have evicted essentially all of it, and an arena reset would
	 * too, so this bound covers both regressions.
	 */
	require(retranslated * 50U < blocks);
}

void geometry_stays_inside_representative_budgets()
{
	constexpr std::size_t gib = std::size_t{1024} * 1024U * 1024U;
	constexpr std::array guest_sizes{4U * gib, 8U * gib, 16U * gib};
	std::optional<arm64::JitCacheGeometry> expected_geometry;
	for (const auto guest_bytes : guest_sizes) {
		const auto whole_process_budget = guest_bytes / 2U;
		const auto geometry =
			arm64::derive_jit_cache_geometry(whole_process_budget, 10);
		require(geometry.total_bytes() <=
			arm64::default_jit_cache_budget_per_executor);
		require(geometry.total_bytes() * 10U <= whole_process_budget);
		if (whole_process_budget >=
			10U * arm64::default_jit_cache_budget_per_executor) {
			if (expected_geometry)
				require(geometry == *expected_geometry);
			else
				expected_geometry = geometry;
		}
	}
}

void native_translation_preserves_fault_prefixes()
{
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr unsigned long generation = 19'701U;
	constexpr std::uint64_t base = 0x410'0000U;
	JitBacking backing{2};
	backing.put32(0, move_immediate(0, 19));
	backing.put32(4, system_call);
	backing.put32(64, move_immediate(0, 23));
	backing.put32(68, 0xf900'0022U); // str x2, [x1]
	backing.put32(72, system_call);
	backing.put32(128, move_immediate(0, 29));
	backing.put32(132, 0U); // UDF: the faulting instruction does not retire.
	backing.put32(page - 4U, move_immediate(0, 31));
	JitMapping mapping{generation, base, backing, 1};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = base;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == 2 && cpu.registers[0] == 19);
	require(executor.cache_validation_diagnostics().translations == 1);
	const auto translated = executor.cache_validation_diagnostics();
	cpu.pc = base;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(executor.cache_validation_diagnostics().translations ==
		translated.translations);

	cpu.pc = base + 64U;
	cpu.registers[1] = base + page;
	cpu.registers[2] = 0x1234U;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::memory_fault);
	require(run.executed == 1 && cpu.pc == base + 68U);
	require(cpu.registers[0] == 23);
	require(executor.fault_address() == base + page);
	require(executor.fault_access() == uml::memory::Access::write);
	require(backing.get64(page) == 0);

	cpu.pc = base + 128U;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::illegal_instruction);
	require(run.executed == 1 && cpu.pc == base + 132U);
	require(cpu.registers[0] == 29);

	// A speculative fetch of the next page must not suppress its valid prefix.
	cpu.pc = base + page - 4U;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::continued);
	require(run.executed == 1 && cpu.pc == base + page);
	require(cpu.registers[0] == 31);
	run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::memory_fault);
	require(run.executed == 0);
	require(executor.fault_access() == uml::memory::Access::execute);
}

/* The virtual CPU does not implement FEAT_PAuth: every non-hint PAC, AUT,
 * XPAC, PACGA, LDRA, and authenticated-branch encoding is UNDEFINED, and the
 * hint-space forms retire as NOPs. */
void pointer_authentication_instructions_are_undefined()
{
	constexpr unsigned long generation = 19'705U;
	constexpr std::uint64_t base = 0x450'0000U;
	constexpr std::array unavailable{
		0xdac1'0020U, // pacia x0, x1
		0xdac1'23e0U, // paciza x0
		0xdac1'43e0U, // xpaci x0
		0x9ac2'3020U, // pacga x0, x1, x2
		0xf820'0420U, // ldraa x0, [x1]
		0xf8a0'0420U, // ldrab x0, [x1]
		0xd71f'0801U, // braa x0, x1
		0xd71f'0c01U, // brab x0, x1
		0xd73f'0801U, // blraa x0, x1
		0xd61f'081fU, // braaz x0
		0xd65f'0bffU, // retaa
		0xd65f'0fffU, // retab
	};
	JitBacking backing{1};
	for (std::size_t index = 0; index < unavailable.size(); ++index) {
		backing.put32(index * 16U, move_immediate(9, 61));
		backing.put32(index * 16U + 4U, unavailable[index]);
		backing.put32(index * 16U + 8U, system_call);
	}
	constexpr std::array hints{
		7U, 8U, 10U, 12U, 14U, 24U, 25U, 26U, 27U, 28U, 29U, 30U, 31U,
		39U,
	};
	constexpr auto hint_offset = unavailable.size() * 16U;
	for (std::size_t index = 0; index < hints.size(); ++index)
		backing.put32(hint_offset + index * 4U,
			0xd503'201fU | hints[index] << 5);
	backing.put32(hint_offset + hints.size() * 4U, system_call);
	JitMapping mapping{generation, base, backing, 1};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	for (std::size_t index = 0; index < unavailable.size(); ++index) {
		cpu.pc = base + index * 16U;
		cpu.registers[0] = base;
		cpu.registers[1] = base;
		cpu.registers[9] = 0;
		const auto run = run_once(executor, memory, generation, cpu);
		require(run.event == ::uml::cpu::EngineEvent::illegal_instruction);
		require(run.executed == 1 && cpu.pc == base + index * 16U + 4U);
		require(cpu.registers[0] == base && cpu.registers[9] == 61);
	}
	/* Every hint-space form is a NOP: no signing, authentication, or
	 * stripping of X30, X17, or SP-relative state. */
	cpu.pc = base + hint_offset;
	cpu.registers[16] = 0x0012'3456'789a'bcdeU;
	cpu.registers[17] = base + 0x40U;
	cpu.registers[30] = 0x0000'7fff'1234'5678U;
	auto expected = cpu;
	const auto run = run_once(executor, memory, generation, cpu);
	require(run.event == ::uml::cpu::EngineEvent::system_call);
	require(run.executed == hints.size() + 1U);
	require(cpu.registers == expected.registers && cpu.sp == expected.sp);
}

void exclusive_and_system_blocks_are_translated()
{
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr unsigned long generation = 19'702U;
	constexpr std::uint64_t base = 0x420'0000U;
	JitBacking backing{2};
	backing.put32(0, 0xc85f'7c23U); // ldxr x3, [x1]
	backing.put32(4, system_call);
	backing.put32(64, 0xd503'3fdfU); // isb
	backing.put32(68, system_call);
	backing.put64(page, 41);
	JitMapping mapping{generation, base, backing, 2};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = base;
	cpu.registers[1] = base + page;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.executed == 1 && cpu.registers[3] == 41);
	require(executor.cache_validation_diagnostics().translations != 0);
	cpu.pc = base + 64U;
	run = run_once(executor, memory, generation, cpu);
	require(run.executed >= 1);
}

/* A dispatch is counted when it starts a translated block, and as reserved
 * when any vCPU holds a reservation at that moment, whether or not its block
 * stores: the share the step 0 measurement of the next backend reads. */
void dispatches_count_the_reservation_held_at_their_start()
{
	constexpr unsigned long generation = 19'710U;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::uint64_t base = 0x480'0000U;
	constexpr std::uint64_t plain = base;
	constexpr std::uint64_t load_exclusive = base + 64U;
	constexpr std::uint64_t clear = base + 128U;
	JitBacking backing{2};
	backing.put32(0, move_immediate(0, 1));
	backing.put32(4, system_call);
	backing.put32(64, 0xc85f'7c23U); // ldxr x3, [x1]
	backing.put32(68, system_call);
	backing.put32(128, 0xd503'3f5fU); // clrex
	backing.put32(132, system_call);
	backing.put64(page, 41);
	JitMapping mapping{generation, base, backing, 2};
	JitExecutor executor{legacy_jit_backend()};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.registers[1] = base + page;
	const auto held = [] {
		return jit_test::exclusive_monitor_state_for_testing()
			.active_reservations;
	};
	/* The reservation lives as long as the run does, so one run holds all
	 * the dispatches. */
	const auto dispatch = [&](std::uint64_t pc) {
		cpu.pc = pc;
		std::size_t executed = 0;
		const auto event =
			executor.run_block(cpu, memory, generation, executed);
		require(event == ::uml::cpu::EngineEvent::system_call ||
			event == ::uml::cpu::EngineEvent::continued);
		return executed;
	};
	require(held() == 0);
	require(executor.begin_execution(generation, base));

	require(dispatch(plain) == 2);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.dispatches == 1);
	require(diagnostics.reserved_dispatches == 0);

	/* The load-exclusive's own dispatch starts before it holds anything. */
	require(dispatch(load_exclusive) == 1);
	require(held() == 1);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.dispatches == 2);
	require(diagnostics.reserved_dispatches == 0);

	/* A block that never stores counts as well. */
	require(dispatch(plain) == 2);
	require(dispatch(plain) == 2);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.dispatches == 4);
	require(diagnostics.reserved_dispatches == 2);

	/* The CLREX starts under the reservation and ends it. */
	require(dispatch(clear) == 1);
	require(held() == 0);
	require(dispatch(plain) == 2);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.dispatches == 6);
	require(diagnostics.reserved_dispatches == 3);
	executor.end_execution();
	require(held() == 0);
}

[[nodiscard]] std::size_t dispatch_once(JitExecutor &executor,
	StaticGuestMemory &memory, unsigned long generation,
	arm64::CpuState &cpu, ::uml::cpu::EngineEvent expected)
{
	std::size_t executed = 0;
	require(executor.run_block(cpu, memory, generation, executed) ==
		expected);
	return executed;
}

/* A dispatch that runs translated code counts once on every path that does:
 * the one instruction a trap-enabled FPCR, a single step or a live IT state
 * runs alone counts as a block does, and its reservation sample is the one
 * taken when it was ready to run. The sequence is the review's: LDXR, MSR
 * FPCR enabling the invalid-operation trap, FADD, MOV, SVC. */
void single_instruction_dispatches_are_counted_once()
{
	constexpr unsigned long generation = 19'711U;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::uint64_t base = 0x490'0000U;
	using Event = ::uml::cpu::EngineEvent;
	JitBacking backing{2};
	backing.put32(0, 0xc85f'7c23U); // ldxr x3, [x1]
	backing.put32(4, 0xd51b'4402U); // msr fpcr, x2
	backing.put32(8, 0x1e62'2820U); // fadd d0, d1, d2
	backing.put32(12, move_immediate(4, 1));
	backing.put32(16, system_call);
	backing.put64(page, 41);
	JitMapping mapping{generation, base, backing, 2};
	const auto held = [] {
		return jit_test::exclusive_monitor_state_for_testing()
			.active_reservations;
	};
	{
		JitExecutor executor{legacy_jit_backend()};
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		cpu.pc = base;
		cpu.registers[1] = base + page;
		cpu.registers[2] = 0x100U; // FPCR.IOE
		require(held() == 0);
		require(executor.begin_execution(generation, base));
		const std::array<std::pair<std::uint64_t, std::uint64_t>, 5> after{{
			{1, 0}, {2, 1}, {3, 2}, {4, 3}, {5, 4}}};
		for (std::size_t step = 0; step < after.size(); ++step) {
			require(dispatch_once(executor, memory, generation, cpu,
				step + 1U < after.size() ? Event::continued
							 : Event::system_call) == 1);
			const auto diagnostics =
				executor.cache_validation_diagnostics();
			require(diagnostics.dispatches == after[step].first);
			require(diagnostics.reserved_dispatches ==
				after[step].second);
			if (step == 0)
				require(held() == 1);
		}
		require(cpu.registers[4] == 1 && cpu.registers[3] == 41);
		executor.end_execution();
		require(held() == 0);
	}
	/* A single step: every instruction is a dispatch. */
	{
		JitExecutor executor{legacy_jit_backend()};
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		cpu.pc = base + 12U;
		executor.set_single_step(true);
		require(executor.begin_execution(generation, base));
		require(dispatch_once(executor, memory, generation, cpu,
			Event::continued) == 1);
		require(dispatch_once(executor, memory, generation, cpu,
			Event::system_call) == 1);
		executor.end_execution();
		const auto diagnostics = executor.cache_validation_diagnostics();
		require(diagnostics.dispatches == 2);
		require(diagnostics.reserved_dispatches == 0);
		require(cpu.registers[4] == 1);
	}
}

/* The AArch32 entry's one-instruction paths: a single step, and an entry in
 * the middle of an IT block, which no block translation serves. */
void aarch32_single_instruction_dispatches_are_counted_once()
{
	constexpr unsigned long generation = 19'712U;
	constexpr std::uint32_t base = 0x4a0'0000U;
	JitBacking backing{1};
	backing.put32(0, 0xe280'0001U);  // add r0, r0, #1
	backing.put32(4, 0xe280'000aU);  // add r0, r0, #10
	backing.put32(8, 0xef00'0000U);  // svc #0
	const std::uint16_t thumb_move = 0x2005U; // movs r0, #5
	backing.put(0x100, std::as_bytes(std::span{&thumb_move, 1}));
	JitMapping mapping{generation, base, backing, 1};
	StaticGuestMemory memory;
	const auto step = [&](JitExecutor &executor, arm64::CpuState &cpu) {
		require(executor.begin_execution(generation, cpu.pc));
		std::size_t executed = 0;
		const auto event = executor.run_a32_block(
			cpu, memory, generation, executed);
		executor.end_execution();
		require(executed == 1);
		return event;
	};
	{
		JitExecutor executor{legacy_jit_backend()};
		executor.set_single_step(true);
		arm64::CpuState cpu{};
		cpu.a32 = 1;
		cpu.pc = arm64::aarch32::a32_key(base);
		require(step(executor, cpu) == ::uml::cpu::EngineEvent::continued);
		require(step(executor, cpu) == ::uml::cpu::EngineEvent::continued);
		require(step(executor, cpu) ==
			::uml::cpu::EngineEvent::system_call);
		require(cpu.registers[0] == 11);
		const auto diagnostics = executor.cache_validation_diagnostics();
		require(diagnostics.dispatches == 3);
		require(diagnostics.reserved_dispatches == 0);
	}
	{
		JitExecutor executor{legacy_jit_backend()};
		arm64::CpuState cpu{};
		cpu.a32 = 1;
		cpu.a32_itstate = 0xe8; // the last instruction of an IT AL block
		cpu.pc = arm64::aarch32::t32_key(base + 0x100U);
		require(step(executor, cpu) == ::uml::cpu::EngineEvent::continued);
		require(cpu.registers[0] == 5 && cpu.a32_itstate == 0);
		const auto diagnostics = executor.cache_validation_diagnostics();
		require(diagnostics.dispatches == 1);
		require(diagnostics.reserved_dispatches == 0);
	}
}

/* A reservation is the process's, not the executing vCPU's: one vCPU holds
 * one across another executor's dispatches, which count it, in both
 * instruction sets, and a dispatch whose tracked variant cannot be made falls
 * back to one instruction without counting twice. */
void a_peer_reservation_counts_for_the_other_executors_dispatches()
{
	constexpr unsigned long generation = 19'713U;
	constexpr auto page = DARWIN_UML_GUEST_PAGE_SIZE;
	constexpr std::uint64_t base = 0x4b0'0000U;
	using Event = ::uml::cpu::EngineEvent;
	JitBacking backing{2};
	backing.put32(0, 0xc85f'7c23U); // ldxr x3, [x1]
	backing.put32(4, system_call);
	backing.put32(64, move_immediate(0, 1));
	backing.put32(68, system_call);
	backing.put32(128, 0xf900'0020U); // str x0, [x1]
	backing.put32(132, system_call);
	backing.put32(192, 0xe280'0001U); // add r0, r0, #1 (A32)
	backing.put32(196, 0xef00'0000U); // svc #0 (A32)
	backing.put64(page, 41);
	JitMapping mapping{generation, base, backing, 2};
	const auto held = [] {
		return jit_test::exclusive_monitor_state_for_testing()
			.active_reservations;
	};
	/* The budget admits two executors. The peer keeps no saved words, so it
	 * cannot rebuild a block's tracked variant. */
	JitExecutor holder{legacy_jit_backend()};
	JitExecutor peer{
		legacy_jit_backend(),
		JitExecutorDiagnosticsOptions{.saved_word_capacity = 0}};
	StaticGuestMemory memory;
	arm64::CpuState holder_cpu{};
	arm64::CpuState peer_cpu{};
	holder_cpu.pc = base;
	holder_cpu.registers[1] = base + page;
	require(held() == 0);

	/* Nothing is held: the peer's dispatch is not reserved. */
	require(peer.begin_execution(generation, base + 64U));
	peer_cpu.pc = base + 64U;
	require(dispatch_once(peer, memory, generation, peer_cpu,
		Event::system_call) == 2);
	peer.end_execution();
	auto diagnostics = peer.cache_validation_diagnostics();
	require(diagnostics.dispatches == 1);
	require(diagnostics.reserved_dispatches == 0);

	require(holder.begin_execution(generation, base));
	require(dispatch_once(holder, memory, generation, holder_cpu,
		Event::continued) == 1);
	require(held() == 1);
	diagnostics = holder.cache_validation_diagnostics();
	require(diagnostics.dispatches == 1);
	require(diagnostics.reserved_dispatches == 0);

	/* The peer's block does not store, and its vCPU holds nothing. */
	require(peer.begin_execution(generation, base + 64U));
	peer_cpu.pc = base + 64U;
	require(dispatch_once(peer, memory, generation, peer_cpu,
		Event::system_call) == 2);
	peer.end_execution();
	require(held() == 1);
	diagnostics = peer.cache_validation_diagnostics();
	require(diagnostics.dispatches == 2);
	require(diagnostics.reserved_dispatches == 1);

	/* So does an AArch32 dispatch. */
	{
		arm64::CpuState a32_cpu{};
		a32_cpu.a32 = 1;
		a32_cpu.pc = arm64::aarch32::a32_key(
			static_cast<std::uint32_t>(base + 192U));
		require(peer.begin_execution(generation, a32_cpu.pc));
		std::size_t executed = 0;
		require(peer.run_a32_block(a32_cpu, memory, generation,
			executed) == Event::system_call);
		peer.end_execution();
		diagnostics = peer.cache_validation_diagnostics();
		require(diagnostics.dispatches == 3);
		require(diagnostics.reserved_dispatches == 2);
	}

	/* A store under the reservation needs its tracked variant, which an
	 * executor with no saved words cannot make: the dispatch falls back to
	 * its first instruction and counts once, reserved. */
	{
		arm64::CpuState cpu{};
		cpu.pc = base + 128U;
		cpu.registers[1] = base + page + 8U;
		require(peer.begin_execution(generation, cpu.pc));
		require(dispatch_once(peer, memory, generation, cpu,
			Event::continued) == 1);
		peer.end_execution();
		diagnostics = peer.cache_validation_diagnostics();
		require(diagnostics.dispatches == 4);
		require(diagnostics.reserved_dispatches == 3);
	}

	holder.end_execution();
	require(held() == 0);
	diagnostics = holder.cache_validation_diagnostics();
	require(diagnostics.dispatches == 1);
	require(diagnostics.reserved_dispatches == 0);
}

/* The AArch32 entry stores what it translates the way the A64 one does: each
 * block is a translation, and one with a direct exit takes a link record. */
void aarch32_blocks_are_counted_like_aarch64_ones()
{
	constexpr unsigned long generation = 19'706U;
	constexpr std::uint32_t base = 0x460'0000U;
	constexpr std::uint32_t target = base + 0x40U;
	JitBacking backing{1};
	backing.put32(0, 0xe280'0001U); // add r0, r0, #1
	/* b target: the offset counts words from the PC, which reads eight
	 * ahead of the branch. */
	backing.put32(4, 0xea00'0000U |
		((target - (base + 4U + 8U)) / 4U & 0x00ff'ffffU));
	backing.put32(0x40, 0xe280'000aU); // add r0, r0, #10
	backing.put32(0x44, 0xef00'0000U); // svc #0
	JitMapping mapping{generation, base, backing, 1};
	StaticGuestMemory memory;
	const auto run_to_svc = [&](JitExecutor &executor) {
		arm64::CpuState cpu{};
		cpu.a32 = 1;
		cpu.pc = arm64::aarch32::a32_key(base);
		for (unsigned step = 0; step < 4; ++step) {
			require(executor.begin_execution(generation, cpu.pc));
			std::size_t executed = 0;
			const auto event = executor.run_a32_block(
				cpu, memory, generation, executed);
			executor.end_execution();
			if (event == ::uml::cpu::EngineEvent::system_call) {
				require(cpu.registers[0] == 11);
				return;
			}
			require(event == ::uml::cpu::EngineEvent::continued);
		}
		require(false);
	};
	JitExecutor executor{legacy_jit_backend()};
	run_to_svc(executor);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 2);
	require(diagnostics.target_link_refusals == 0);
	require(diagnostics.direct_link_table_high_water > 0);
	/* Two blocks, the second translated after the first, so no chain. */
	require(diagnostics.dispatches == 2);
	require(diagnostics.reserved_dispatches == 0);
}

} // namespace

int main()
{
	const uml::testing::RuntimeTestRoute runtime_route;
	constexpr std::size_t mib = std::size_t{1024} * 1024U;
	/* Two executors at their 256 MiB cap. */
	require(arm64::set_jit_cache_budget(2U * 256U * mib, 2));
	native_translation_preserves_fault_prefixes();
	exclusive_and_system_blocks_are_translated();
	dispatches_count_the_reservation_held_at_their_start();
	single_instruction_dispatches_are_counted_once();
	aarch32_single_instruction_dispatches_are_counted_once();
	a_peer_reservation_counts_for_the_other_executors_dispatches();
	pointer_authentication_instructions_are_undefined();
	aarch32_blocks_are_counted_like_aarch64_ones();
	geometry_stays_inside_representative_budgets();
	private_cache_retains_its_bounded_working_set();
	unrelated_page_change_reuses_exact_block();
	in_block_change_rejects_saved_words();
	executable_permission_change_rejects_saved_block();
	remapped_code_is_refetched_from_the_current_mapping();
	cross_page_block_is_validated_completely();
	unrelated_change_keeps_the_chains();
	related_change_retires_only_the_blocks_it_touches();
	aarch32_change_retires_only_the_blocks_it_touches(false);
	aarch32_change_retires_only_the_blocks_it_touches(true);
	flushed_page_with_the_same_code_links_again();
	unnamed_changes_wipe_every_record();
	cross_page_block_is_retired_by_either_page();
	record_refreshed_without_selectors_is_listed_later();
	process_switches_retain_only_their_own_validated_links();
	exited_address_spaces_do_not_exhaust_link_tables();
	cache_replacement_keeps_validation_metadata_bounded();
	arena_reset_discards_saved_validation_words();
	full_saved_word_arena_runs_blocks_unvalidated();
	arena_reset_recompiles_link_descriptors();
	reordered_words_cannot_hide_behind_a_digest_collision();
	stale_sequence_control_reports_avoided_translation_work();
	return 0;
}

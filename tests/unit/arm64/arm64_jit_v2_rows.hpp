// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The harness of the v2 backend's rows: the guest's memory, the same program
 * run by an executor with the v2 backend and by one with the legacy backend
 * (which must leave the same registers, memory, event, retired count and
 * fault report), and what the rows state about v2's own part in the run.
 */
#pragma once

#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "cpu/arm64/jit/jit_cache.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_publication.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "cpu/engine.hpp"
#include "memory/static_guest_memory.hpp"
#include "platform/apple/host_features.hpp"

#include <array>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <vector>

namespace v2_rows {

using namespace uml::emulator::tests;

namespace arm64 = uml::cpu::arm64;
namespace jit_test = uml::cpu::arm64::jit::testing;
using arm64::JitExecutor;
using arm64::JitExecutorDiagnosticsOptions;
using arm64::JitExecutorOptions;
using uml::cpu::JitBackend;
using uml::memory::Access;
using uml::memory::StaticGuestMemory;
using Event = uml::cpu::EngineEvent;

inline constexpr std::uint64_t page = DARWIN_UML_GUEST_PAGE_SIZE;
inline constexpr std::uint64_t code_base = 0xb0'0000;
/* Two data pages, then an unmapped one. */
inline constexpr std::uint64_t data_base = 0xb1'0000;
inline constexpr std::size_t data_pages = 2;
inline constexpr std::uint64_t unmapped = data_base + data_pages * page;
inline constexpr std::uint64_t tag = 0xab00'0000'0000'0000ULL;

inline constexpr std::uint32_t svc = 0xd400'0001U;
inline constexpr std::uint32_t add_x0_one = 0x9100'0400U;

/* `arena` is the code arena's size, 0 for the default. */
[[nodiscard]] inline JitExecutor make_executor(JitBackend backend,
					std::size_t arena = 0)
{
	return JitExecutor{JitExecutorOptions{.jit_backend = backend},
			   JitExecutorDiagnosticsOptions{.code_arena_size = arena}};
}

/* The guest's memory: the program at the start of a code page, two pages of
 * data, and no page after them. */
class Machine final {
public:
	/* `writable` is whether the guest may write the data pages. */
	Machine(unsigned long generation,
		const std::vector<std::uint32_t> &words,
		std::size_t pages = data_pages, bool writable = true,
		std::size_t code_pages = 1, std::size_t code_offset = 0)
		: generation_{generation}, pages_{pages}, code_pages_{code_pages},
		  code_{code_pages},
		  data_{pages},
		  code_mapping_{generation, code_base, code_, code_pages},
		  data_mapping_{generation, data_base, data_, pages,
				writable ? PROT_READ | PROT_WRITE : PROT_READ, 0,
				writable}
	{
		for (std::size_t index = 0; index < words.size(); ++index)
			code_.put32(code_offset + index * 4, words[index]);
		std::vector<std::byte> pattern(pages * page);
		for (std::size_t index = 0; index < pattern.size(); ++index)
			pattern[index] = static_cast<std::byte>(index * 7U + 3U);
		data_.put(0, pattern);
	}

	[[nodiscard]] unsigned long generation() const noexcept
	{
		return generation_;
	}

	[[nodiscard]] std::vector<std::byte> data() const
	{
		std::vector<std::byte> bytes(pages_ * page);
		data_.get(0, bytes);
		return bytes;
	}

	[[nodiscard]] std::vector<std::byte> code() const
	{
		std::vector<std::byte> bytes(page);
		code_.get(0, bytes);
		return bytes;
	}

	void put_data64(std::size_t offset, std::uint64_t value)
	{
		data_.put(offset, std::as_bytes(std::span{&value, 1}));
	}

	/* A word of the program, rewritten behind the executor's back: no change
	 * is published, so a unit cached for the old word is still valid. */
	void put_code32(std::size_t offset, std::uint32_t word)
	{
		code_.put32(offset, word);
	}

	/* The whole address space flushed and the code mapped again: the change
	 * that no range can name (`put_code32` first changes what is mapped). */
	void flush_and_remap_code()
	{
		require(darwin_uml_static_vm_flush_generation(generation_) == 0);
		require(darwin_uml_static_vm_activate(generation_) == 0);
		require(darwin_uml_static_vm_map(
				reinterpret_cast<void *>(code_base), code_.descriptor(), 0,
				code_pages_ * page, PROT_READ | PROT_WRITE | PROT_EXEC, 1,
				1) == 0);
	}

private:
	unsigned long generation_;
	std::size_t pages_;
	std::size_t code_pages_;
	JitBacking code_;
	JitBacking data_;
	JitMapping code_mapping_;
	GenerationMapping data_mapping_;
};

struct V2Counts final {
	std::uint64_t units{};
	std::uint64_t guest_instructions{};
	std::uint64_t dispatches{};
	std::uint64_t zero_length{};
	std::uint64_t refused{};
	std::uint64_t tracked{};
	std::uint64_t tracked_single{};
	std::uint64_t mismatches{};
	std::uint64_t arena_resets{};
	/* The accesses that left through the terminal exit to the legacy
	 * helper. */
	std::uint64_t terminals{};
	/* The accesses that missed the TLB and refilled it. */
	std::uint64_t refills{};
	/* The links between units (jit_executor.hpp). */
	std::uint64_t links{};
	std::uint64_t link_refusals{};
	std::uint64_t link_site_exits{};
	std::uint64_t indirect_misses{};
	std::uint64_t indirect_trains{};
	std::uint64_t edge_pool_resets{};
	std::uint64_t unit_pool_resets{};
	std::uint64_t ranged_passes{};
	std::uint64_t units_retired{};
	std::uint64_t link_wipes{};
	std::uint64_t retired_lookups{};
	std::uint64_t indirect_clears{};
	std::uint64_t superblock_units{};
	std::uint64_t superblock_entries{};
	std::uint64_t retired{};
	std::uint64_t superblock_retired{};
};

[[nodiscard]] inline V2Counts counts_of(const JitExecutor &executor)
{
	const auto diagnostics = executor.cache_validation_diagnostics();
	return {diagnostics.v2_units,
		diagnostics.v2_guest_instructions,
		diagnostics.v2_dispatches,
		diagnostics.v2_handoffs_zero_length,
		diagnostics.v2_handoffs_refused,
		diagnostics.v2_handoffs_tracked,
		diagnostics.v2_handoffs_tracked_single,
		diagnostics.validation_mismatches,
		diagnostics.arena_resets,
		diagnostics.v2_terminals,
		diagnostics.v2_refills,
		diagnostics.v2_links_made,
		diagnostics.v2_link_refusals,
		diagnostics.v2_link_site_exits,
		diagnostics.v2_indirect_misses,
		diagnostics.v2_indirect_trains,
		diagnostics.v2_edge_pool_resets,
		diagnostics.v2_unit_pool_resets,
		diagnostics.v2_ranged_passes,
		diagnostics.v2_units_retired,
		diagnostics.v2_link_wipes,
		diagnostics.v2_retired_lookups,
		diagnostics.v2_indirect_clears,
		diagnostics.v2_superblock_units,
		diagnostics.v2_superblock_entries,
		diagnostics.v2_retired,
		diagnostics.v2_superblock_retired};
}

[[nodiscard]] inline V2Counts operator-(const V2Counts &after, const V2Counts &before)
{
	return {after.units - before.units,
		after.guest_instructions - before.guest_instructions,
		after.dispatches - before.dispatches,
		after.zero_length - before.zero_length,
		after.refused - before.refused,
		after.tracked - before.tracked,
		after.tracked_single - before.tracked_single,
		after.mismatches - before.mismatches,
		after.arena_resets - before.arena_resets,
		after.terminals - before.terminals,
		after.refills - before.refills,
		after.links - before.links,
		after.link_refusals - before.link_refusals,
		after.link_site_exits - before.link_site_exits,
		after.indirect_misses - before.indirect_misses,
		after.indirect_trains - before.indirect_trains,
		after.edge_pool_resets - before.edge_pool_resets,
		after.unit_pool_resets - before.unit_pool_resets,
		after.ranged_passes - before.ranged_passes,
		after.units_retired - before.units_retired,
		after.link_wipes - before.link_wipes,
		after.retired_lookups - before.retired_lookups,
		after.indirect_clears - before.indirect_clears,
		after.superblock_units - before.superblock_units,
		after.superblock_entries - before.superblock_entries,
		after.retired - before.retired,
		after.superblock_retired - before.superblock_retired};
}

struct Result final {
	Event event{};
	std::size_t executed{};
	std::uint64_t fault_address{};
	Access fault_access{};
	bool fault_alignment{};
	arm64::CpuState cpu{};
	std::vector<std::byte> data;
	std::vector<std::byte> code;
	/* The v2 counters this run added (an executor may be a pooled one that
	 * has run before). */
	V2Counts v2_counts{};
};

/* Runs `cpu` as the engine's loop does: one begin_execution, then blocks until
 * one ends the run with an event other than a continued run. */
[[nodiscard]] inline Result run(JitExecutor &executor, const Machine &machine,
			 arm64::CpuState &cpu, std::size_t blocks = 64)
{
	StaticGuestMemory memory;
	Result result;
	const auto before = counts_of(executor);
	require(executor.begin_execution(machine.generation(), cpu.pc));
	for (std::size_t block = 0; block < blocks; ++block) {
		std::size_t executed = 0;
		result.event =
			executor.run_block(cpu, memory, machine.generation(), executed);
		result.executed += executed;
		if (result.event != Event::continued)
			break;
	}
	if (result.event == Event::memory_fault) {
		result.fault_address = executor.fault_address();
		result.fault_access = executor.fault_access();
		result.fault_alignment = executor.fault_alignment();
	}
	executor.end_execution();
	result.cpu = cpu;
	result.data = machine.data();
	result.code = machine.code();
	result.v2_counts = counts_of(executor) - before;
	return result;
}

[[nodiscard]] inline arm64::CpuState initial_state()
{
	arm64::CpuState cpu{};
	for (unsigned index = 0; index < 31; ++index)
		cpu.registers[index] = 0x0100U + index;
	cpu.registers[1] = data_base + 0x100;
	cpu.registers[2] = 8;
	cpu.registers[3] = 0x1122'3344'5566'7788ULL;
	cpu.registers[4] = 0xa5a5'a5a5'dead'beefULL;
	cpu.sp = data_base + 0x800;
	cpu.pc = code_base;
	return cpu;
}

/* `exact_executed` is false for a program that holds a store-exclusive: a
 * host store-exclusive may fail now and then, as any may, and the guest then
 * retries, so the retired count is not the same on every run. */
inline void require_same(const Result &legacy, const Result &v2,
			 bool exact_executed = true)
{
	require(v2.event == legacy.event);
	if (exact_executed)
		require(v2.executed == legacy.executed);
	require(v2.cpu.registers == legacy.cpu.registers);
	require(v2.cpu.sp == legacy.cpu.sp);
	require(v2.cpu.pc == legacy.cpu.pc);
	require(v2.cpu.nzcv == legacy.cpu.nzcv);
	require(v2.cpu.fpcr == legacy.cpu.fpcr);
	require(v2.cpu.fpsr == legacy.cpu.fpsr);
	require(std::memcmp(v2.cpu.vectors.data(), legacy.cpu.vectors.data(),
			    sizeof(v2.cpu.vectors)) == 0);
	require(v2.data == legacy.data);
	require(v2.code == legacy.code);
	if (v2.event == Event::memory_fault) {
		require(v2.fault_address == legacy.fault_address);
		require(v2.fault_access == legacy.fault_access);
		require(v2.fault_alignment == legacy.fault_alignment);
	}
}

struct Both final {
	Result legacy;
	Result v2;
};

inline unsigned long next_generation = 9200;

/* The program on each backend, from the same state and the same memory. */
template <typename Prepare>
[[nodiscard]] Both both(const std::vector<std::uint32_t> &words,
			arm64::CpuState initial, Prepare &&prepare,
			std::size_t pages = data_pages, std::size_t arena = 0,
			std::size_t blocks = 64, bool writable = true)
{
	Both pair;
	for (const auto backend : {JitBackend::legacy, JitBackend::v2}) {
		Machine machine{next_generation++, words, pages, writable};
		prepare(machine);
		auto executor = make_executor(backend, arena);
		auto cpu = initial;
		auto result = run(executor, machine, cpu, blocks);
		(backend == JitBackend::legacy ? pair.legacy : pair.v2) =
			std::move(result);
	}
	require_same(pair.legacy, pair.v2);
	return pair;
}

[[nodiscard]] inline Both both(const std::vector<std::uint32_t> &words,
			arm64::CpuState initial)
{
	return both(words, initial, [](Machine &) {});
}

/* Whether v2 ran `instructions` guest instructions and handed none of them
 * over because it refused the unit. */
inline void require_v2_ran(const Result &result, std::size_t instructions)
{
	if (result.v2_counts.guest_instructions != instructions ||
	    result.v2_counts.refused != 0)
		std::fprintf(stderr, "v2 ran %llu of %zu: units %llu refused %llu\n",
			     static_cast<unsigned long long>(
				     result.v2_counts.guest_instructions),
			     instructions,
			     static_cast<unsigned long long>(result.v2_counts.units),
			     static_cast<unsigned long long>(result.v2_counts.refused));
	require(result.v2_counts.guest_instructions == instructions);
	require(result.v2_counts.refused == 0);
}

/* The program on each backend twice, the second time from the executor's
 * cache. */
struct Twice final {
	Result legacy_cold;
	Result legacy_warm;
	Result v2_cold;
	Result v2_warm;
};

/* `same_twice` is whether the program leaves the state it began from alone,
 * so that its second run on the same memory must equal its first. */
[[nodiscard]] inline Twice twice(const std::vector<std::uint32_t> &words,
			  const arm64::CpuState &initial, bool same_twice = true)
{
	Twice both_runs;
	for (const auto backend : {JitBackend::legacy, JitBackend::v2}) {
		Machine machine{next_generation++, words};
		auto executor = make_executor(backend);
		auto cold_cpu = initial;
		auto cold = run(executor, machine, cold_cpu);
		auto warm_cpu = initial;
		auto warm = run(executor, machine, warm_cpu);
		(backend == JitBackend::legacy ? both_runs.legacy_cold
					       : both_runs.v2_cold) = std::move(cold);
		(backend == JitBackend::legacy ? both_runs.legacy_warm
					       : both_runs.v2_warm) = std::move(warm);
	}
	require_same(both_runs.legacy_cold, both_runs.v2_cold);
	require_same(both_runs.legacy_warm, both_runs.v2_warm);
	if (same_twice)
		require_same(both_runs.v2_cold, both_runs.v2_warm);
	return both_runs;
}

/* Whether v2 ran the program's words from its cache: no unit compiled, none
 * refused, and the units that ran cold ran again (a unit the cold run linked
 * is entered with the unit before it, so the warm run dispatches no more). */
inline void require_v2_ran_warm(const Twice &runs, std::size_t instructions)
{
	require_v2_ran(runs.v2_cold, instructions);
	require(runs.v2_warm.v2_counts.units == 0);
	require(runs.v2_warm.v2_counts.refused == 0);
	require(runs.v2_warm.v2_counts.dispatches <=
		runs.v2_cold.v2_counts.dispatches);
	require(runs.v2_warm.v2_counts.dispatches != 0);
	require(runs.v2_cold.v2_counts.dispatches != 0);
}

/* What the legacy backend does with a word: it translates it (and the
 * system call after it) or it does not, the word being reserved, unimplemented
 * or without a native form on the host. */
struct LegacyTranslation final {
	bool translated{};
};

[[nodiscard]] inline LegacyTranslation legacy_translation(std::uint32_t word)
{
	const std::array<std::uint32_t, 2> guest{word, svc};
	const auto compiled = jit_test::compile_block(0x5b00'0000, guest);
	LegacyTranslation result;
	result.translated = compiled.guest_instructions == 2 && !compiled.guest_illegal;
	return result;
}

/* The profiles the decision is checked on: the host's own, the baseline of
 * the Apple ABI, and the host's with one capability taken away. */
[[nodiscard]] inline std::vector<uml::cpu::HostCapabilities> capability_profiles()
{
	using Host = uml::cpu::HostCapabilities;
	using Feature = uml::cpu::ArmFeature;
	const Host probed = uml::platform::apple::probed_host_capabilities();
	std::vector<Host> profiles{probed, uml::cpu::baseline_host_capabilities()};
	const auto without_flag = [&](bool Host::*flag) {
		auto host = probed;
		host.*flag = false;
		profiles.push_back(host);
	};
	without_flag(&Host::floating_point);
	without_flag(&Host::advanced_simd);
	without_flag(&Host::fp16);
	without_flag(&Host::aes);
	without_flag(&Host::pmull);
	without_flag(&Host::sha1);
	without_flag(&Host::sha2);
	without_flag(&Host::sha3);
	without_flag(&Host::sha512);
	for (const auto feature :
	     {Feature::bf16, Feature::i8mm, Feature::dotprod, Feature::rdm,
	      Feature::fhm, Feature::frintts, Feature::fcma, Feature::jscvt,
	      Feature::lse, Feature::lrcpc, Feature::lrcpc2}) {
		auto host = probed;
		host.supported.reset(static_cast<std::size_t>(feature));
		profiles.push_back(host);
	}
	return profiles;
}

/* A guest program's vector file, from a fixed generator, with the values
 * that the corner cases need in the first registers. */
inline void fill_vectors(arm64::CpuState &cpu)
{
	std::uint64_t seed = 0x9e37'79b9'7f4a'7c15ULL;
	for (auto &lane : cpu.vectors) {
		for (auto &byte : lane.bytes) {
			seed ^= seed << 13;
			seed ^= seed >> 7;
			seed ^= seed << 17;
			byte = static_cast<std::byte>(seed >> 24);
		}
	}
	const auto put = [&](unsigned index, unsigned half, std::uint64_t value) {
		std::memcpy(cpu.vectors[index].bytes.data() + 8U * half, &value,
			    sizeof(value));
	};
	/* The smallest double denormal, 1.0, a signalling NaN, infinity. */
	put(1, 0, 1);
	put(2, 0, 0x3ff0'0000'0000'0000ULL);
	put(5, 0, 0x7ff0'0000'0000'0001ULL);
	put(7, 0, 0x7ff0'0000'0000'0000ULL);
	/* 3.75 for the conversions to integer. */
	put(3, 0, 0x400e'0000'0000'0000ULL);
}

[[nodiscard]] inline arm64::CpuState fp_state(std::uint32_t fpcr, std::uint32_t fpsr = 0)
{
	auto cpu = initial_state();
	fill_vectors(cpu);
	cpu.fpcr = fpcr;
	cpu.fpsr = fpsr;
	return cpu;
}

/* A failed requirement aborts; this names the row that was running. */
inline const char *current_row = "";

inline void report_row(int)
{
	constexpr char prefix[] = "row: ";
	(void)!::write(2, prefix, sizeof(prefix) - 1);
	(void)!::write(2, current_row, std::strlen(current_row));
	(void)!::write(2, "\n", 1);
	std::signal(SIGABRT, SIG_DFL);
	std::raise(SIGABRT);
}

/* The one row to run (a substring of its name), when the test is given one. */
inline const char *only_row = nullptr;
inline std::size_t rows_run = 0;

inline void row(const char *name, void (*body)())
{
	if (only_row != nullptr && std::strstr(name, only_row) == nullptr)
		return;
	current_row = name;
	++rows_run;
	body();
}

#define ROW(name) row(#name, &name)

} // namespace v2_rows

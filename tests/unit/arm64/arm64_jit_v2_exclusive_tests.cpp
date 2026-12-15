// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's fused exclusive runs: the hot lock sequences of the
 * Android runtime and every word class a run may hold, run by an executor
 * with the v2 backend and by one with the legacy backend, which must leave
 * the same registers, flags, memory, event and fault report, and the same
 * monitor. Each row also states what v2 did with the run: a fused run is a
 * unit whose load and store were never handed to the legacy path (only the
 * program's final system call is), and a discarded attempt left through the
 * terminal exit, which runs the load as the deferred semantic instruction. A
 * program that the legacy backend ran for both would not pass.
 */
#include "arm64_jit_gadget_reference.hpp"

#include "jit_exclusive_run_support.hpp"

#include "cpu/arm64/jit/jit_publication.hpp"
#include "cpu/arm64/jit/jit_reservation_life.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <initializer_list>
#include <span>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
using namespace a64;

constexpr std::uint64_t slot_offset = 0x100;
constexpr std::uint64_t slot = data_base + slot_offset;

/* The words of a hot sequence, padded with system calls to sixteen words: the
 * side exits of every shape leave to the word twelve past the load. */
[[nodiscard]] std::vector<std::uint32_t> program_of(const Shape &shape)
{
	std::vector<std::uint32_t> words(shape.words.begin(),
					 shape.words.begin() + shape.length);
	words.resize(16, system_call);
	return words;
}

struct Reg final {
	unsigned index;
	std::uint64_t value;
};

[[nodiscard]] std::uint64_t mask_of(unsigned size)
{
	return size == 3U ? ~std::uint64_t{} : (std::uint64_t{1} << (8U << size)) - 1U;
}

/* The word at the slot, as many bytes as the access is wide. */
[[nodiscard]] std::uint64_t slot_value(const Result &result, unsigned size)
{
	std::uint64_t value = 0;
	for (unsigned index = 0; index < (1U << size); ++index)
		value |= static_cast<std::uint64_t>(
				 std::to_integer<unsigned>(result.data[slot_offset + index]))
			 << (8U * index);
	return value;
}

/* Where the program is placed and what the guest may do with its data. */
struct Layout final {
	std::size_t pages{data_pages};
	bool writable{true};
	std::size_t code_pages{1};
	std::size_t code_offset{0};
};

/* One run of the program: the words at the slot and the one after it, and the
 * registers. */
struct Step final {
	std::uint64_t memory{};
	std::uint64_t memory_high{};
	arm64::CpuState cpu;
};

/* What a legacy executor and a v2 executor do with the same sequence of runs,
 * each on one executor, so that every run after the first is served from its
 * cache. */
[[nodiscard]] std::vector<Both> sequence(const std::vector<std::uint32_t> &words,
					 const std::vector<Step> &steps,
					 const Layout &layout = {},
					 bool tracked = false, bool compare_reference = true)
{
	std::vector<Both> results(steps.size());
	arm64::CpuState holder{};
	if (tracked)
		require(arm64::begin_jit_reservation(holder));
	Machine machine{next_generation++, words, layout.pages, layout.writable,
		layout.code_pages, layout.code_offset};
	Machine reference{next_generation++, words, layout.pages, layout.writable,
		layout.code_pages, layout.code_offset};
	auto executor = make_executor();
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	StaticGuestMemory reference_memory;
	for (std::size_t index = 0; index < steps.size(); ++index) {
		for (auto *memory : {&machine, &reference}) {
			memory->put_data64(slot_offset, steps[index].memory);
			memory->put_data64(slot_offset + 8U, steps[index].memory_high);
		}
		auto cpu = steps[index].cpu;
		results[index].v2 = run(executor, machine, cpu);
		results[index].reference = gadget_result(*gadgets, reference_memory,
			reference, steps[index].cpu);
	}
	if (tracked)
		arm64::end_jit_reservation(holder);
	/* The monitor is software-owned in v2 and host-owned in gadgets.
	 * Callers check the v2 monitor at the boundary they exercise. */
	if (compare_reference)
		for (const auto &pair : results)
			require_same(pair.reference, pair.v2, false);
	return results;
}

/* The state a sequence starts from, with the registers of a case and the
 * program counter at its entry. */
[[nodiscard]] arm64::CpuState start(std::initializer_list<Reg> registers,
				    std::uint64_t pc = code_base)
{
	arm64::CpuState cpu{};
	cpu.pc = pc;
	cpu.sp = data_base + 0x800;
	for (const auto &reg : registers)
		cpu.registers[reg.index] = reg.value;
	return cpu;
}

/* The counts of a run, as a failed requirement of require_fused prints them. */
void dump(const Result &result)
{
	const auto &c = result.v2_counts;
	std::fprintf(stderr,
		     "event %d executed %zu units %llu guest %llu dispatches %llu "
		     "fused %llu tracked %llu terminals %llu "
		     "refills %llu\n",
		     static_cast<int>(result.event), result.executed,
		     static_cast<unsigned long long>(c.units),
		     static_cast<unsigned long long>(c.guest_instructions),
		     static_cast<unsigned long long>(c.dispatches),
		     static_cast<unsigned long long>(c.fused_entries),
		     static_cast<unsigned long long>(c.tracked_units),
		     static_cast<unsigned long long>(c.terminals),
		     static_cast<unsigned long long>(c.refills));
}

/* v2 ran the run whole: nothing of it went to the legacy path, the system
 * call that ends the program included. */
void require_fused(const Result &result)
{
	const bool fused = result.v2_counts.fused_entries != 0;
	if (!fused)
		dump(result);
	require(fused);
}

/*
 * The hot sequences with the state each is run on, and what its success and
 * its exit leave behind.
 */
struct Case final {
	const Shape *shape;
	std::uint64_t memory_ok;
	std::uint64_t memory_exit;
	std::vector<Reg> registers; // besides the address register
	/* A register that differs on the exit path, where the memory alone does
	 * not make the branch leave. */
	std::vector<Reg> exit_registers;
	std::uint64_t memory_after;
	std::vector<Reg> after;
	std::uint32_t nzcv_after;
	unsigned rt;
};

constexpr std::uint64_t marker = 0x5c00'0000U;

[[nodiscard]] std::vector<Case> cases()
{
	return {
		{&shape_j1, 0, 1, {}, {}, marker, {{16, 0}, {17, marker}}, 0, 16},
		{&shape_j2, marker, 0x1234, {}, {}, 0, {{16, 0}, {17, marker}},
		 0x6000'0000U, 16},
		{&shape_c1_w, 5, 6, {{2, 5}, {0, 9}}, {}, 9, {{17, 0}, {0, 9}},
		 0x6000'0000U, 17},
		{&shape_c1_x, 0x1'0000'0005ULL, 0x2'0000'0005ULL,
		 {{2, 0x1'0000'0005ULL}, {0, 9}}, {}, 9, {{17, 0}, {0, 9}},
		 0x6000'0000U, 17},
		{&shape_l1, 0, 1, {{9, 7}}, {}, 7, {{10, 0}, {11, 7}}, 0x4000'0000U, 10},
		{&shape_u1, 5, 5, {{9, 5}}, {{9, 0x1000'0000U}}, 0, {{10, 0}, {11, 0}},
		 0x4000'0000U, 10},
	};
}

[[nodiscard]] arm64::CpuState state_of(const Case &c, bool exit_path,
				       std::uint64_t pc = code_base)
{
	auto cpu = start({}, pc);
	cpu.registers[c.shape->base] = slot;
	for (const auto &reg : c.registers)
		cpu.registers[reg.index] = reg.value;
	if (exit_path)
		for (const auto &reg : c.exit_registers)
			cpu.registers[reg.index] = reg.value;
	return cpu;
}

/* The success path: the guest ends with no monitor and the state the semantic
 * path gives. */
void check_success_state(const Both &pair, const Case &c)
{
	const auto &result = pair.v2;
	require(result.event == Event::system_call);
	require(result.cpu.exclusive_size == 0U && result.cpu.exclusive_key == 0U);
	for (const auto &reg : c.after)
		require(result.cpu.registers[reg.index] == reg.value);
	require(result.cpu.nzcv == c.nzcv_after);
	require(slot_value(result, c.shape->size) ==
		(c.memory_after & mask_of(c.shape->size)));
	/* The run and the retry word that follows it, then the system call; a
	 * host store-exclusive that failed makes the guest retry, which only
	 * adds. */
	require(result.executed >= c.shape->length + 1U);
}

/* The exit path: the attempt is discarded, the load re-executes alone and arms
 * a reservation, and the guest takes the branch the loaded value selects and
 * reaches the end without a store. */
void check_exit_state(const Both &pair, const Case &c)
{
	const auto &result = pair.v2;
	require(result.event == Event::system_call);
	require(result.executed == pair.reference.executed);
	require(result.cpu.exclusive_size == (std::size_t{1} << c.shape->size));
	require(result.cpu.exclusive_key != 0U);
	require(result.cpu.registers[c.rt] == (c.memory_exit & mask_of(c.shape->size)));
	require(slot_value(result, c.shape->size) ==
		(c.memory_exit & mask_of(c.shape->size)));
}

/* A run that ran in a unit of its own: the sequence was fused and the guest's
 * words after it went on in v2's units. */
void check_success(const Both &pair, const Case &c, bool warm)
{
	check_success_state(pair, c);
	const auto &result = pair.v2;
	if (!warm)
		require(result.v2_counts.guest_instructions >= c.shape->length);
	require(result.v2_counts.terminals == 0);
	require_fused(result);
	if (warm)
		require(result.v2_counts.units == 0 && result.v2_counts.dispatches >= 1);
}

/* A discarded attempt left through the terminal exit. */
void check_exit(const Both &pair, const Case &c, bool warm)
{
	check_exit_state(pair, c);
	const auto &result = pair.v2;
	require(result.v2_counts.terminals >= 1);
	require_fused(result);
	if (warm)
		require(result.v2_counts.units == 0 && result.v2_counts.dispatches >= 1);
}

/* Every hot sequence runs fused and leaves as the legacy backend does, by its
 * success and by each exit, and the translation serves both again. */
void the_hot_sequences_fuse_and_roll_back()
{
	for (const auto &c : cases()) {
		const auto words = program_of(*c.shape);
		const auto ok = state_of(c, false);
		const auto exit = state_of(c, true);
		const auto runs = sequence(words, {{c.memory_ok, 0, ok},
						   {c.memory_exit, 0, exit},
						   {c.memory_ok, 0, ok},
						   {c.memory_exit, 0, exit}});
		check_success(runs[0], c, false);
		check_exit(runs[1], c, false);
		check_success(runs[2], c, true);
		check_exit(runs[3], c, true);
	}
}

/* Every hot sequence with a page boundary after each of its words: the unit
 * reads on into the next page and runs the sequence whole, and the exit path
 * discards it. */
void a_sequence_that_straddles_a_page_runs_whole()
{
	for (const auto &c : cases()) {
		const auto words = program_of(*c.shape);
		for (std::size_t before = 1; before < c.shape->length; ++before) {
			const Layout layout{.code_pages = 2,
					    .code_offset = page - before * 4U};
			const auto entry = code_base + layout.code_offset;
			const auto ok = state_of(c, false, entry);
			const auto exit = state_of(c, true, entry);
			const auto runs = sequence(words,
						   {{c.memory_ok, 0, ok},
						    {c.memory_exit, 0, exit},
						    {c.memory_ok, 0, ok}},
						   layout);
			check_success(runs[0], c, false);
			check_exit(runs[1], c, false);
			check_success(runs[2], c, true);
		}
	}
}

/*
 * The base is a register of the sequence ART gives, but an interior entry
 * starts an ordinary unit: the store-exclusive there fails without a
 * reservation and succeeds with one the guest took apart from it, and v2
 * hands it to the legacy path as the word it is.
 */
void an_interior_store_entry_is_ordinary_code()
{
	for (const auto &c : cases()) {
		auto words = program_of(*c.shape);
		const auto store_index = c.shape->store_index;
		const auto store_word = c.shape->words[store_index];
		const auto store_rt = store_word & 31U;
		const auto status = (store_word >> 16U) & 31U;
		/* No retry after the store. */
		words[store_index + 1U] = system_call;
		/* An unfused load-exclusive of its own at 0x200, which goes on to
		 * the store. */
		words.resize(130, nop);
		words[128] = load_exclusive(c.shape->size, false, 5, c.shape->base);
		words[129] = branch(static_cast<int>(store_index) - 129);
		words.push_back(system_call);

		const auto store_pc = code_base + store_index * 4U;
		auto without = state_of(c, false, store_pc);
		without.registers[store_rt != 31U ? store_rt : 0U] = 0x77U;
		auto with = state_of(c, false, code_base + 0x200U);
		with.registers[store_rt != 31U ? store_rt : 0U] = 0x77U;
		const auto runs = sequence(
			words, {{c.memory_ok, 0, without}, {c.memory_ok, 0, with}}, {}, false, false);

		/* No reservation: it fails, memory untouched. */
		const auto &failed = runs[0].v2;
		require(failed.event == Event::system_call && failed.executed == 2);
		require(status == 31U || failed.cpu.registers[status] == 1U);
		require(slot_value(failed, c.shape->size) ==
			(c.memory_ok & mask_of(c.shape->size)));
		/* The store-exclusive is a unit of its own, the dispatcher's word,
		 * and so is the system call after it. */
		require(failed.v2_counts.guest_instructions == 2);
		require(failed.v2_counts.terminals == 1);

		/* A reservation taken by a load of its own: it succeeds. */
		const auto &passed = runs[1].v2;
		require(passed.event == Event::system_call && passed.executed == 4);
		require(status == 31U || passed.cpu.registers[status] == 0U);
		const auto expected = store_rt == 31U ? 0U : 0x77U;
		require(slot_value(passed, c.shape->size) == expected);
		require(passed.cpu.exclusive_size == 0U);
		/* The load of its own and the store-exclusive. */
		require(passed.v2_counts.terminals == 2);
	}
}

/*
 * A run that leaves before its store when the pair is rolled back, then loops
 * through a store-exclusive of its own with no new load: the recursion tail of
 * a thin lock. Clearing the reservation and continuing would fail that store
 * for ever; the rolled-back load re-arms it.
 */
void a_recursive_lock_makes_progress()
{
	std::vector<std::uint32_t> words{
		load_exclusive(2, true, 10, 8),
		logical_register(false, 2, false, 11, 10, 9),
		tst_w_cfffffff(10),
		branch_condition(ne, 4),
		store_exclusive(2, false, 10, 11, 8),
		compare_branch(false, true, 10, -5),
		system_call,
		/* 2: the owner re-enters: its count goes up by one */
		add_sub_immediate(false, false, false, 11, 10, 0x10) | (1U << 22U),
		store_exclusive(2, false, 12, 11, 8),
		compare_branch(false, true, 12, -9),
		system_call};
	const auto owned = start({{8, slot}, {9, 1U}});
	const auto runs = sequence(words, {{1U, 0, owned}, {0U, 0, owned}});
	/* Owned by thread 1: the count goes up and the store goes through. */
	require(runs[0].v2.event == Event::system_call);
	require(slot_value(runs[0].v2, 2) == 0x1'0001U);
	require(runs[0].v2.cpu.registers[12] == 0U && runs[0].v2.executed < 40U);
	require(runs[0].v2.v2_counts.terminals >= 1);
	/* The unowned case takes the fast path on the same code. */
	require(slot_value(runs[1].v2, 2) == 1U && runs[1].v2.cpu.registers[10] == 0U);
	require(runs[1].v2.v2_counts.terminals == 0);
}

/* The run branches on Z before any of its words sets it, and the run touches
 * a register of every kind: the flags must be the guest's at the branch. */
void the_incoming_flags_reach_a_side_exit()
{
	std::vector<std::uint32_t> words(17, system_call);
	const std::array<std::uint32_t, 7> run{
		load_exclusive(2, false, 0, 1),
		branch_condition(eq, 15), // out: the system call at word 16
		add_sub_register(false, false, false, 0, 3, 4),
		logical_register(false, 2, false, 0, 0, 6),
		logical_register(false, 1, false, 0, 0, 7),
		store_exclusive(2, false, 0, 8, 1),
		compare_branch(false, true, 0, -6),
	};
	std::copy(run.begin(), run.end(), words.begin());
	auto cpu = start({{1, slot}, {3, 1}, {4, 2}, {6, 4}, {7, 8}, {8, 0xabcd}});
	auto zero = cpu;
	zero.nzcv = 0x4000'0000U;
	const auto runs = sequence(words, {{0x1234U, 0, cpu}, {0x1234U, 0, zero},
					   {0x1234U, 0, cpu}, {0x1234U, 0, zero}});
	/* Z clear: the data register reaches memory, not the flags. */
	for (const std::size_t index : {0U, 2U}) {
		const auto &result = runs[index].v2;
		require(result.event == Event::system_call);
		require(slot_value(result, 2) == 0xabcdU && result.cpu.registers[0] == 0U);
		require(result.cpu.exclusive_size == 0U);
		require(result.v2_counts.terminals == 0);
		require_fused(result);
	}
	/* Z set: the run is discarded and the branch taken from the load. */
	for (const std::size_t index : {1U, 3U}) {
		const auto &result = runs[index].v2;
		require(result.event == Event::system_call);
		require(result.executed == runs[index].reference.executed);
		require(slot_value(result, 2) == 0x1234U);
		require(result.cpu.nzcv == 0x4000'0000U);
		require(result.cpu.exclusive_size == 4U);
		require(result.v2_counts.terminals >= 1);
		require_fused(result);
	}
	require(runs[2].v2.v2_counts.units == 0 && runs[3].v2.v2_counts.units == 0);
}

/* Enter every STXR with the recorded gadget key so a host monitor loss
 * uses the value-based completion path. Drop the software key only for the
 * planned failure. CLREX before even a planned success exercises this
 * completion without relying on a host preemption. */
[[nodiscard]] Result stepped_exclusive_reference(
	uml::cpu::CpuEngine &gadgets, StaticGuestMemory &memory,
	const Machine &machine, arm64::CpuState cpu, std::uint64_t store_pc,
	unsigned status_register, bool loses_first_attempt = false)
{
	using uml::cpu::ExitReason;
	for (std::size_t retired = 0; retired < 256U; ++retired) {
		const bool store = cpu.pc == store_pc;
		const bool planned_loss = store && loses_first_attempt;
		if (store) {
			require(cpu.exclusive_key != 0,
				"the gadget STXR must start with a live reservation key");
			if (planned_loss)
				cpu.clear_exclusive_monitor();
			asm volatile("clrex" ::: "memory");
			loses_first_attempt = false;
		}
		const auto exit = run_gadget_reference(gadgets, memory, machine, cpu, true);
		require(exit.retired_instructions == 1);
		if (store)
			require(cpu.registers[status_register] == (planned_loss ? 1U : 0U),
				"the gadget STXR status after host CLREX differs from the plan");
		if (exit.reason == ExitReason::system_call) {
			require(!loses_first_attempt);
			return {.event = Event::system_call, .executed = retired + 1U,
				.cpu = cpu, .data = machine.data(), .code = machine.code()};
		}
		require(exit.reason == ExitReason::single_step,
			"the stepped gadget reference exited before SVC");
	}
	uml::testing::fail("the stepped gadget reference did not reach SVC");
}

/* A run discarded after it set flags, and one after it wrote registers the
 * guest keeps: the guest has the state it had before the run. */
void a_discarded_run_restores_its_registers_and_flags()
{
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 3, 1),
		add_sub_register(true, true, true, 6, 3, 4), // subs x6, x3, x4
		add_sub_immediate(true, false, false, 7, 6, 3),
		branch_condition(ne, 4),
		store_exclusive(3, false, 5, 7, 1),
		compare_branch(false, true, 5, -5),
		system_call, system_call};
	const auto cpu = start({{1, slot}, {4, 0x77U}, {6, 0xdead'beefU}, {7, 0xfeed'faceU}});
	Machine reference{next_generation++, words};
	Machine candidate{next_generation++, words};
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	auto executor = make_executor();
	StaticGuestMemory memory;
	std::array<Result, 3> runs;
	const std::array<std::uint64_t, 3> values{0x1111U, 0x77U, 0x1111U};
	for (std::size_t index = 0; index < runs.size(); ++index) {
		reference.put_data64(slot_offset, values[index]);
		candidate.put_data64(slot_offset, values[index]);
		const auto expected = stepped_exclusive_reference(
			*gadgets, memory, reference, cpu, code_base + 16U, 5);
		auto state = cpu;
		runs[index] = run(executor, candidate, state);
		const auto &actual = runs[index];
		/* The branch-away paths retire exactly. On the fused store
		 * path v2 itself uses a native STXR that can fail transiently. */
		require_same(expected, actual, index != 1);
		/* Gadget LDXR records the address key and value. The JIT also
		 * records the width, checked below on its own terms. */
		require((actual.cpu.exclusive_key != 0U) ==
			(expected.cpu.exclusive_key != 0U));
	}
	/* The loaded value differs from x4: the run is discarded and the branch
	 * taken on the flags the semantic path sets. */
	for (const std::size_t index : {0U, 2U}) {
		const auto &result = runs[index];
		require(result.event == Event::system_call);
		require(result.v2_counts.terminals >= 1);
		require(result.cpu.exclusive_size == 8U);
		require_fused(result);
	}
	/* Equal: the store goes through. */
	require(runs[1].cpu.exclusive_size == 0U);
	require(runs[1].v2_counts.terminals == 0);
	require(slot_value(runs[1], 3) == 3U);
	require_fused(runs[1]);
}

/* A discarded run is re-executed from its load, so what it wrote is observable
 * only to a word of the run that reads it before the run writes it again: an
 * early side exit reads the registers and the flags the run's later words
 * set. The run branches on a register and on Z before its own words write
 * them, then writes both, then leaves on the register it wrote: the guest must
 * take the same branches the second time as the first, which the registers and
 * the flags restored from CpuState give it. */
void a_discarded_run_restores_what_its_words_read_again()
{
	constexpr unsigned out_register = 8;
	constexpr unsigned out_flags = 10;
	constexpr unsigned out_taken = 12;
	std::vector<std::uint32_t> words(14, system_call);
	const std::array<std::uint32_t, 8> run{
		load_exclusive(3, false, 3, 1),
		compare_branch(true, false, 6, out_register - 1),   // cbz x6, out_register
		branch_condition(eq, out_flags - 2),                 // b.eq out_flags
		add_sub_register(true, true, true, 6, 3, 4),         // subs x6, x3, x4
		compare_branch(true, false, 6, out_taken - 4),       // cbz x6, out_taken
		store_exclusive(3, false, 5, 7, 1),
		compare_branch(false, true, 5, -6),
		system_call};
	std::copy(run.begin(), run.end(), words.begin());
	words[out_register] = add_sub_immediate(true, false, false, 0, 0, 1);
	words[out_flags] = add_sub_immediate(true, false, false, 0, 0, 4);
	words[out_taken] = add_sub_immediate(true, false, false, 0, 0, 2);
	/* Only the three add words are followed by their own system call. */
	words[out_register + 1U] = system_call;
	words[out_flags + 1U] = system_call;
	words[out_taken + 1U] = system_call;
	auto cpu = start({{0, 0x100U}, {1, slot}, {4, 0x77U}, {6, 0x5555U}, {7, 0x99U}});
	cpu.nzcv = 0;
	const auto runs = sequence(words, {{0x77U, 0, cpu}, {0x77U, 0, cpu}});
	for (const auto &pair : runs) {
		const auto &result = pair.v2;
		require(result.event == Event::system_call);
		/* x3 equals x4: the subtraction is zero and sets Z, the second
		 * branch is taken, and the guest then leaves on it, from the load,
		 * with the register and the flags the run found. */
		require(result.cpu.registers[0] == 0x102U);
		require(result.cpu.registers[6] == 0U);
		require(result.executed == pair.reference.executed);
		require(result.v2_counts.terminals >= 1);
		require_fused(result);
	}
}

/* The rollback leaves for the terminal exit with the CpuState's own address in
 * the scratch register that names a guest address in a refill. That exit's
 * record is terminal-only, so the refill gives it the terminal exit whatever
 * the address is; a record that could resume would serve it when a guest page
 * is mapped at that very number, as a separate backing can be, and the run
 * would go on from its read probe with the CpuState's number for an address.
 * The discarded run of the row above, with a page mapped there, must be the
 * semantic load's, as on the legacy backend. */
void a_rollback_is_the_terminal_exit_with_the_cpu_address_mapped()
{
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 3, 1),
		add_sub_register(true, true, true, 6, 3, 4), // subs x6, x3, x4
		add_sub_immediate(true, false, false, 7, 6, 3),
		branch_condition(ne, 4),
		store_exclusive(3, false, 5, 7, 1),
		compare_branch(false, true, 5, -5),
		system_call, system_call};
	Both pair;
	/* A record that resumed would loop in the unit, which no budget
	 * bounds: the row ends, and is named, when the alarm does. */
	alarm(30);
	Machine machine{next_generation++, words};
	machine.put_data64(slot_offset, 0x1111U);
	machine.put_data64(slot_offset + 8U, 0);
	auto cpu = start({{1, slot}, {4, 0x77U}, {6, 0xdead'beefU}, {7, 0xfeed'faceU}});
	const auto cpu_page = reinterpret_cast<std::uint64_t>(&cpu) & ~(page - 1U);
	JitBacking other{1};
	JitMapping mapped{machine.generation(), cpu_page, other, 1};
	auto executor = make_executor();
	pair.v2 = run(executor, machine, cpu);
	alarm(0);
	require(pair.v2.executed == 5U && pair.v2.cpu.registers[6] == 0x109aU);
	require(pair.v2.event == Event::system_call);
	require(pair.v2.v2_counts.terminals >= 1);
	require(pair.v2.cpu.exclusive_size == 8U);
	require_fused(pair.v2);
}

/* The registers a run reads that the frame holds, in the registers of its
 * pool, and one more than the pool: the run declines and completes as the
 * semantic path completes it. */
void a_run_beyond_the_scratch_registers_declines()
{
	const std::vector<std::uint32_t> words{
		load_exclusive(2, false, 24, 1),
		add_sub_register(false, false, false, 25, 24, 26),
		store_exclusive(2, false, 5, 25, 1),
		compare_branch(false, true, 5, -3),
		system_call};
	const auto cpu = start({{1, slot}, {26, 5}});
	const auto runs = sequence(words, {{0x1234U, 0, cpu}, {0x1234U, 0, cpu}});
	for (const auto &pair : runs) {
		const auto &result = pair.v2;
		require(result.event == Event::system_call);
		require(result.cpu.registers[24] == 0x1234U);
		require(slot_value(result, 2) == 0x1239U);
	}
	/* The run is no run: the load and the store-exclusive are each the
	 * dispatcher's, the word between them is a unit with the store, and
	 * nothing of it is the legacy backend's. */
	require(runs[0].v2.v2_counts.units == 3);
	require(runs[0].v2.v2_counts.guest_instructions == 5);
	require(runs[0].v2.v2_counts.terminals == 2);
}

/* The registers of the guest map that the frame holds, in every place a run
 * names one: the base, the load's register, the data, the status, and the
 * stack pointer as the base. */
void the_registers_the_frame_holds_in_a_run()
{
	constexpr std::array<unsigned, 8> frame{18, 23, 24, 25, 26, 27, 28, 29};
	struct Program final {
		std::vector<std::uint32_t> words;
		std::vector<Reg> registers;
		/* What the store leaves at the slot. */
		std::uint64_t stored;
	};
	std::vector<Program> programs;
	for (const auto r : frame) {
		// the base
		programs.push_back({{load_exclusive(3, false, 0, r),
				     add_sub_immediate(true, false, false, 0, 0, 1),
				     store_exclusive(3, false, 5, 0, r),
				     compare_branch(false, true, 5, -3), system_call},
				    {{r, slot}}, 0x1235U});
		// the load's register, and the data
		programs.push_back({{load_exclusive(3, false, r, 1),
				     add_sub_immediate(true, false, false, 0, r, 1),
				     store_exclusive(3, false, 5, 0, 1),
				     compare_branch(false, true, 5, -3), system_call},
				    {}, 0x1235U});
		programs.push_back({{load_exclusive(3, false, 0, 1),
				     add_sub_immediate(true, false, false, r, 0, 1),
				     store_exclusive(3, true, 5, r, 1),
				     compare_branch(false, true, 5, -3), system_call},
				    {}, 0x1235U});
		// a register the run reads and does not write
		programs.push_back({{load_exclusive(3, false, 0, 1),
				     add_sub_register(true, false, false, 0, 0, r),
				     store_exclusive(3, false, 5, 0, 1),
				     compare_branch(false, true, 5, -3), system_call},
				    {{r, 0x40U + r}}, 0x1234U + 0x40U + r});
		// the status
		programs.push_back({{load_exclusive(3, true, 0, 1),
				     add_sub_immediate(true, false, false, 0, 0, 1),
				     store_exclusive(3, false, r, 0, 1),
				     compare_branch(false, true, r, -3), system_call},
				    {}, 0x1235U});
	}
	// two of them at once: the load's register and the data
	programs.push_back({{load_exclusive(3, false, 26, 1),
			     add_sub_immediate(true, false, false, 27, 26, 1),
			     store_exclusive(3, false, 5, 27, 1),
			     compare_branch(false, true, 5, -3), system_call},
			    {}, 0x1235U});
	// the data and the status
	programs.push_back({{load_exclusive(3, false, 0, 1),
			     add_sub_immediate(true, false, false, 26, 0, 1),
			     store_exclusive(3, false, 25, 26, 1),
			     compare_branch(false, true, 25, -3), system_call},
			    {}, 0x1235U});
	// the stack pointer as the base, aligned
	programs.push_back({{load_exclusive(3, false, 0, 31),
			     add_sub_immediate(true, false, false, 0, 0, 1),
			     store_exclusive(3, false, 5, 0, 31),
			     compare_branch(false, true, 5, -3), system_call},
			    {}, 0x1235U});
	// a load into the zero register, and a status that is the zero register
	programs.push_back({{load_exclusive(3, false, 31, 1),
			     store_exclusive(3, false, 5, 3, 1),
			     compare_branch(false, true, 5, -2), system_call},
			    {}, 0x1122'3344'5566'7788ULL});
	/* A status that is the zero register has no retry on it: the guest
	 * loops on the memory it reads back. */
	programs.push_back({{load_exclusive(3, false, 0, 1),
			     add_sub_immediate(true, false, false, 0, 0, 1),
			     store_exclusive(3, false, 31, 0, 1), load_x(6, 1),
			     add_sub_register(true, true, false, 7, 6, 0),
			     compare_branch(true, true, 7, -5), system_call},
			    {}, 0x1235U});
	programs.push_back({{load_exclusive(3, false, 0, 1),
			     add_sub_immediate(true, false, false, 26, 0, 1),
			     store_exclusive(3, false, 31, 26, 1), load_x(6, 1),
			     add_sub_register(true, true, false, 7, 6, 26),
			     compare_branch(true, true, 7, -5), system_call},
			    {}, 0x1235U});

	for (const auto &program : programs) {
		auto cpu = initial_state();
		cpu.registers[1] = slot;
		cpu.sp = slot;
		for (const auto &reg : program.registers)
			cpu.registers[reg.index] = reg.value;
		const auto runs = sequence(program.words,
					   {{0x1234U, 0, cpu}, {0x1234U, 0, cpu}});
		for (const auto &pair : runs) {
			const auto &result = pair.v2;
			require(result.event == Event::system_call);
			require(slot_value(result, 3) == program.stored);
			require(result.cpu.exclusive_size == 0U &&
				result.cpu.exclusive_key == 0U);
			require(result.v2_counts.terminals == 0);
			require_fused(result);
		}
		require(runs[1].v2.v2_counts.units == 0);
	}
}

/* A stack pointer that is not aligned, an address that is not aligned, one
 * that is read-only and one that maps nothing: the semantic path's, whatever
 * the legacy backend does with them. */
void the_faults_of_a_run_are_the_semantic_paths()
{
	const auto words = program_of(shape_j1);
	const auto fault_state = [](std::uint64_t address) {
		return start({{19, address}});
	};
	/* A page that is read-only: the store faults at its own word, after the
	 * load, the move and the branch retired. */
	{
		const Layout layout{.writable = false};
		const auto runs = sequence(words, {{0U, 0, fault_state(slot)},
						   {0U, 0, fault_state(slot)}},
					   layout);
		for (const auto &pair : runs) {
			const auto &result = pair.v2;
			require(result.event == Event::memory_fault);
			require(result.executed == 3U && result.cpu.pc == code_base + 12U);
			require(result.fault_address == slot);
			require(slot_value(result, 2) == 0U);
			require(result.v2_counts.terminals >= 1);
		}
	}
	/* The same page with a branch that skips the store: no fault. */
	{
		auto skipped = words;
		skipped[2] = compare_branch(false, true, 16, 3);
		const Layout layout{.writable = false};
		const auto runs = sequence(skipped, {{1U, 0, fault_state(slot)}}, layout);
		const auto &result = runs[0].v2;
		require(result.event == Event::system_call);
		require(result.cpu.registers[16] == 1U && slot_value(result, 2) == 1U);
	}
	/* A base that maps nothing: no instruction retired. */
	{
		const auto runs = sequence(words, {{0U, 0, fault_state(unmapped)},
						   {0U, 0, fault_state(unmapped)}});
		for (const auto &pair : runs) {
			const auto &result = pair.v2;
			require(result.event == Event::memory_fault);
			require(result.executed == 0U && result.cpu.pc == code_base);
			require(result.fault_address == unmapped);
			require(result.v2_counts.terminals >= 1);
		}
	}
	/* An address that is not aligned to the access, across a sixteen-byte
	 * block: always a fault, on a page the TLB holds as on one it does not. */
	for (const std::uint64_t offset : {13U, 14U, 15U}) {
		const auto runs = sequence(words, {{0U, 0, fault_state(slot)},
						   {0U, 0, fault_state(slot + offset)},
						   {0U, 0, fault_state(slot + offset)}});
		for (const std::size_t index : {1U, 2U}) {
			const auto &result = runs[index].v2;
			require(result.event == Event::memory_fault);
			require(result.fault_alignment);
			require(result.executed == 0U);
			require(result.v2_counts.terminals >= 1);
		}
	}
	/* A stack pointer that is not aligned to sixteen bytes, to the access or
	 * to neither: a fault whether the page is cached or not. */
	for (const std::uint64_t misalignment : {4U, 8U}) {
		const std::vector<std::uint32_t> sp_words{
			load_exclusive(3, false, 0, 31),
			add_sub_immediate(true, false, false, 0, 0, 1),
			store_exclusive(3, false, 5, 0, 31),
			compare_branch(false, true, 5, -3), system_call};
		auto cpu = start({});
		cpu.sp = slot;
		auto bad = cpu;
		bad.sp = slot + misalignment;
		const auto runs = sequence(sp_words, {{0U, 0, cpu}, {0U, 0, bad}, {0U, 0, bad}});
		for (const std::size_t index : {1U, 2U}) {
			const auto &result = runs[index].v2;
			require(result.event == Event::memory_fault);
			require(result.fault_alignment);
			require(result.executed == 0U);
			require(result.v2_counts.terminals >= 1);
		}
	}
}

/*
 * The monitor ends as a whole. A fused run replaces the software reservation
 * an unfused load-exclusive opened before it, and ends it with its store, so
 * the vCPU is left with no size and no key: nothing that asks whether the
 * vCPU holds a monitor (the executor's reconciliation, an entry into
 * ahead-of-time code) may meet a stale one.
 */
void a_fused_run_ends_the_whole_monitor()
{
	std::vector<std::uint32_t> words(32, system_call);
	/* An unfused load-exclusive: the word after it is no word of a run. */
	words[0] = load_exclusive(3, false, 5, 6);
	words[1] = branch(15);
	const auto run = program_of(shape_j1);
	std::copy(run.begin(), run.end(), words.begin() + 16);
	const auto cpu = start({{6, slot}, {19, slot}});
	const auto runs = sequence(words, {{0U, 0, cpu}, {0U, 0, cpu}});
	for (const auto &pair : runs) {
		const auto &result = pair.v2;
		require(result.event == Event::system_call);
		require(result.cpu.exclusive_size == 0U && result.cpu.exclusive_key == 0U);
		require(slot_value(result, 2) == marker);
		/* The first load-exclusive leaves for the dispatcher, the run does
		 * not. */
		require(result.v2_counts.terminals == 1);
	}
	/* The first load-exclusive is a unit of its own, the dispatcher's word;
	 * the branch, the run that follows it and the system call are v2's too,
	 * the run as the tracked unit that the load-exclusive's reservation
	 * calls for. */
	/* The load-exclusive, the branch, the run's four words, the retry branch
	 * and the system call, and the run again as its tracked unit. */
	require(runs[0].v2.v2_counts.guest_instructions == 12);
	require(runs[0].v2.v2_counts.tracked_units == 1);
	require(runs[1].v2.v2_counts.units == 0);
}

/* A fused run ends a monitor the vCPU's fields still hold, though no unfused
 * load-exclusive of this block opened it: the run's own clears are what the
 * guest sees afterwards. */
void a_fused_run_clears_the_monitor_fields()
{
	const auto words = program_of(shape_j1);
	auto cpu = start({{19, slot}});
	cpu.exclusive_size = 8;
	cpu.exclusive_key = slot;
	const auto runs = sequence(words, {{0U, 0, cpu}, {0U, 0, cpu}});
	for (const auto &pair : runs) {
		const auto &result = pair.v2;
		require(result.event == Event::system_call);
		require(slot_value(result, 2) == marker);
		require(result.cpu.exclusive_size == 0U && result.cpu.exclusive_key == 0U);
		require(result.v2_counts.terminals == 0);
	}
	require_fused(runs[0].v2);
}

/* A unit that holds no exclusive leaves the monitor's fields as they were:
 * the engines agree on a monitor the guest never touched, which the
 * instruction corpus compares. The unit is two register moves, which v2
 * lowers and runs (a NOP is a word the legacy backend takes). */
void a_unit_without_exclusives_leaves_the_monitor_alone()
{
	const std::vector<std::uint32_t> words{
		0xaa02'03e1U, // mov x1, x2
		0xaa04'03e3U, // mov x3, x4
		system_call};
	auto cpu = start({});
	const auto sentinel = data_base + page;
	cpu.exclusive_key = sentinel;
	const auto runs = sequence(words, {{0U, 0, cpu}});
	const auto &v2 = runs[0].v2;
	/* v2 entered one unit of the two moves and the system call, and ran no
	 * other word. */
	require(v2.v2_counts.units == 1 && v2.v2_counts.guest_instructions == 3 &&
		v2.v2_counts.dispatches >= 1);
	require(v2.cpu.registers[1] == cpu.registers[2] &&
		v2.cpu.registers[3] == cpu.registers[4]);
	require(v2.cpu.exclusive_size == 0U);
	require(v2.cpu.exclusive_key == sentinel);
	require(runs[0].reference.cpu.exclusive_key == sentinel);
}

/* A CLREX after an unfused load-exclusive: the reservation is over, and the
 * words after it run as they would without one. */
void a_clrex_ends_the_reservation()
{
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 5, 6),
		0xd503'3f5fU, // clrex
		add_sub_immediate(true, false, false, 1, 1, 1),
		add_sub_immediate(true, false, false, 2, 2, 2),
		system_call};
	const auto cpu = start({{6, slot}});
	for (const bool tracked : {false, true}) {
		const auto runs = sequence(words, {{0U, 0, cpu}, {0U, 0, cpu}}, {}, tracked);
		for (const auto &pair : runs) {
			const auto &result = pair.v2;
			require(result.event == Event::system_call);
			require(result.cpu.exclusive_size == 0U && result.cpu.exclusive_key == 0U);
			require(result.cpu.registers[1] == 1U && result.cpu.registers[2] == 2U);
		}
		/* The load-exclusive is a unit of its own, the dispatcher's word;
		 * the CLREX is a unit of its own; the two adds and the system call
		 * are one unit. */
		if (!tracked) {
			require(runs[0].v2.v2_counts.guest_instructions == 5);
			require(runs[0].v2.v2_counts.units == 3);
		}
		require(runs[1].v2.v2_counts.units == 0);
	}
}

/*
 * Every class of word a run may hold, against the legacy backend: the same
 * program and state run by each, and the registers, the flags and the memory
 * must agree. A side exit is taken in some states and not in others.
 */
struct Middle final {
	std::uint32_t word;
	bool exit{}; // a branch whose target is the end of the program
};

[[nodiscard]] std::vector<std::uint32_t>
program_with(std::uint32_t load, const std::vector<Middle> &middles,
	     std::uint32_t store, unsigned status)
{
	std::vector<std::uint32_t> words{load};
	const auto end = middles.size() + 3U;
	for (const auto &middle : middles) {
		auto word = middle.word;
		if (middle.exit) {
			const auto offset =
				static_cast<std::uint32_t>(end - words.size()) & 0x7ffffU;
			if ((word & 0xff00'0010U) == 0x5400'0000U ||
			    (word & 0x7e00'0000U) == 0x3400'0000U)
				word = (word & ~(0x7ffffU << 5U)) | (offset << 5U);
			else
				word = (word & ~(0x3fffU << 5U)) | ((offset & 0x3fffU) << 5U);
		}
		words.push_back(word);
	}
	words.push_back(store);
	words.push_back(compare_branch(false, true, status, -static_cast<int>(words.size())));
	words.push_back(system_call);
	return words;
}

void every_word_class_matches_the_legacy_backend()
{
	using M = Middle;
	const std::vector<std::vector<M>> programs{
		{{movz(true, 6, 0x1234, 1)}},
		{{movn(false, 6, 0x55, 0)}},
		{{movz(true, 6, 1)}, {movk(true, 6, 0xbeef, 2)}},
		{{add_sub_immediate(true, false, false, 6, 3, 7)}},
		{{add_sub_immediate(false, true, false, 6, 3, 1)}},
		{{add_sub_immediate(true, false, true, 6, 3, 1)}},
		{{add_sub_immediate(false, true, true, 6, 3, 5)}},
		{{add_sub_immediate(true, true, true, 31, 3, 5)}, {0x5400'0001U, true}},
		{{add_sub_register(true, false, false, 6, 3, 4, 0, 3)}},
		{{add_sub_register(true, true, false, 6, 3, 4, 2, 2)}},
		{{add_sub_register(true, false, true, 6, 3, 4)}},
		{{add_sub_register(false, true, true, 6, 3, 4, 1, 1)}},
		{{logical_immediate(true, 0, 6, 3, 0, 56, 7)}},
		{{logical_immediate(false, 1, 6, 3, 0, 28, 3)}},
		{{logical_immediate(true, 2, 6, 3, 0, 1, 0)}},
		{{logical_immediate(true, 3, 6, 3, 1, 0, 15)}},
		{{logical_register(true, 0, false, 6, 3, 4)}},
		{{logical_register(true, 1, false, 6, 3, 4, 3, 7)}},
		{{logical_register(false, 2, false, 6, 3, 4, 0, 3)}},
		{{logical_register(true, 0, true, 6, 3, 4)}},
		{{logical_register(false, 1, true, 6, 3, 4)}},
		{{logical_register(true, 2, true, 6, 3, 4, 1, 4)}},
		{{logical_register(true, 3, false, 6, 3, 4)}},
		{{logical_register(false, 3, true, 6, 3, 4)}},
		/* A register the run reads and writes, then stores: the guest's
		 * register is published after the store. */
		{{logical_register(true, 1, false, 6, 6, 3)}},
		{{add_sub_register(true, true, false, 6, 6, 9)},
		 {add_sub_register(true, true, true, 31, 3, 6)},
		 {0x5400'0001U, true},
		 {add_sub_register(true, true, false, 6, 9, 4)}},
		{{logical_register(true, 1, false, 7, 7, 3)},
		 {add_sub_immediate(true, false, false, 6, 7, 1)}},
		/* The zero register as a source, a destination and a status. */
		{{logical_register(true, 1, false, 6, 31, 3)}},
		{{add_sub_register(true, false, false, 6, 3, 31)}},
		{{logical_register(true, 3, false, 31, 3, 4)}, {0x5400'0001U, true}},
		/* Side exits, taken and not. */
		{{compare_branch(true, false, 3, 0), true},
		 {add_sub_immediate(true, false, false, 6, 3, 1)}},
		{{compare_branch(false, true, 3, 0), true},
		 {add_sub_immediate(true, false, false, 6, 3, 1)}},
		{{test_branch(false, 3, 40, 0), true}, {movz(true, 6, 9)}},
		{{test_branch(true, 3, 3, 0), true}, {movz(true, 6, 9)}},
		{{add_sub_register(true, true, true, 31, 3, 4)},
		 {branch_condition(lt, 0), true},
		 {add_sub_immediate(true, false, false, 6, 3, 1)}},
		/* A branch on the incoming flags. */
		{{branch_condition(eq, 0), true},
		 {add_sub_immediate(true, false, false, 6, 3, 2)}},
		{{branch_condition(mi, 0), true},
		 {add_sub_immediate(true, false, false, 6, 3, 2)}},
		{{compare_branch(true, false, 4, 0), true},
		 {test_branch(false, 4, 0, 0), true},
		 {movz(true, 6, 2)},
		 {movk(true, 6, 3, 1)}},
		/* A branch on the incoming flags, a word that sets them, a write
		 * after it and a branch that leaves: the guest must meet its own
		 * flags again at the first branch. */
		{{branch_condition(mi, 0), true},
		 {add_sub_register(true, false, true, 31, 3, 4)},
		 {movz(true, 6, 7)},
		 {branch_condition(ne, 0), true}},
	};
	const std::array<std::uint64_t, 4> memories{
		0x0123'4567'89ab'cdefULL, 0, 0x8000'0000'0000'0000ULL,
		0xffff'ffff'ffff'ffffULL};
	const std::array<std::uint32_t, 3> flags{0x0000'0000U, 0x4000'0000U,
						 0x8000'0000U};
	std::size_t fused = 0;
	std::size_t discarded = 0;
	for (const auto &program : programs) {
		const auto words = program_with(load_exclusive(3, false, 3, 1), program,
						store_exclusive(3, false, 5, 6, 1), 5);
		for (const auto memory : memories) {
			for (const auto nzcv : flags) {
				for (const auto x4 :
				     {std::uint64_t{0x1111}, memory, std::uint64_t{0}}) {
					auto cpu = start({{1, slot},
							  {4, x4},
							  {6, 0x1111'2222'3333'4444ULL},
							  {7, 5},
							  {8, 0x8000'0000'0000'0001ULL},
							  {9, 0xffff'ffffULL},
							  {20, 0x2020}});
					cpu.nzcv = nzcv;
					const auto runs = sequence(words, {{memory, 0, cpu}});
					const auto &result = runs[0].v2;
					require(result.event == Event::system_call);
					/* The run is never declined: only the system call is the
					 * legacy path's. */
					require_fused(result);
					(result.v2_counts.terminals == 0 ? fused : discarded) += 1;
				}
			}
		}
	}
	/* The comparison would pass if nothing were fused, or nothing left. */
	require(fused > programs.size());
	require(discarded > programs.size() / 2U);
}

/*
 * LDXP and STXP: the pair of registers is one access of eight or sixteen
 * bytes, alignment and translation included, and every run of one agrees with
 * the legacy backend on the registers, the flags, both words of memory and
 * the fault a bad address raises.
 */
struct PairProgram final {
	bool wide;
	bool acquire;
	bool release;
	std::vector<Middle> middles;
	unsigned store_rt;
	unsigned store_rt2;
};

void pair_runs_match_the_legacy_backend()
{
	const auto add = [](bool wide, unsigned rd, unsigned rn, unsigned imm) {
		return add_sub_immediate(wide, false, false, rd, rn, imm);
	};
	std::vector<PairProgram> programs;
	for (const bool wide : {true, false}) {
		programs.push_back({wide, false, false, {}, 3, 8});
		programs.push_back({wide, true, true, {}, 3, 8});
		programs.push_back({wide, false, false, {{add(wide, 3, 3, 1)}}, 3, 8});
		programs.push_back({wide, true, true,
				    {{add(wide, 3, 3, 1)}, {add(wide, 8, 8, 1)}}, 3, 8});
		programs.push_back({wide, false, false,
				    {{add_sub_immediate(wide, false, true, 3, 3, 1)},
				     {logical_register(wide, 1, false, 8, 8, 3)}},
				    3, 8});
		// Other registers than the load's, built from them.
		programs.push_back({wide, false, false,
				    {{add_sub_register(wide, false, false, 6, 3, 4)},
				     {logical_register(wide, 2, false, 7, 8, 4)}},
				    6, 7});
		programs.push_back({wide, false, false, {}, 8, 3}); // the pair swapped
		programs.push_back({wide, false, false, {}, 3, 3});
		programs.push_back({wide, false, false, {}, 31, 31}); // the zero register
		programs.push_back({wide, false, false, {{add(wide, 3, 3, 1)}}, 3, 31});
		// A compare-and-swap of the pair, and a side exit on a register.
		programs.push_back({wide, true, true,
				    {{add_sub_register(wide, true, true, 31, 3, 4)},
				     {0x5400'0001U, true},
				     {logical_register(wide, 2, false, 6, 3, 8)}},
				    6, 8});
		programs.push_back({wide, false, false,
				    {{compare_branch(wide, true, 3, 0), true},
				     {add(wide, 6, 8, 2)}},
				    6, 8});
	}
	const std::array<std::uint64_t, 4> memories{
		0x0123'4567'89ab'cdefULL, 0, 0x8000'0000'0000'0000ULL,
		0xffff'ffff'ffff'ffffULL};
	const std::array<std::uint32_t, 2> flags{0x0000'0000U, 0x6000'0000U};
	std::size_t fused = 0;
	for (const auto &program : programs) {
		const auto words = program_with(
			load_pair_exclusive(program.wide, program.acquire, 3, 8, 1),
			program.middles,
			store_pair_exclusive(program.wide, program.release, 5,
					     program.store_rt, program.store_rt2, 1),
			5);
		for (const auto memory : memories) {
			for (const auto nzcv : flags) {
				for (const auto x4 : {std::uint64_t{0x1111}, memory}) {
					auto cpu = start({{1, slot},
							  {4, x4},
							  {6, 0x1111'2222'3333'4444ULL},
							  {7, 5},
							  {8, 0x8000'0000'0000'0001ULL},
							  {9, 0xffff'ffffULL},
							  {20, 0x2020}});
					cpu.nzcv = nzcv;
					const auto runs =
						sequence(words, {{memory, ~memory, cpu}});
					const auto &result = runs[0].v2;
					require(result.event == Event::system_call);
					require_fused(result);
					fused += result.v2_counts.terminals == 0 ? 1U : 0U;
				}
			}
		}
	}
	require(fused > programs.size());
}

/* A pair that spans two sixteen-byte granules, or lies at an address that is
 * not mapped, faults as the single instruction does and reads or writes
 * nothing. One that is merely not aligned to its whole but stays within a
 * granule is the semantic path's: the fused run declines it to the helper, and
 * the two agree. */
void pair_faults_are_the_semantic_paths()
{
	for (const bool wide : {true, false}) {
		const auto words = program_with(
			load_pair_exclusive(wide, false, 3, 8, 1),
			{{add_sub_immediate(wide, false, false, 3, 3, 1)}},
			store_pair_exclusive(wide, false, 5, 3, 8, 1), 5);
		const auto run_at = [&](std::uint64_t address) {
			auto cpu = start({{1, address}});
			return sequence(words, {{7U, 9U, cpu}, {7U, 9U, cpu}});
		};
		const std::array<std::uint64_t, 4> spanning{
			wide ? 8U : 12U, wide ? 1U : 9U, wide ? 3U : 13U,
			unmapped - slot};
		for (const auto offset : spanning) {
			for (const auto &pair : run_at(slot + offset)) {
				const auto &result = pair.v2;
				require(result.event == Event::memory_fault);
				require(slot_value(result, 3) == 7U);
				require(result.v2_counts.terminals >= 1);
			}
		}
		const std::array<std::uint64_t, 5> within{1U, 2U, 3U, 4U, wide ? 0U : 5U};
		for (const auto offset : within)
			(void)run_at(slot + offset);
	}
}

/* Every size of the access, with each ordering of the load and the store: it
 * fuses, stores its own width and leaves the rest of the word. */
void every_size_of_the_access_fuses()
{
	for (unsigned size = 0; size < 4U; ++size) {
		for (const bool acquire : {false, true}) {
			for (const bool release : {false, true}) {
				const std::vector<std::uint32_t> words{
					load_exclusive(size, acquire, 0, 1),
					compare_branch(false, true, 0, 3),
					store_exclusive(size, release, 5, 3, 1),
					compare_branch(false, true, 5, -3),
					system_call, system_call};
				const auto cpu = start({{1, slot}, {3, 0x1122'3344'5566'7788ULL}});
				const auto runs = sequence(
					words, {{0U, 0x9999U, cpu},
						{0x0123'4567'89ab'cdefULL, 0, cpu},
						{0U, 0x9999U, cpu}});
				const auto stored = 0x1122'3344'5566'7788ULL & mask_of(size);
				require(slot_value(runs[0].v2, size) == stored);
				require(runs[0].v2.cpu.exclusive_size == 0U);
				require(runs[0].v2.v2_counts.terminals == 0);
				require_fused(runs[0].v2);
				/* A non-zero load leaves without a store. */
				require(runs[1].v2.cpu.exclusive_size == (std::size_t{1} << size));
				require(slot_value(runs[1].v2, size) ==
					(0x0123'4567'89ab'cdefULL & mask_of(size)));
				require(runs[1].v2.v2_counts.terminals >= 1);
				require_fused(runs[1].v2);
				require(runs[2].v2.v2_counts.units == 0);
			}
		}
		/* Not aligned to the size and across a sixteen-byte block: the
		 * alignment fault of the semantic path, at the load's word. */
		for (std::uint64_t missing = 1; missing < (1U << size); ++missing) {
			const std::uint64_t offset = 16U - missing;
			const std::vector<std::uint32_t> words{
				load_exclusive(size, false, 0, 1),
				store_exclusive(size, false, 5, 3, 1),
				compare_branch(false, true, 5, -2), system_call};
			const auto cpu = start({{1, slot + offset}});
			for (const auto &pair : sequence(words, {{0U, 0, cpu}})) {
				require(pair.v2.event == Event::memory_fault);
				require(pair.v2.fault_alignment);
				require(pair.v2.executed == 0U);
			}
		}
	}
}

/* While another vCPU holds a reservation the unit runs in the legacy tracked
 * variant of its own words, and leaves what it leaves without one. */
void a_run_under_a_held_reservation_is_tracked()
{
	for (const auto &c : cases()) {
		const auto words = program_of(*c.shape);
		const auto ok = state_of(c, false);
		const auto exit = state_of(c, true);
		const auto runs = sequence(words, {{c.memory_ok, 0, ok},
						   {c.memory_exit, 0, exit},
						   {c.memory_ok, 0, ok},
						   {c.memory_exit, 0, exit}},
					   {}, true);
		for (std::size_t index = 0; index < runs.size(); ++index) {
			const auto &result = runs[index].v2;
			if (index % 2U == 0U)
				check_success_state(runs[index], c);
			else
				check_exit_state(runs[index], c);
			require(result.v2_counts.tracked_units >= 1);
			require(result.v2_counts.dispatches >= 1);
		}
	}
}

/* B: the branch word from `from` to `to`; CBNZ Xrt likewise. */
[[nodiscard]] constexpr std::uint32_t branch_between(std::uint64_t from,
						     std::uint64_t to) noexcept
{
	return 0x1400'0000U |
	       (static_cast<std::uint32_t>((to - from) / 4U) & 0x3ff'ffffU);
}

[[nodiscard]] constexpr std::uint32_t compare_branch_nonzero(
	unsigned rt, std::uint64_t from, std::uint64_t to) noexcept
{
	return 0xb500'0000U |
	       ((static_cast<std::uint32_t>((to - from) / 4U) & 0x7ffffU) << 5U) | rt;
}

constexpr std::uint32_t str_x3_x1_word = 0xf900'0023U;

constexpr std::uint32_t blr_x9_word = 0xd63f'0120U;
constexpr std::uint32_t ret_word = 0xd65f'03c0U;
constexpr std::uint32_t add_x0_four = 0x9100'1000U;

/* U and V (units with no store) branch to each other and then to T (one with
 * a store), on another page. */
[[nodiscard]] std::vector<std::uint32_t> store_free_then_store()
{
	std::vector<std::uint32_t> words(page / 4U + 4U);
	words[0] = add_x0_one;
	words[1] = branch_between(code_base + 4U, code_base + 8U);
	words[2] = add_x0_one;
	words[3] = branch_between(code_base + 12U, code_base + page);
	words[page / 4U] = str_x3_x1_word;
	words[page / 4U + 1U] = add_x0_four;
	words[page / 4U + 2U] = svc;
	return words;
}

/* U calls T (a unit with a store, on another page) through BLR x9, and T
 * returns to the system call after the BLR. */
[[nodiscard]] std::vector<std::uint32_t> store_free_calls_store()
{
	std::vector<std::uint32_t> words(page / 4U + 4U);
	words[0] = add_x0_one;
	words[1] = blr_x9_word;
	words[2] = svc;
	words[page / 4U] = str_x3_x1_word;
	words[page / 4U + 1U] = add_x0_four;
	words[page / 4U + 2U] = ret_word;
	return words;
}

[[nodiscard]] std::uint64_t data_at(const Machine &machine, std::size_t offset)
{
	const auto data = machine.data();
	std::uint64_t word = 0;
	std::memcpy(&word, data.data() + offset, sizeof(word));
	return word;
}

/* While a reservation is held, the stores of a chain must be tracked. Units
 * with no store chain as they do without one (here U to V, by a link), and
 * the unit with a store that a link (`call` false) or an indirect hit (`call`
 * true) enters leaves at its entry before it ran anything: the dispatch
 * returns at T with what came before it, T's store not done, and the next
 * dispatch runs T as its tracked unit. */
void a_store_free_chain_stops_at_a_store_while_a_reservation_is_held(bool call)
{
	const auto words = call ? store_free_calls_store() : store_free_then_store();
	const std::size_t before_t = call ? 2U : 4U;
	const std::uint64_t x0_at_t = call ? 1U : 2U;
	constexpr std::uint64_t sentinel = 0x5a5a'5a5a'5a5a'5a5aULL;
	Machine machine{next_generation++, words, data_pages, true, 2};
	auto executor = make_executor();
	const auto start = [] {
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.registers[9] = code_base + page;
		return cpu;
	};
	/* Two runs make the links and train the indirect targets. */
	for (int warm = 0; warm < 2; ++warm) {
		auto cpu = start();
		const auto first = run(executor, machine, cpu);
		require(first.event == Event::system_call &&
			cpu.registers[0] == before_t / 2U + 4U);
	}
	machine.put_data64(0x100, sentinel);
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	StaticGuestMemory memory;
	auto cpu = start();
	require(executor.begin_execution(machine.generation(), cpu.pc));
	const auto before = counts_of(executor);
	std::size_t executed = 0;
	auto event = executor.run_block(cpu, memory, machine.generation(), executed);
	/* Everything before T in one dispatch, ending at T, whose store is not
	 * done. */
	require(event == Event::continued && executed == before_t);
	require(cpu.pc == code_base + page && cpu.registers[0] == x0_at_t);
	require(data_at(machine, 0x100) == sentinel);
	/* T then runs tracked, and stores: its three words, the system call that
	 * ends the program among them when it is T's own (`call` false). */
	executed = 0;
	event = executor.run_block(cpu, memory, machine.generation(), executed);
	require(event == (call ? Event::continued : Event::system_call) &&
		executed == 3U);
	require(data_at(machine, 0x100) == initial_state().registers[3]);
	const auto counts = counts_of(executor) - before;
	/* The dispatch of the chain before T and the dispatch of T's tracked
	 * unit. */
	require(counts.tracked_units == 1 &&counts.dispatches == 2);
	for (std::size_t block = 0; block < 4 && event == Event::continued;
	     ++block) {
		executed = 0;
		event = executor.run_block(cpu, memory, machine.generation(),
					   executed);
	}
	require(event == Event::system_call &&
		cpu.registers[0] == before_t / 2U + 4U);
	executor.end_execution();
	arm64::end_jit_reservation(holder);
}

void a_store_free_chain_stops_at_a_linked_store_while_a_reservation_is_held()
{
	a_store_free_chain_stops_at_a_store_while_a_reservation_is_held(false);
}

void a_store_free_chain_stops_at_an_indirect_store_while_a_reservation_is_held()
{
	a_store_free_chain_stops_at_a_store_while_a_reservation_is_held(true);
}

/* Calls and taken branches in the exclusive window must be linked once
 * warm. Even with another vCPU's reservation held, the first attempt
 * completes, with the guest results of the gadget engine. */
void a_warm_retry_loop_completes_on_its_first_attempt()
{
	constexpr std::uint32_t add_x12_one = 0x9100'058cU;
	constexpr std::uint32_t add_x11_one = 0x9100'056bU;
	constexpr std::uint32_t nop_word = 0xd503'201fU;
	const std::vector<std::uint32_t> head{add_x12_one, load_exclusive(3, false, 0, 1)};
	const auto stxr = store_exclusive(3, false, 8, 0, 1);
	std::vector<std::vector<std::uint32_t>> programs;
	for (const unsigned units : {2U, 6U}) {
		auto words = head;
		/* bl to the word after the loop's eight. */
		words.push_back(0x9400'0008U);
		words.push_back(add_x0_one);
		words.push_back(stxr);
		words.push_back(0x3500'0000U | ((static_cast<std::uint32_t>(-5) & 0x7ffffU) << 5) | 8U);
		words.push_back(svc);
		words.resize(10, nop_word);
		for (unsigned unit = 0; unit < units; ++unit) {
			words.push_back(add_x11_one);
			words.push_back(branch_between(0, 4));
		}
		words.push_back(ret_word);
		programs.push_back(std::move(words));
	}
	{
		auto words = head;
		for (unsigned taken = 0; taken < 6; ++taken) {
			words.push_back(compare_branch_nonzero(1, 0, 8));
			words.push_back(nop_word);
		}
		words.push_back(add_x0_one);
		words.push_back(stxr);
		const auto back = -static_cast<int>(words.size());
		words.push_back(0x3500'0000U | ((static_cast<std::uint32_t>(back) & 0x7ffffU) << 5) | 8U);
		words.push_back(svc);
		programs.push_back(std::move(words));
	}
	for (const auto &words : programs) {
		const auto store = std::find(words.begin(), words.end(), stxr);
		require(store != words.end());
		const auto store_pc = code_base + 4U * (store - words.begin());
		for (const bool held : {false, true}) {
			arm64::CpuState holder{};
			if (held)
				require(arm64::begin_jit_reservation(holder));
			Machine reference{next_generation++, words};
			Machine candidate{next_generation++, words};
			auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
			auto executor = make_executor();
			StaticGuestMemory memory;
			for (unsigned pass = 0; pass < 3; ++pass) {
				auto cpu = initial_state();
				cpu.registers[0] = 0;
				cpu.registers[12] = 0;
				if (pass != 0)
					reference.put_data(0, candidate.data());
				const auto result = run(executor, candidate, cpu, 4000);
				require(result.event == Event::system_call);
				if (pass != 0) {
					auto input = initial_state();
					input.registers[0] = 0;
					input.registers[12] = 0;
					const auto expected =
						stepped_exclusive_reference(
							*gadgets, memory, reference, input, store_pc, 8);
					require(cpu.registers[12] == 1U,
						"a warm retry loop took more than one attempt");
					require_same(expected, result);
				}
			}
			if (held)
				arm64::end_jit_reservation(holder);
		}
	}
}

/* What a drive of a program under a held reservation leaves: the registers,
 * the data pages, and the event and the retired count over the whole drive. */
struct Drive final {
	Event event{};
	std::size_t executed{};
	arm64::CpuState cpu{};
	std::vector<std::byte> data;
};

/* The program from `cpu`, the dispatches one after another, as the engine's
 * loop runs them, with another vCPU's reservation held. */
[[nodiscard]] Drive drive_held(Machine &machine,
			       arm64::CpuState cpu, std::size_t blocks = 64)
{
	Drive drive;
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	auto executor = make_executor();
	StaticGuestMemory memory;
	require(executor.begin_execution(machine.generation(), cpu.pc));
	for (std::size_t block = 0; block < blocks; ++block) {
		std::size_t executed = 0;
		drive.event =
			executor.run_block(cpu, memory, machine.generation(), executed);
		drive.executed += executed;
		if (drive.event != Event::continued)
			break;
	}
	executor.end_execution();
	arm64::end_jit_reservation(holder);
	drive.cpu = cpu;
	drive.data = machine.data();
	return drive;
}

/* A store to a different granule preserves the exclusive window. The JIT's
 * lifetime bound can still clear the monitor once per vCPU and site, past
 * four dispatches or 64 instructions after the load-exclusive's dispatch.
 * Cold, the call, each body unit, the return and the prefix before the
 * deferred store-exclusive each age it: units + 3 dispatches. The prefix
 * counts on its own, as it did when the store-exclusive started a block.
 * Warm, three dispatches leave only the 2 * units + 3 instruction bound.
 * Gadgets supply the architectural outcome with the monitor cleared at
 * the store-exclusive when the JIT's bound requires it. */
void a_store_unit_inside_the_window_preserves_the_reservation()
{
	static_assert(arm64::reservation_bound_dispatches == 4U &&
		      arm64::reservation_bound_instructions == 64U);
	constexpr std::uint32_t add_x12_one = 0x9100'058cU;
	constexpr std::uint32_t add_x11_one = 0x9100'056bU;
	constexpr std::uint32_t nop_word = 0xd503'201fU;
	/* str x3, [x1, #0x400]. */
	constexpr std::uint32_t store_elsewhere = str_x3_x1_word | (0x400U / 8U << 10U);
	const auto stxr = store_exclusive(3, false, 8, 0, 1);
	struct Shape final {
		unsigned units;
		unsigned store_unit;
	};
	for (const auto shape : {Shape{1, 0}, Shape{2, 0}, Shape{3, 1}, Shape{6, 0},
				 Shape{6, 3}, Shape{6, 5}, Shape{20, 10}, Shape{40, 20}}) {
		std::vector<std::uint32_t> words{add_x12_one, load_exclusive(3, false, 0, 1),
						 0x9400'0008U, add_x0_one, stxr,
						 0x3500'0000U |
							 ((static_cast<std::uint32_t>(-5) & 0x7ffffU) << 5) | 8U,
						 svc};
		words.resize(10, nop_word);
		for (unsigned unit = 0; unit < shape.units; ++unit) {
			words.push_back(unit == shape.store_unit ? store_elsewhere
								 : add_x11_one);
			words.push_back(branch_between(0, 4));
		}
		words.push_back(ret_word);
		for (const bool held : {false, true}) {
			arm64::CpuState holder{};
			if (held)
				require(arm64::begin_jit_reservation(holder));
			Machine reference{next_generation++, words};
			Machine candidate{next_generation++, words};
			auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
			StaticGuestMemory memory;
			auto executor = make_executor();
			for (unsigned pass = 0; pass < 3; ++pass) {
				const bool ages_out = pass == 0 ? shape.units + 3U > 4U
							       : 2U * shape.units + 3U > 64U;
				auto initial = initial_state();
				initial.registers[0] = 0;
				initial.registers[12] = 0;
				const auto expected = stepped_exclusive_reference(
					*gadgets, memory, reference, initial, code_base + 16U, 8, ages_out);
				auto cpu = initial;
				const auto result = run(executor, candidate, cpu, 4000);
				if (result.executed != expected.executed ||
				    result.cpu.registers[12] != expected.cpu.registers[12])
					std::fprintf(stderr, "units %u store %u held %d pass %u: "
						     "reference %llu attempts %zu retired; v2 %llu %zu\n",
						     shape.units, shape.store_unit, held, pass,
						     static_cast<unsigned long long>(expected.cpu.registers[12]),
						     expected.executed,
						     static_cast<unsigned long long>(result.cpu.registers[12]),
						     result.executed);
				require(expected.cpu.registers[12] == (ages_out ? 2U : 1U),
					"the gadget reference did not exercise the planned attempts");
				require_same(expected, result);
				require(arm64::reservation_site_is_long(
					result.cpu.jit_reservation, code_base + 4U) == ages_out,
					"the load-exclusive site did not match the planned aging");
			}
			if (held)
				arm64::end_jit_reservation(holder);
		}
	}
}

/* Every word that may write memory is a unit with a store, whatever the
 * path its write takes: a unit with such a word that a link or an indirect
 * hit enters while a reservation is held leaves at its entry before it ran
 * anything, so that nothing it does is outside the tracking. The stores of
 * every size and form, the pair, the ordered, the SIMD and the structure
 * store, DC ZVA, the atomics, and a store that crosses a page and so takes
 * the semantic helper rather than a direct write. After the stop the word
 * runs as its tracked unit, and the whole run leaves the
 * registers and the memory the legacy backend leaves. */
void every_word_that_may_write_stops_a_tracked_chain_at_its_entry()
{
	/* `next` is the word after it, `pattern` what the memory it may write
	 * holds when the tracked run starts, and `comparand` (when not zero) what
	 * x7 holds: a compare-and-swap writes only to a memory that holds its
	 * comparand, here the value the machine's own data has at the address. */
	struct Kind final {
		const char *name;
		std::uint32_t word;
		std::uint64_t address;
		std::uint32_t next = add_x0_four;
		std::uint64_t pattern = 0x5a5a'5a5a'5a5a'5a5aULL;
		std::uint64_t comparand = 0;
	};
	const std::uint64_t machine_data_at_x1 = [] {
		std::uint64_t value = 0;
		for (std::size_t byte = 0; byte < 8; ++byte)
			value |= static_cast<std::uint64_t>(
					 ((0x100U + byte) * 7U + 3U) & 0xffU)
				 << (8U * byte);
		return value;
	}();
	const std::uint64_t inside = data_base + 0x100;
	const std::uint64_t crossing = data_base + page - 4U;
	const std::array kinds{
		Kind{"str x", str_x3_x1_word, inside},
		/* Two stores in a row, which the compiler lowers as one run. */
		Kind{"str run", str_x3_x1_word, inside, 0xf900'0424U},  // str x4, [x1, #8]
		Kind{"cas", 0xc8a7'7c24U, inside, add_x0_four, machine_data_at_x1,
		     machine_data_at_x1},                               // cas x7, x4, [x1]
		Kind{"stlur", 0xd900'0023U, inside},                    // stlur x3, [x1]
		Kind{"stnp", 0xa800'1023U, inside},                     // stnp x3, x4, [x1]
		Kind{"strb", 0x3900'0023U, inside},
		Kind{"stp", 0xa900'1023U, inside},
		Kind{"stlr", 0xc89f'fc23U, inside},
		Kind{"str q", 0x3d80'0020U, inside},
		Kind{"st1", 0x4c00'7020U, inside},
		Kind{"dc zva", 0xd50b'7421U, inside},
		Kind{"ldadd", 0xf823'0024U, inside},
		Kind{"swp", 0xf823'8024U, inside},
		Kind{"str x across a page", str_x3_x1_word, crossing},
		Kind{"stp across a page", 0xa900'1023U, crossing},
	};
	for (const auto &kind : kinds) {
		auto words = store_free_then_store();
		words[page / 4U] = kind.word;
		words[page / 4U + 1U] = kind.next;
		const auto start = [&] {
			auto cpu = initial_state();
			cpu.registers[0] = 0;
			cpu.registers[1] = kind.address;
			if (kind.comparand != 0U)
				cpu.registers[7] = kind.comparand;
			return cpu;
		};
		Machine machine{next_generation++, words, data_pages, true, 2};
		auto executor = make_executor();
		/* Two runs make the links. */
		for (int warm = 0; warm < 2; ++warm) {
			auto cpu = start();
			const auto first = run(executor, machine, cpu);
			require(first.event == Event::system_call);
		}
		/* What the word writes, which the warm runs made as the word does,
		 * is a pattern that nothing writes back: a write shows. */
		for (std::size_t offset = 0xc0; offset < 0x180; offset += 8U)
			machine.put_data64(offset, kind.pattern);
		machine.put_data64(page - 8U, kind.pattern);
		machine.put_data64(page, kind.pattern);
		const auto untouched = machine.data();
		arm64::CpuState holder{};
		require(arm64::begin_jit_reservation(holder));
		StaticGuestMemory memory;
		auto cpu = start();
		require(executor.begin_execution(machine.generation(), cpu.pc));
		std::size_t executed = 0;
		auto event = executor.run_block(cpu, memory, machine.generation(), executed);
		if (executed != 4U || cpu.pc != code_base + page ||
		    machine.data() != untouched)
			std::fprintf(stderr, "%s: retired %zu pc %llx, memory %s\n", kind.name,
				     executed, static_cast<unsigned long long>(cpu.pc),
				     machine.data() == untouched ? "untouched" : "written");
		/* U and V ran, and the word at the page's start did not. */
		require(event == Event::continued && executed == 4U);
		require(cpu.pc == code_base + page);
		require(machine.data() == untouched);
		executor.end_execution();
		arm64::end_jit_reservation(holder);
		Machine other{next_generation++, words, data_pages, true, 2};
		Machine reference{next_generation++, words, data_pages, true, 2};
		const auto initial_data = reference.data();
		auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
		StaticGuestMemory reference_memory;
		const auto expected =
			gadget_result(*gadgets, reference_memory, reference, start());
		const auto native = drive_held(other, start());
		require(native.event == expected.event && native.executed == expected.executed);
		require(native.cpu.registers == expected.cpu.registers);
		require(native.data == expected.data && native.data != initial_data);

	}
}

struct Observation final {
	unsigned refills{};
	unsigned published{};
};

/* Runs in a dispatch, at a refill of the TLB by a unit's access: the
 * dispatch holds the store publication, in the direct state. */
void observe_publication(void *context)
{
	auto &seen = *static_cast<Observation *>(context);
	++seen.refills;
	const auto *participant = arm64::current_jit_store_participant;
	if (participant != nullptr &&
	    participant->state().load() == arm64::JitStoreState::direct)
		++seen.published;
}

/* The publication a dispatch opens spans the units it links: a store of a
 * unit entered through a link from one with no store of its own runs inside
 * it. A loop of such units walks a page further on each pass, so each store
 * refills the TLB, and the test reads the publication there. */
void a_store_free_dispatch_holds_the_publication_across_a_linked_store()
{
	constexpr std::uint32_t sub_x2_one = 0xd100'0442U;
	constexpr std::uint32_t add_x1_page = 0x9140'0421U;  // add x1, x1, #1, lsl 12
	std::vector<std::uint32_t> words(page / 4U + 4U);
	/* U: add x1, sub x2, b T.  T: str, cbnz x2 U, then the system call. */
	words[0] = add_x1_page;
	words[1] = sub_x2_one;
	words[2] = branch_between(code_base + 8U, code_base + page);
	words[page / 4U] = str_x3_x1_word;
	words[page / 4U + 1U] = compare_branch_nonzero(2, code_base + page + 4U,
						       code_base);
	words[page / 4U + 2U] = svc;
	Machine machine{next_generation++, words, 12, true, 2};
	Observation seen;
	JitExecutor executor{
		JitExecutorOptions{},
		JitExecutorDiagnosticsOptions{.on_v2_refill = &observe_publication,
					      .on_v2_refill_context = &seen}};
	/* The first run makes the links; the second walks other pages in one
	 * dispatch. */
	for (const std::uint64_t first_page : {0U, 5U}) {
		auto cpu = initial_state();
		cpu.registers[1] = data_base + first_page * page;
		cpu.registers[2] = 3;
		const auto before = seen;
		const auto result = run(executor, machine, cpu);
		require(result.event == Event::system_call);
		const auto refills = seen.refills - before.refills;
		const auto published = seen.published - before.published;
		require(refills >= 3 && published == refills);
		if (first_page != 0U)
			require(result.v2_counts.dispatches == 1);
	}
}

/* At a refill: whether the dispatch holds the store publication in any
 * state. */
void observe_any_publication(void *context)
{
	auto &seen = *static_cast<Observation *>(context);
	++seen.refills;
	const auto *participant = arm64::current_jit_store_participant;
	if (participant != nullptr &&
	    participant->state().load() != arm64::JitStoreState::idle)
		++seen.published;
}

/* While a reservation is held, a chain of units with no store runs no store,
 * so it holds no publication, as a legacy chain of blocks with no store holds
 * none, and another vCPU's exclusive helper does not wait for it. A loop of
 * two such units walks a page further on each pass, in one dispatch. */
void a_store_free_chain_under_a_held_reservation_holds_no_publication()
{
	constexpr std::uint32_t sub_x2_one = 0xd100'0442U;
	constexpr std::uint32_t add_x1_page = 0x9140'0421U;  // add x1, x1, #1, lsl 12
	constexpr std::uint32_t ldr_x5_x1 = 0xf940'0025U;
	std::vector<std::uint32_t> words(page / 4U + 4U);
	/* U: add x1, ldr, sub x2, b V.  V: cbnz x2 U, then the system call. */
	words[0] = add_x1_page;
	words[1] = ldr_x5_x1;
	words[2] = sub_x2_one;
	words[3] = branch_between(code_base + 12U, code_base + page);
	words[page / 4U] = compare_branch_nonzero(2, code_base + page, code_base);
	words[page / 4U + 1U] = svc;
	Machine machine{next_generation++, words, 12, true, 2};
	Observation seen;
	JitExecutor executor{
		JitExecutorOptions{},
		JitExecutorDiagnosticsOptions{.on_v2_refill = &observe_any_publication,
					      .on_v2_refill_context = &seen}};
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	for (const std::uint64_t first_page : {0U, 5U}) {
		auto cpu = initial_state();
		cpu.registers[1] = data_base + first_page * page;
		cpu.registers[2] = 3;
		const auto before = seen;
		const auto result = run(executor, machine, cpu);
		require(result.event == Event::system_call);
		const auto refills = seen.refills - before.refills;
		require(refills >= 3 && seen.published == before.published);
		if (first_page != 0U)
			require(result.v2_counts.dispatches == 1);
	}
	arm64::end_jit_reservation(holder);
}

/* A dispatch ends after the same number of instructions with a reservation
 * held as without, so a vCPU takes a pending interrupt or timer, which the
 * executor looks for between dispatches, as soon as it did. U and V (units
 * with no store) loop on each other, U to V by a link and V to U by a
 * back-edge, for far more instructions than a dispatch's budget. The dispatch
 * with another vCPU's reservation held runs the chain as one dispatch, in the
 * tracked budget (the sign of what is left is still bit 61), and ends where
 * the dispatch with none held does, within a unit of the budget. */
void a_tracked_store_free_chain_ends_at_the_budget_an_untracked_one_does()
{
	constexpr std::uint32_t sub_x5_one = 0xd100'04a5U;
	constexpr std::uint64_t budget = 4096;
	constexpr std::uint64_t longest_unit = 64;
	std::vector<std::uint32_t> words(page / 4U + 4U);
	/* U: add x0, b V.  V: add x0, sub x5, cbnz x5 U, the system call. */
	words[0] = add_x0_one;
	words[1] = branch_between(code_base + 4U, code_base + page);
	words[page / 4U] = add_x0_one;
	words[page / 4U + 1U] = sub_x5_one;
	words[page / 4U + 2U] = compare_branch_nonzero(5, code_base + page + 8U,
						       code_base);
	words[page / 4U + 3U] = svc;
	Machine machine{next_generation++, words, data_pages, true, 2};
	auto executor = make_executor();
	const auto start = [](std::uint64_t iterations) {
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.registers[5] = iterations;
		return cpu;
	};
	/* Two short runs make the link and train the back-edge. */
	for (int warm = 0; warm < 2; ++warm) {
		auto cpu = start(3);
		const auto first = run(executor, machine, cpu);
		require(first.event == Event::system_call &&
			cpu.registers[0] == 6U);
	}
	StaticGuestMemory memory;
	const auto dispatch = [&](bool held) {
		arm64::CpuState holder{};
		if (held)
			require(arm64::begin_jit_reservation(holder));
		auto cpu = start(20'000);
		require(executor.begin_execution(machine.generation(), cpu.pc));
		const auto before = counts_of(executor);
		std::size_t executed = 0;
		const auto event = executor.run_block(cpu, memory,
						      machine.generation(),
						      executed);
		const auto counts = counts_of(executor) - before;
		executor.end_execution();
		if (held)
			arm64::end_jit_reservation(holder);
		/* One dispatch, not run by the tracked variant of a unit. */
		require(event == Event::continued && counts.dispatches == 1);
		/* It stopped at a unit's entry: five instructions to the
		 * iteration, U's two done when it stopped at V. */
		const bool at_v = cpu.pc == code_base + page;
		require(at_v || cpu.pc == code_base);
		const std::uint64_t done = 20'000U - cpu.registers[5];
		require(executed == 5U * done + (at_v ? 2U : 0U));
		require(cpu.registers[0] == 2U * done + (at_v ? 1U : 0U));
		return executed;
	};
	const auto free = dispatch(false);
	const auto held = dispatch(true);
	/* It ended at the budget, not at its first unit or at the system call. */
	require(free + longest_unit >= budget && free <= budget + longest_unit);
	require(held == free);
}

/* The back-edge of a loop inside one unit with no store also tests the sign
 * of what is left of the budget, not the bit that a store's charge tests: it
 * stays one dispatch under a held reservation and ends where the dispatch
 * with none held does, at the same instruction. */
void a_loop_inside_one_unit_ends_at_the_budget_under_a_held_reservation()
{
	constexpr std::uint32_t sub_x5_one = 0xd100'04a5U;
	constexpr std::uint64_t budget = 4096;
	constexpr std::uint64_t longest_unit = 64;
	std::vector<std::uint32_t> words(4);
	/* add x0, sub x5, cbnz x5 to the add, the system call. */
	words[0] = add_x0_one;
	words[1] = sub_x5_one;
	words[2] = compare_branch_nonzero(5, code_base + 8U, code_base);
	words[3] = svc;
	Machine machine{next_generation++, words, data_pages, true, 2};
	auto executor = make_executor();
	const auto start = [](std::uint64_t iterations) {
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.registers[5] = iterations;
		return cpu;
	};
	/* Two short runs train the back-edge. */
	for (int warm = 0; warm < 2; ++warm) {
		auto cpu = start(3);
		const auto first = run(executor, machine, cpu);
		require(first.event == Event::system_call &&
			cpu.registers[0] == 3U);
	}
	StaticGuestMemory memory;
	const auto dispatch = [&](bool held) {
		arm64::CpuState holder{};
		if (held)
			require(arm64::begin_jit_reservation(holder));
		auto cpu = start(20'000);
		require(executor.begin_execution(machine.generation(), cpu.pc));
		const auto before = counts_of(executor);
		std::size_t executed = 0;
		const auto event = executor.run_block(cpu, memory,
						      machine.generation(),
						      executed);
		const auto counts = counts_of(executor) - before;
		executor.end_execution();
		if (held)
			arm64::end_jit_reservation(holder);
		require(event == Event::continued && counts.dispatches == 1);
		/* It left at the back-edge, whole iterations of three. */
		const std::uint64_t done = 20'000U - cpu.registers[5];
		require(cpu.pc == code_base && cpu.registers[0] == done);
		require(executed == 3U * done);
		return executed;
	};
	const auto free = dispatch(false);
	const auto held = dispatch(true);
	require(free + longest_unit >= budget && free <= budget + longest_unit);
	require(held == free);
}

/* While a reservation is held, a unit whose run the legacy backend's tracked
 * variant cannot hold (the legacy block runs out of shadow registers after
 * the load) is v2's own tracked unit: the pair is fused, so the load's
 * helper does not run inside the publication that the unit's own store
 * opens, and nothing goes to the legacy backend. */
void a_tracked_unit_fuses_a_run_the_legacy_variant_could_not_hold()
{
	/* The retry is the guest's: a host store-exclusive may fail now and
	 * then, and the run is entered again from the load. */
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 0, 1),
		add_sub_register(true, false, false, 2, 3, 4),
		add_sub_register(true, false, false, 5, 6, 7),
		store_exclusive(3, false, 8, 0, 1),
		compare_branch(false, true, 8, -4),
		system_call};
	const auto cpu = start({{1, slot}, {3, 3}, {4, 4}, {6, 6}, {7, 7}});
	const auto runs = sequence(words, {{0x1234U, 0, cpu}}, {}, true);
	const auto &result = runs[0].v2;
	require(result.event == Event::system_call);
	require(result.cpu.registers[0] == 0x1234U);
	require(result.cpu.registers[2] == 7U && result.cpu.registers[5] == 13U);
	require(result.cpu.registers[8] == 0U);
	require(slot_value(result, 3) == 0x1234U);
	require(result.v2_counts.tracked_units >= 1);
	/* The run itself is entered as a fused run, not through the helper of
	 * its load. */
	require(result.v2_counts.terminals == 0);
}

} // namespace

int main(int argc, char **argv)
{
	if (argc > 1)
		only_row = argv[1];
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	std::signal(SIGALRM, &report_row);
	ROW(the_hot_sequences_fuse_and_roll_back);
	ROW(a_sequence_that_straddles_a_page_runs_whole);
	ROW(an_interior_store_entry_is_ordinary_code);
	ROW(a_recursive_lock_makes_progress);
	ROW(the_incoming_flags_reach_a_side_exit);
	ROW(a_discarded_run_restores_its_registers_and_flags);
	ROW(a_discarded_run_restores_what_its_words_read_again);
	ROW(a_rollback_is_the_terminal_exit_with_the_cpu_address_mapped);
	ROW(a_run_beyond_the_scratch_registers_declines);
	ROW(the_registers_the_frame_holds_in_a_run);
	ROW(the_faults_of_a_run_are_the_semantic_paths);
	ROW(a_fused_run_ends_the_whole_monitor);
	ROW(a_fused_run_clears_the_monitor_fields);
	ROW(a_unit_without_exclusives_leaves_the_monitor_alone);
	ROW(a_clrex_ends_the_reservation);
	ROW(every_word_class_matches_the_legacy_backend);
	ROW(pair_runs_match_the_legacy_backend);
	ROW(pair_faults_are_the_semantic_paths);
	ROW(every_size_of_the_access_fuses);
	ROW(a_run_under_a_held_reservation_is_tracked);
	ROW(a_store_free_chain_stops_at_a_linked_store_while_a_reservation_is_held);
	ROW(a_store_free_chain_stops_at_an_indirect_store_while_a_reservation_is_held);
	ROW(a_warm_retry_loop_completes_on_its_first_attempt);
	ROW(a_store_free_dispatch_holds_the_publication_across_a_linked_store);
	ROW(a_store_free_chain_under_a_held_reservation_holds_no_publication);
	ROW(a_tracked_store_free_chain_ends_at_the_budget_an_untracked_one_does);
	ROW(a_loop_inside_one_unit_ends_at_the_budget_under_a_held_reservation);
	ROW(a_store_unit_inside_the_window_preserves_the_reservation);
	ROW(every_word_that_may_write_stops_a_tracked_chain_at_its_entry);
	ROW(a_tracked_unit_fuses_a_run_the_legacy_variant_could_not_hold);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The HINT words (NOP, YIELD, WFE, WFI, SEV, SEVL, the pointer-authentication
 * and branch-target hints and every other immediate) are lowered by v2: a
 * guest profile with none of the extensions they belong to runs each as a
 * NOP, as the legacy backend does. A function's entry and return are the
 * words of this class (BTI, PACIASP, AUTIASP), so a unit that held back at
 * them cost two dispatches each (v2 to the legacy backend and back). The rows
 * state, for all 128 immediates, first in a program and in the middle of one,
 * that v2 runs them itself, that they never trap and change no register, flag
 * or memory, and the shapes of a function's entry and return. PRFM and PRFUM
 * are prefetch hints that fault on nothing and write no register: v2 lowers
 * them as a NOP in the forms the legacy backend does, and leaves the rest of
 * the class (the indexed forms, an invalid extend) to it.
 */
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/jit/v2/v2_compiler.hpp"

#include <algorithm>
#include <cstdio>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

constexpr std::uint32_t hint_base = 0xd503'201fU;
constexpr std::uint32_t paciasp = 0xd503'233fU;
constexpr std::uint32_t autiasp = 0xd503'23bfU;
constexpr std::uint32_t ret = 0xd65f'03c0U;
/* stp x2, x3, [x1] */
constexpr std::uint32_t stp_x2_x3_x1 = 0xa900'0c22U;
/* bl .+16 */
constexpr std::uint32_t bl_forward_4 = 0x9400'0004U;

[[nodiscard]] constexpr std::uint32_t hint(unsigned immediate) noexcept
{
	return hint_base | (immediate << 5U);
}

/* Whether the guest is where the program left it: no register but the ones
 * the program's own adds write changed. */
void require_registers_untouched(const arm64::CpuState &cpu,
				 const arm64::CpuState &initial,
				 unsigned adds_to_x0)
{
	for (unsigned index = 0; index < 31; ++index) {
		const auto expected = initial.registers[index] +
				      (index == 0 ? adds_to_x0 : 0U);
		require(cpu.registers[index] == expected);
	}
	require(cpu.sp == initial.sp);
	require(cpu.nzcv == initial.nzcv);
	require(cpu.fpcr == initial.fpcr);
	require(cpu.fpsr == initial.fpsr);
}

void every_hint_word_is_lowered_and_runs_inside_v2()
{
	const auto initial = initial_state();
	for (unsigned immediate = 0; immediate < 128; ++immediate) {
		const auto word = hint(immediate);
		if (!v2::lowers(word)) {
			std::fprintf(stderr, "hint #%u is not lowered\n", immediate);
			require(v2::lowers(word));
		}
		require(!v2::ends_unit(word));
		/* The word first in the program, then in the middle of it. */
		const auto first = compare_case({word, add_x0_one, svc}, initial);
		require(first.v2.event == Event::system_call);
		require_registers_untouched(first.v2.cpu, initial, 1);
		require_v2_ran(first.v2, 3);
		require(first.v2.v2_counts.units == 1);
		const auto middle = compare_case({add_x0_one, word, add_x0_one, svc}, initial);
		require(middle.v2.event == Event::system_call);
		require_registers_untouched(middle.v2.cpu, initial, 2);
		require_v2_ran(middle.v2, 4);
		require(middle.v2.v2_counts.units == 1);
		/* The system call is v2's own: nothing is handed over. */
	}
}

/* A program of hints alone, to a branch and through it. */
void a_run_of_hints_to_a_branch_is_one_unit()
{
	const auto initial = initial_state();
	std::vector<std::uint32_t> words;
	for (unsigned immediate = 0; immediate < 64; ++immediate)
		words.push_back(hint(immediate));
	/* The unit's limit is its words, so the branch begins the next unit. */
	words.push_back(0x1400'0001U);  // b .+4
	words.push_back(add_x0_one);
	words.push_back(svc);
	const auto pair = compare_case(words, initial);
	require(pair.v2.event == Event::system_call);
	require_registers_untouched(pair.v2.cpu, initial, 1);
	require_v2_ran(pair.v2, words.size());
}

/* PRFM and PRFUM in each form the legacy backend lowers: the literal, the
 * unsigned offset, the unscaled and the register offset with each valid
 * extend and with and without the shift, with every prefetch operation (the
 * Rt field, which names no register) and bases of every kind: a mapped one,
 * a null one, a garbage one and SP. */
[[nodiscard]] std::vector<std::uint32_t> prefetch_words()
{
	std::vector<std::uint32_t> words;
	for (unsigned operation = 0; operation < 32; ++operation) {
		for (const std::uint32_t offset : {0U, 1U, 0x40000U, 0x7ffffU})
			words.push_back(0xd800'0000U | (offset << 5U) | operation);
		for (const unsigned base : {0U, 1U, 3U, 31U}) {
			for (const unsigned offset : {0U, 1U, 4095U})
				words.push_back(0xf980'0000U | (offset << 10U) |
						(base << 5U) | operation);
			for (const std::uint32_t offset : {0U, 1U, 0x100U, 0x1ffU})
				words.push_back(0xf880'0000U | (offset << 12U) |
						(base << 5U) | operation);
			/* UXTW, LSL, SXTW and SXTX. */
			for (const unsigned option : {2U, 3U, 6U, 7U})
				for (const unsigned shift : {0U, 1U})
					for (const unsigned index : {2U, 4U, 31U})
						words.push_back(0xf8a0'0800U | (index << 16U) |
								(option << 13U) |
								(shift << 12U) | (base << 5U) |
								operation);
		}
	}
	return words;
}

/* A prefetch lowers to a NOP in a unit, and the unit runs: no register, flag
 * or memory changes, and nothing faults whatever the base holds. */
void a_prefetch_is_a_nop_in_the_unit()
{
	const auto words = prefetch_words();
	for (const auto word : words) {
		require(v2::lowers(word) && !v2::ends_unit(word));
		/* The unit's one word after its charge is a NOP: the host never
		 * sees the guest's prefetch (its bits 11:5 are those of a hint
		 * the host runs natively for four of them). */
		v2::UnitBuilder unit{code_base, 1};
		v2::lower_unit(unit, std::span<const std::uint32_t>{&word, 1});
		require(unit.ok());
		require(unit.words().size() > 2 && unit.words()[2] == hint_base);
		require(std::find(unit.words().begin(), unit.words().end(), word) ==
			unit.words().end());
	}
	const auto initial = initial_state();
	/* A unit of 32 prefetches at a time and the add that shows the unit ran. */
	constexpr std::size_t batch = 32;
	for (std::size_t first = 0; first < words.size(); first += batch) {
		std::vector<std::uint32_t> program{
			words.begin() + static_cast<std::ptrdiff_t>(first),
			words.begin() + static_cast<std::ptrdiff_t>(
						std::min(first + batch, words.size()))};
		const auto count = program.size();
		program.push_back(add_x0_one);
		program.push_back(svc);
		const auto pair = compare_case(program, initial);
		require(pair.v2.event == Event::system_call);
		require_registers_untouched(pair.v2.cpu, initial, 1);
		require_v2_ran(pair.v2, count + 2U);
		require(pair.v2.v2_counts.units == 1);
		Machine fresh{next_generation++, program};
		require(pair.v2.data == fresh.data());
	}
}

/* The forms of the class that are no prefetch: the pre- and post-index forms
 * (unallocated) and a register offset with an invalid extend. v2 does not
 * lower them, and the legacy backend's illegal-instruction report is what
 * runs. */
void indexed_and_invalid_prefetch_forms_are_undefined()
{
	const auto initial = initial_state();
	std::vector<std::uint32_t> words;
	for (const unsigned operation : {0U, 5U, 24U, 31U}) {
		for (const unsigned base : {0U, 1U, 31U}) {
			/* Pre-index and post-index. */
			words.push_back(0xf880'0c00U | (base << 5U) | operation);
			words.push_back(0xf880'0400U | (0x10U << 12U) | (base << 5U) |
					operation);
			/* UXTB, UXTH, SXTB and SXTH. */
			for (const unsigned option : {0U, 1U, 4U, 5U})
				words.push_back(0xf8a0'0800U | (2U << 16U) |
						(option << 13U) | (base << 5U) | operation);
		}
	}
	for (const auto word : words) {
		require(!v2::lowers(word));
		const auto pair = compare_case({word, add_x0_one, svc}, initial);
		require(pair.reference.event == Event::illegal_instruction);
		require(pair.v2.event == Event::illegal_instruction);
		require_registers_untouched(pair.v2.cpu, initial, 0);
		require(pair.v2.executed == 0 && pair.v2.cpu.pc == code_base);
		require(pair.v2.v2_counts.guest_instructions == 1);
	}
}

/* A function as a compiler writes it: BTI at the entry, PACIASP, the body,
 * AUTIASP and the return; and the entry that stores a pair after PACIASP. All
 * of it, but the call that ends the program, is v2's. */
void a_function_with_pointer_authentication_hints_stays_inside_v2()
{
	const auto initial = initial_state();
	const std::vector<std::uint32_t> words{
		bl_forward_4,   // 0: bl .+16   (to the function's first word)
		add_x0_one,     // 1: the return address
		svc,            // 2
		0xd503'201fU,   // 3: unused
		hint(34),       // 4: bti c
		paciasp,        // 5
		stp_x2_x3_x1,   // 6: the pair stored after PACIASP
		autiasp,        // 7
		ret,            // 8
	};
	const auto pair = compare_case(words, initial);
	require(pair.v2.event == Event::system_call);
	require(pair.v2.cpu.registers[0] == initial.registers[0] + 1U);
	/* The call, the function's five words, the add after it and the SVC. */
	require_v2_ran(pair.v2, 1U + 5U + 1U + 1U);
	std::uint64_t first = 0;
	std::uint64_t second = 0;
	std::memcpy(&first, pair.v2.data.data() + 0x100, sizeof(first));
	std::memcpy(&second, pair.v2.data.data() + 0x108, sizeof(second));
	require(first == initial.registers[2] && second == initial.registers[3]);
}

/* The two shapes that were two thirds of the dispatches of a boot: a block of
 * AUTIASP and RET, and PACIASP then the body, each run again from the cache. */
void the_entry_and_return_shapes_run_again_from_the_cache()
{
	const auto initial = initial_state();
	const std::vector<std::uint32_t> words{
		bl_forward_4,   // 0
		add_x0_one,     // 1
		svc,            // 2
		hint(0),        // 3
		paciasp,        // 4
		add_x0_one,     // 5
		autiasp,        // 6
		ret,            // 7
	};
	const auto runs = compare_twice(words, initial);
	require(runs.v2_cold.event == Event::system_call);
	require(runs.v2_warm.event == Event::system_call);
	require_v2_ran_warm(runs, 1U + 4U + 1U + 1U);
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
	ROW(every_hint_word_is_lowered_and_runs_inside_v2);
	ROW(a_run_of_hints_to_a_branch_is_one_unit);
	ROW(a_prefetch_is_a_nop_in_the_unit);
	ROW(indexed_and_invalid_prefetch_forms_are_undefined);
	ROW(a_function_with_pointer_authentication_hints_stays_inside_v2);
	ROW(the_entry_and_return_shapes_run_again_from_the_cache);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

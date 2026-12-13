// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The FEAT_MOPS words v2 lowers: a prologue or an epilogue ends its unit in
 * the terminal exit, a fused triple can resume at its outgoing link, and the
 * main stage is no code. The JIT and gadget engines must leave the same
 * registers, flags, memory, event, retired count and fault report; the rows
 * also state the unit shapes, which words v2 lowers, and that the three words
 * are never split by the length of a unit. The instruction corpus holds the
 * architectural results (arm64-base-mops-*).
 */
#include "arm64_jit_sme_test_support.hpp"
#include "arm64_jit_v2_exit_test_support.hpp"
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/detail/memory_copy_set.hpp"
#include "cpu/arm64/jit/jit_semantic_reservation.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_mops.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <mach/mach.h>
#include <optional>
#include <pthread.h>
#include <random>
#include <semaphore>
#include <span>
#include <thread>
#include <vector>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;
using Family = arm64::detail::MopsFamily;

/* One stage of an operation on x0 (the destination), x1 (the source, or the
 * value of a SET) and x2 (the count). */
[[nodiscard]] constexpr std::uint32_t stage_word(Family family, unsigned stage,
						 unsigned destination = 0,
						 unsigned source = 1,
						 unsigned count = 2) noexcept
{
	const std::uint32_t prologue =
		family == Family::set
			? 0x19c0'0400U | (source << 16) | (count << 5) | destination
			: (family == Family::copy_general ? 0x1d00'0400U : 0x1900'0400U) |
				  (source << 16) | (count << 5) | destination;
	return arm64::detail::mops_stage_word(prologue, family, stage);
}

void append_sequence(std::vector<std::uint32_t> &words, Family family,
		     unsigned destination = 0, unsigned source = 1,
		     unsigned count = 2)
{
	for (unsigned stage = 0; stage < 3; ++stage)
		words.push_back(stage_word(family, stage, destination, source, count));
}

constexpr std::array<Family, 3> families{Family::copy_forward, Family::copy_general,
					 Family::set};

[[nodiscard]] arm64::CpuState operation(Family family, std::uint64_t destination,
					std::uint64_t source, std::uint64_t count)
{
	auto cpu = initial_state();
	cpu.registers[0] = destination;
	cpu.registers[1] = family == Family::set ? 0xa5U : source;
	cpu.registers[2] = count;
	return cpu;
}

/* Three words are one call of the helper: the sequence retires the three, in
 * one unit that ends at the epilogue, with the same result as gadgets
 * for each family, forward and backward, across the 64-byte blocks, a page
 * boundary and the sizes around them. */
void a_sequence_is_one_helper_call_and_matches_the_legacy_backend()
{
	constexpr std::size_t pages = 3;
	for (const auto family : families) {
		for (const std::uint64_t count :
		     {0U, 1U, 7U, 63U, 64U, 65U, 200U, 4095U, 4096U, 5000U}) {
			/* Destination and source apart, the destination above an
			 * overlapping source (copied backward) and below one. */
			for (const auto &[destination, source] :
			     {std::pair{data_base + 0x1100, data_base + 0x100},
			      std::pair{data_base + 0x108, data_base + 0x100},
			      std::pair{data_base + 0x100, data_base + 0x108},
			      std::pair{data_base + 0x100, data_base + 0x100}}) {
				if (count > 4096U && destination != data_base + 0x1100)
					continue;
				std::vector<std::uint32_t> words;
				append_sequence(words, family);
				words.push_back(svc);
				const auto cpu = operation(family, destination, source, count);
				const auto result = compare_case(words, cpu, [](Machine &) {}, pages);
				require(result.v2.event == Event::system_call &&
					result.v2.executed == 4);
				require_v2_ran(result.v2, 4);
				/* The sequence and the SVC. */
				require(result.v2.v2_counts.units == 2);
			}
		}
	}
}

/* Compare every register and both data pages on cold and warm entry.
 * In particular guest x26-x28 occupy frame slots while the bridge uses
 * the native registers of the same numbers. */
void warmed_transfers_keep_every_register()
{
	std::mt19937 random{0x4d4f5053U};
	for (unsigned row = 0; row < 60; ++row) {
		const auto family = families[row % families.size()];
		std::array<unsigned, 31> registers{};
		for (unsigned i = 0; i < registers.size(); ++i)
			registers[i] = i;
		std::shuffle(registers.begin(), registers.end(), random);
		if (row == 0)
			registers = {18, 30, 19};
		if (row == 1 || row == 2)
			registers = {26, 27, 28};
		const auto d = registers[0];
		const auto n = registers[1];
		const auto source = registers[2];
		const bool set = family == Family::set;
		const bool cold = (row & 4U) != 0;
		const bool cross = (row & 8U) != 0;
		const bool fault = (row & 16U) != 0;
		const auto size = 8U + random() % (row & 32U ? 1000U : 56U);
		const auto from = data_base + 0x140U + random() % 8U;
		const auto geometry = row / 3U % 3U;
		auto to = geometry == 0 ? from - 3 : geometry == 1 ? from + 5 :
			data_base + page + 0x130U + random() % 8U;
		if (cross)
			to = data_base + (fault ? 2U : 1U) * page - 2U;
		auto initial = initial_state();
		initial.registers[d] = to;
		initial.registers[n] = size;
		initial.registers[source] = set ? 0x123456789abcde7fULL : from;
		std::vector<std::uint32_t> words;
		if (!cold && !set)
			words.push_back(0xf940'001fU | (source << 5));
		if (!cold)
			words.push_back(0x3900'001fU | (d << 5)); // STRB WZR
		append_sequence(words, family, d, source, n);
		words.push_back(svc);
		const auto result = compare_twice(words, initial, false);
		const auto event = cross && fault ? Event::memory_fault : Event::system_call;
		for (const auto *run : {&result.v2_cold, &result.v2_warm}) {
			const bool admitted = !cross && (!cold || run == &result.v2_warm);
			require(run->event == event);
			require(run->v2_counts.mops_resumed == (admitted ? 1U : 0U));
			require(run->v2_counts.terminals == (admitted ? 0U : 1U));
			if (set)
				require(run->cpu.registers[source] == initial.registers[source]);
		}
	}
}

/* The data pages as an operation of `family` leaves them when `done` bytes of
 * its transfer have been made: the fill value, or the source's bytes, in the
 * bytes from the destination on. */
[[nodiscard]] std::vector<std::byte> after_transfer(Family family, std::size_t pages,
						     std::uint64_t destination,
						     std::uint64_t source,
						     std::uint64_t done)
{
	/* The pages the machine starts with; the program is no part of them. */
	std::vector<std::byte> bytes = Machine{next_generation++, {svc}, pages}.data();
	const auto from = bytes;
	for (std::uint64_t offset = 0; offset < done; ++offset)
		bytes[destination - data_base + offset] =
			family == Family::set ? std::byte{0xa5}
					      : from[source - data_base + offset];
	return bytes;
}

void a_page_aligned_warm_copy_resumes()
{
	constexpr auto source = data_base;
	constexpr auto destination = data_base + page;
	const auto family = Family::copy_forward;
	std::vector<std::uint32_t> words{0x3940'003fU, 0x3900'001fU}; // warm x1 and x0
	append_sequence(words, family);
	words.push_back(svc);
	const auto result = compare_case(words, operation(family, destination, source, page),
		[](Machine &machine) {
			std::array<std::byte, page> different;
			different.fill(std::byte{0xa5});
			machine.put_data(page, different);
		});
	require(result.v2.event == Event::system_call && result.v2.executed == 6);
	require(result.v2.v2_counts.mops_resumed == 1 &&
		result.v2.v2_counts.terminals == 0);
	require(result.v2.data == after_transfer(family, data_pages, destination, source, page));
}

void a_copy_crossing_by_one_byte_declines()
{
	constexpr auto source = data_base + 32;
	const auto family = Family::copy_forward;
	std::vector<std::uint32_t> words{0x3940'003fU, 0x3900'001fU}; // warm x1 and x0
	append_sequence(words, family);
	words.push_back(svc);
	for (const auto offset : {4088U, 4089U}) {
		const auto destination = data_base + page + offset;
		const auto result = compare_case(words, operation(family, destination, source, 8),
					 [](Machine &) {}, 3);
		const bool fits = offset == 4088;
		require(result.v2.event == Event::system_call && result.v2.executed == 6);
		require(result.v2.v2_counts.mops_resumed == (fits ? 1U : 0U) &&
			result.v2.v2_counts.terminals == (fits ? 0U : 1U));
		require(result.v2.data == after_transfer(family, 3, destination, source, 8));
	}
}

void a_zero_count_resumes_without_probing()
{
	const auto family = Family::copy_forward;
	std::vector<std::uint32_t> words;
	append_sequence(words, family);
	words.push_back(svc);
	const auto result = compare_case(words, operation(family, unmapped, unmapped + page, 0));
	require(result.v2.event == Event::system_call && result.v2.executed == 4);
	require(result.v2.v2_counts.mops_resumed == 1 &&
		result.v2.v2_counts.terminals == 0);
}

/* A resumed chunk runs through the bridge of a refill, with a number that is no
 * record's and, in the register a plain site's address is in, the source: for
 * SET its fill value, which may name a page the TLB holds a displaced read of.
 * (A copy's source is in the table, so it is not displaced.) The thunk must
 * pass the chunk on to C++. */
void a_resumed_chunk_passes_the_displaced_read_by()
{
	/* Shares the first data page's TLB index (memory/tlb.hpp). */
	constexpr auto alias = data_base + 0x400'0000;
	constexpr auto destination = data_base + page;
	std::vector<std::uint32_t> words{
		0xf940'007fU,  // ldr xzr, [x3]
		0xf940'009fU,  // ldr xzr, [x4]: displaces x3's page
		0x3900'001fU,  // strb wzr, [x0]
	};
	append_sequence(words, Family::set);
	words.push_back(svc);
	Machine machine{next_generation++, words};
	const JitBacking backing{1};
	const GenerationMapping mapping{machine.generation(), alias, backing, 1,
		PROT_READ | PROT_WRITE, false};
	auto cpu = operation(Family::set, destination, 0, 16);
	cpu.registers[1] = data_base + 0xa5U;
	cpu.registers[3] = data_base;
	cpu.registers[4] = alias;
	auto executor = make_executor();
	const auto result = run(executor, machine, cpu);
	require(result.event == Event::system_call && result.executed == 7);
	require(result.v2_counts.mops_resumed == 1 &&
		result.v2_counts.terminals == 0);
	const auto made = result.data.begin() + (destination - data_base);
	require(std::all_of(made, made + 16,
		[](std::byte byte) { return byte == std::byte{0xa5}; }));
}

/* A fault in the epilogue leaves the prologue and the main stage retired, the
 * PC at the epilogue and the registers where the transfer got, the bytes it
 * made in memory, and the first byte the page does not hold as the fault's
 * address. The epilogue then restarts alone from there, as a stage of its own,
 * once the page is there, and finishes the transfer: the destination as a whole
 * is what the operation makes. */
void a_fault_in_the_epilogue_restarts_at_the_epilogue()
{
	constexpr std::uint64_t source = data_base + 0x100;
	constexpr std::uint64_t destination = unmapped - 0x180;
	constexpr std::uint64_t total = 0x400;
	constexpr std::uint64_t done = 0x180;
	for (const auto family : families) {
		std::vector<std::uint32_t> words;
		append_sequence(words, family);
		words.push_back(svc);
		/* The destination runs off the two mapped pages. */
		const auto cpu = operation(family, destination, source, total);
		const auto fault = compare_case(words, cpu);
		require(fault.v2.event == Event::memory_fault);
		require(fault.v2.executed == 2);
		require(fault.v2.cpu.pc == code_base + 8);
		require(fault.v2.fault_address == unmapped);
		require(fault.v2.fault_access == Access::write);
		/* The registers are where the bytes made leave them. */
		require(fault.v2.cpu.registers[0] == unmapped);
		require(fault.v2.cpu.registers[2] == total - done);
		require(family == Family::set ? fault.v2.cpu.registers[1] == 0xa5U
					      : fault.v2.cpu.registers[1] == source + done);
		/* The bytes before the page are written. */
		require(fault.v2.data == after_transfer(family, data_pages, destination,
							source, done));
		/* The restart, with a third page the second run can write, and the
		 * bytes of the first run in the pages it had. */
		auto again = fault.v2.cpu;
		auto kept = fault.v2.data;
		const auto taken_byte = destination + done - 1U - data_base;
		kept[taken_byte] ^= std::byte{0xff};
		const auto restart = compare_case(words, again, [&](Machine &machine) {
			machine.put_data(0, kept);
		}, 3);
		require(restart.v2.event == Event::system_call);
		require(restart.v2.executed == 2);
		require(restart.v2.cpu.registers[2] == 0);
		require(restart.v2.cpu.registers[0] == destination + total);
		auto expected = after_transfer(family, 3, destination, source, total);
		expected[taken_byte] = kept[taken_byte];
		require(restart.v2.data == expected);
	}
}

/* Keep a compiled triple across a permission change, then use the same
 * executor in another address space with different source bytes. */
void mops_rechecks_permissions_and_address_space()
{
	constexpr auto source = data_base + 0x100;
	constexpr auto destination = data_base + page;
	const std::vector<std::uint32_t> words{
		0xf940'003fU, // ldr xzr, [x1]
		0x3900'001fU, // strb wzr, [x0]
		svc,
		stage_word(Family::copy_general, 0),
		stage_word(Family::copy_general, 1),
		stage_word(Family::copy_general, 2),
		svc,
	};
	Machine first{next_generation++, words};
	Machine second{next_generation++, words};
	auto executor = make_executor();
	const auto initial = operation(Family::copy_general, destination, source, 16);
	auto cpu = initial;
	require(run(executor, first, cpu).event == Event::system_call);
	const auto prologue_pc = code_base + 12;
	cpu = initial;
	cpu.pc = prologue_pc;
	const auto good = run(executor, first, cpu);
	require(good.event == Event::system_call && good.v2_counts.mops_resumed == 1);

	require(darwin_uml_static_vm_activate(first.generation()) == 0);
	require(darwin_uml_static_vm_protect(
		reinterpret_cast<void *>(destination), page, PROT_READ) == 0);
	cpu = initial;
	cpu.pc = prologue_pc;
	const auto fault = run(executor, first, cpu);
	require(fault.event == Event::memory_fault && fault.executed == 2);
	require(fault.cpu.pc == prologue_pc + 8);
	require(fault.fault_address == destination && fault.fault_access == Access::write);
	require(fault.v2_counts.mops_resumed == 0 && fault.v2_counts.terminals == 1);
	require(fault.data == good.data);

	second.put_data64(source - data_base, 0x1234'5678'9abc'def0ULL);
	cpu = initial;
	cpu.pc = prologue_pc;
	const auto switched = run(executor, second, cpu);
	require(switched.event == Event::system_call && switched.v2_counts.mops_resumed == 0);
	require(switched.v2_counts.terminals == 1);
	require(std::equal(switched.data.begin() + (source - data_base),
			   switched.data.begin() + (source - data_base) + 16,
			   switched.data.begin() + (destination - data_base)));
}

void a_resumed_triple_uses_trained_direct_and_indirect_links()
{
	std::vector<std::uint32_t> words;
	append_sequence(words, Family::copy_general);
	words.push_back(0xd65f'0060U); // RET x3
	words.push_back(svc);
	auto initial = operation(Family::copy_general, unmapped, unmapped, 0);
	initial.registers[3] = code_base + 16;
	const auto pair = compare_twice(words, initial);
	for (const auto *run : {&pair.v2_cold, &pair.v2_warm}) {
		require(run->event == Event::system_call && run->executed == words.size());
		require(run->v2_counts.mops_resumed == 1 && run->v2_counts.terminals == 0);
	}
	require(pair.v2_cold.v2_counts.links >= 1 && pair.v2_cold.v2_counts.indirect_trains >= 1);
	require(pair.v2_warm.v2_counts.dispatches == 1 && pair.v2_warm.v2_counts.indirect_misses == 0);
}

void a_builder_relower_retires_the_prefix_and_the_mops_triple()
{
	std::vector<std::uint32_t> words(48, 0x9100'0508U); // add x8, x8, #1
	append_sequence(words, Family::set);
	words.push_back(svc);
	const auto initial = operation(Family::set, data_base, unmapped, 0);
	const auto pair = compare_case(words, initial, [](Machine &) {}, data_pages, 0, 20, true,
			       {.v2_builder_words = 32});
	require(pair.v2.event == Event::system_call && pair.v2.executed == words.size());
	require(pair.v2.v2_counts.prefix_relowers > 0U);
	require(pair.v2.v2_counts.mops_resumed == 1 && pair.v2.v2_counts.terminals == 0);
}

/* A stage entered on its own: the main stage is no code, the epilogue is the
 * helper's with the registers the prologue left, or the architecture's illegal
 * instruction where they are not. */
void a_stage_entered_alone_matches_the_gadget_reference()
{
	for (const auto family : families) {
		for (const unsigned stage : {1U, 2U}) {
			const std::vector<std::uint32_t> words{
				stage_word(family, stage),
				add_x0_one,
				svc,
			};
			const auto cpu = operation(family, data_base + 0x1100, data_base + 0x100, 0x40);
			const auto result = compare_with_gadgets(words, cpu);
			/* The words ran in v2's units, none handed over. The main
			 * stage is no code and the program runs to its SVC; the
			 * epilogue, with the flags and count of no prologue, is the
			 * architecture's illegal instruction. */
			require(result.v2_counts.units != 0);
			if (stage == 1U) {
				require(result.event == Event::system_call);
				require_v2_ran(result, 3);
			} else {
				require(result.event == Event::illegal_instruction &&
					result.executed == 0);
			}
		}
		/* After a prologue of its own, in another unit. */
		const std::vector<std::uint32_t> words{
			stage_word(family, 0), stage_word(family, 1), add_x0_one,
			stage_word(family, 2), svc,
		};
		const auto result = compare_with_gadgets(words, operation(family, data_base + 0x1100, data_base + 0x100, 0x40));
		require(result.event == Event::system_call);
		require_v2_ran(result, result.executed);
		require(result.v2_counts.units != 0);
	}
}

/* A prologue the main stage and epilogue of which do not follow it exactly, or
 * that is the last word, is the helper's alone: it ends its unit and retires
 * one, and the words after it are another unit's. */
void a_prologue_without_its_sequence_is_a_unit_of_its_own()
{
	for (const auto family : families) {
		const auto prologue = stage_word(family, 0);
		const auto other = stage_word(family, 1, 3, 4, 5);
		for (const auto &words : {std::vector<std::uint32_t>{prologue},
					  std::vector<std::uint32_t>{prologue, svc},
					  std::vector<std::uint32_t>{prologue, stage_word(family, 1), svc},
					  std::vector<std::uint32_t>{prologue, other, stage_word(family, 2), svc},
					  std::vector<std::uint32_t>{prologue, stage_word(family, 1),
								     stage_word(family, 2, 3, 4, 5), svc}}) {
			require(v2::mops_sequence_length(words) == 1);
			require(v2::unit_length(words) == 1);
			const auto result =
				compare_prefix(words, operation(family, data_base + 0x1100, data_base + 0x100, 0x40), 1);
			require(result.v2.event == Event::continued && result.v2.executed == 1);
			require(result.v2.cpu.pc == code_base + 4);
		}
		std::vector<std::uint32_t> sequence;
		append_sequence(sequence, family);
		require(v2::mops_sequence_length(sequence) == 3);
		require(v2::unit_length(sequence) == 3);
	}
}

/* The main stage is no code: it stays in the unit between the words around
 * it, and the flags the prologue set are intact for it. */
void the_main_stage_is_no_code_in_its_unit()
{
	for (const auto family : families) {
		const std::vector<std::uint32_t> words{
			add_x0_one,
			0xeb03'007fU,  // cmp x3, x3
			stage_word(family, 1),
			0x9a9f'17e5U,  // cset x5, eq
			svc,
		};
		require(v2::lowers(stage_word(family, 1)) &&
			!v2::ends_unit(stage_word(family, 1)));
		require(v2::unit_length(words) == words.size());
		const auto result = compare_case(words, initial_state());
		require(result.v2.executed == words.size());
		require_v2_ran(result.v2, words.size());
		require(result.v2.v2_counts.units == 1 && result.v2.cpu.registers[5] == 1U);
	}
}

/* Words before the sequence are in its unit, a store among them is the unit's,
 * and a unit with the epilogue's stores is its tracked unit while a
 * reservation is held. */
void a_unit_with_a_store_and_a_sequence_is_tracked_while_a_reservation_is_held()
{
	std::vector<std::uint32_t> words{
		0xf900'00c3U,  // str x3, [x6]
		add_x0_one,
	};
	append_sequence(words, Family::set);
	auto cpu = operation(Family::set, data_base + 0x1100, 0, 0x100);
	cpu.registers[6] = data_base + 0x20;
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto tracked = compare_prefix(words, cpu, 5);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::continued && tracked.v2.executed == 5);
	require(tracked.v2.v2_counts.units == 2 &&
		tracked.v2.v2_counts.tracked_units == 1);
	require(tracked.v2.v2_counts.mops_resumed == 0 &&
		tracked.v2.v2_counts.terminals == 1);
	const auto direct = compare_prefix(words, cpu, 5);
	require(direct.v2.v2_counts.tracked_units == 0 && direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
}

/* What a prologue of `family` leaves of an operation's state: the registers
 * and flags an epilogue entered on its own then finds. */
[[nodiscard]] arm64::CpuState after_prologue(Family family, std::uint64_t destination,
					      std::uint64_t source, std::uint64_t count)
{
	const std::vector<std::uint32_t> words{stage_word(family, 0), svc};
	const auto result = compare_prefix(words, operation(family, destination, source, count), 1);
	require(result.v2.event == Event::continued && result.v2.executed == 1);
	auto cpu = result.v2.cpu;
	cpu.pc = code_base;
	return cpu;
}

constexpr std::uint64_t lone_destination = data_base + 0x1100;
constexpr std::uint64_t lone_source = data_base + 0x100;
constexpr std::uint64_t lone_count = 0x40;

[[nodiscard]] constexpr std::uint32_t ldxrb(unsigned base, unsigned rt) noexcept
{
	return 0x085f'7c00U | (base << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t stxrb(unsigned status, unsigned base,
					     unsigned rt) noexcept
{
	return 0x0800'7c00U | (status << 16U) | (base << 5U) | rt;
}

/* The helper publishes stores for a standalone epilogue and invalidates
 * the reservation granules it writes,
 * so a unit with such an epilogue needs no tracked variant while a reservation
 * is held. The epilogue has the state a prologue left it, so it does transfer:
 * the event and copied bytes are checked against the gadget result. */
void a_lone_epilogue_is_no_direct_store_of_its_unit()
{
	for (const auto family : families) {
		const std::vector<std::uint32_t> words{
			0x9100'0508U,  // add x8, x8, #1
			stage_word(family, 2),
			svc,
		};
		/* The epilogue is a sequence of one where it stands. */
		require(v2::mops_sequence_length(std::span{words}.subspan(1)) == 1);
		require(v2::unit_length(words) == 2);
		const auto cpu = after_prologue(family, lone_destination, lone_source, lone_count);
		arm64::CpuState holder{};
		require(arm64::begin_jit_reservation(holder));
		const auto held = compare_prefix(words, cpu, 2);
		arm64::end_jit_reservation(holder);
		require(held.v2.event == Event::continued && held.v2.executed == 2);
		require_v2_ran(held.v2, 2);
		require( held.v2.v2_counts.units == 1);
		require(held.v2.cpu.registers[2] == 0);
		require(held.v2.data == after_transfer(family, data_pages, lone_destination,
						       lone_source, lone_count));
	}
}

/* The reason the epilogue needs no tracked variant: a store of the epilogue
 * ends the reservation another virtual CPU holds when it writes the granule,
 * and leaves it when it does not. The holder takes the reservation with an
 * exclusive load before the epilogue runs and stores exclusively after it. */
void a_lone_epilogue_ends_the_reservation_of_the_granules_it_writes()
{
	for (const auto family : families) {
		for (const bool inside : {true, false}) {
			const std::vector<std::uint32_t> words{
				ldxrb(1, 5),     // the holder, at code_base
				svc,
				stxrb(6, 1, 4),  // code_base + 8
				svc,
				0x9100'0508U,    // the writer, at code_base + 16
				stage_word(family, 2),
				svc,
			};
			/* The state the epilogue finds is made before the two
			 * executors exist: the cache admits two at once. */
			auto writer =
				after_prologue(family, lone_destination, lone_source, lone_count);
			writer.pc = code_base + 16;
			Machine machine{next_generation++, words};
			auto holder_executor = make_executor();
			auto writer_executor = make_executor();
			StaticGuestMemory memory;
			const std::uint64_t address =
				inside ? lone_destination + 0x20 : lone_destination + 0x500;
			arm64::CpuState holder{};
			holder.pc = code_base;
			holder.registers[1] = address;
			holder.registers[4] = 0xc7;
			std::size_t executed = 0;
			require(holder_executor.begin_execution(machine.generation(), holder.pc));
			require(holder_executor.run_block(holder, memory, machine.generation(),
							   executed) == Event::continued);
			/* The reservation is held. */
			require(holder.exclusive_size == 1);
			require(writer_executor.begin_execution(machine.generation(), writer.pc));
			Event event = Event::continued;
			for (unsigned block = 0; block < 4 && event == Event::continued; ++block)
				event = writer_executor.run_block(writer, memory,
								  machine.generation(), executed);
			writer_executor.end_execution();
			require(event == Event::system_call);
			require(writer.registers[2] == 0);
			holder.pc = code_base + 8;
			require(holder_executor.run_block(holder, memory, machine.generation(),
							   executed) == Event::continued);
			holder_executor.end_execution();
			/* The store-exclusive fails exactly where the epilogue wrote. */
			require(holder.registers[6] == (inside ? 1U : 0U));
			auto expected = after_transfer(family, data_pages, lone_destination,
						       lone_source, lone_count);
			if (!inside)
				expected[address - data_base] = std::byte{0xc7};
			require(machine.data() == expected);
		}
	}
}

/* Nine-byte copies whose source and destination overlap, on either side, in a
 * linked loop: the first has no translation and takes the terminal helper, and
 * every later one resumes, leaving what the gadgets leave. */
void linked_overlapping_nine_byte_copies_resume()
{
	constexpr std::size_t passes = 8;
	for (const auto family : {Family::copy_forward, Family::copy_general}) {
		for (const std::int64_t distance : {-8, -1, 1, 8}) {
			/* A forward-only copy is defined with the source above. */
			if (family == Family::copy_forward && distance < 0)
				continue;
			std::vector<std::uint32_t> words{
				0xaa0a'03e0U,  // mov x0, x10
				0xaa0b'03e1U,  // mov x1, x11
				0xd280'0122U,  // movz x2, #9
			};
			append_sequence(words, family);
			words.push_back(0x9100'814aU);  // add x10, x10, #32
			words.push_back(0x9100'816bU);  // add x11, x11, #32
			words.push_back(0xd100'058cU);  // sub x12, x12, #1
			words.push_back(0xb5ff'feecU);  // cbnz x12, the first word
			words.push_back(svc);
			auto cpu = initial_state();
			cpu.registers[10] = data_base + 0x1100;
			cpu.registers[11] = cpu.registers[10] +
					    static_cast<std::uint64_t>(distance);
			cpu.registers[12] = passes;
			const auto result = compare_case(words, cpu);
			require(result.v2.event == Event::system_call &&
				result.v2.executed == passes * 10 + 1);
			require(result.v2.v2_counts.mops_resumed == passes - 1 &&
				result.v2.v2_counts.terminals == 1);
		}
	}
}

/* A resumed chunk is stored without the lock of the exclusive operations: a run
 * whose translations are warm finishes while another thread holds it. */
void a_resumed_chunk_takes_no_exclusive_lock()
{
	for (const auto family : families) {
		std::vector<std::uint32_t> words{
			0x3940'00ffU,  // ldrb wzr, [x7]
			0x3900'00dfU,  // strb wzr, [x6]
		};
		append_sequence(words, family);
		words.push_back(svc);
		auto cpu = operation(family, lone_destination, lone_source, 9);
		cpu.registers[6] = data_base + 0x1f00;
		cpu.registers[7] = lone_source;
		Machine machine{next_generation++, words};
		auto executor = make_executor();
		auto &lock = arm64::jit::semantic::exclusive_memory_mutex;
		std::atomic<bool> finished{false};
		std::atomic<bool> stuck{false};
		lock.lock();
		/* Releases the lock when the run is over, or when it is late. */
		std::thread watchdog{[&] {
			const auto deadline = std::chrono::steady_clock::now() +
					      std::chrono::seconds{20};
			while (!finished.load() &&
			       std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds{1});
			stuck.store(!finished.load());
			lock.unlock();
		}};
		const auto result = run(executor, machine, cpu);
		finished.store(true);
		watchdog.join();
		require(!stuck.load());
		require(result.event == Event::system_call && result.executed == 6);
		require(result.v2_counts.mops_resumed == 1 &&
			result.v2_counts.terminals == 0);
		auto expected = after_transfer(family, data_pages, lone_destination,
					       lone_source, 9);
		expected[0x1f00] = std::byte{0};
		require(result.data == expected);
	}
}

struct ForcedState final {
	bool armed{};
	arm64::JitStoreState state{};
	unsigned refills{};
};

/* Runs in a dispatch, at the refill of a sequence: what the chunk then reads as
 * its dispatch's publication. */
void force_publication_state(void *context)
{
	auto &forced = *static_cast<ForcedState *>(context);
	if (!forced.armed)
		return;
	++forced.refills;
	require(arm64::current_jit_store_participant != nullptr);
	arm64::current_jit_store_participant->state().store(forced.state);
}

/* A chunk is resumed only under a direct publication. Every other state takes
 * the terminal helper, which locks. */
void a_chunk_is_declined_unless_the_publication_is_direct()
{
	using State = arm64::JitStoreState;
	for (const auto family : families) {
		for (const auto state : {State::direct, State::tracked, State::checking,
					 State::idle}) {
			std::vector<std::uint32_t> words;
			append_sequence(words, family);
			words.push_back(svc);
			const auto initial =
				operation(family, lone_destination, lone_source, 9);
			Machine machine{next_generation++, words};
			ForcedState forced{.state = state};
			auto executor = make_executor(
				0, {.on_v2_refill = &force_publication_state,
				    .on_v2_refill_context = &forced});
			auto cpu = initial;
			/* The first run fills the translations. */
			require(run(executor, machine, cpu).event == Event::system_call);
			forced.armed = true;
			cpu = initial;
			const auto result = run(executor, machine, cpu);
			const bool direct = state == State::direct;
			require(forced.refills == 1);
			require(result.event == Event::system_call && result.executed == 4);
			require(result.v2_counts.mops_resumed == (direct ? 1U : 0U) &&
				result.v2_counts.terminals == (direct ? 0U : 1U));
			require(result.data == after_transfer(family, data_pages,
							      lone_destination,
							      lone_source, 9));
		}
	}
}

/* A whole triple that another virtual CPU's reservation covers ends it, on a
 * unit that was linked and resumed before the reservation was taken, and one
 * that writes other granules leaves it. */
void a_triple_ends_the_reservation_another_executor_holds()
{
	for (const auto family : families) {
		for (const bool inside : {true, false}) {
			std::vector<std::uint32_t> words{
				ldxrb(1, 5),     // the holder, at code_base
				svc,
				stxrb(6, 1, 4),  // code_base + 8
				svc,
				0x9100'0508U,    // the writer, at code_base + 16
				0x1400'0001U,    // b, the next word: a unit with no store
			};
			append_sequence(words, family);
			words.push_back(svc);
			auto initial =
				operation(family, lone_destination, lone_source, lone_count);
			initial.pc = code_base + 16;
			Machine machine{next_generation++, words};
			auto holder_executor = make_executor();
			auto writer_executor = make_executor();
			/* The first run fills the translations and the links, the
			 * second resumes. */
			auto writer = initial;
			for (unsigned warm = 0; warm < 2; ++warm) {
				writer = initial;
				const auto result = run(writer_executor, machine, writer);
				require(result.event == Event::system_call);
				require(result.v2_counts.mops_resumed == warm);
			}
			StaticGuestMemory memory;
			const std::uint64_t address =
				inside ? lone_destination + 0x20 : lone_destination + 0x500;
			arm64::CpuState holder{};
			holder.pc = code_base;
			holder.registers[1] = address;
			holder.registers[4] = 0xc7;
			std::size_t executed = 0;
			require(holder_executor.begin_execution(machine.generation(), holder.pc));
			require(holder_executor.run_block(holder, memory, machine.generation(),
							   executed) == Event::continued);
			/* The reservation is held. */
			require(holder.exclusive_size == 1);
			writer = initial;
			const auto held = run(writer_executor, machine, writer);
			require(held.event == Event::system_call);
			require(held.v2_counts.mops_resumed == 0 &&
				held.v2_counts.terminals == 1);
			holder.pc = code_base + 8;
			require(holder_executor.run_block(holder, memory, machine.generation(),
							   executed) == Event::continued);
			holder_executor.end_execution();
			/* The store-exclusive fails exactly where the triple wrote. */
			require(holder.registers[6] == (inside ? 1U : 0U));
			auto expected = after_transfer(family, data_pages, lone_destination,
						       lone_source, lone_count);
			if (!inside)
				expected[address - data_base] = std::byte{0xc7};
			require(machine.data() == expected);
		}
	}
}

/* Bounds each wait of the two threads below on each other, so that a hang
 * fails here and not at the test's timeout. */
constexpr std::chrono::seconds handoff_bound{20};

/* Another virtual CPU's exclusive load and store of one byte, on a thread of
 * its own: the load at code_base once `start` is released, the store at
 * code_base + 8 once `writer_done` is, and `finished` released when the thread
 * is through with its executor. */
struct LateLoad final {
	JitExecutor &executor;
	const Machine &machine;
	arm64::CpuState cpu{};
	std::binary_semaphore start{0};
	std::binary_semaphore writer_done{0};
	std::binary_semaphore finished{0};
	std::atomic<bool> loaded{false};
};

void *load_then_store(void *context)
{
	auto &late = *static_cast<LateLoad *>(context);
	const auto generation = late.machine.generation();
	StaticGuestMemory memory;
	std::size_t executed = 0;
	require(late.start.try_acquire_for(handoff_bound));
	require(late.executor.begin_execution(generation, late.cpu.pc));
	require(late.executor.run_block(late.cpu, memory, generation, executed) ==
		Event::continued);
	late.loaded.store(true);
	require(late.writer_done.try_acquire_for(handoff_bound));
	late.cpu.pc = code_base + 8;
	require(late.executor.run_block(late.cpu, memory, generation, executed) ==
		Event::continued);
	late.executor.end_execution();
	late.finished.release();
	return nullptr;
}

/* The processor time `thread` has had, in microseconds. */
[[nodiscard]] std::uint64_t run_time(pthread_t thread)
{
	thread_basic_info_data_t info{};
	mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
	require(thread_info(pthread_mach_thread_np(thread), THREAD_BASIC_INFO,
			    reinterpret_cast<thread_info_t>(&info), &count) ==
		KERN_SUCCESS);
	const auto seconds = static_cast<std::uint64_t>(info.user_time.seconds) +
			     static_cast<std::uint64_t>(info.system_time.seconds);
	return seconds * 1'000'000U +
	       static_cast<std::uint64_t>(info.user_time.microseconds) +
	       static_cast<std::uint64_t>(info.system_time.microseconds);
}

struct PausedWriter final {
	LateLoad &late;
	pthread_t reader{};
	bool armed{};
	unsigned refills{};
	/* The load closed the store phase, and whether it was through while the
	 * writer was still held. */
	bool gated{};
	bool loaded_early{};
};

/* Runs in the writer's dispatch, at the refill of its sequence, before the
 * chunk looks at the publication. Holds the writer there while the load runs
 * into the gate. A gate that waits for the writer spins: the reader is seen to
 * have run for 20 ms without getting through, many times what a load takes. One
 * that does not wait lets the load finish. At the deadline the writer goes on
 * without the load, which then reads after the chunk. */
void pause_writer(void *context)
{
	using namespace std::chrono_literals;
	auto &writer = *static_cast<PausedWriter *>(context);
	if (!writer.armed)
		return;
	++writer.refills;
	require(arm64::current_jit_store_participant != nullptr &&
		arm64::current_jit_store_participant->state().load() ==
			arm64::JitStoreState::direct);
	writer.late.start.release();
	const auto deadline = std::chrono::steady_clock::now() + 10s;
	std::optional<std::uint64_t> closed_at;
	while (!writer.late.loaded.load() &&
	       std::chrono::steady_clock::now() < deadline) {
		if (closed_at) {
			if (run_time(writer.reader) - *closed_at >= 20'000U)
				break;
		} else if (arm64::jit_exclusive_operation_is_active(
				   arm64::jit_exclusive_operation_phase.load())) {
			closed_at = run_time(writer.reader);
		}
		std::this_thread::sleep_for(100us);
	}
	writer.gated = closed_at.has_value();
	writer.loaded_early = writer.late.loaded.load();
}

/* The other order: the writer's chunk is under way, its publication direct,
 * when another virtual CPU's exclusive load of a byte it writes arrives. The
 * load's gate waits for the publication to end, so it reads what the chunk
 * stores, and its reservation holds. */
void an_exclusive_load_drains_a_resumed_writer()
{
	for (const auto family : families) {
		const std::vector<std::uint32_t> words{
			ldxrb(1, 5),     // the reader, at code_base
			svc,
			stxrb(6, 1, 4),  // code_base + 8
			svc,
			stage_word(family, 0),  // the writer, at code_base + 16
			stage_word(family, 1),
			stage_word(family, 2),
			svc,
		};
		auto initial =
			operation(family, lone_destination, lone_source, lone_count);
		initial.pc = code_base + 16;
		constexpr std::uint64_t address = lone_destination + 0x20;
		Machine machine{next_generation++, words};
		auto reader_executor = make_executor();
		LateLoad late{.executor = reader_executor, .machine = machine};
		late.cpu.pc = code_base;
		late.cpu.registers[1] = address;
		late.cpu.registers[4] = 0xc7;
		late.cpu.registers[6] = 2;
		PausedWriter paused{.late = late};
		auto writer_executor = make_executor(
			0, {.on_v2_refill = &pause_writer,
			    .on_v2_refill_context = &paused});
		/* The first run fills the translations, the second resumes. */
		auto writer = initial;
		for (unsigned warm = 0; warm < 2; ++warm) {
			writer = initial;
			const auto result = run(writer_executor, machine, writer);
			require(result.event == Event::system_call);
			require(result.v2_counts.mops_resumed == warm);
		}
		/* Bytes the chunk under test changes. */
		const std::array<std::byte, lone_count> zeros{};
		machine.put_data(lone_destination - data_base, zeros);
		auto expected = after_transfer(family, data_pages, lone_destination,
					       lone_source, lone_count);
		const auto stored = expected[address - data_base];
		require(stored != std::byte{0});

		pthread_attr_t attributes;
		require(pthread_attr_init(&attributes) == 0);
		/* An executor compiles on the stack of the thread that runs it. */
		require(pthread_attr_setstacksize(&attributes, 8U << 20U) == 0);
		require(pthread_create(&paused.reader, &attributes, &load_then_store,
				       &late) == 0);
		pthread_attr_destroy(&attributes);
		paused.armed = true;
		writer = initial;
		const auto result = run(writer_executor, machine, writer);
		require(paused.refills == 1);
		late.writer_done.release();
		require(late.finished.try_acquire_for(handoff_bound),
			"the reader did not finish");
		require(pthread_join(paused.reader, nullptr) == 0);
		/* The results below hold for a load that came after the chunk
		 * too; only the overlap of the two was not exercised. */
		if (!paused.gated && !paused.loaded_early)
			std::fputs("no overlap: the load did not reach its gate while the "
				   "writer was held\n",
				   stderr);
		require(result.event == Event::system_call);
		require(result.v2_counts.mops_resumed == 1 &&
			result.v2_counts.terminals == 0);
		require(!paused.loaded_early);
		require(late.cpu.registers[5] == std::to_integer<std::uint64_t>(stored));
		/* The store-exclusive succeeds: the chunk was stored before the
		 * reservation was taken. */
		require(late.cpu.registers[6] == 0);
		expected[address - data_base] = std::byte{0xc7};
		require(machine.data() == expected);
	}
}

/* A loop of chunks that walks into the unmapped page: the chunks before it
 * resume, and the one that crosses the end of the mapping leaves what the
 * gadgets leave, its registers and fault report included. */
void a_fault_ends_a_resumed_chain_as_the_gadgets_do()
{
	for (const auto family : families) {
		std::vector<std::uint32_t> words{
			0xaa0a'03e0U,  // mov x0, x10
			0xaa0b'03e1U,  // mov x1, x11
			0xd280'0122U,  // movz x2, #9
		};
		append_sequence(words, family);
		words.push_back(0x9104'014aU);  // add x10, x10, #0x100
		words.push_back(0x17ff'fff9U);  // b, the first word
		auto cpu = initial_state();
		cpu.registers[10] = data_base + 0x1bfc;
		cpu.registers[11] = family == Family::set ? 0xa5U : lone_source;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::memory_fault &&
			result.v2.fault_address == unmapped);
		/* The first has no translation, the fifth crosses the end. */
		require(result.v2.v2_counts.mops_resumed == 3 &&
			result.v2.v2_counts.terminals == 2);
	}
}

/* A sequence in the middle of a unit retires the words before it and its own
 * three, and the next instruction is the one after it: the helper's exit knows
 * the index of the sequence in its unit. */
void a_sequence_in_the_middle_of_a_unit_resumes_after_it()
{
	for (const auto family : families) {
		for (const std::size_t before : {1U, 2U, 5U}) {
			std::vector<std::uint32_t> words(before, 0x9100'0508U);  // add x8, x8, #1
			append_sequence(words, family);
			words.push_back(0x9100'0529U);  // add x9, x9, #1: the next unit's
			words.push_back(svc);
			Machine machine{next_generation++, words};
			auto executor = make_executor();
			auto cpu = operation(family, data_base + 0x1100, data_base + 0x100, 0x40);
			cpu.registers[8] = 0;
			cpu.registers[9] = 0;
			const auto result = run(executor, machine, cpu, 1);
			require(result.event == Event::continued);
			require(result.executed == before + 3U);
			require(result.cpu.pc == code_base + 4U * (before + 3U));
			require(result.cpu.registers[8] == before && result.cpu.registers[9] == 0);
			require(result.cpu.registers[2] == 0);
		}
	}
}

/* The sequence is never split by the length of a unit: the unit ends before
 * its prologue, which begins the next unit with the sequence in view. */
void the_length_of_a_unit_never_splits_a_sequence()
{
	for (const std::size_t before : {60U, 61U, 62U, 63U, 64U}) {
		std::vector<std::uint32_t> words(before, add_x0_one);
		append_sequence(words, Family::set);
		words.push_back(svc);
		const auto length = v2::unit_length(words);
		/* 61 words and the three are the 64 of a full unit. */
		require(length == (before <= 61U ? before + 3U : before));
		auto cpu = operation(Family::set, data_base + 0x1100, 0, 0x100);
		const auto result = compare_case(words, cpu, [](Machine &) {}, data_pages, 0, 8);
		require(result.v2.event == Event::system_call);
		require(result.v2.executed == before + 4U);
		require(result.v2.cpu.registers[0] == data_base + 0x1100 + 0x100 + before);
		/* The sequence ran as one call: its words were in one unit. */
	}
}

/* A loop of sequences retires every iteration and the final call. */
void a_loop_of_sequences_retires_exactly()
{
	std::vector<std::uint32_t> words{0x9100'0508U};  // add x8, x8, #1
	append_sequence(words, Family::set);
	words.push_back(0x9100'4000U | 3U << 5 | 3U);  // add x3, x3, #16
	words.push_back(0xd100'0484U);                 // sub x4, x4, #1
	words.push_back(0xb5ff'ff44U);                 // cbnz x4, .-24 (to the add)
	words.push_back(svc);
	auto cpu = operation(Family::set, data_base + 0x1000, 0, 0x20);
	cpu.registers[3] = 0;
	cpu.registers[4] = 30;
	const auto result = compare_with_gadgets(words, cpu, [](Machine &) {}, 400);
	require(result.event == Event::system_call);
	require(result.executed == 30U * 7U + 1U);
}

/* Tagged addresses, where the guest ignores the top byte, are the helper's to
 * resolve. */
void tagged_addresses_match_the_gadget_reference()
{
	constexpr std::size_t source = 0x100;
	constexpr std::size_t destination = 0x1110;
	constexpr std::size_t count = 0x80;
	for (const bool tbi : {false, true}) {
		for (const auto family : families) {
			std::vector<std::uint32_t> words;
			append_sequence(words, family);
			words.push_back(svc);
			auto cpu = operation(family, tag | (data_base + destination),
					     tag | (data_base + source), count);
			cpu.tbi_enabled = tbi;
			auto expected = Machine{next_generation++, words}.data();
			const auto result = compare_with_gadgets(words, cpu);
			if (tbi) {
				require(result.event == Event::system_call && result.executed == 4,
					"tagged MOPS with TBI enabled must retire through SVC");
				if (family == Family::set)
					std::fill_n(expected.begin() + destination, count, std::byte{0xa5});
				else
					std::copy_n(expected.begin() + source, count,
						    expected.begin() + destination);
			} else {
				require(result.event == Event::memory_fault && result.executed == 2 &&
					result.cpu.pc == code_base + 8U,
					"tagged MOPS with TBI disabled must fault at the epilogue");
			}
			require(result.data == expected, "tagged MOPS changed the wrong data bytes");
			/* The sequence ran in v2's unit, whatever it did with the
			 * address: a fault retires two of its three words. */
			require(result.v2_counts.units != 0);
			require(result.v2_counts.guest_instructions ==
				(result.event == Event::system_call ? result.executed
								      : result.executed + 1U));
		}
	}
}

/* The words v2 lowers are the valid ones: every word of the MOPS space, over
 * the stages, the families and the register fields that make a word reserved
 * (the destination, count or source naming one another or SP, the SETG forms
 * and the unallocated sizes), is lowered exactly when the shared decoder calls
 * it valid. */
void mops_lowering_agrees_with_the_shared_decoder()
{
	std::size_t lowered = 0;
	for (const auto base : {0x1900'0400U, 0x1d00'0400U, 0x19c0'0400U}) {
		for (unsigned stage = 0; stage < 4; ++stage) {
			for (const unsigned destination : {0U, 3U, 30U, 31U}) {
				for (const unsigned count : {0U, 2U, 3U, 31U}) {
					for (const unsigned source : {0U, 1U, 3U, 30U, 31U}) {
						for (const unsigned options : {0U, 4U, 8U, 12U}) {
							const std::uint32_t word =
								base | (stage << 22) | (options << 12) |
								(source << 16) | (count << 5) | destination;
							const auto mops = arm64::detail::decode_mops(word);
							const bool valid = mops.recognized && mops.valid;
							if (v2::lowers(word) != valid)
								std::fprintf(stderr, "decision differs at %08x\n", word);
							require(v2::lowers(word) == valid);
							lowered += valid;

						}
					}
				}
			}
		}
	}
	require(lowered != 0);
	/* The words one bit from a MOPS word that are not MOPS words. */
	for (const auto word : {0x1900'0400U, 0x1d01'0440U, 0x19c1'0440U}) {
		for (unsigned bit = 0; bit < 32; ++bit) {
			const auto changed = word ^ (1U << bit);
			const auto mops = arm64::detail::decode_mops(changed);
			if (!(mops.recognized && mops.valid))
				require(!v2::lowers(changed) ||
					!arm64::detail::decode_mops(changed).recognized);
		}
	}
}

void mops_decode_is_the_same_in_all_svcr_modes()
{
	auto host = uml::emulator::tests::jit_sme::injected_sme_host();
	const uml::cpu::HostCapabilitiesScope scope{host};
	std::size_t valid_words = 0;
	std::size_t reserved_words = 0;
	for (unsigned size = 0; size < 4; ++size)
		for (unsigned general = 0; general < 2; ++general)
			for (unsigned op1 = 0; op1 < 4; ++op1)
				for (unsigned op2 = 0; op2 < 16; ++op2) {
					const std::uint32_t word = (size << 30) | 0x1900'0400U |
						(general << 26) | (op1 << 22) | (1U << 16) |
						(op2 << 12) | (2U << 5);
					const auto form = arm64::detail::decode_mops(word);
					require(form.recognized);
					valid_words += form.valid;
					reserved_words += !form.valid;
					for (std::uint8_t mode = 0; mode <= arm64::svcr_mask; ++mode) {
						const std::array guest{word};
						v2::UnitBuilder unit{code_base, guest.size()};
						v2::lower_unit(unit, guest, mode);
						require(unit.ok());
						if (uml::emulator::tests::v2_exit_test::exits_illegal(unit) ==
							form.valid) {
							std::fprintf(stderr, "%08x SVCR=%u: MOPS decode selected the wrong terminal\n",
								     word, static_cast<unsigned>(mode));
							require(false);
						}
					}
				}
	require(valid_words != 0U && reserved_words != 0U);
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
	ROW(a_sequence_is_one_helper_call_and_matches_the_legacy_backend);
	ROW(warmed_transfers_keep_every_register);
	ROW(a_page_aligned_warm_copy_resumes);
	ROW(a_copy_crossing_by_one_byte_declines);
	ROW(a_zero_count_resumes_without_probing);
	ROW(a_resumed_chunk_passes_the_displaced_read_by);
	ROW(a_fault_in_the_epilogue_restarts_at_the_epilogue);
	ROW(mops_rechecks_permissions_and_address_space);
	ROW(a_resumed_triple_uses_trained_direct_and_indirect_links);
	ROW(a_builder_relower_retires_the_prefix_and_the_mops_triple);
	ROW(a_stage_entered_alone_matches_the_gadget_reference);
	ROW(a_prologue_without_its_sequence_is_a_unit_of_its_own);
	ROW(the_main_stage_is_no_code_in_its_unit);
	ROW(a_unit_with_a_store_and_a_sequence_is_tracked_while_a_reservation_is_held);
	ROW(a_lone_epilogue_is_no_direct_store_of_its_unit);
	ROW(a_lone_epilogue_ends_the_reservation_of_the_granules_it_writes);
	ROW(linked_overlapping_nine_byte_copies_resume);
	ROW(a_resumed_chunk_takes_no_exclusive_lock);
	ROW(a_chunk_is_declined_unless_the_publication_is_direct);
	ROW(a_triple_ends_the_reservation_another_executor_holds);
	ROW(an_exclusive_load_drains_a_resumed_writer);
	ROW(a_fault_ends_a_resumed_chain_as_the_gadgets_do);
	ROW(a_sequence_in_the_middle_of_a_unit_resumes_after_it);
	ROW(the_length_of_a_unit_never_splits_a_sequence);
	ROW(a_loop_of_sequences_retires_exactly);
	ROW(tagged_addresses_match_the_gadget_reference);
	ROW(mops_lowering_agrees_with_the_shared_decoder);
	ROW(mops_decode_is_the_same_in_all_svcr_modes);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

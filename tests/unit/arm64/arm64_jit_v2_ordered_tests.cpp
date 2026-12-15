// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's ordered and atomic accesses: the same guest programs run
 * by an executor with the v2 backend and by one with the legacy backend, which
 * must leave the same registers, memory, event, retired count and fault
 * report, cold and again from the cache. Each row also states that v2 lowered
 * and ran the words, so that a program the legacy backend ran for both would
 * not pass.
 */
#include "arm64_jit_gadget_reference.hpp"
#include "arm64_ordered_encoding_test_support.hpp"

#include "cpu/arm64/jit/v2/v2_compiler.hpp"

#include <algorithm>
#include <array>
#include <cstring>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

void ordered_and_atomic_encodings_keep_their_native_ordering()
{
	using namespace arm64_ordered_encoding_test;
	auto host = uml::cpu::host_capabilities();
	for (const auto feature : {uml::cpu::ArmFeature::lse,
				   uml::cpu::ArmFeature::lrcpc,
				   uml::cpu::ArmFeature::lrcpc2})
		host.supported.set(static_cast<std::size_t>(feature));
	const uml::cpu::HostCapabilitiesScope scope{host};
	const auto check = [](std::uint32_t word, bool store, bool unscaled,
			      bool has_source = false) {
		const std::array guest{word, svc};
		require(v2::unit_length(guest) == guest.size());
		v2::UnitBuilder unit{code_base, guest.size()};
		v2::lower_unit(unit, guest);
		require(unit.ok() && unit.store_mask() == static_cast<unsigned>(store));
		constexpr std::uint32_t registers = (31U << 16U) | (31U << 5U) | 31U;
		const auto native = word & ~(unscaled ? 0x1ffU << 12U : 0U);
		/* No native operand may use x18, including the translated address. */
		require(std::ranges::count_if(unit.words(), [&](std::uint32_t emitted) {
			if ((emitted & ~registers) != (native & ~registers))
				return false;
			require(((emitted >> 5U) & 31U) != 18U, "ordered Rn names x18");
			require((emitted & 31U) != 18U, "ordered Rt names x18");
			if (has_source)
				require(((emitted >> 16U) & 31U) != 18U, "ordered Rs names x18");
			if (unscaled)
				require(((emitted >> 12U) & 0x1ffU) == 0U);
			return true;
		}) == 1);
	};
	for (const unsigned rn : {5U, 31U}) {
		for (unsigned size = 0; size < 4; ++size) {
			check(ordered(stlr_form, size, rn, 3), true, false);
			check(ordered(ldar_form, size, rn, 4), false, false);
			check(ordered(ldapr_form, size, rn, 4), false, false);
			check(ordered_unscaled(0, size, -8, rn, 3), true, true);
			check(ordered_unscaled(1, size, 8, rn, 4), false, true);
			if (size < 3)
				check(ordered_unscaled(2, size, -1, rn, 4), false, true);
			if (size < 2)
				check(ordered_unscaled(3, size, 1, rn, 4), false, true);
			for (const bool acquire : {false, true}) {
				for (const bool release : {false, true}) {
					for (unsigned op = 0; op < 9; ++op)
						check(atomic(size, acquire, release, op, rn, 6, 7),
							      true, false, true);
					check(compare_swap(size, acquire, release, rn, 6, 7),
						      true, false, true);
				}
			}
		}
	}
	check(atomic(3, true, true, 0, 31, 9, 9), true, false, true);
	check(atomic(3, true, true, 0, 31, 18, 18), true, false, true);
	check(atomic(2, true, false, 8, 5, 31, 31), true, false, true);
	check(compare_swap(3, true, true, 31, 9, 9), true, false, true);
	check(compare_swap(3, true, true, 31, 18, 18), true, false, true);
	check(compare_swap(2, true, false, 5, 31, 31), true, false, true);
}

/* The registers a program of ordered and atomic accesses addresses: x1 and x2
 * pinned, x24, x26 and x27 held in the frame, SP, all in the data pages. */
[[nodiscard]] arm64::CpuState ordered_state()
{
	auto cpu = initial_state();
	cpu.registers[1] = data_base + 0x100;
	cpu.registers[2] = data_base + 0x200;
	cpu.registers[24] = data_base + 0x300;
	cpu.registers[26] = data_base + 0x400;
	cpu.registers[27] = data_base + 0x500;
	cpu.sp = data_base + 0x800;
	return cpu;
}

/* Every ordered and atomic form of the integer registers with every kind of
 * register in the guest map (the pinned ones, SP, x18 and x23-x29 that live
 * in the frame, and the zero register). */
const std::vector<std::uint32_t> &every_form_list()
{
	static const std::vector<std::uint32_t> words{
		0x08df'fc25,  // ldarb w5, [x1]
		0x48df'fc26,  // ldarh w6, [x1]
		0x88df'fc27,  // ldar w7, [x1]
		0xc8df'fc28,  // ldar x8, [x1]
		0x089f'fc43,  // stlrb w3, [x2]
		0x489f'fc43,  // stlrh w3, [x2]
		0x889f'fc43,  // stlr w3, [x2]
		0xc89f'fc43,  // stlr x3, [x2]
		0x38bf'c029,  // ldaprb w9, [x1]
		0x78bf'c02a,  // ldaprh w10, [x1]
		0xb8bf'c02b,  // ldapr w11, [x1]
		0xf8bf'c02c,  // ldapr x12, [x1]
		0x1940'302d,  // ldapurb w13, [x1, #3]
		0x5940'202e,  // ldapurh w14, [x1, #2]
		0x9940'402f,  // ldapur w15, [x1, #4]
		0xd940'8030,  // ldapur x16, [x1, #8]
		0x1980'1031,  // ldapursb x17, [x1, #1]
		0x59c0'2020,  // ldapursh w0, [x1, #2]
		0x9980'4024,  // ldapursw x4, [x1, #4]
		0x1900'5043,  // stlurb w3, [x2, #5]
		0x5900'6043,  // stlurh w3, [x2, #6]
		0x9900'8043,  // stlur w3, [x2, #8]
		0xd901'0043,  // stlur x3, [x2, #16]
		0xf823'0025,  // ldadd x3, x5, [x1]
		0xb8e3'0026,  // ldaddal w3, w6, [x1]
		0x3823'0027,  // ldaddb w3, w7, [x1]
		0x78e3'0028,  // ldaddalh w3, w8, [x1]
		0xf823'1029,  // ldclr x3, x9, [x1]
		0xf8a3'202a,  // ldeora x3, x10, [x1]
		0xf863'302b,  // ldsetl x3, x11, [x1]
		0xf823'402c,  // ldsmax x3, x12, [x1]
		0xb823'502d,  // ldsmin w3, w13, [x1]
		0xf8e3'602e,  // ldumaxal x3, x14, [x1]
		0x3823'702f,  // lduminb w3, w15, [x1]
		0xf823'8030,  // swp x3, x16, [x1]
		0x38e3'8031,  // swpalb w3, w17, [x1]
		0xf823'003f,  // stadd x3, [x1]
		0xb863'003f,  // staddl w3, [x1]
		0xf8a3'003f,  // ldadda x3, xzr, [x1]
		0xf83f'0025,  // ldadd xzr, x5, [x1]
		0xc8a3'7c44,  // cas x3, x4, [x2]
		0x88e3'fc44,  // casal w3, w4, [x2]
		0x08e3'7c44,  // casab w3, w4, [x2]
		0x48e3'fc44,  // casalh w3, w4, [x2]
		0xc8ff'7c44,  // casa xzr, x4, [x2]
		0xf823'0319,  // ldadd x3, x25, [x24]
		0xf832'8313,  // swp x18, x19, [x24]
		0xc8b2'7f13,  // cas x18, x19, [x24]
		0xc8f8'7f59,  // casa x24, x25, [x26]
		0xf837'037c,  // ldadd x23, x28, [x27]
		0xc8df'ffe5,  // ldar x5, [sp]
		0xc89f'ffe3,  // stlr x3, [sp]
		0xd940'83e5,  // ldapur x5, [sp, #8]
		0x9900'43e3,  // stlur w3, [sp, #4]
		0xf823'03e6,  // ldadd x3, x6, [sp]
		0xc8a3'7fe4,  // cas x3, x4, [sp]
		0xc8df'fc32,  // ldar x18, [x1]
		0xc89f'fc57,  // stlr x23, [x2]
		0xf8bf'c038,  // ldapr x24, [x1]
		0xc8df'fc3f,  // ldar xzr, [x1]
		0xc89f'fc5f,  // stlr xzr, [x2]
	};
	return words;
}

/* Every form on aligned addresses: the words run natively in one unit and
 * leave what the legacy backend leaves. */
void every_ordered_and_atomic_form_matches_the_legacy_backend()
{
	auto words = every_form_list();
	words.push_back(svc);
	const auto cpu = ordered_state();
	const auto runs = compare_twice(words, cpu, false);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.executed == words.size());
	require_v2_ran_warm(runs, words.size());
	require(result.v2_counts.units == 1);
	/* The program stored and exchanged: the data changed. */
	Machine fresh{next_generation++, words};
	require(result.data != fresh.data());
	require(result.cpu.registers != cpu.registers);
}

/* An access of the table: the word, the value of x1 and x24 it runs with, the
 * displacement the word adds, and the access it makes. */
struct Misaligned final {
	std::uint32_t word;
	std::uint64_t base;
	Access access;
	std::int64_t displacement{};
};

/* The program of the table's row: the instructions that retire before it
 * (none; an add; a load and a store of x2's page, which leave the page cached
 * for both so that the access finds its entry), the access, an add when
 * `after` and the system call. */
[[nodiscard]] std::vector<std::uint32_t> program_of(const Misaligned &row,
						   std::size_t before,
						   bool after = false)
{
	std::vector<std::uint32_t> words;
	if (before == 1U)
		words.push_back(add_x0_one);
	if (before == 2U) {
		words.push_back(0xf940'0049);  // ldr x9, [x2]
		words.push_back(0xf900'0049);  // str x9, [x2]
	}
	words.push_back(row.word);
	if (after)
		words.push_back(add_x0_one);
	words.push_back(svc);
	return words;
}

[[nodiscard]] arm64::CpuState state_of(const Misaligned &row)
{
	auto cpu = ordered_state();
	cpu.registers[1] = row.base;
	cpu.registers[24] = row.base;
	return cpu;
}

/* The access of each row runs from the first place of the run and behind one
 * retired instruction, cold and from the cache, and faults at its own word as
 * an alignment fault that reports its address, with nothing of it done. */
void require_alignment_faults(const std::vector<Misaligned> &rows)
{
	for (const auto &row : rows) {
		for (const std::size_t before : {0U, 1U, 2U}) {
			const auto words = program_of(row, before);
			const std::size_t prefix = words.size() - 2U;
			const auto cpu = state_of(row);
			const auto runs = compare_twice(words, cpu);
			const auto &result = runs.v2_cold;
			if (result.event != Event::memory_fault)
				std::fprintf(stderr, "no fault: word %08x base %llx\n",
					     row.word,
					     static_cast<unsigned long long>(row.base));
			require(result.event == Event::memory_fault);
			require(result.executed == prefix);
			require(result.cpu.pc == code_base + 4 * prefix);
			require(result.fault_alignment);
			require(result.fault_address ==
				row.base + static_cast<std::uint64_t>(row.displacement));
			require(result.fault_access == row.access);
			require_v2_ran_warm(runs, prefix + 2);
			require(result.v2_counts.terminals == 1);
			require(runs.v2_warm.v2_counts.terminals == 1);
			/* The access did nothing before it faulted. */
			Machine fresh{next_generation++, words};
			require(result.data == fresh.data());
		}
	}
}

/* LDAR and STLR at an address the access does not fit in one 16-byte block of
 * is the alignment fault at its own word with the address reported and
 * nothing of it retired: in the first place of the run and behind one retired
 * instruction, cold and from the cache, with the base in a pinned register
 * and in the frame. */
void an_ordered_access_across_a_block_is_the_alignment_fault_at_its_word()
{
	require_alignment_faults({
		{0xc8df'fc20, data_base + 12, Access::read},   // ldar x0, [x1]
		{0x88df'fc20, data_base + 14, Access::read},   // ldar w0, [x1]
		{0x48df'fc20, data_base + 15, Access::read},   // ldarh w0, [x1]
		{0xc89f'fc20, data_base + 12, Access::write},  // stlr x0, [x1]
		{0x889f'fc20, data_base + 0x10e, Access::write},  // stlr w0, [x1]
		{0x489f'fc20, data_base + 0x10f, Access::write},  // stlrh w0, [x1]
		{0xc8df'ff00, data_base + 0x1c, Access::read},  // ldar x0, [x24]
		{0xc89f'ff00, data_base + 0x2c, Access::write},  // stlr x0, [x24]
	});
}

/* LDAPUR X0, [X1, #12] with X1 page aligned is the alignment fault at X1+12,
 * through the helper the legacy backend's slow path calls, with nothing
 * retired. The same for the other unscaled forms and the LDAPR forms. */
void a_misaligned_unscaled_or_acquire_access_faults_at_its_address()
{
	require_alignment_faults({
		{0xd940'c020, data_base, Access::read, 12},       // ldapur x0, [x1, #12]
		{0x9940'e020, data_base, Access::read, 14},       // ldapur w0, [x1, #14]
		{0x5940'f020, data_base, Access::read, 15},       // ldapurh w0, [x1, #15]
		{0x9980'e020, data_base, Access::read, 14},       // ldapursw x0, [x1, #14]
		{0x59c0'f020, data_base, Access::read, 15},       // ldapursh w0, [x1, #15]
		{0xd95f'c020, data_base + 16, Access::read, -4},  // ldapur x0, [x1, #-4]
		{0xd940'c300, data_base, Access::read, 12},       // ldapur x0, [x24, #12]
		{0xd900'c020, data_base, Access::write, 12},      // stlur x0, [x1, #12]
		{0x9900'e020, data_base, Access::write, 14},      // stlur w0, [x1, #14]
		{0x5900'f020, data_base, Access::write, 15},      // stlurh w0, [x1, #15]
		{0xf8bf'c020, data_base + 12, Access::read},      // ldapr x0, [x1]
		{0xb8bf'c020, data_base + 14, Access::read},      // ldapr w0, [x1]
		{0x78bf'c020, data_base + 15, Access::read},      // ldaprh w0, [x1]
	});
}

/* An access misaligned inside one 16-byte block is no fault on a host with
 * FEAT_LSE2: v2 leaves its unit before the word, the legacy helper does it
 * as one access, and the words after it run on. */
void a_misaligned_access_inside_a_block_is_done_by_the_helper()
{
	const std::vector<Misaligned> rows{
		{0xc8df'fc20, data_base + 4, Access::read},       // ldar x0, [x1]
		{0x88df'fc20, data_base + 2, Access::read},       // ldar w0, [x1]
		{0x48df'fc20, data_base + 1, Access::read},       // ldarh w0, [x1]
		{0xc89f'fc20, data_base + 4, Access::write},      // stlr x0, [x1]
		{0x889f'fc20, data_base + 2, Access::write},      // stlr w0, [x1]
		{0x489f'fc20, data_base + 1, Access::write},      // stlrh w0, [x1]
		{0xf8bf'c020, data_base + 4, Access::read},       // ldapr x0, [x1]
		{0xd940'4020, data_base, Access::read, 4},        // ldapur x0, [x1, #4]
		{0x9940'2020, data_base, Access::read, 2},        // ldapur w0, [x1, #2]
		{0xd900'4020, data_base, Access::write, 4},       // stlur x0, [x1, #4]
		{0xf823'0025, data_base + 4, Access::write},      // ldadd x3, x5, [x1]
		{0xb8e3'0025, data_base + 2, Access::write},      // ldaddal w3, w5, [x1]
		{0xf823'8025, data_base + 1, Access::write},      // swp x3, x5, [x1]
		{0xc8a3'7c24, data_base + 4, Access::write},      // cas x3, x4, [x1]
		{0xb823'6025, data_base + 6, Access::write},      // ldumax w3, w5, [x1]
		{0xf823'003f, data_base + 4, Access::write},      // stadd x3, [x1]
		{0x48e3'fc24, data_base + 1, Access::write},      // casalh w3, w4, [x1]
	};
	const bool lse2 = uml::cpu::host_capabilities().has(uml::cpu::ArmFeature::lse2);
	for (const auto &row : rows) {
		for (const std::size_t before : {1U, 2U}) {
			const auto words = program_of(row, before, true);
			const std::size_t retired_before = words.size() - 3U;
			const auto cpu = state_of(row);
			const auto runs = compare_cold_and_warm_with_gadgets(words, cpu);
			const auto &result = runs.v2_cold;
			if (!lse2)
				continue;
			require(result.event == Event::system_call);
			require(result.executed == words.size());
			/* The unit of the words up to the SVC, which leaves at the
			 * access through the helper, and the unit of the word after
			 * it and the SVC. */
			require_v2_ran_warm(runs, retired_before + 5U);
			require(result.v2_counts.units == 2);
			require(result.v2_counts.terminals == 1);
			require(runs.v2_warm.v2_counts.terminals == 1);
		}
	}
}

/* A misaligned SP is the alignment fault for the ordered and unscaled forms
 * too, before any access. */
void a_misaligned_sp_is_the_alignment_fault_for_the_ordered_forms()
{
	for (const std::uint32_t word :
	     {0xc8df'ffe0U /* ldar x0, [sp] */, 0xc89f'ffe0U /* stlr x0, [sp] */,
	      0xd940'c3e0U /* ldapur x0, [sp, #12] */,
	      0xf823'03e5U /* ldadd x3, x5, [sp] */}) {
		for (const bool tbi : {false, true}) {
			auto cpu = ordered_state();
			cpu.sp = (tbi ? tag : 0) | (data_base + 0x808);
			cpu.tbi_enabled = tbi;
			const auto runs = compare_twice({word, svc}, cpu);
			const auto &result = runs.v2_cold;
			require(result.event == Event::memory_fault);
			require(result.executed == 0);
			require(result.fault_alignment);
			require(result.fault_address == cpu.sp,
				"SP alignment must report the full SP before address generation");
			require_v2_ran_warm(runs, 2);
			require(result.cpu.sp == cpu.sp);
		}
	}
}

/* An atomic that does not fit one 16-byte block faults at its own word: v2
 * stops before it and the legacy helper runs it once the unit's publication
 * has ended, after the instructions that retired before it. */
void a_misaligned_atomic_runs_the_legacy_helper_after_the_unit()
{
	const std::vector<Misaligned> rows{
		{0xf823'0025, data_base + 12, Access::write},     // ldadd x3, x5, [x1]
		{0xb8e3'0025, data_base + 14, Access::write},     // ldaddal w3, w5, [x1]
		{0xf823'8025, data_base + 9, Access::write},      // swp x3, x5, [x1]
		{0xc8a3'7c24, data_base + 12, Access::write},     // cas x3, x4, [x1]
		{0xb823'6025, data_base + 14, Access::write},     // ldumax w3, w5, [x1]
		{0xf823'003f, data_base + 12, Access::write},     // stadd x3, [x1]
		{0x48e3'fc24, data_base + 15, Access::write},     // casalh w3, w4, [x1]
	};
	for (const auto &row : rows) {
		for (const std::size_t before : {1U, 2U}) {
			const auto words = program_of(row, before, true);
			const std::size_t retired_before = words.size() - 3U;
			const auto cpu = state_of(row);
			const auto runs = compare_twice(words, cpu);
			const auto &result = runs.v2_cold;
			require(result.event == Event::memory_fault);
			require(result.executed == retired_before);
			require(result.cpu.pc == code_base + 4 * retired_before);
			require(result.fault_alignment);
			require(result.fault_address == row.base);
			require_v2_ran_warm(runs, retired_before + 3U);
			require(result.v2_counts.terminals == 1);
			require(result.cpu.registers[0] ==
				cpu.registers[0] + (before == 1U ? 1U : 0U));
			Machine fresh{next_generation++, words};
			require(result.data == fresh.data());
		}
	}
}

/* An ordered or atomic access to a page that is not mapped faults at its own
 * word with the words before it retired and the memory unwritten. */
void an_ordered_or_atomic_access_to_an_unmapped_page_faults_at_its_word()
{
	const std::array rows{
		Misaligned{0xc8df'fc20, unmapped, Access::read},   // ldar x0, [x1]
		Misaligned{0xc89f'fc20, unmapped, Access::write},  // stlr x0, [x1]
		Misaligned{0xf8bf'c020, unmapped, Access::read},   // ldapr x0, [x1]
		Misaligned{0xd940'c020, unmapped - 12, Access::read},  // ldapur x0, [x1, #12]
		Misaligned{0xd900'c020, unmapped - 12, Access::write},  // stlur x0, [x1, #12]
		Misaligned{0xf823'0025, unmapped, Access::write},  // ldadd x3, x5, [x1]
		Misaligned{0xf823'8025, unmapped, Access::write},  // swp x3, x5, [x1]
		Misaligned{0xc8a3'7c24, unmapped, Access::write},  // cas x3, x4, [x1]
		Misaligned{0xf823'003f, unmapped, Access::write},  // stadd x3, [x1]
	};
	for (const auto &row : rows) {
		const std::vector<std::uint32_t> words{
			add_x0_one,
			row.word,
			svc,
		};
		auto cpu = ordered_state();
		cpu.registers[1] = row.base;
		const auto runs = compare_twice(words, cpu);
		const auto &result = runs.v2_cold;
		require(result.event == Event::memory_fault);
		require(result.executed == 1);
		require(result.cpu.pc == code_base + 4);
		require(!result.fault_alignment);
		require_v2_ran_warm(runs, 3);
		require(result.v2_counts.terminals == 1);
		Machine fresh{next_generation++, words};
		require(result.data == fresh.data());
	}
}

/* The ordered and atomic stores of a unit are tracked while a reservation is
 * held, and give the same memory as the unit run directly. */
void a_unit_with_ordered_and_atomic_stores_is_tracked_while_a_reservation_is_held()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		0xc89f'fc43,  // stlr x3, [x2]
		0xf823'0025,  // ldadd x3, x5, [x1]
		0xd901'0043,  // stlur x3, [x2, #16]
		0xc8a3'7c44,  // cas x3, x4, [x2]
		0xf823'8325,  // swp x3, x5, [x25]
		0xc8df'fc26,  // ldar x6, [x1]
		svc,
	};
	auto cpu = ordered_state();
	cpu.registers[25] = data_base + 0x600;
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto tracked = compare_case(words, cpu);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::system_call);
	require(tracked.v2.executed == words.size());
	require(tracked.v2.v2_counts.units == 2);
	require(tracked.v2.v2_counts.tracked_units == 1);
	require(tracked.v2.v2_counts.dispatches == 1);
	const auto direct = compare_case(words, cpu);
	require(direct.v2.v2_counts.tracked_units == 0);
	require(direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
	Machine fresh{next_generation++, words};
	require(direct.v2.data != fresh.data());
}

/* Each ordered or atomic write to the reserved address must invalidate
 * the load-exclusive's reservation. A subsequent read-only access to a
 * fresh reservation must leave it intact. */
void an_ordered_or_atomic_store_invalidates_the_reservation()
{
	struct Store final {
		std::uint32_t word;
		std::uint64_t operand;
		std::uint64_t replacement;
		std::uint64_t expected;
	};
	constexpr std::uint64_t initial = 11;
	const std::array stores{
		Store{0xc89f'fc23, 13, 0, 13},    // stlr x3, [x1]
		Store{0xf823'0025, 13, 0, 24},    // ldadd x3, x5, [x1]
		Store{0xf823'8025, 13, 0, 13},    // swp x3, x5, [x1]
		Store{0xc8a3'7c29, initial, 93, 93}, // cas x3, x9, [x1]
		/* A same-bits write requires a version change even when the value
		 * check in the store-exclusive could still succeed. */
		Store{0xc89f'fc23, initial, 0, initial},
		Store{0xf823'0025, 0, 0, initial},
		Store{0xf823'8025, initial, 0, initial},
		Store{0xc8a3'7c29, initial, initial, initial},
	};
	for (const auto &store : stores) {
		const std::vector<std::uint32_t> words{
			0xc85f'7c20,  // ldxr x0, [x1]
			0x1400'0001,  // b .+4
			store.word,
			0xc807'7c28,  // stxr w7, x8, [x1]
			0xc85f'7c20,  // ldxr x0, [x1]
			0x1400'0001,  // b .+4
			0xc8df'fc26,  // ldar x6, [x1]
			0xc805'7c24,  // stxr w5, x4, [x1]
			svc,
		};
		Machine machine{next_generation++, words};
		auto executor = make_executor();
		auto cpu = ordered_state();
		machine.put_data64(0x100, initial);
		cpu.registers[3] = store.operand;
		cpu.registers[4] = 93;
		cpu.registers[8] = 77;
		cpu.registers[9] = store.replacement;
		const auto result = run(executor, machine, cpu);
		if (cpu.registers[7] != 1 || cpu.registers[0] != store.expected ||
		    cpu.registers[6] != store.expected)
			std::fprintf(stderr, "store %08x: first STXR status %llu, "
				"LDXR value %llu, LDAR value %llu, expected %llu\n", store.word,
				static_cast<unsigned long long>(cpu.registers[7]),
				static_cast<unsigned long long>(cpu.registers[0]),
				static_cast<unsigned long long>(cpu.registers[6]),
				static_cast<unsigned long long>(store.expected));
		require(cpu.registers[7] == 1);
		require(cpu.registers[0] == store.expected && cpu.registers[6] == store.expected);
		/* The second STXR has only seen an intervening load. */
		require(cpu.registers[5] == 0);
		std::uint64_t stored{};
		std::memcpy(&stored, result.data.data() + (cpu.registers[1] - data_base),
			    sizeof(stored));
		require(stored == cpu.registers[4]);
		require(result.event == Event::system_call);
		require(result.executed == words.size());
		/* The words behind each branch: the store's unit ran as v2's, with
		 * the reservation held. */
		require(result.v2_counts.guest_instructions >= 3);
		require(result.v2_counts.tracked_units >= 1);
	}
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
	ROW(ordered_and_atomic_encodings_keep_their_native_ordering);
	ROW(every_ordered_and_atomic_form_matches_the_legacy_backend);
	ROW(an_ordered_access_across_a_block_is_the_alignment_fault_at_its_word);
	ROW(a_misaligned_unscaled_or_acquire_access_faults_at_its_address);
	ROW(a_misaligned_access_inside_a_block_is_done_by_the_helper);
	ROW(a_misaligned_sp_is_the_alignment_fault_for_the_ordered_forms);
	ROW(a_misaligned_atomic_runs_the_legacy_helper_after_the_unit);
	ROW(an_ordered_or_atomic_access_to_an_unmapped_page_faults_at_its_word);
	ROW(a_unit_with_ordered_and_atomic_stores_is_tracked_while_a_reservation_is_held);
	ROW(an_ordered_or_atomic_store_invalidates_the_reservation);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

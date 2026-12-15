// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's system words: barriers, ISB, the thread register, FPCR,
 * FPSR, the constant registers, DC ZVA, SVC, BRK and IC IVAU. The same guest
 * programs run by v2 and by the gadget engine must leave
 * the same registers, memory, event, retired count and fault report, cold and
 * again from the cache; each row also states that v2 lowered and ran the
 * words.
 */
#include "arm64_jit_gadget_reference.hpp"
#include "static_mmu_test_support.hpp"

#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_system.hpp"

#include "cpu/arm64/code_synchronization.hpp"
#include "cpu/arm64/id_registers.hpp"

#include <algorithm>
#include <array>
#include <cstring>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

void barrier_words_preserve_options_and_select_the_host_sb_form()
{
	constexpr std::uint32_t sb = 0xd503'30ffU;
	constexpr std::array portable_sb{0xd503'3f9fU, 0xd503'3fdfU};
	for (const bool native_sb : {false, true}) {
		auto host = uml::cpu::host_capabilities();
		host.supported.set(static_cast<std::size_t>(uml::cpu::ArmFeature::sb),
				   native_sb);
		const uml::cpu::HostCapabilitiesScope scope{host};
		for (const auto opcode : {0xd503'309fU, 0xd503'30bfU, 0xd503'30dfU}) {
			for (unsigned option = 0; option < 16; ++option) {
				const std::array guest{opcode | (option << 8U), add_x0_one};
				require(v2::unit_length(guest) == guest.size());
				v2::UnitBuilder unit{code_base, guest.size()};
				v2::lower_unit(unit, guest);
				require(unit.ok());
				require(std::ranges::count(unit.words(), guest.front()) == 1);
			}
		}
		const std::array guest{sb, add_x0_one};
		v2::UnitBuilder unit{code_base, guest.size()};
		v2::lower_unit(unit, guest);
		require(unit.ok());
		const auto emitted = unit.words();
		require(std::ranges::count(emitted, sb) == static_cast<int>(native_sb));
		const auto substitute = std::ranges::search(emitted, portable_sb);
		require(substitute.empty() == native_sb);
	}
}

void restricted_completion_barriers_exit_without_retiring()
{
	for (unsigned scope = 0; scope < 4; ++scope) {
		const auto word = 0xd503'323fU | (scope << 10U);
		Machine machine{next_generation++, {word, add_x0_one, svc}};
		auto executor = make_executor();
		const auto initial = initial_state();
		auto cpu = initial;
		const auto result = run(executor, machine, cpu);
		require(result.event == Event::illegal_instruction);
		require(result.executed == 0 && result.cpu.pc == initial.pc);
		require(result.cpu.registers == initial.registers &&
			result.cpu.nzcv == initial.nzcv);
		require_v2_ran(result, 1);
		require(result.v2_counts.dispatches == 1);
	}
}

/* The words of every system form v2 lowers, through every kind of guest
 * register (pinned, SP-free, the frame's, the zero register), with floating
 * point words between the FPCR and FPSR writes that observe them. */
const std::vector<std::uint32_t> &every_system_word()
{
	static const std::vector<std::uint32_t> words{
		0xd53b'd045,  // mrs x5, tpidr_el0
		0xd51b'd043,  // msr tpidr_el0, x3
		0xd53b'd046,  // mrs x6, tpidr_el0
		0xd53b'd052,  // mrs x18, tpidr_el0
		0xd51b'd057,  // msr tpidr_el0, x23
		0xd53b'd047,  // mrs x7, tpidr_el0
		0xd53b'd05f,  // mrs xzr, tpidr_el0
		0xd51b'd05f,  // msr tpidr_el0, xzr
		0xd53b'd048,  // mrs x8, tpidr_el0
		0xd53b'd068,  // mrs x8, tpidrro_el0
		0xd53b'00e9,  // mrs x9, dczid_el0
		0xd53b'002a,  // mrs x10, ctr_el0
		0xd538'000b,  // mrs x11, midr_el1
		0xd538'040c,  // mrs x12, id_aa64pfr0_el1
		0xd538'060d,  // mrs x13, id_aa64isar0_el1
		0xd53b'0038,  // mrs x24, ctr_el0
		0xd53b'003f,  // mrs xzr, ctr_el0
		0xd503'3bbf,  // dmb ish
		0xd503'3f9f,  // dsb sy
		0xd503'3fdf,  // isb
		0xd503'30ff,  // sb
		0xd503'3dbf,  // dmb ld
		0xd53b'440e,  // mrs x14, fpcr
		0xd2a0'080f,  // movz x15, #0x40, lsl #16   (round towards plus infinity)
		0xd51b'440f,  // msr fpcr, x15
		0xd53b'4410,  // mrs x16, fpcr
		0x1e62'2840,  // fadd d0, d2, d2
		0x1e61'1843,  // fdiv d3, d2, d1
		0xd53b'4431,  // mrs x17, fpsr
		0xd280'13f3,  // movz x19, #0x9f
		0xd51b'4433,  // msr fpsr, x19
		0xd53b'4433,  // mrs x19, fpsr
		0x1e61'28a0,  // fadd d0, d5, d1            (a signalling NaN: IOC)
		0xd53b'4417,  // mrs x23, fpcr
		0xd53b'4438,  // mrs x24, fpsr
		0xd51b'4438,  // msr fpsr, x24
		0xd53b'443f,  // mrs xzr, fpsr
		0xd51b'4417,  // msr fpcr, x23
		0xd50b'7421,  // dc zva, x1
		0xd50b'7422,  // dc zva, x2
		0xd50b'7439,  // dc zva, x25
	};
	return words;
}

[[nodiscard]] arm64::CpuState system_state(std::uint32_t fpcr = 0)
{
	auto cpu = fp_state(fpcr);
	cpu.registers[1] = data_base + 0x147;
	cpu.registers[2] = data_base + 0x213;
	cpu.registers[25] = data_base + 0x3a5;
	cpu.registers[23] = 0x0040'0000;
	cpu.tls = 0x5151'5151'0000'0001ULL;
	return cpu;
}

/* Every form once, in a unit of words that only MSR FPCR ends, which runs
 * from the cache the second time. */
void every_system_form_matches_the_legacy_backend()
{
	auto words = every_system_word();
	words.push_back(svc);
	const auto cpu = system_state();
	const auto runs = compare_twice(words, cpu, false);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.executed == words.size());
	/* The writes of FPCR end their units without overlap. */
	require_v2_ran_warm(runs, words.size());
	require(result.v2_counts.units == 3);
	/* The program did what its words say. */
	require(result.cpu.tls == 0);
	require(result.cpu.registers[8] == 0 && result.cpu.registers[9] == 4 &&
		result.cpu.registers[10] == 0x8444'8004U &&
		result.cpu.registers[11] == 0x000f'0000U);
	require(result.cpu.registers[16] == 0x0040'0000U);
	for (const auto [block, expected] : {std::pair{0x140U, true}, {0x200U, true},
					     {0x380U, true}, {0x100U, false}}) {
		bool zero = true;
		for (unsigned offset = 0; offset < 64; ++offset)
			zero = zero && result.data[block + offset] == std::byte{0};
		require(zero == expected);
	}
	/* The blocks are the 64 bytes the addresses name, and only them. */
	Machine fresh{next_generation++, words};
	std::size_t changed = 0;
	for (std::size_t offset = 0; offset < result.data.size(); ++offset)
		changed += result.data[offset] != fresh.data()[offset];
	require(changed != 0 && changed <= 3 * 64);
}

/* The thread register is the guest's across the units of a run and its
 * registers, a write through the frame's registers included. */
void the_thread_register_follows_the_guest_registers()
{
	const std::vector<std::uint32_t> words{
		0xd51b'd057,  // msr tpidr_el0, x23
		0xd53b'd04a,  // mrs x10, tpidr_el0
		0xd51b'd058,  // msr tpidr_el0, x24
		0xd53b'd052,  // mrs x18, tpidr_el0
		0xd53b'd05d,  // mrs x29, tpidr_el0
		svc,
	};
	auto cpu = system_state();
	cpu.registers[23] = 0x2323'2323'2323'2323ULL;
	cpu.registers[24] = 0x2424'2424'2424'2424ULL;
	const auto runs = compare_twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require_v2_ran_warm(runs, words.size());
	require(result.cpu.registers[10] == 0x2323'2323'2323'2323ULL);
	require(result.cpu.registers[18] == 0x2424'2424'2424'2424ULL);
	require(result.cpu.registers[29] == 0x2424'2424'2424'2424ULL);
	require(result.cpu.tls == 0x2424'2424'2424'2424ULL);
}

/* The guest's FPSR is the live one in a unit that holds no other floating
 * point word: MRS FPSR reads the status the run began with, and MSR FPSR
 * writes the one the next read and the run's end see. */
void fpsr_is_the_guests_in_a_unit_of_system_words_alone()
{
	const std::vector<std::uint32_t> words{
		0xd53b'4420,  // mrs x0, fpsr
		0x1400'0001,  // b .+4
		0xd280'03e1,  // movz x1, #0x1f
		0xd51b'4421,  // msr fpsr, x1
		0x1400'0001,  // b .+4
		0xd53b'4422,  // mrs x2, fpsr
		svc,
	};
	const auto cpu = fp_state(0, 0x0000'0090);
	const auto runs = compare_twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require_v2_ran_warm(runs, words.size());
	require(result.v2_counts.units == 3);
	require(result.cpu.registers[0] == 0x90 && result.cpu.registers[2] == 0x1f);
	require(result.cpu.fpsr == 0x1f);
}

/* A write of FPCR or FPSR keeps the fields the guest may write, and the
 * guest reads them back so. */
void a_write_of_fpcr_or_fpsr_keeps_the_writable_fields()
{
	const std::vector<std::uint32_t> words{
		0x9293'e000,  // movn x0, #0x9f00     (every bit but the trap enables)
		0xd51b'4400,  // msr fpcr, x0
		0xd53b'4401,  // mrs x1, fpcr
		0xd51b'4420,  // msr fpsr, x0
		0xd53b'4423,  // mrs x3, fpsr
		svc,
	};
	const auto cpu = fp_state(0);
	const auto runs = compare_twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require_v2_ran_warm(runs, words.size());
	require(result.cpu.registers[1] != ~std::uint64_t{0} &&
		result.cpu.registers[1] == result.cpu.fpcr && result.cpu.fpcr != 0);
	require(result.cpu.registers[3] == result.cpu.fpsr &&
		(result.cpu.fpsr & 0x0800'009fU) == result.cpu.fpsr &&
		result.cpu.fpsr != 0);
}

/* An MSR FPCR that enables an exception trap makes the next floating-point
 * word trap. The unit ends after the write and the dispatcher executes the
 * next instruction in the isolated FP path when the enable is set. */
void an_msr_fpcr_that_enables_a_trap_makes_the_next_fp_word_trap()
{
	struct Case final {
		std::uint32_t fpcr;
		bool enables;
		bool traps;
	};
	for (const auto &row : {Case{0x0000'0100U /* IOE */, true, true},
				Case{0x0000'0200U /* DZE */, true, false},
				Case{0x0000'1000U /* IXE */, true, false},
				Case{0x0100'0000U /* FZ */, false, false},
				Case{0x0000'0000U, false, false}}) {
		/* x0 = the value (the low half, then the high half over it), the
		 * write, a word that raises an invalid operation, the call. */
		const std::vector<std::uint32_t> words{
			0xd280'0000U | ((row.fpcr & 0xffffU) << 5U),  // movz x0, #low
			0xf2a0'0000U | ((row.fpcr >> 16U) << 5U),     // movk x0, #high, lsl #16
			0xd51b'4400U,  // msr fpcr, x0
			0x1e61'28a0U,  // fadd d0, d5, d1   (a signalling NaN operand)
			svc,
		};
		auto cpu = fp_state(0);
		const auto runs = compare_twice(words, cpu);
		const auto &result = runs.v2_cold;
		/* v2 ran the two moves and the write as one unit, and the word
		 * behind it only where the dispatcher let it: with no enable. */
		require(result.v2_counts.units >= 1);
		require_v2_ran_warm(runs, row.enables ? 3 : 5);
		require(result.v2_counts.units == (row.enables ? 1U : 2U));
		if (row.traps) {
			require(result.event != Event::system_call);
		} else {
			require(result.event == Event::system_call);
			require((result.cpu.fpsr & 1U) != 0);
		}
		require(result.cpu.fpcr == row.fpcr);
	}
}

/* A context restored lazily keeps its floating-point image aside until a unit
 * that touches the floating-point state runs (CpuState::defer_fp_load). A
 * unit whose only floating-point word is a system word still reads or
 * writes the saved image's register, so each of the four forms alone must
 * see the saved FPCR or FPSR, not the stale one the registers hold. The saved
 * and the materialised values differ so that a stale read shows. */
void a_system_word_alone_sees_the_deferred_floating_point_image()
{
	static const auto image = [] {
		std::array<arm64::VectorRegister, 32> vectors{};
		for (std::size_t reg = 0; reg < vectors.size(); ++reg)
			for (std::size_t byte = 0; byte < vectors[reg].bytes.size(); ++byte)
				vectors[reg].bytes[byte] = static_cast<std::byte>(
					(reg * 29U + byte * 13U + 5U) & 0xffU);
		return vectors;
	}();
	constexpr std::uint32_t saved_fpcr = 0x0040'0000U;
	constexpr std::uint32_t saved_fpsr = 0x0000'0090U;
	struct Form final {
		std::uint32_t word;
		/* The register the word leaves in x0 and what it holds. */
		bool reads;
		std::uint64_t read;
	};
	for (const auto &form : {Form{0xd53b'4400U /* mrs x0, fpcr */, true, saved_fpcr},
				 Form{0xd53b'4420U /* mrs x0, fpsr */, true, saved_fpsr},
				 Form{0xd51b'4401U /* msr fpcr, x1 */, false, 0},
				 Form{0xd51b'4421U /* msr fpsr, x1 */, false, 0}}) {
		const std::vector<std::uint32_t> words{form.word, svc};
		auto cpu = fp_state(0, 0);
		cpu.registers[1] = 0x0000'0010U;
		/* The registers hold FPCR 0 and FPSR 0 and the image of fill_vectors(),
		 * not the saved context's. */
		cpu.defer_fp_load(image.data(), saved_fpcr, saved_fpsr, ~0U);
		cpu.fpcr = 0;
		cpu.fpsr = 0;
		const auto runs = compare_twice(words, cpu, false);
		const auto &result = runs.v2_cold;
		require(result.event == Event::system_call);
		require_v2_ran_warm(runs, 2);
		require(runs.v2_warm.v2_counts.units == 0);
		for (const auto *run : {&runs.v2_cold, &runs.v2_warm}) {
			if (form.reads)
				require(run->cpu.registers[0] == form.read);
			/* The image the run saw was the saved one. */
			require(std::memcmp(run->cpu.vectors.data(), image.data(),
					    sizeof(image)) == 0);
		}
	}
}

/* The same, with the word in a unit of other words and its result consumed
 * there: the unit's flag for the guest's vectors comes from the word alone, so
 * the dispatcher makes the saved image current whatever else the unit holds.
 * No other word of the unit touches the floating-point state, so a read that
 * did not ask for it would see the stale registers. */
void a_system_word_among_integer_words_sees_the_deferred_image()
{
	static const auto image = [] {
		std::array<arm64::VectorRegister, 32> vectors{};
		for (std::size_t reg = 0; reg < vectors.size(); ++reg)
			for (std::size_t byte = 0; byte < vectors[reg].bytes.size(); ++byte)
				vectors[reg].bytes[byte] = static_cast<std::byte>(
					(reg * 31U + byte * 11U + 7U) & 0xffU);
		return vectors;
	}();
	constexpr std::uint32_t saved_fpcr = 0x0040'0000U;
	constexpr std::uint32_t saved_fpsr = 0x0000'0090U;
	constexpr std::uint32_t add_x3_x0_one = 0x9100'0403U;
	for (const auto &form : {std::pair{0xd53b'4400U /* mrs x0, fpcr */, saved_fpcr},
				 std::pair{0xd53b'4420U /* mrs x0, fpsr */, saved_fpsr}}) {
		/* The read between integer words, its result used by the next. */
		const std::vector<std::uint32_t> words{add_x0_one, form.first,
						       add_x3_x0_one, add_x0_one, svc};
		auto cpu = fp_state(0, 0);
		cpu.defer_fp_load(image.data(), saved_fpcr, saved_fpsr, ~0U);
		cpu.fpcr = 0;
		cpu.fpsr = 0;
		const auto runs = compare_twice(words, cpu, false);
		require(runs.v2_cold.event == Event::system_call);
		require_v2_ran_warm(runs, 5);
		/* One unit: the read and the words around it ran together. */
		require(runs.v2_cold.v2_counts.units == 1);
		for (const auto *run : {&runs.v2_cold, &runs.v2_warm}) {
			/* x0 is the read's value and the add after it, x3 the read's
			 * value and one. */
			require(run->cpu.registers[3] == std::uint64_t{form.second} + 1U);
			require(run->cpu.registers[0] == std::uint64_t{form.second} + 1U);
			require(std::memcmp(run->cpu.vectors.data(), image.data(),
					    sizeof(image)) == 0);
		}
	}
}

/* DC ZVA zeroes the 64-byte block its address names, the address being the
 * guest's with its tag ignored where TBI is on, and a block that is not
 * mapped, not writable, or named by the zero register is the memory fault of
 * the instruction, at the block's address, with nothing written. */
void dc_zva_zeroes_its_block_or_faults_at_its_word()
{
	struct Row final {
		std::uint64_t address;
		bool tbi;
		bool writable;
		bool faults;
		std::uint64_t reported;
	};
	const std::array rows{
		Row{data_base + 0x147, false, true, false, 0},
		Row{data_base + page - 0x10, false, true, false, 0},
		Row{tag | (data_base + 0x2a0), true, true, false, 0},
		Row{unmapped + 0x23, false, true, true, unmapped},
		Row{unmapped, false, true, true, unmapped},
		Row{tag | (unmapped + 0x23), true, true, true, unmapped},
		Row{tag | (data_base + 0x2a0), false, true, true,
		    (tag | (data_base + 0x2a0)) & ~std::uint64_t{63}},
		Row{data_base + 0x147, false, false, true, data_base + 0x140},
	};
	for (const auto &row : rows) {
		for (const std::size_t before : {0U, 2U}) {
			/* The store of the page would fault on a page that is read-only. */
			if (!row.writable && before != 0U)
				continue;
			std::vector<std::uint32_t> words;
			/* A load and a store of the page make its entry the cache's. */
			if (before != 0U) {
				words.push_back(0xf940'0049);  // ldr x9, [x2]
				words.push_back(0xf900'0049);  // str x9, [x2]
			}
			words.push_back(0xd50b'7421);  // dc zva, x1
			words.push_back(0xd503'3fdf);  // isb
			words.push_back(svc);
			auto cpu = system_state();
			cpu.registers[1] = row.address;
			cpu.registers[2] = data_base + 0x40;
			cpu.tbi_enabled = row.tbi;
			const auto pair = compare_case(words, cpu, [](Machine &) {}, data_pages, 0,
					       64, row.writable);
			const auto &result = pair.v2;
			Machine fresh{next_generation++, words};
			if (row.faults) {
				require(result.event == Event::memory_fault);
				require(result.executed == before);
				require(result.cpu.pc == code_base + 4 * before);
				require(result.fault_access == Access::write);
				require(!result.fault_alignment);
				require(result.fault_address == row.reported);
				require(result.v2_counts.terminals == 1);
				require(result.data == fresh.data());
			} else {
				require(result.event == Event::system_call);
				require(result.executed == words.size());
				const auto block = (row.address & 0x00ff'ffff'ffff'ffffULL) &
						   ~std::uint64_t{63};
				const auto offset = static_cast<std::size_t>(block - data_base);
				for (std::size_t index = 0; index < result.data.size(); ++index) {
					const bool inside = index >= offset && index < offset + 64U;
					require((result.data[index] == std::byte{0}) == inside ||
						(!inside && result.data[index] == fresh.data()[index]));
				}
				require(result.v2_counts.terminals == 0);
			}
			require_v2_ran(result, words.size());
		}
	}
}

/* The zero register names address zero. */
void dc_zva_of_the_zero_register_faults_at_zero()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		0xd50b'743f,  // dc zva, xzr
		svc,
	};
	const auto runs = compare_twice(words, system_state());
	const auto &result = runs.v2_cold;
	require(result.event == Event::memory_fault);
	require(result.executed == 1 && result.fault_address == 0);
	require(result.fault_access == Access::write);
	require_v2_ran_warm(runs, 3);
	require(result.v2_counts.terminals == 1);
}

/* A unit with DC ZVA is tracked while a reservation is held, as a unit with
 * any store is, and gives the same memory. */
void a_unit_with_dc_zva_is_tracked_while_a_reservation_is_held()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		0xd50b'7421,  // dc zva, x1
		svc,
	};
	const auto cpu = system_state();
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto tracked = compare_case(words, cpu);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::system_call);
	require(tracked.v2.v2_counts.units == 2 && tracked.v2.v2_counts.tracked_units == 1 &&tracked.v2.v2_counts.dispatches == 1);
	const auto direct = compare_case(words, cpu);
	require(direct.v2.v2_counts.tracked_units == 0 && direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
	Machine fresh{next_generation++, words};
	require(direct.v2.data != fresh.data());
}

/* SVC and BRK end their unit with the words before them in it: the SVC
 * retires and resumes after itself, the BRK retires and resumes at itself, and
 * the word after either is not compiled. */
void svc_and_brk_end_a_unit_and_leave_as_the_legacy_backend_does()
{
	struct Form final {
		std::uint32_t word;
		Event event;
		/* The PC the run stops at, in words from the program's start. */
		unsigned stops_at;
	};
	const auto initial = initial_state();
	for (const auto &form :
	     {Form{0xd400'0001U /* svc #0 */, Event::system_call, 3},
	      Form{0xd41f'ffe1U /* svc #0xffff */, Event::system_call, 3},
	      Form{0xd420'0000U /* brk #0 */, Event::breakpoint, 2},
	      Form{0xd43f'ffe0U /* brk #0xffff */, Event::breakpoint, 2}}) {
		const std::vector<std::uint32_t> words{add_x0_one, add_x0_one,
						       form.word, add_x0_one};
		/* The compiler cuts the unit at the word. */
		require(v2::lowers(form.word) && v2::ends_unit(form.word));
		require(v2::unit_length(words) == 3);
		const auto result = compare_case(words, initial);
		require(result.v2.event == form.event);
		require(result.v2.cpu.pc == code_base + 4U * form.stops_at);
		require(result.v2.cpu.registers[0] == initial.registers[0] + 2U);
		require(result.v2.executed == 3);
		/* One unit of the three words, whose end is the word. */
		require_v2_ran(result.v2, 3);
		require(result.v2.v2_counts.units == 1 &&
			result.v2.v2_counts.dispatches == 1);
		/* The run from the cache is the same. */
		const auto runs = compare_twice(words, initial);
		require_v2_ran_warm(runs, 3);
		require(runs.v2_warm.event == form.event);
	}
}

/* The word alone is a unit of one. */
void an_svc_or_brk_alone_is_a_unit_of_one()
{
	for (const auto &[word, event] :
	     {std::pair{0xd400'0001U, Event::system_call},
	      std::pair{0xd420'0000U, Event::breakpoint}}) {
		const auto result = compare_case({word}, initial_state());
		require(result.v2.event == event && result.v2.executed == 1);
		require_v2_ran(result.v2, 1);
		require(result.v2.v2_counts.units == 1);
	}
}

/* The registers of the frame, the flags and the stack pointer a unit holds
 * are the guest's at the exit the word leaves by. */
void svc_and_brk_leave_the_guests_registers_and_flags()
{
	for (const std::uint32_t word : {0xd400'0001U, 0xd420'0000U}) {
		const std::vector<std::uint32_t> words{
			0xd280'0ab2U,  // movz x18, #0x55
			0xd280'0cd8U,  // movz x24, #0x66
			0xd280'0efdU,  // movz x29, #0x77
			0xeb03'007fU,  // cmp x3, x3        (Z and C)
			0x9100'03dfU,  // add sp, x30, #0
			word,
		};
		auto cpu = initial_state();
		const auto result = compare_case(words, cpu);
		const auto &state = result.v2.cpu;
		require(state.registers[18] == 0x55 && state.registers[24] == 0x66 &&
			state.registers[29] == 0x77);
		require(state.nzcv == 0x6000'0000U);
		require(state.sp == cpu.registers[30]);
		require_v2_ran(result.v2, words.size());
	}
}

/* After a conditional branch that is taken or not, in the same unit. */
void an_svc_after_a_conditional_branch_ends_the_superblock()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		0xb400'0049U,  // cbz x9, .+8   (to the add after the first SVC)
		svc,
		0x9100'1000U,  // add x0, x0, #4
		svc,
	};
	for (const std::uint64_t x9 : {std::uint64_t{0}, std::uint64_t{1}}) {
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.registers[9] = x9;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::system_call);
		if (x9 == 0) {
			require(result.v2.executed == 4 && result.v2.cpu.registers[0] == 5);
			require(result.v2.cpu.pc == code_base + 20);
		} else {
			require(result.v2.executed == 3 && result.v2.cpu.registers[0] == 1);
			require(result.v2.cpu.pc == code_base + 12);
		}
		require(result.v2.v2_counts.superblock_units == 1);
	}
}

/* An SVC or BRK whose unit's entry charge fails executes nothing: a loop that
 * retires the whole 4,096 a dispatch is charged leaves the unit of the word,
 * linked the second time, with a budget of nothing, and the dispatch ends
 * before it. The next dispatch runs the word once: it retires, and the PC is
 * after an SVC and at a BRK. */
void an_svc_or_brk_whose_entry_charge_fails_executes_nothing()
{
	struct Form final {
		std::uint32_t word;
		Event event;
		std::uint64_t pc_after;
	};
	for (const auto &form : {Form{svc, Event::system_call, code_base + 20},
				 Form{0xd420'0000U, Event::breakpoint, code_base + 16}}) {
		const std::vector<std::uint32_t> words{
			add_x0_one,
			0xd100'0421U,  // sub x1, x1, #1
			0xb5ff'ffc1U,  // cbnz x1, .-8  (to the add)
			0x1400'0001U,  // b .+4
			form.word,
		};
		Machine machine{next_generation++, words};
		auto executor = make_executor();
		for (const bool linked : {false, true}) {
			StaticGuestMemory memory;
			auto cpu = initial_state();
			cpu.registers[0] = 0;
			cpu.registers[1] = 1365;  // 3 * 1365 + 1 = 4096
			require(executor.begin_execution(machine.generation(), cpu.pc));
			std::size_t executed = 0;
			auto event = executor.run_block(cpu, memory, machine.generation(),
							executed);
			/* The loop and its branch retire the whole dispatch, and the
			 * dispatch ends before the word, with it unexecuted. */
			require(event == Event::continued && executed == 4096);
			require(cpu.pc == code_base + 16 && cpu.registers[0] == 1365);
			executed = 0;
			event = executor.run_block(cpu, memory, machine.generation(),
						   executed);
			require(event == form.event && executed == 1);
			require(cpu.pc == form.pc_after);
			executor.end_execution();
			/* The first pass left the loop's exit unlinked and the word's unit
			 * entered through the dispatcher, which linked them: the second
			 * leaves the loop by the link, and the charge of the word's unit
			 * fails there. */
			require(counts_of(executor).links == 1);
			(void)linked;
		}
	}
}

/* Wherever the word is in its unit, the exit retires the instructions up to
 * and including it, once, and resumes at the PC after an SVC and at a BRK: the
 * exit takes the word's own index, which adds the 4 for the SVC itself. */
void svc_and_brk_retire_once_and_resume_exactly_at_every_position()
{
	for (const bool is_svc : {true, false}) {
		const std::uint32_t word = is_svc ? svc : 0xd420'0000U;
		for (unsigned position = 0; position < 7; ++position) {
			std::vector<std::uint32_t> words(position, add_x0_one);
			words.push_back(word);
			words.push_back(0x9100'4000U);  // add x0, x0, #16: never run
			require(v2::unit_length(words) == position + 1U);
			auto cpu = initial_state();
			cpu.registers[0] = 0;
			const auto runs = compare_twice(words, cpu);
			for (const auto *run_result : {&runs.v2_cold, &runs.v2_warm}) {
				require(run_result->event ==
					(is_svc ? Event::system_call : Event::breakpoint));
				require(run_result->executed == position + 1U);
				require(run_result->cpu.pc ==
					code_base + 4U * (position + (is_svc ? 1U : 0U)));
				require(run_result->cpu.registers[0] == position);
			}
			require_v2_ran_warm(runs, position + 1U);
			const auto result = compare_case(words, cpu);
			require(result.v2.executed == position + 1U);
		}
	}
}

/* The word that is the target of a taken forward branch, and the same word
 * reached by falling through, are the unit's end alike. */
void an_svc_or_brk_at_a_forward_branch_target_retires_and_resumes_exactly()
{
	for (const bool is_svc : {true, false}) {
		const std::uint32_t word = is_svc ? svc : 0xd420'0000U;
		const std::vector<std::uint32_t> words{
			add_x0_one,
			0xb400'0049U,  // cbz x9, .+8  (to the word)
			0x9100'4000U,  // add x0, x0, #16
			word,
			0x9104'0000U,  // add x0, x0, #256: never run
		};
		for (const std::uint64_t x9 : {std::uint64_t{0}, std::uint64_t{1}}) {
			auto cpu = initial_state();
			cpu.registers[0] = 0;
			cpu.registers[9] = x9;
			const auto result = compare_case(words, cpu);
			require(result.v2.event ==
				(is_svc ? Event::system_call : Event::breakpoint));
			/* Taken: the add, the cbz and the word; not taken: and the add
			 * of 16 between. */
			require(result.v2.executed == (x9 == 0 ? 3U : 4U));
			require(result.v2.cpu.registers[0] == (x9 == 0 ? 1U : 17U));
			require(result.v2.cpu.pc == code_base + 12U + (is_svc ? 4U : 0U));
		}
	}
}

/* A unit with a store and an SVC is its tracked unit
 * while a reservation is held, system call included. */
void a_unit_with_a_store_and_an_svc_is_tracked_while_a_reservation_is_held()
{
	const std::vector<std::uint32_t> words{
		0xf900'0023U,  // str x3, [x1]
		add_x0_one,
		svc,
	};
	const auto cpu = initial_state();
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto tracked = compare_case(words, cpu);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::system_call && tracked.v2.executed == 3);
	require(tracked.v2.v2_counts.units == 2 && tracked.v2.v2_counts.tracked_units == 1 &&tracked.v2.v2_counts.dispatches == 1);
	const auto direct = compare_case(words, cpu);
	require(direct.v2.v2_counts.tracked_units == 0 && direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
}

/* IC IVAU, Xt. */
[[nodiscard]] constexpr std::uint32_t ic_ivau(unsigned rt) noexcept
{
	return 0xd50b'7520U | rt;
}

/* One backend's run of a program for `blocks` blocks, with the unmapped-address
 * note IC IVAU leaves for the entry loop (code_synchronization.hpp) taken
 * after it, as the loop takes it. */
struct Noted final {
	Result result;
	bool pending{};
	std::uint64_t address{};
};

[[nodiscard]] Noted run_noted(
			      const std::vector<std::uint32_t> &words,
			      arm64::CpuState cpu, std::size_t blocks = 1)
{
	Machine machine{next_generation++, words};
	auto executor = make_executor();
	auto &note = arm64::unmapped_code_note();
	note.clear();
	Noted noted;
	noted.result = run(executor, machine, cpu, blocks);
	noted.pending = note.take(noted.address);
	return noted;
}

/* IC IVAU ends its unit, leaves the PC after itself, retires, and the words
 * around it are the units before and after. */
void ic_ivau_ends_a_unit_and_leaves_as_the_legacy_backend_does()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		ic_ivau(1),
		add_x0_one,
		svc,
	};
	require(v2::lowers(ic_ivau(1)) && v2::ends_unit(ic_ivau(1)));
	require(v2::unit_length(words) == 2);
	const auto initial = initial_state();
	const auto result = compare_case(words, initial);
	require(result.v2.event == Event::system_call && result.v2.executed == 4);
	require(result.v2.cpu.registers[0] == initial.registers[0] + 2U);
	require(result.v2.cpu.pc == code_base + 16);
	/* Two units of two words, and nothing handed over. */
	require_v2_ran(result.v2, 4);
	require(result.v2.v2_counts.units == 2);
	const auto runs = compare_twice(words, initial);
	require_v2_ran_warm(runs, 4);
	require(runs.v2_warm.event == Event::system_call);
}

/* The word alone is a unit of one, and its run is one retired instruction at
 * the PC after it. */
void an_ic_ivau_alone_is_a_unit_of_one()
{
	const auto result = compare_prefix({ic_ivau(1)}, initial_state(), 1);
	require(result.v2.event == Event::continued && result.v2.executed == 1);
	require(result.v2.cpu.pc == code_base + 4);
	require_v2_ran(result.v2, 1);
	require(result.v2.v2_counts.units == 1);
}

/* The address is the register the word names, whichever kind of register it
 * is: the helper finds the registers the unit stored. A page the guest maps
 * is no note, and an address nothing maps, the zero register's null page
 * among them, is the note the entry loop turns into a fault at the word. */
void ic_ivau_names_its_address_through_every_kind_of_register()
{
	for (const unsigned rt : {0U, 1U, 5U, 17U, 18U, 19U, 22U, 23U, 24U, 28U, 29U, 30U, 31U}) {
		for (const std::uint64_t address : {data_base + 0x100, unmapped + 0x40}) {
			auto cpu = initial_state();
			if (rt != 31U)
				cpu.registers[rt] = address;
			const std::vector<std::uint32_t> words{
				0xeb03'007fU,  // cmp x3, x3: no register changes
				ic_ivau(rt),
				svc,
			};
			const auto v2_run = run_noted(words, cpu);
			const bool expect_note = rt == 31U || address == unmapped + 0x40;
			const std::uint64_t named = rt == 31U ? 0U : address;
			{
				const auto *run_result = &v2_run;
				require(run_result->result.event == Event::continued);
				/* The word retired, and the PC is after it: the entry
				 * loop takes both back when it reports the fault. */
				require(run_result->result.executed == 2);
				require(run_result->result.cpu.pc == code_base + 8);
				require(run_result->pending == expect_note);
				require(!expect_note || run_result->address == named);
			}
			require(v2_run.result.cpu.registers == cpu.registers);
			require(v2_run.result.v2_counts.guest_instructions == 2 &&
				v2_run.result.v2_counts.units == 1);
		}
	}
}

/* The address is untagged where the guest ignores the top byte, as a load's
 * is, and left as it is where it does not. */
void ic_ivau_untags_its_address_where_the_guest_ignores_the_top_byte()
{
	for (const bool tbi : {false, true}) {
		for (const std::uint64_t address : {data_base + 0x100, unmapped + 0x40}) {
			auto cpu = initial_state();
			cpu.tbi_enabled = tbi;
			cpu.registers[1] = tag | address;
			const std::vector<std::uint32_t> words{ic_ivau(1), svc};
			const auto v2_run = run_noted(words, cpu);
			/* Where the tag is ignored the note names the untagged address
			 * of a page nothing maps, and none for a page the guest maps. Where
			 * it is not, the address goes to the bridge as it is, and the
			 * backends agree on what the bridge does with it. */
			require(v2_run.result.event == Event::continued &&
				v2_run.result.executed == 1);
			if (tbi) {
				const bool unmapped_page = address == unmapped + 0x40;
				require(v2_run.pending == unmapped_page);
				require(!unmapped_page || v2_run.address == address);
			} else if (v2_run.pending) {
				require(v2_run.address == (tag | address));
			}
			require(v2_run.result.v2_counts.guest_instructions == 1);
		}
	}
}

/* The word publishes the code change of the frame its address names to the
 * address spaces that translated it: the guest's generation hears of a change
 * to the page its own code is on. */
void ic_ivau_publishes_the_code_change_of_the_frame_it_names()
{
	const std::vector<std::uint32_t> words{add_x0_one, ic_ivau(1), svc};
	Machine machine{next_generation++, words};
	auto executor = make_executor();
	auto cpu = initial_state();
	cpu.registers[1] = code_base;
	const auto before = darwin_uml_static_vm_code_changes(machine.generation());
	const auto result = run(executor, machine, cpu, 1);
	require(result.event == Event::continued && result.executed == 2);
	require(darwin_uml_static_vm_code_changes(machine.generation()) == before + 1);
}

/* The store and load before IC IVAU agree with the gadget result. */
void ic_ivau_after_a_store_publishes_the_store_as_the_legacy_backend_does()
{
	const std::vector<std::uint32_t> words{
		0xf900'0023U,  // str x3, [x1]
		0xf940'0025U,  // ldr x5, [x1]
		ic_ivau(1),
		0xf900'0424U,  // str x4, [x1, #8]
		svc,
	};
	const auto result = compare_case(words, initial_state());
	require(result.v2.event == Event::system_call && result.v2.executed == 5);
	require(result.v2.cpu.registers[5] == initial_state().registers[3]);
	require_v2_ran(result.v2, 5);
	require(result.v2.v2_counts.units == 2);
}

/* A loop containing IC IVAU accounts for every iteration, including
 * linked passes and the terminal exit refund. */
void a_loop_of_ic_ivau_retires_what_the_legacy_backend_does()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		ic_ivau(1),
		0xd100'0442U,  // sub x2, x2, #1
		0xb5ff'ffa2U,  // cbnz x2, .-12 (to the add)
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[0] = 0;
	cpu.registers[2] = 50;
	const auto result = compare_case(words, cpu, [](Machine &) {}, data_pages, 0, 200);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == 4U * 50U + 1U);
	require(result.v2.cpu.registers[0] == 50U);
}

/* A unit with a store and an IC IVAU is its tracked unit
 * while a reservation is held. */
void a_unit_with_a_store_and_an_ic_ivau_is_tracked_while_a_reservation_is_held()
{
	const std::vector<std::uint32_t> words{
		0xf900'0023U,  // str x3, [x1]
		add_x0_one,
		ic_ivau(1),
	};
	const auto cpu = initial_state();
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto tracked = compare_prefix(words, cpu, 3);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::continued && tracked.v2.executed == 3);
	require(tracked.v2.cpu.pc == code_base + 12);
	require(tracked.v2.v2_counts.units == 2 && tracked.v2.v2_counts.tracked_units == 1 &&tracked.v2.v2_counts.dispatches == 1);
	const auto direct = compare_prefix(words, cpu, 3);
	require(direct.v2.v2_counts.tracked_units == 0 && direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
}

/* The helper is host C++ (the address space's frame bookkeeping, which does
 * floating-point arithmetic when it first sees a generation), so it runs under
 * the host's FP environment as every other helper of a unit does: a unit that
 * used the guest's FPCR and FPSR has them live in the hardware, and the word
 * puts the host's back before it calls out and leaves the guest's in the CPU
 * state. */
void ic_ivau_runs_its_helper_under_the_host_fp_environment()
{
	/* A mapped page, the generation's own code page, and a high address the
	 * bridge hands to the generation-zero bookkeeping, which the first such
	 * word of a process allocates. */
	for (const std::uint64_t address :
	     {data_base + 0x100, code_base, tag | data_base}) {
		const std::vector<std::uint32_t> words{
			0x1e62'2840U,  // fadd d0, d2, d2: exact, and the unit's FP state
			ic_ivau(1),
			svc,
		};
		Machine machine{next_generation++, words};
		auto executor = make_executor();
		/* Flush to zero and round toward zero, no flags raised. */
		auto cpu = fp_state(0x01c0'0000U, 0);
		cpu.registers[1] = address;
		cpu.tbi_enabled = false;
		std::uint64_t host_fpcr = 0;
		__asm__ volatile("mrs %0, fpcr" : "=r"(host_fpcr));
		StaticGuestMemory memory;
		require(executor.begin_execution(machine.generation(), cpu.pc));
		std::size_t executed = 0;
		const auto event =
			executor.run_block(cpu, memory, machine.generation(), executed);
		std::uint64_t hardware_fpcr = ~std::uint64_t{0};
		__asm__ volatile("mrs %0, fpcr" : "=r"(hardware_fpcr));
		require(event == Event::continued && executed == 2);
		/* The host's environment is the hardware's and the guest's is no
		 * longer live. */
		require(!cpu.gadget_fp_active);
		require(hardware_fpcr == host_fpcr);
		executor.end_execution();
		/* The guest's own values are the state's. */
		require(cpu.fpcr == 0x01c0'0000U && cpu.fpsr == 0);
		require(cpu.pc == code_base + 8);
	}
}

/* DC CVAU, DC CVAC and DC CIVAC, Xt. */
constexpr std::array<std::uint32_t, 3> dc_clean_words{0xd50b'7b20U, 0xd50b'7a20U,
						      0xd50b'7e20U};

/* The words are no code in their unit: the unit holds the words around them,
 * whatever the named register holds: an address the guest maps, one nothing maps, the null page, a tagged
 * address, and the registers of the frame. None faults, and none leaves the
 * note that IC IVAU does. */
void dc_cvau_cvac_and_civac_are_nops_in_their_unit()
{
	for (const auto operation : dc_clean_words) {
		for (const unsigned rt : {1U, 5U, 18U, 24U, 29U, 30U, 31U}) {
			for (const std::uint64_t address :
			     {data_base + 0x100, unmapped + 0x40, std::uint64_t{0},
			      tag | (data_base + 0x100)}) {
				auto cpu = initial_state();
				if (rt != 31U)
					cpu.registers[rt] = address;
				const std::vector<std::uint32_t> words{
					add_x0_one,
					operation | rt,
					add_x0_one,
					svc,
				};
				require(v2::lowers(operation | rt) && !v2::ends_unit(operation | rt));
				require(v2::unit_length(words) == 4);
				arm64::unmapped_code_note().clear();
				const auto result = compare_case(words, cpu);
				require(!arm64::has_unmapped_code_synchronization());
				require(result.v2.event == Event::system_call &&
					result.v2.executed == 4);
				require(result.v2.cpu.registers[0] == cpu.registers[0] + 2U);
				require_v2_ran(result.v2, 4);
				/* The word is no break in the unit. */
				require(result.v2.v2_counts.units == 1);
			}
		}
	}
}

/* The word alone, and as the first and the last of a unit. */
void a_dc_clean_word_alone_or_at_the_ends_of_a_unit_is_the_legacy_backends()
{
	for (const auto operation : dc_clean_words) {
		const auto word = operation | 1U;
		for (const auto &words : {std::vector<std::uint32_t>{word, svc},
					  std::vector<std::uint32_t>{word, add_x0_one, svc},
					  std::vector<std::uint32_t>{add_x0_one, word, svc},
					  std::vector<std::uint32_t>{word, word, word, svc}}) {
			const auto result = compare_case(words, initial_state());
			require(result.v2.event == Event::system_call);
			require_v2_ran(result.v2, words.size());
			require(result.v2.v2_counts.units == 1);
		}
	}
}

/* MRS Xt, NZCV and MSR NZCV, Xt. */
[[nodiscard]] constexpr std::uint32_t mrs_nzcv(unsigned rt) noexcept
{
	return 0xd53b'4200U | rt;
}

[[nodiscard]] constexpr std::uint32_t msr_nzcv(unsigned rt) noexcept
{
	return 0xd51b'4200U | rt;
}

/* A value whose flag nibble is `nibble` and whose other bits are not zero, so
 * that a write that took more than the four flags shows. */
[[nodiscard]] constexpr std::uint64_t flags_value(unsigned nibble) noexcept
{
	return (0xfedc'ba98'0765'4321ULL & ~0xf000'0000ULL) |
	       (std::uint64_t{nibble} << 28);
}

/* The flags are the host's inside a unit, so a read and a write of NZCV are one
 * host word each, and stay in the unit with the words around them. */
void mrs_and_msr_nzcv_stay_in_the_unit_and_are_the_guests_flags()
{
	const std::vector<std::uint32_t> words{
		0xeb03'007fU,  // cmp x3, x3        (Z and C)
		mrs_nzcv(5),
		0xd2b4'0006U,  // movz x6, #0xa000, lsl #16   (N and C)
		msr_nzcv(6),
		0x9a1f'03e8U,  // adc x8, xzr, xzr  (the carry the write set)
		mrs_nzcv(9),
		0x9a9f'17eaU,  // cset x10, eq
		0x9a9f'57ebU,  // cset x11, mi
		svc,
	};
	for (const auto word : words)
		require(v2::lowers(word));
	const auto initial = initial_state();
	const auto result = compare_case(words, initial);
	require(result.v2.event == Event::system_call && result.v2.executed == words.size());
	require(result.v2.cpu.registers[5] == 0x6000'0000U);
	require(result.v2.cpu.registers[8] == 1U && result.v2.cpu.registers[9] == 0xa000'0000U);
	require(result.v2.cpu.registers[10] == 0U && result.v2.cpu.registers[11] == 1U);
	require_v2_ran(result.v2, words.size());
	require(result.v2.v2_counts.units == 1);
	const auto runs = compare_twice(words, initial);
	require_v2_ran_warm(runs, words.size());
}

/* Through every kind of register, with every value of the four flags and
 * garbage in the other bits: a read leaves the flags alone and writes nothing
 * but them, and a write takes the four and nothing else. */
void nzcv_is_read_and_written_through_every_kind_of_register()
{
	for (const unsigned rt : {0U, 5U, 17U, 18U, 19U, 22U, 23U, 24U, 28U, 29U, 30U, 31U}) {
		for (unsigned nibble = 0; nibble < 16; ++nibble) {
			auto cpu = initial_state();
			cpu.nzcv = nibble << 28;
			if (rt != 31U)
				cpu.registers[rt] = flags_value(15U - nibble);
			/* The read: Rt holds the flags and nothing else, and the
			 * flags are as they were. */
			const std::uint64_t flags = cpu.nzcv & 0xf000'0000U;
			const auto read = compare_case({mrs_nzcv(rt), svc}, cpu);
			require(read.v2.cpu.nzcv == flags);
			if (rt != 31U)
				require(read.v2.cpu.registers[rt] == flags);
			require_v2_ran(read.v2, 2);
			/* The write: the flags are Rt's top four bits. */
			const auto write = compare_case({msr_nzcv(rt), mrs_nzcv(9), svc}, cpu);
			const auto expected =
				rt == 31U ? 0U : static_cast<std::uint32_t>(
							 cpu.registers[rt] & 0xf000'0000U);
			require(write.v2.cpu.nzcv == expected);
			require(write.v2.cpu.registers[9] == expected);
			require_v2_ran(write.v2, 3);
		}
	}
}

/* A flag write then a memory access through the slow path (a page crossing
 * leaves the unit for the helper) and a flag read after it: the flags are the
 * ones that were written. */
void nzcv_survives_a_cold_exit_of_the_unit()
{
	const std::vector<std::uint32_t> words{
		0xd2b4'0006U,  // movz x6, #0xa000, lsl #16
		msr_nzcv(6),
		0xf940'0027U,  // ldr x7, [x1]          (crosses a page: the helper)
		mrs_nzcv(8),
		0x9a9f'57e9U,  // cset x9, mi
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[1] = data_base + page - 4U;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.cpu.registers[8] == 0xa000'0000U && result.v2.cpu.registers[9] == 1U);
}

/* The flags a conditional branch reads are the ones MSR NZCV wrote. */
void a_conditional_branch_reads_the_flags_msr_nzcv_wrote()
{
	const std::vector<std::uint32_t> words{
		msr_nzcv(6),
		0x5400'0060U,  // b.eq .+12   (over the next two words)
		0x9100'0400U,  // add x0, x0, #1
		0x9100'0400U,  // add x0, x0, #1
		svc,
	};
	for (unsigned nibble = 0; nibble < 16; ++nibble) {
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.registers[6] = flags_value(nibble);
		const auto result = compare_case(words, cpu);
		const bool zero = (nibble & 4U) != 0U;
		require(result.v2.cpu.registers[0] == (zero ? 0U : 2U));
	}
}

/* Expected system allocation and guest feature policy for the sweep. */
[[nodiscard]] bool lowered_system_class(std::uint32_t word)
{
	const auto system = word & 0xffff'ffe0U;
	const auto &host = uml::cpu::host_capabilities();
	using uml::cpu::ArmFeature;
	/* The counters, DIT and the interrupt masks: DIT needs the host's
	 * FEAT_DIT and the self-synchronized count needs FEAT_ECV. */
	const bool counters_dit_and_masks =
		system == 0xd53b'e000U || system == 0xd53b'e040U ||
		(system == 0xd53b'e0c0U && host.has(ArmFeature::ecv)) ||
		((system == 0xd53b'42a0U || system == 0xd51b'42a0U ||
		  (word & 0xffff'f0ffU) == 0xd503'405fU) &&
		 host.has(ArmFeature::dit)) ||
		(word & 0xffff'f0ffU) == 0xd503'40dfU ||
		(word & 0xffff'f0ffU) == 0xd503'40ffU;
	const auto crm = (word >> 8) & 15U;
	const bool sme_controls = arm64::implements_sme(host) &&
		(system == 0xd53b'4240U || system == 0xd51b'4240U ||
		 system == 0xd53b'd0a0U || system == 0xd51b'd0a0U ||
		 ((word & 0xffff'f0ffU) == 0xd503'407fU && crm >= 2U && crm <= 7U));
	return counters_dit_and_masks || sme_controls ||
	       (word == 0xd500'401fU && host.has(ArmFeature::flag_m)) ||
	       ((word == 0xd500'403fU || word == 0xd500'405fU) &&
		host.has(ArmFeature::flag_m) && host.has(ArmFeature::flag_m2)) ||
	       (word & 0xffff'f01fU) == 0xd503'201fU ||  // hint
	       (word & 0xffd8'f000U) == 0xd500'2000U ||  // extended hint
	       (word & 0xffff'f0ffU) == 0xd503'305fU ||  // clrex
	       (word & 0xffff'f0ffU) == 0xd503'309fU ||  // dsb
	       (word & 0xffff'f0ffU) == 0xd503'30bfU ||  // dmb
	       (word & 0xffff'f0ffU) == 0xd503'30dfU ||  // isb
	       word == 0xd503'30ffU ||                   // sb
	       system == 0xd53b'd040U || system == 0xd51b'd040U ||
	       system == 0xd53b'd060U || system == 0xd53b'00e0U ||
	       system == 0xd53b'0020U || system == 0xd53b'4400U ||
	       system == 0xd51b'4400U || system == 0xd53b'4420U ||
	       system == 0xd51b'4420U || system == 0xd50b'7420U ||
	       (word & 0xffe0'001fU) == 0xd400'0001U ||  // svc
	       (word & 0xffe0'001fU) == 0xd420'0000U ||  // brk
	       system == 0xd50b'7520U ||                 // ic ivau
	       system == 0xd53b'4200U || system == 0xd51b'4200U ||  // nzcv
	       system == 0xd50b'7a20U || system == 0xd50b'7b20U ||  // dc cvac, cvau
	       system == 0xd50b'7e20U ||                 // dc civac
	       uml::cpu::arm64::detail::emulated_id_register(word);
}

void system_lowering_covers_the_supported_classes()
{
	std::uint64_t seed = 0x6a09'e667'f3bc'c908ULL;
	const auto next = [&seed] {
		seed ^= seed << 13;
		seed ^= seed >> 7;
		seed ^= seed << 17;
		return seed;
	};
	std::size_t lowered = 0;
	std::size_t of_the_class = 0;
	const auto check = [&](std::uint32_t word) {
		const bool v2_lowers = v2::lowers(word);
		if ((word >> 24) != 0xd5U && (word >> 24) != 0xd4U)
			return;
		const bool expected = lowered_system_class(word);
		if (v2_lowers != expected)
			std::fprintf(stderr, "system %08x lowers=%d expected=%d\n",
				word, v2_lowers, expected);
		require(v2_lowers == expected);
		of_the_class += expected;
		lowered += v2_lowers;
	};
	std::vector<std::uint32_t> base{every_system_word().begin(),
					every_system_word().end()};
	for (const std::uint32_t word :
	     {0xd503'323fU, 0xd503'31ffU, 0xd503'305fU, 0xd50b'7520U, 0xd50b'7b20U,
	      0xd53b'4200U, 0xd53b'e040U, 0xd51b'4200U, 0xd503'201fU, 0xd500'401fU,
	      /* The counters, DIT and the interrupt masks. */
	      0xd53b'e000U, 0xd53b'e0c0U, 0xd53b'42a0U, 0xd51b'42a0U, 0xd503'415fU,
	      0xd503'42dfU, 0xd503'42ffU,
	      /* SME control and guest thread state. */
	      0xd53b'4240U, 0xd51b'4240U, 0xd53b'd0a0U, 0xd51b'd0a0U,
	      0xd503'407fU, 0xd503'437fU, 0xd503'457fU, 0xd503'477fU,
	      0xd503'487fU, 0xd503'4b7fU,
	      /* SVC, BRK and their neighbours in the exception class. */
	      0xd400'0001U, 0xd420'0000U, 0xd400'0002U, 0xd400'0003U, 0xd440'0000U,
	      0xd4a0'0001U})
		base.push_back(word);
	for (const auto &profile : capability_profiles()) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		check(0xd503'4b7fU); // Reserved SVCR immediate (CRm=11).
		for (std::size_t round = 0; round < 40; ++round) {
			for (const auto word : base) {
				auto changed = word;
				const unsigned flips = 1U + static_cast<unsigned>(next() % 4U);
				for (unsigned flip = 0; flip < flips; ++flip)
					changed ^= 1U << (static_cast<unsigned>(next() % 20U));
				check(changed);
			}
		}
		/* Check every one- and two-bit neighbour of the directed allocated
		 * and reserved system and exception encodings. */
		for (const auto near : {ic_ivau(0), ic_ivau(31), mrs_nzcv(0), msr_nzcv(31),
					0xd53b'e040U, 0xd53b'42a0U, 0xd503'42dfU, 0xd503'415fU,
					0xd50b'7b20U, 0xd50b'7a3fU, 0xd50b'7e21U, 0xd400'0001U,
					0xd420'0000U, 0xd400'0002U, 0xd400'0003U, 0xd440'0000U}) {
			check(near);
			for (unsigned first = 0; first < 32; ++first) {
				check(near ^ (1U << first));
				for (unsigned second = first + 1; second < 32; ++second)
					check(near ^ (1U << first) ^ (1U << second));
			}
		}
		for (std::size_t count = 0; count < 20'000; ++count)
			check(0xd500'0000U | (static_cast<std::uint32_t>(next()) & 0x00ff'ffffU));
	}
	require(lowered != 0 && of_the_class != 0);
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
	ROW(barrier_words_preserve_options_and_select_the_host_sb_form);
	ROW(restricted_completion_barriers_exit_without_retiring);
	ROW(every_system_form_matches_the_legacy_backend);
	ROW(the_thread_register_follows_the_guest_registers);
	ROW(fpsr_is_the_guests_in_a_unit_of_system_words_alone);
	ROW(a_write_of_fpcr_or_fpsr_keeps_the_writable_fields);
	ROW(an_msr_fpcr_that_enables_a_trap_makes_the_next_fp_word_trap);
	ROW(a_system_word_alone_sees_the_deferred_floating_point_image);
	ROW(a_system_word_among_integer_words_sees_the_deferred_image);
	ROW(dc_zva_zeroes_its_block_or_faults_at_its_word);
	ROW(dc_zva_of_the_zero_register_faults_at_zero);
	ROW(a_unit_with_dc_zva_is_tracked_while_a_reservation_is_held);
	ROW(svc_and_brk_end_a_unit_and_leave_as_the_legacy_backend_does);
	ROW(an_svc_or_brk_alone_is_a_unit_of_one);
	ROW(svc_and_brk_leave_the_guests_registers_and_flags);
	ROW(an_svc_after_a_conditional_branch_ends_the_superblock);
	ROW(an_svc_or_brk_whose_entry_charge_fails_executes_nothing);
	ROW(svc_and_brk_retire_once_and_resume_exactly_at_every_position);
	ROW(an_svc_or_brk_at_a_forward_branch_target_retires_and_resumes_exactly);
	ROW(a_unit_with_a_store_and_an_svc_is_tracked_while_a_reservation_is_held);
	ROW(ic_ivau_ends_a_unit_and_leaves_as_the_legacy_backend_does);
	ROW(an_ic_ivau_alone_is_a_unit_of_one);
	ROW(ic_ivau_names_its_address_through_every_kind_of_register);
	ROW(ic_ivau_untags_its_address_where_the_guest_ignores_the_top_byte);
	ROW(ic_ivau_publishes_the_code_change_of_the_frame_it_names);
	ROW(ic_ivau_after_a_store_publishes_the_store_as_the_legacy_backend_does);
	ROW(a_loop_of_ic_ivau_retires_what_the_legacy_backend_does);
	ROW(a_unit_with_a_store_and_an_ic_ivau_is_tracked_while_a_reservation_is_held);
	ROW(ic_ivau_runs_its_helper_under_the_host_fp_environment);
	ROW(dc_cvau_cvac_and_civac_are_nops_in_their_unit);
	ROW(a_dc_clean_word_alone_or_at_the_ends_of_a_unit_is_the_legacy_backends);
	ROW(mrs_and_msr_nzcv_stay_in_the_unit_and_are_the_guests_flags);
	ROW(nzcv_is_read_and_written_through_every_kind_of_register);
	ROW(nzcv_survives_a_cold_exit_of_the_unit);
	ROW(a_conditional_branch_reads_the_flags_msr_nzcv_wrote);
	ROW(system_lowering_covers_the_supported_classes);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

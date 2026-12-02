// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's system words: barriers, ISB, the thread register, FPCR,
 * FPSR, the constant registers and DC ZVA. The same guest programs run by an
 * executor with the v2 backend and by one with the legacy backend must leave
 * the same registers, memory, event, retired count and fault report, cold and
 * again from the cache; each row also states that v2 lowered and ran the
 * words.
 */
#include "arm64_jit_v2_rows.hpp"

#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_system.hpp"

#include "cpu/arm64/id_registers.hpp"

#include <array>
#include <cstring>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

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
	const auto runs = twice(words, cpu, false);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.executed == words.size());
	/* The writes of FPCR end their units without overlap. */
	require_v2_ran_warm(runs, words.size() - 1);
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
	const auto runs = twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require_v2_ran_warm(runs, words.size() - 1);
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
	const auto runs = twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require_v2_ran_warm(runs, words.size() - 1);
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
	const auto runs = twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require_v2_ran_warm(runs, words.size() - 1);
	require(result.cpu.registers[1] != ~std::uint64_t{0} &&
		result.cpu.registers[1] == result.cpu.fpcr && result.cpu.fpcr != 0);
	require(result.cpu.registers[3] == result.cpu.fpsr &&
		(result.cpu.fpsr & 0x0800'009fU) == result.cpu.fpsr &&
		result.cpu.fpsr != 0);
}

/* An MSR FPCR that enables an exception trap makes the next floating-point
 * word trap, as it does on the legacy backend: the unit ends after the write,
 * and the dispatcher's check sees the enable and gives the word, and the
 * rest of the run, to the legacy backend. Without an enable the word runs on
 * in a unit of its own. */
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
		const auto runs = twice(words, cpu);
		const auto &result = runs.v2_cold;
		/* v2 ran the two moves and the write as one unit, and the word
		 * behind it only where the dispatcher let it: with no enable. */
		require(result.v2_counts.units >= 1);
		require_v2_ran_warm(runs, row.enables ? 3 : 4);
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
		const auto runs = twice(words, cpu, false);
		const auto &result = runs.v2_cold;
		require(result.event == Event::system_call);
		require_v2_ran_warm(runs, 1);
		require(runs.v2_warm.v2_counts.units == 0);
		for (const auto *run : {&runs.legacy_cold, &runs.legacy_warm,
					&runs.v2_cold, &runs.v2_warm}) {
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
		const auto runs = twice(words, cpu, false);
		require(runs.v2_cold.event == Event::system_call);
		require_v2_ran_warm(runs, 4);
		/* One unit: the read and the words around it ran together. */
		require(runs.v2_cold.v2_counts.units == 1);
		for (const auto *run : {&runs.legacy_cold, &runs.legacy_warm,
					&runs.v2_cold, &runs.v2_warm}) {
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
			const auto pair = both(words, cpu, [](Machine &) {}, data_pages, 0,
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
			require_v2_ran(result, words.size() - 1);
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
	const auto runs = twice(words, system_state());
	const auto &result = runs.v2_cold;
	require(result.event == Event::memory_fault);
	require(result.executed == 1 && result.fault_address == 0);
	require(result.fault_access == Access::write);
	require_v2_ran_warm(runs, 2);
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
	const auto tracked = both(words, cpu);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::system_call);
	require(tracked.v2.v2_counts.units == 1 && tracked.v2.v2_counts.tracked == 1 &&
		tracked.v2.v2_counts.tracked_single == 0 &&
		tracked.v2.v2_counts.dispatches == 0);
	const auto direct = both(words, cpu);
	require(direct.v2.v2_counts.tracked == 0 && direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
	Machine fresh{next_generation++, words};
	require(direct.v2.data != fresh.data());
}

/* The lowering decision of the system class is the legacy backend's: v2
 * lowers a word only when the legacy backend translates it, and lowers
 * every word of the classes it takes that the legacy backend translates,
 * over changed and random words on each profile. */
[[nodiscard]] bool lowered_system_class(std::uint32_t word)
{
	const auto system = word & 0xffff'ffe0U;
	return (word & 0xffff'f0ffU) == 0xd503'309fU ||  // dsb
	       (word & 0xffff'f0ffU) == 0xd503'30bfU ||  // dmb
	       (word & 0xffff'f0ffU) == 0xd503'30dfU ||  // isb
	       word == 0xd503'30ffU ||                   // sb
	       system == 0xd53b'd040U || system == 0xd51b'd040U ||
	       system == 0xd53b'd060U || system == 0xd53b'00e0U ||
	       system == 0xd53b'0020U || system == 0xd53b'4400U ||
	       system == 0xd51b'4400U || system == 0xd53b'4420U ||
	       system == 0xd51b'4420U || system == 0xd50b'7420U ||
	       uml::cpu::arm64::detail::emulated_id_register(word);
}

void the_system_lowering_decision_is_the_legacy_backends()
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
		const auto legacy = legacy_translation(word);
		if (v2_lowers && !legacy.translated)
			std::fprintf(stderr, "v2 lowers %08x, legacy does not\n", word);
		require(!v2_lowers || legacy.translated);
		if (lowered_system_class(word)) {
			if (v2_lowers != legacy.translated)
				std::fprintf(stderr, "decisions differ at %08x\n", word);
			require(v2_lowers == legacy.translated);
			++of_the_class;
		}
		lowered += v2_lowers;
	};
	std::vector<std::uint32_t> base{every_system_word().begin(),
					every_system_word().end()};
	for (const std::uint32_t word :
	     {0xd503'323fU, 0xd503'31ffU, 0xd503'305fU, 0xd50b'7520U, 0xd50b'7b20U,
	      0xd53b'4200U, 0xd53b'e040U, 0xd51b'4200U, 0xd503'201fU, 0xd500'401fU})
		base.push_back(word);
	for (const auto &profile : capability_profiles()) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		for (std::size_t round = 0; round < 40; ++round) {
			for (const auto word : base) {
				auto changed = word;
				const unsigned flips = 1U + static_cast<unsigned>(next() % 4U);
				for (unsigned flip = 0; flip < flips; ++flip)
					changed ^= 1U << (static_cast<unsigned>(next() % 20U));
				check(changed);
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
	ROW(the_system_lowering_decision_is_the_legacy_backends);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

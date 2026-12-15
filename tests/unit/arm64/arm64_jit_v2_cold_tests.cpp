// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The words v2 lowers that the legacy backend alone lowered before: the
 * flag-manipulation words (FEAT_FlagM, FlagM2), the counter and DIT views of
 * the system registers, the interrupt-mask immediates, FEAT_CSSC, FJCVTZS,
 * FCADD and FCMLA. Each runs first in a program, between lowered words, and
 * with its operands in the guest registers that live in the host's and in the
 * frame; the two backends must leave the same state and the state must be what
 * the architecture says. A word of a feature the host lacks is the legacy
 * backend's, which reports it as the guest's illegal instruction.
 */
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/detail/floating_integer_conversion.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_cssc.hpp"
#include "cpu/arm64/jit/v2/v2_unit.hpp"
#include "cpu/host_capabilities.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <utility>
#include <vector>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
using uml::cpu::ArmFeature;
namespace v2 = uml::cpu::arm64::jit::v2;

constexpr std::uint32_t mrs_nzcv_x0 = 0xd53b'4200U;

[[nodiscard]] bool host_has(ArmFeature feature)
{
	return uml::cpu::host_capabilities().has(feature);
}

/* The guest's flags as the architecture's pseudocode names them. */
struct Flags final {
	bool n{}, z{}, c{}, v{};
	[[nodiscard]] static Flags of(std::uint32_t nzcv) noexcept
	{
		return {((nzcv >> 31) & 1U) != 0, ((nzcv >> 30) & 1U) != 0,
			((nzcv >> 29) & 1U) != 0, ((nzcv >> 28) & 1U) != 0};
	}
	[[nodiscard]] std::uint32_t pack() const noexcept
	{
		return (std::uint32_t{n} << 31) | (std::uint32_t{z} << 30) |
		       (std::uint32_t{c} << 29) | (std::uint32_t{v} << 28);
	}
};

/* The word between two lowered words, then the flags read into x0. `state`
 * is the initial NZCV in bits 31:28. */
[[nodiscard]] Both run_flag_word(std::uint32_t word, std::uint32_t state,
				 arm64::CpuState cpu)
{
	cpu.nzcv = state;
	const std::vector<std::uint32_t> program{add_x0_one, word, mrs_nzcv_x0, svc};
	return compare_case(program, cpu);
}

/* Whether the host has the feature: then v2 ran the whole program, and the
 * flags are the architecture's; otherwise both backends report the word as
 * illegal. */
void require_flags(const Both &result, bool has_feature, std::uint32_t expected)
{
	if (!has_feature) {
		require(result.v2.event == Event::illegal_instruction);
		return;
	}
	require(result.v2.event == Event::system_call);
	require(result.v2.cpu.registers[0] == expected);
	require(static_cast<std::uint32_t>(result.v2.cpu.nzcv) == expected);
	require_v2_ran(result.v2, 4);
}

constexpr std::uint32_t cfinv = 0xd500'401fU;
constexpr std::uint32_t xaflag = 0xd500'403fU;
constexpr std::uint32_t axflag = 0xd500'405fU;

[[nodiscard]] constexpr std::uint32_t rmif(unsigned rn, unsigned shift, unsigned mask)
{
	return 0xba00'0400U | (shift << 15) | (rn << 5) | mask;
}

[[nodiscard]] constexpr std::uint32_t setf(bool sixteen, unsigned rn)
{
	return 0x3a00'080dU | (sixteen ? 0x4000U : 0U) | (rn << 5);
}

/* CFINV inverts C; AXFLAG and XAFLAG convert between the two formats of the
 * flags the Arm pseudocode of FlagM2 gives, for every initial NZCV. */
void the_flag_format_words_run_in_the_unit_for_every_flag_state()
{
	for (unsigned state = 0; state < 16; ++state) {
		const auto flags = Flags::of(state << 28);
		const auto initial = flags.pack();
		auto expected = flags;
		expected.c = !flags.c;
		require_flags(run_flag_word(cfinv, initial, initial_state()),
			      host_has(ArmFeature::flag_m), expected.pack());
		/* AXFLAG: N and V clear, Z = Z or V, C = C and not V. */
		const Flags ax{false, flags.z || flags.v, flags.c && !flags.v, false};
		require_flags(run_flag_word(axflag, initial, initial_state()),
			      host_has(ArmFeature::flag_m2), ax.pack());
		/* XAFLAG: N = not C and not Z, Z = Z and C, C = C or Z,
		 * V = not C and Z. */
		const Flags xa{!flags.c && !flags.z, flags.z && flags.c,
			       flags.c || flags.z, !flags.c && flags.z};
		require_flags(run_flag_word(xaflag, initial, initial_state()),
			      host_has(ArmFeature::flag_m2), xa.pack());
	}
}

/* RMIF rotates the register right by the shift and moves the low nibble into
 * the flags the mask names; the register is read from the pinned registers,
 * from the frame (x24) and as the zero register (31). */
void rmif_moves_the_rotated_nibble_into_the_masked_flags()
{
	const std::uint64_t values[] = {0x0, 0xf, 0x1, 0x8, 0x5, 0xa000'0000'0000'0000ULL,
					0x8000'0000'0000'0001ULL, 0x1234'5678'9abc'def0ULL};
	for (const unsigned rn : {3U, 24U, 31U}) {
		for (const auto value : values) {
			for (const unsigned shift : {0U, 1U, 4U, 33U, 60U, 63U}) {
				for (const unsigned mask : {0U, 1U, 5U, 8U, 15U}) {
					for (const std::uint32_t initial :
					     {0x0000'0000U, 0xf000'0000U, 0x5000'0000U}) {
						auto cpu = initial_state();
						cpu.registers[rn == 31U ? 1U : rn] = value;
						const std::uint64_t source = rn == 31U ? 0 : value;
						const auto rotated =
							shift == 0U ? source
								    : (source >> shift) |
									      (source << (64U - shift));
						auto flags = Flags::of(initial);
						if ((mask & 8U) != 0)
							flags.n = (rotated >> 3) & 1U;
						if ((mask & 4U) != 0)
							flags.z = (rotated >> 2) & 1U;
						if ((mask & 2U) != 0)
							flags.c = (rotated >> 1) & 1U;
						if ((mask & 1U) != 0)
							flags.v = rotated & 1U;
						require_flags(run_flag_word(rmif(rn, shift, mask),
									    initial, cpu),
							      host_has(ArmFeature::flag_m),
							      flags.pack());
					}
				}
			}
		}
	}
}

/* SETF8 and SETF16 set N and Z from the low byte or halfword, V from the bit
 * above it xor its top bit, and leave C. */
void setf_sets_the_flags_from_the_low_byte_or_halfword()
{
	const std::uint32_t values[] = {0x0, 0x1, 0x7f, 0x80, 0xff, 0x100, 0x180, 0x1ff,
					0x8000, 0xffff, 0x1'0000, 0x1'8000, 0x1'ffff,
					0xffff'ff00U, 0x1234'5678U};
	for (const bool sixteen : {false, true}) {
		for (const unsigned rn : {3U, 24U, 31U}) {
			for (const auto value : values) {
				for (const std::uint32_t initial : {0x0000'0000U, 0x2000'0000U}) {
					auto cpu = initial_state();
					cpu.registers[rn == 31U ? 1U : rn] = 0xdead'0000'0000ULL | value;
					const std::uint32_t source = rn == 31U ? 0U : value;
					const unsigned top = sixteen ? 15U : 7U;
					const std::uint32_t low =
						sixteen ? (source & 0xffffU) : (source & 0xffU);
					Flags flags = Flags::of(initial);
					flags.n = (source >> top) & 1U;
					flags.z = low == 0U;
					flags.v = ((source >> (top + 1U)) & 1U) !=
						  ((source >> top) & 1U);
					require_flags(run_flag_word(setf(sixteen, rn), initial, cpu),
						      host_has(ArmFeature::flag_m), flags.pack());
				}
			}
		}
	}
}

constexpr std::uint32_t mov_x0_x24 = 0xaa18'03e0U;
constexpr std::uint32_t brk = 0xd420'0000U;

/* The guest's own program, with the guest's illegal instruction not among
 * them: the unit ran every word of it. */
[[nodiscard]] arm64::CpuState state_with(unsigned reg, std::uint64_t value)
{
	auto cpu = initial_state();
	cpu.registers[reg] = value;
	return cpu;
}

[[nodiscard]] std::uint64_t host_counter()
{
	std::uint64_t value;
	asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value));
	return value;
}

[[nodiscard]] std::uint64_t host_counter_frequency()
{
	std::uint64_t value;
	asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
	return value;
}

void counter_reads_emit_once_except_when_discarded()
{
	auto host = uml::cpu::host_capabilities();
	host.supported.set(static_cast<std::size_t>(ArmFeature::ecv));
	const uml::cpu::HostCapabilitiesScope scope{host};
	for (const auto counter : {0xd53b'e000U, 0xd53b'e040U, 0xd53b'e0c0U}) {
		for (const unsigned rt : {5U, 18U, 31U}) {
			const std::array words{counter | rt, add_x0_one};
			v2::UnitBuilder unit{code_base, words.size()};
			require(v2::unit_length(words) == words.size());
			v2::lower_unit(unit, words);
			require(unit.ok());
			const auto read = [counter](std::uint32_t word) {
				if ((word & ~31U) != counter)
					return false;
				require((word & 31U) != 18U);
				return true;
			};
			require(std::ranges::count_if(unit.words(), read) == (rt != 31U));
			for (const auto word : unit.words()) {
				require((word & 0xfc00'0000U) != 0x9400'0000U);
				require((word & 0xffff'fc1fU) != 0xd63f'0000U);
			}
		}
	}
}

/* CNTFRQ_EL0 reads the host's frequency, and CNTVCT_EL0 a count between the
 * counts the host read before and after the run, into a register that lives
 * in the host's and into one that lives in the frame; into XZR it reads
 * nothing and changes nothing. */
void the_counter_registers_are_the_hosts_inside_the_unit()
{
	struct Operand {
		unsigned rt;
		std::uint32_t consume;
	};
	constexpr std::array operands{
		Operand{5U, 0xaa05'03e0U}, // mov x0, x5
		Operand{24U, mov_x0_x24},
		Operand{31U, add_x0_one},
	};
	for (const auto [rt, consume] : operands) {
		const std::uint32_t frequency = 0xd53b'e000U | rt;
		const auto cpu = state_with(rt == 31U ? 5U : rt, 0x77);
		const std::vector<std::uint32_t> program{add_x0_one, frequency, consume, svc};
		const auto result = compare_case(program, cpu);
		require(result.v2.event == Event::system_call);
		require_v2_ran(result.v2, 4);
		if (rt == 31U) {
			require(result.v2.cpu.registers[5] == 0x77);
		} else {
			require(result.v2.cpu.registers[rt] == host_counter_frequency());
			require(result.v2.cpu.registers[0] == host_counter_frequency());
		}
	}
	/* The count itself: one run, v2 alone, read between two host reads. */
	for (const auto [rt, consume] : operands) {
		for (const std::uint32_t base : {0xd53b'e040U, 0xd53b'e0c0U}) {
			if (base == 0xd53b'e0c0U && !host_has(ArmFeature::ecv))
				continue;
			const std::vector<std::uint32_t> program{
				add_x0_one, base | rt, consume, svc};
			Machine machine{next_generation++, program};
			auto executor = make_executor();
			auto cpu = state_with(rt == 31U ? 5U : rt, 0x77);
			const auto before = host_counter();
			const auto result = run(executor, machine, cpu);
			const auto after = host_counter();
			require(result.event == Event::system_call);
			require_v2_ran(result, 4);
			if (rt == 31U) {
				require(result.cpu.registers[5] == 0x77);
			} else {
				const auto count = result.cpu.registers[rt];
				require(count >= before && count <= after);
				require(result.cpu.registers[0] == count,
					"dependent read missed the live counter value");
			}
		}
	}
	/* The self-synchronized count is an illegal exit without FEAT_ECV. */
	if (!host_has(ArmFeature::ecv)) {
		const auto result = compare_case({0xd53b'e0c5U, svc}, initial_state());
		require(result.v2.event == Event::illegal_instruction && result.v2.executed == 0);
		require( result.v2.v2_counts.units == 1);
	}
}

/* PSTATE.DIT is a byte of CpuState and bit 24 of the register: what a write
 * sets, a read returns, in every direction and register form. */
void dit_round_trips_between_the_register_bit_and_the_state_byte()
{
	const bool has_dit = host_has(ArmFeature::dit);
	const std::uint64_t values[] = {0x0, 0x1, 0x100'0000ULL, 0xfeff'ffffULL,
					0xffff'ffff'ffff'ffffULL, 0x1100'0000ULL};
	for (const unsigned rt : {5U, 24U, 31U}) {
		for (const auto value : values) {
			for (const bool initial : {false, true}) {
				auto cpu = state_with(rt == 31U ? 5U : rt, value);
				cpu.pstate_dit = initial;
				const std::vector<std::uint32_t> program{
					add_x0_one, 0xd51b'42a0U | rt, 0xd53b'42a0U | 6U,
					0xd53b'42a0U | 24U, mov_x0_x24, svc};
				const auto result = compare_case(program, cpu);
				if (!has_dit) {
					require(result.v2.event == Event::illegal_instruction);
					continue;
				}
				const bool bit = rt != 31U && ((value >> 24) & 1U) != 0;
				require(result.v2.event == Event::system_call);
				require(result.v2.cpu.pstate_dit == bit);
				require(result.v2.cpu.registers[6] == (bit ? 0x100'0000ULL : 0));
				require(result.v2.cpu.registers[0] == (bit ? 0x100'0000ULL : 0));
				require_v2_ran(result.v2, 6);
			}
		}
	}
	/* The immediate form writes the low bit of the immediate, and a read
	 * returns the byte the program left. */
	for (const unsigned immediate : {0U, 1U, 2U, 15U}) {
		auto cpu = initial_state();
		cpu.pstate_dit = (immediate & 1U) == 0U;
		const std::vector<std::uint32_t> program{
			add_x0_one, 0xd503'405fU | (immediate << 8), 0xd53b'42a0U | 6U, svc};
		const auto result = compare_case(program, cpu);
		if (!has_dit) {
			require(result.v2.event == Event::illegal_instruction);
			continue;
		}
		require(result.v2.cpu.pstate_dit == ((immediate & 1U) != 0U));
		require(result.v2.cpu.registers[6] == (((immediate & 1U) != 0U) ? 0x100'0000ULL : 0));
		require_v2_ran(result.v2, 4);
	}
}

/* MSR DAIFSet and DAIFClr or and clear the immediate in the byte, where EL0
 * may; where it may not the word is the guest's illegal instruction, reported
 * at the word with the instructions before it retired and nothing for it. */
void daif_moves_the_mask_bits_and_is_illegal_where_el0_may_not_use_it()
{
	for (const bool set : {true, false}) {
		for (unsigned immediate = 0; immediate < 16; ++immediate) {
			for (const unsigned initial : {0x0U, 0x5U, 0xaU, 0xfU}) {
				auto cpu = initial_state();
				cpu.pstate_daif_access = true;
				cpu.pstate_daif = static_cast<std::uint8_t>(initial);
				const std::uint32_t word =
					(set ? 0xd503'40dfU : 0xd503'40ffU) | (immediate << 8);
				const auto result = compare_case({add_x0_one, word, add_x0_one, svc}, cpu);
				require(result.v2.event == Event::system_call);
				require(result.v2.cpu.pstate_daif ==
					(set ? (initial | immediate) : (initial & ~immediate & 0xfU)));
				require_v2_ran(result.v2, 4);
			}
		}
	}
	for (const std::uint32_t word : {0xd503'42dfU, 0xd503'42ffU}) {
		auto cpu = initial_state();
		cpu.pstate_daif_access = false;
		cpu.pstate_daif = 0x3;
		const std::vector<std::uint32_t> program{add_x0_one, add_x0_one, word, add_x0_one, svc};
		const auto result = compare_case(program, cpu);
		require(result.v2.event == Event::illegal_instruction);
		require(result.v2.cpu.pc == code_base + 8U);
		require(result.v2.executed == 2U);
		require(result.v2.cpu.registers[0] == initial_state().registers[0] + 2U);
		require(result.v2.cpu.pstate_daif == 0x3);
		require(result.v2.v2_counts.guest_instructions >= 2);
	}
}

/* SVC resumes after itself and counts; BRK reports at itself and counts; both
 * end their unit, so the words after them are another dispatch's. */
void svc_and_brk_end_the_unit_and_retire_as_the_design_states()
{
	{
		const auto result = compare_case({add_x0_one, svc, add_x0_one}, initial_state());
		require(result.v2.event == Event::system_call);
		require(result.v2.executed == 2U && result.v2.cpu.pc == code_base + 8U);
		require(result.v2.cpu.registers[0] == initial_state().registers[0] + 1U);
		require(result.v2.v2_counts.units == 1);
	}
	{
		const auto result = compare_case({add_x0_one, brk, add_x0_one}, initial_state());
		require(result.v2.event == Event::breakpoint);
		require(result.v2.executed == 2U && result.v2.cpu.pc == code_base + 4U);
		require(result.v2.v2_counts.units == 1);
	}
}

/* The profiles the gated words are checked on: the ones the decision tests
 * use, and the host's with each feature of the gated words taken away. */
[[nodiscard]] std::vector<uml::cpu::HostCapabilities> gated_profiles()
{
	auto profiles = capability_profiles();
	const auto probed = profiles.front();
	for (const auto feature : {ArmFeature::dit, ArmFeature::ecv, ArmFeature::flag_m,
				   ArmFeature::flag_m2, ArmFeature::jscvt, ArmFeature::fcma}) {
		auto host = probed;
		host.supported.reset(static_cast<std::size_t>(feature));
		profiles.push_back(host);
		/* And the host with only that feature. */
		auto only = probed;
		only.supported.reset();
		only.supported.set(static_cast<std::size_t>(feature));
		profiles.push_back(only);
	}
	return profiles;
}

/* Each backend reads a live counter during its own run. */
[[nodiscard]] Result run_gated_counter_word(const std::vector<std::uint32_t> &program,
					   const arm64::CpuState &initial,
					   unsigned rt)
{
	const auto run_counter = [&] {
		Machine machine{next_generation++, program};
		auto executor = make_executor();
		auto cpu = initial;
		const auto before = host_counter();
		auto result = run(executor, machine, cpu);
		const auto after = host_counter();
		const auto count = result.cpu.registers[rt];
		require(count >= before && count <= after);
		return result;
	};

	auto v2 = run_counter();
	require(v2.event == Event::system_call && v2.executed == program.size());
	return v2;
}

/* A word of an extension is lowered exactly where the host has the extension,
 * and where it does not both backends report the word as the guest's illegal
 * instruction (it is the legacy backend's to report). */
void a_word_of_an_extension_is_lowered_where_the_host_has_it_and_illegal_where_not()
{
	struct Gated final {
		std::uint32_t word;
		ArmFeature feature;
		/* The word is a vector word: the host's Advanced SIMD is needed too. */
		bool vector{};
		/* The word is of half precision: and so is the host's FP16. */
		bool half{};
		/* The word is of FlagM2, which the guest is told of only with
		 * FlagM (ID_AA64ISAR0.TS is 2 only where FlagM is): both bits. */
		bool with_flag_m{};
	};
	constexpr unsigned counter_rt = 5U;
	constexpr std::uint32_t cntvctss_x5 = 0xd53b'e0c0U | counter_rt;
	const Gated gated[] = {
		{cfinv, ArmFeature::flag_m},
		{xaflag, ArmFeature::flag_m2, false, false, true},
		{axflag, ArmFeature::flag_m2, false, false, true},
		{rmif(3, 1, 5), ArmFeature::flag_m},
		{setf(false, 3), ArmFeature::flag_m},
		{setf(true, 24), ArmFeature::flag_m},
		{0xd53b'42a0U | 5U, ArmFeature::dit},
		{0xd51b'42a0U | 3U, ArmFeature::dit},
		{0xd503'415fU, ArmFeature::dit},
		{cntvctss_x5, ArmFeature::ecv},
		{0x1e7e'0065U, ArmFeature::jscvt},
		{0x6e82'e420U, ArmFeature::fcma, true},
		{0x6e82'c420U, ArmFeature::fcma, true},
		{0x6f82'1020U, ArmFeature::fcma, true},
		{0x6e42'e420U, ArmFeature::fcma, true, true},
		{0x6e42'c420U, ArmFeature::fcma, true, true},
	};
	const auto real = capability_profiles().front();
	for (const auto &profile : gated_profiles()) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		/* A profile that claims what the machine lacks is a decision to
		 * check and no program to run: the legacy backend would emit the
		 * word the machine cannot execute. */
		const bool runnable = (profile.supported & ~real.supported).none();
		for (const auto &entry : gated) {
			const bool has = profile.has(entry.feature) &&
					 (!entry.with_flag_m || profile.has(ArmFeature::flag_m)) &&
					 (!entry.vector || profile.advanced_simd) &&
					 (!entry.half || profile.fp16);
			require(v2::lowers(entry.word) == has);
			if (!runnable)
				continue;
			const auto cpu = initial_state();
			const std::vector<std::uint32_t> program{add_x0_one, entry.word, svc};
			if (!has) {
				/* Gadgets provides some of these extensions in software.
				 * The forced JIT profile must run only the ADD prefix. */
				Machine machine{next_generation++, program};
				auto executor = make_executor();
				auto state = cpu;
				const auto result = run(executor, machine, state);
				auto expected = cpu.registers;
				++expected[0];
				require(result.event == Event::illegal_instruction);
				require(result.executed == 1U && state.pc == code_base + 4U);
				require(state.registers == expected && state.nzcv == cpu.nzcv);
				require(result.v2_counts.units == 2);
			} else {
				const auto result = entry.word == cntvctss_x5
					? run_gated_counter_word(program, cpu, counter_rt)
					: compare_case(program, cpu).v2;
				require_v2_ran(result, 3);
			}
		}
	}
}

/* FEAT_CSSC. Where the host has the extension a unit runs the host's own word;
 * where it does not (this machine's case) v2 lowers the word itself. Either
 * way the guest's registers and flags are the architecture's. */
enum class Cssc : unsigned {
	count_trailing_zeros,
	population_count,
	absolute_value,
	signed_maximum,
	unsigned_maximum,
	signed_minimum,
	unsigned_minimum,
};

struct CsscWord final {
	Cssc operation{};
	bool wide{};
	bool immediate{};
	unsigned rd{}, rn{}, rm{}, imm8{};
};

[[nodiscard]] constexpr std::uint32_t encode(const CsscWord &word)
{
	const std::uint32_t sf = word.wide ? 0x8000'0000U : 0U;
	const std::uint32_t registers = (word.rn << 5) | word.rd;
	switch (word.operation) {
	case Cssc::count_trailing_zeros:
		return sf | 0x5ac0'1800U | registers;
	case Cssc::population_count:
		return sf | 0x5ac0'1c00U | registers;
	case Cssc::absolute_value:
		return sf | 0x5ac0'2000U | registers;
	default:
		break;
	}
	/* SMAX, UMAX, SMIN, UMIN. */
	const auto extremum = static_cast<unsigned>(word.operation) - 3U;
	if (word.immediate)
		return sf | 0x11c0'0000U | (extremum << 18) | (word.imm8 << 10) | registers;
	return sf | 0x1ac0'6000U | (word.rm << 16) | (extremum << 10) | registers;
}

/* The pseudocode of the instructions: the operands at the width of the word,
 * the immediate of SMAX and SMIN signed and of UMAX and UMIN unsigned. */
[[nodiscard]] std::uint64_t cssc_result(const CsscWord &word, std::uint64_t a,
					std::uint64_t b)
{
	const unsigned bits = word.wide ? 64U : 32U;
	const std::uint64_t mask = word.wide ? ~0ULL : 0xffff'ffffULL;
	const auto signed_of = [&](std::uint64_t value) {
		return word.wide ? static_cast<std::int64_t>(value)
				 : std::int64_t{static_cast<std::int32_t>(value)};
	};
	a &= mask;
	if (word.immediate) {
		const bool is_signed = word.operation == Cssc::signed_maximum ||
				       word.operation == Cssc::signed_minimum;
		b = is_signed ? static_cast<std::uint64_t>(
					std::int64_t{static_cast<std::int8_t>(word.imm8)})
			      : word.imm8;
	}
	b &= mask;
	switch (word.operation) {
	case Cssc::count_trailing_zeros: {
		unsigned count = 0;
		while (count < bits && ((a >> count) & 1U) == 0U)
			++count;
		return count;
	}
	case Cssc::population_count: {
		unsigned count = 0;
		for (unsigned bit = 0; bit < bits; ++bit)
			count += (a >> bit) & 1U;
		return count;
	}
	case Cssc::absolute_value: {
		const auto value = signed_of(a);
		const auto magnitude = value < 0 ? 0ULL - static_cast<std::uint64_t>(value)
						 : static_cast<std::uint64_t>(value);
		return magnitude & mask;
	}
	case Cssc::signed_maximum:
		return signed_of(a) >= signed_of(b) ? a : b;
	case Cssc::unsigned_maximum:
		return a >= b ? a : b;
	case Cssc::signed_minimum:
		return signed_of(a) <= signed_of(b) ? a : b;
	case Cssc::unsigned_minimum:
		return a <= b ? a : b;
	}
	return 0;
}

/* One word between lowered words: the destination holds the architecture's
 * result, the flags are what they were, and no other register changed. */
void check_cssc(const CsscWord &word, std::uint64_t a, std::uint64_t b, std::uint32_t nzcv)
{
	auto cpu = initial_state();
	cpu.nzcv = nzcv;
	if (word.rn != 31U)
		cpu.registers[word.rn] = a;
	if (!word.immediate && word.rm != 31U)
		cpu.registers[word.rm] = b;
	const std::uint64_t first = word.rn == 31U ? 0U : cpu.registers[word.rn];
	const std::uint64_t second = word.immediate || word.rm == 31U ? 0U : cpu.registers[word.rm];
	const auto expected = cssc_result(word, first, second);
	const auto before = cpu;
	const auto result = compare_case({add_x0_one, encode(word), svc}, cpu);
	require(result.v2.event == Event::system_call);
	require_v2_ran(result.v2, 3);
	require(static_cast<std::uint32_t>(result.v2.cpu.nzcv) == nzcv);
	for (unsigned reg = 0; reg < 31; ++reg) {
		std::uint64_t wanted = before.registers[reg];
		if (reg == 0U)
			wanted += 1U;
		if (reg == word.rd)
			wanted = expected;
		if (result.v2.cpu.registers[reg] != wanted)
			std::fprintf(stderr,
				     "cssc %08x x%u: %016llx, wanted %016llx (a %016llx b %016llx)\n",
				     encode(word), reg,
				     static_cast<unsigned long long>(result.v2.cpu.registers[reg]),
				     static_cast<unsigned long long>(wanted),
				     static_cast<unsigned long long>(first),
				     static_cast<unsigned long long>(second));
		require(result.v2.cpu.registers[reg] == wanted);
	}
}

constexpr std::uint64_t cssc_values[] = {
	0x0, 0x1, 0x2, 0x3, 0x7f, 0x80, 0xff, 0x100, 0x7fff'ffffULL, 0x8000'0000ULL,
	0xffff'ffffULL, 0x1'0000'0000ULL, 0xdead'beef'0000'0005ULL,
	0x7fff'ffff'ffff'ffffULL, 0x8000'0000'0000'0000ULL, 0xffff'ffff'ffff'ffffULL,
	0xffff'ffff'ffff'ff80ULL, 0x8000'0000'0000'0001ULL};

/* CTZ, CNT and ABS at both widths, with a source and a destination in the
 * host's registers, in the frame, the same, and the zero register. */
void ctz_cnt_and_abs_give_the_architectures_result()
{
	constexpr std::pair<unsigned, unsigned> registers[] = {
		{5, 3}, {5, 5}, {24, 3}, {3, 24}, {24, 24}, {31, 3}, {5, 31}, {24, 31}};
	unsigned index = 0;
	for (const auto operation :
	     {Cssc::count_trailing_zeros, Cssc::population_count, Cssc::absolute_value})
		for (const bool wide : {false, true})
			for (const auto [rd, rn] : registers)
				for (const auto value : cssc_values)
					check_cssc({.operation = operation, .wide = wide, .rd = rd, .rn = rn},
						   value, 0, (index++ % 16U) << 28);
}

constexpr std::uint64_t pair_values[] = {
	0x0, 0x1, 0x5, 0x7f, 0x80, 0xff, 0x7fff'ffffULL, 0x8000'0000ULL, 0xffff'ffffULL,
	0x1'0000'0005ULL, 0x8000'0000'0000'0000ULL, 0xffff'ffff'ffff'ffffULL};

/* SMAX, UMAX, SMIN and UMIN (register) for every pair of values, at both
 * widths (the W form compares the low halves: 0x1'0000'0005 and 5 are equal). */
void the_extrema_of_two_registers_give_the_architectures_result()
{
	unsigned index = 0;
	for (const auto operation : {Cssc::signed_maximum, Cssc::unsigned_maximum,
				     Cssc::signed_minimum, Cssc::unsigned_minimum})
		for (const bool wide : {false, true})
			for (const auto a : pair_values)
				for (const auto b : pair_values)
					check_cssc({.operation = operation, .wide = wide, .rd = 5, .rn = 3, .rm = 4},
						   a, b, (index++ % 16U) << 28);
}

/* The same words with their three registers in every place the host and the
 * frame hold a register, aliased and as the zero register. */
void the_extrema_keep_their_operands_when_the_registers_alias_or_live_in_the_frame()
{
	constexpr unsigned triples[][3] = {{5, 3, 4},   {5, 5, 4},    {5, 3, 5},    {5, 5, 5},
					   {24, 3, 4},  {24, 24, 4},  {24, 3, 24},  {24, 24, 24},
					   {5, 24, 25}, {24, 25, 23}, {31, 3, 4},   {5, 31, 4},
					   {5, 3, 31},  {3, 31, 31}};
	constexpr std::uint64_t values[] = {0x1, 0xffff'ffff'ffff'ffffULL, 0x1'0000'0005ULL, 0x8000'0000ULL};
	unsigned index = 0;
	for (const auto operation : {Cssc::signed_maximum, Cssc::unsigned_maximum,
				     Cssc::signed_minimum, Cssc::unsigned_minimum})
		for (const bool wide : {false, true})
			for (const auto &triple : triples)
				for (const auto a : values)
					for (const auto b : values)
						check_cssc({.operation = operation, .wide = wide,
							    .rd = triple[0], .rn = triple[1], .rm = triple[2]},
							   a, b, (index++ % 16U) << 28);
}

/* The extrema compare, and the guest's flags are the same after them whatever
 * they were before, for each of the sixteen states and both outcomes. */
void the_extrema_leave_every_flag_state_as_it_was()
{
	constexpr std::pair<std::uint64_t, std::uint64_t> pairs[] = {
		{1, 2}, {2, 1}, {5, 5}, {0x8000'0000ULL, 1}, {1, 0xffff'ffff'ffff'ffffULL}};
	for (std::uint32_t state = 0; state < 16; ++state)
		for (const auto operation : {Cssc::signed_maximum, Cssc::unsigned_maximum,
					     Cssc::signed_minimum, Cssc::unsigned_minimum})
			for (const bool wide : {false, true})
				for (const auto &[a, b] : pairs) {
					check_cssc({.operation = operation, .wide = wide, .rd = 5, .rn = 3, .rm = 4},
						   a, b, state << 28);
					check_cssc({.operation = operation, .wide = wide, .immediate = true,
						    .rd = 24, .rn = 3, .imm8 = 0x80},
						   a, b, state << 28);
				}
}

/* The immediate forms: SMAX and SMIN read it as signed (0x80 is -128 and 0xff is
 * -1), UMAX and UMIN as unsigned (0xff is 255), at both widths. */
void the_extrema_with_an_immediate_give_the_architectures_result()
{
	constexpr std::pair<unsigned, unsigned> registers[] = {
		{5, 3}, {5, 5}, {24, 24}, {24, 3}, {5, 24}, {5, 31}, {31, 3}, {3, 31}};
	constexpr std::uint64_t values[] = {
		0x0, 0x1, 0x7f, 0x80, 0xff, 0x7fff'ffffULL, 0x8000'0000ULL,
		0xffff'ffff'ffff'ff80ULL, 0xffff'ffff'ffff'ffffULL};
	unsigned index = 0;
	for (const auto operation : {Cssc::signed_maximum, Cssc::unsigned_maximum,
				     Cssc::signed_minimum, Cssc::unsigned_minimum})
		for (const bool wide : {false, true})
			for (const unsigned imm8 : {0x0U, 0x1U, 0x7fU, 0x80U, 0xffU})
				for (const auto [rd, rn] : registers)
					for (const auto value : values)
						check_cssc({.operation = operation, .wide = wide,
							    .immediate = true, .rd = rd, .rn = rn,
							    .imm8 = imm8},
							   value, 0, (index++ % 16U) << 28);
}

/* A host with the extension runs its own word, with the registers of the unit
 * substituted; a host without it runs no word of the extension: v2 emits the
 * integer sequences instead. A word is lowered either way. */
void a_host_with_the_extension_runs_its_own_word_and_one_without_runs_none()
{
	auto with = capability_profiles().front();
	with.cssc = true;
	with.supported.set(static_cast<std::size_t>(ArmFeature::cssc));
	auto without = with;
	without.cssc = false;
	without.supported.reset(static_cast<std::size_t>(ArmFeature::cssc));
	const CsscWord words[] = {
		{.operation = Cssc::count_trailing_zeros, .wide = true, .rd = 5, .rn = 3},
		{.operation = Cssc::population_count, .rd = 5, .rn = 3},
		{.operation = Cssc::absolute_value, .wide = true, .rd = 5, .rn = 3},
		{.operation = Cssc::signed_maximum, .wide = true, .rd = 5, .rn = 3, .rm = 4},
		{.operation = Cssc::unsigned_minimum, .rd = 5, .rn = 3, .rm = 4},
		{.operation = Cssc::signed_minimum, .wide = true, .immediate = true, .rd = 5, .rn = 3, .imm8 = 0x80},
		{.operation = Cssc::unsigned_maximum, .immediate = true, .rd = 5, .rn = 3, .imm8 = 0xff},
	};
	constexpr std::uint64_t pc = 0x4f00'0000;
	for (const auto &word : words) {
		const auto guest = encode(word);
		const auto lowered = [&](const uml::cpu::HostCapabilities &profile) {
			const uml::cpu::HostCapabilitiesScope scope{profile};
			require(v2::lowers(guest));
			const std::vector<std::uint32_t> program{guest};
			v2::UnitBuilder unit{pc, program.size()};
			v2::lower_unit(unit, program);
			require(unit.ok());
			const auto emitted = unit.words();
			return std::vector<std::uint32_t>(emitted.begin(), emitted.end());
		};
		const auto native = lowered(with);
		require(std::count(native.begin(), native.end(), guest) == 1,
			"the host's own word is not in the unit");
		const auto emulated = lowered(without);
		for (const auto emitted : emulated)
			require(!v2::decode_cssc(emitted).has_value(),
				"a word of the extension is in the unit of a host without it");
		require(emulated.size() > native.size());
	}
	/* A destination that is the zero register is no work at all: the unit of
	 * the word holds only what every unit does, whichever the operation. */
	const auto size_of = [&](std::uint32_t guest) {
		const uml::cpu::HostCapabilitiesScope scope{without};
		const std::vector<std::uint32_t> program{guest};
		v2::UnitBuilder unit{pc, program.size()};
		v2::lower_unit(unit, program);
		require(unit.ok());
		return unit.words().size();
	};
	std::size_t fixed = 0;
	for (const auto operation : {Cssc::count_trailing_zeros, Cssc::population_count,
				     Cssc::absolute_value, Cssc::signed_maximum,
				     Cssc::unsigned_minimum})
		for (const bool immediate : {false, true}) {
			if (immediate && operation <= Cssc::absolute_value)
				continue;
			CsscWord word{.operation = operation, .wide = true, .immediate = immediate,
				      .rd = 31, .rn = 24, .rm = 3, .imm8 = 0x7f};
			const auto size = size_of(encode(word));
			if (fixed == 0)
				fixed = size;
			require(size == fixed, "a write to the zero register left code behind");
			word.rd = 5;
			require(size_of(encode(word)) > fixed);
		}
}

/* A word is the extension's exactly where the encoding is: the neighbours the
 * architecture leaves unallocated, and the flag-setting class they sit in,
 * are not lowered. */
void the_neighbours_of_the_extension_are_not_lowered()
{
	auto profiles = capability_profiles();
	auto claiming = profiles.front();
	claiming.cssc = true;
	claiming.supported.set(static_cast<std::size_t>(ArmFeature::cssc));
	profiles.push_back(claiming);
	for (const auto &profile : profiles) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		for (const std::uint32_t word : {
			     0x5ac0'2400U | 5U | (3U << 5),  // the one-source operation after ABS
			     0x5ac0'1800U | 5U | (3U << 5) | (1U << 16), // opcode2 not zero
			     0x3ac0'6000U | 5U | (3U << 5) | (4U << 16), // S set
			     0x1ac0'7000U | 5U | (3U << 5) | (4U << 16), // 0111 in bits 15:12
			     0x11c0'0000U | (1U << 20) | 5U | (3U << 5), // immediate form, bit 20
			     0x31c0'0000U | 5U | (3U << 5),              // S set
			     0x51c0'0000U | 5U | (3U << 5),              // op set
		     })
			require(!v2::lowers(word) && !v2::decode_cssc(word).has_value(),
				"an unallocated neighbour of the extension is lowered");
	}
	/* The reserved forms of FCADD and FCMLA: a half-precision size of none,
	 * the double with a half-width vector, the single by element with a half
	 * vector or with L set. */
	for (const auto &profile : profiles) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		for (const std::uint32_t word :
		     {0x6e02'e420U, 0x6e02'c420U, 0x2ec2'e420U, 0x2ec2'c420U, 0x2f82'1020U,
		      0x6fa2'1020U})
			require(!v2::lowers(word), "a reserved complex word is lowered");
	}
	/* And the allocated words are lowered on every profile. */
	for (const auto &profile : profiles) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		for (const std::uint32_t word : {0xdac0'1860U, 0x5ac0'1c60U, 0xdac0'2060U,
						 0x9ac4'6060U, 0x1ac4'6c60U, 0x91cf'ffffU})
			require(v2::lowers(word));
	}
}

/* FJCVTZS: ECMAScript's ToInt32 of a double, and the flags the instruction
 * defines (N, C and V clear, Z set when the conversion was exact). */
struct Js final {
	std::uint32_t result;
	/* The flags are the instruction's definition for an operand of the
	 * 32-bit range; outside it the row compares the two backends alone. */
	bool flags_known;
	bool exact;
};

[[nodiscard]] Js javascript_to_int32(double value)
{
	if (std::isnan(value) || std::isinf(value))
		return {0, true, false};
	const double truncated = std::trunc(value);
	const double wrapped = std::fmod(truncated, 4294967296.0);
	const auto integer = static_cast<std::int64_t>(wrapped);
	const bool in_range = truncated >= -2147483648.0 && truncated <= 2147483647.0;
	/* Z says the double is exactly the integer: minus zero is not (the
	 * result is +0 and the sign is lost), which is what a JavaScript engine
	 * tests the flag for. */
	const bool exact = truncated == value && !(value == 0.0 && std::signbit(value));
	return {static_cast<std::uint32_t>(integer), in_range, exact};
}

constexpr std::uint64_t doubles[] = {
	0x0000'0000'0000'0000ULL, 0x8000'0000'0000'0000ULL, 0x3ff0'0000'0000'0000ULL,
	0xbff0'0000'0000'0000ULL, 0x3fe0'0000'0000'0000ULL, 0xbfe0'0000'0000'0000ULL,
	0x400e'0000'0000'0000ULL, 0xc00e'0000'0000'0000ULL,
	0x41df'ffff'ffc0'0000ULL, /* 2147483647.0 */
	0x41e0'0000'0000'0000ULL, /* 2147483648.0 */
	0xc1e0'0000'0000'0000ULL, /* -2147483648.0 */
	0xc1e0'0000'0020'0000ULL, /* -2147483649.0 */
	0x41f0'0000'0140'0000ULL, /* 4294967301.0 */
	0x4202'a05f'2010'0000ULL, /* 10000000000.5 */
	0x43e0'0000'0000'0000ULL, /* 2^63 */
	0x7e37'e43c'8800'759cULL, /* 1e300 */
	0x7ff8'0000'0000'0000ULL, 0x7ff0'0000'0000'0000ULL, 0xfff0'0000'0000'0000ULL,
	0x0000'0000'0000'0001ULL, /* the smallest subnormal */
	0x000f'ffff'ffff'ffffULL, /* the largest subnormal */
	0x8000'0000'0000'0001ULL, 0x0000'0100'0000'0000ULL};

/* FJCVTZS Wd, Dn on the two settings of the host characterization: a host
 * whose word sets the flags wrongly for a subnormal gets the unit's
 * correction, and one whose word does not gets none; the guest sees the
 * instruction's definition either way. */
void fjcvtzs_gives_the_javascript_conversion_and_its_flags()
{
	for (const bool correct : {false, true}) {
		auto profile = capability_profiles().front();
		profile.jscvt_subnormal_flags_correct = correct;
		const uml::cpu::HostCapabilitiesScope scope{profile};
		if (!profile.has(ArmFeature::jscvt))
			continue;
		for (const unsigned rd : {5U, 24U, 31U}) {
			for (const auto bits : doubles) {
				auto cpu = fp_state(0);
				cpu.registers[5] = 0x1234;
				std::memcpy(cpu.vectors[3].bytes.data(), &bits, sizeof(bits));
				double value;
				std::memcpy(&value, &bits, sizeof(value));
				const auto js = javascript_to_int32(value);
				const std::uint32_t fjcvtzs = 0x1e7e'0060U | rd;
				const auto result = compare_case({add_x0_one, fjcvtzs, mrs_nzcv_x0 | 7U, svc}, cpu);
				require(result.v2.event == Event::system_call);
				require_v2_ran(result.v2, 4);
				if (rd != 31U)
					require(result.v2.cpu.registers[rd] == js.result);
				else
					require(result.v2.cpu.registers[5] == 0x1234);
				const auto flags = static_cast<std::uint32_t>(result.v2.cpu.registers[7]);
				require((flags & 0xb000'0000U) == 0);
				if (js.flags_known && ((flags >> 30) & 1U) != (js.exact ? 1U : 0U))
					std::fprintf(stderr,
						     "fjcvtzs of %016llx: flags %08x, correct %d rd %u\n",
						     static_cast<unsigned long long>(bits), flags,
						     correct, rd);
				if (js.flags_known)
					require(((flags >> 30) & 1U) == (js.exact ? 1U : 0U));
			}
		}
	}
}

/* FJCVTZS with FPCR.FZ set: a subnormal operand is read as a zero of its own
 * sign, so the result is 0, Z is the flag of that zero (clear for minus zero),
 * and FPSR.IDC is set. Every other operand converts as with FZ clear, and
 * neither the rounding mode nor a sticky flag already in FPSR changes the
 * conversion, on a host whose word is right and one whose word needs the
 * correction. */
void fjcvtzs_under_flush_to_zero_reads_a_subnormal_as_zero()
{
	constexpr std::uint32_t flush_to_zero = 0x0100'0000U;
	constexpr std::uint32_t denormal_flag = 0x80U;
	/* The flags of an exception that FJCVTZS raises: Invalid Operation,
	 * Inexact and Input Denormal. */
	constexpr std::uint32_t raised = 0x91U;
	for (const bool correct : {false, true}) {
		auto profile = capability_profiles().front();
		/* A host whose word sets Z for a flushed subnormal needs the unit's
		 * correction; a profile that claims its word is right is a claim
		 * such a machine cannot meet, and there is no program to run. */
		if (correct && !profile.jscvt_subnormal_flags_correct)
			continue;
		profile.jscvt_subnormal_flags_correct = correct;
		const uml::cpu::HostCapabilitiesScope scope{profile};
		if (!profile.has(ArmFeature::jscvt))
			continue;
		for (const std::uint32_t rounding : {0U, 1U, 2U, 3U}) {
			for (const std::uint32_t sticky : {0U, 0x9fU}) {
				for (const auto bits : doubles) {
					const bool subnormal = ((bits >> 52) & 0x7ffU) == 0U &&
							       (bits & 0x000f'ffff'ffff'ffffULL) != 0U;
					const auto fpcr = flush_to_zero | (rounding << 22);
					/* The software engine's definition. */
					const auto reference =
						uml::cpu::arm64::detail::convert_floating_to_javascript_integer(
							bits, fpcr);
					auto cpu = fp_state(fpcr, sticky);
					cpu.registers[5] = 0x1234;
					std::memcpy(cpu.vectors[3].bytes.data(), &bits, sizeof(bits));
					const auto result = compare_case({add_x0_one, 0x1e7e'0065U,
								  mrs_nzcv_x0 | 7U, svc}, cpu);
					require(result.v2.event == Event::system_call);
					require_v2_ran(result.v2, 4);
					require(result.v2.cpu.registers[5] == reference.value);
					const auto flags = static_cast<std::uint32_t>(result.v2.cpu.registers[7]);
					require((flags & 0xb000'0000U) == 0);
					require(((flags >> 30) & 1U) == (reference.sets_z ? 1U : 0U));
					/* The flushed operand is the one that sets IDC, and the
					 * flags that were set stay set. */
					require(((result.v2.cpu.fpsr & denormal_flag) != 0U) ==
						(subnormal || (sticky & denormal_flag) != 0U));
					require((result.v2.cpu.fpsr & raised) ==
						((sticky | reference.exceptions) & raised));
				}
			}
		}
	}
}

/* The correction is in the unit exactly where the host needs it. */
void the_subnormal_correction_is_emitted_only_for_a_host_that_needs_it()
{
	constexpr std::uint64_t pc = 0x4f00'0000;
	const auto size_of = [&](bool correct, std::uint32_t word) {
		auto profile = capability_profiles().front();
		profile.jscvt_subnormal_flags_correct = correct;
		const uml::cpu::HostCapabilitiesScope scope{profile};
		const std::vector<std::uint32_t> program{word};
		v2::UnitBuilder unit{pc, program.size()};
		v2::lower_unit(unit, program);
		require(unit.ok());
		return unit.words().size();
	};
	if (!capability_profiles().front().has(ArmFeature::jscvt))
		return;
	for (const std::uint32_t word : {0x1e7e'0065U, 0x1e7e'0078U, 0x1e7e'007fU})
		require(size_of(false, word) > size_of(true, word),
			"the host that needs the correction got none");
	require(size_of(true, 0x1e7e'0065U) == size_of(true, 0x1e7e'0062U));
	/* The correction: the source's bits in an integer register, its
	 * exponent, a branch past it for a normal number, its fraction, a branch
	 * past it for zero, and the flags cleared; and nothing of it on a host
	 * whose word is right. */
	const auto words_of = [&](bool correct, std::uint32_t word) {
		auto profile = capability_profiles().front();
		profile.jscvt_subnormal_flags_correct = correct;
		const uml::cpu::HostCapabilitiesScope scope{profile};
		const std::vector<std::uint32_t> program{word};
		v2::UnitBuilder unit{pc, program.size()};
		v2::lower_unit(unit, program);
		require(unit.ok());
		const auto emitted = unit.words();
		return std::vector<std::uint32_t>(emitted.begin(), emitted.end());
	};
	const auto count_of = [](const std::vector<std::uint32_t> &words, std::uint32_t mask,
				 std::uint32_t value) {
		return std::count_if(words.begin(), words.end(),
				     [&](std::uint32_t word) { return (word & mask) == value; });
	};
	const auto corrected = words_of(false, 0x1e7e'0065U);
	const auto right = words_of(true, 0x1e7e'0065U);
	require(count_of(corrected, 0xffff'ffffU, 0xd51b'421fU) == 1);       // msr nzcv, xzr
	require(count_of(corrected, 0xffff'fc00U, 0x9e66'0000U) == 1);       // fmov x, d
	require(count_of(corrected, 0xffff'fc00U, 0xd374'f800U) == 1);       // ubfx #52, #11
	require(count_of(corrected, 0xffff'fc00U, 0xd374'cc00U) == 1);       // lsl #12
	require(count_of(corrected, 0xff00'0000U, 0xb500'0000U) >= 1);       // cbnz
	require(count_of(corrected, 0xff00'0000U, 0xb400'0000U) >= 1);       // cbz
	require(count_of(right, 0xffff'ffffU, 0xd51b'421fU) == 0);
	require(count_of(right, 0xffff'fc00U, 0x9e66'0000U) == 0);
	/* The host's own word is in both. */
	require(count_of(corrected, 0xffff'ffffU, 0x1e7e'0065U) == 1);
	require(count_of(right, 0xffff'ffffU, 0x1e7e'0065U) == 1);
}

/* FCADD and FCMLA: the complex arithmetic the instruction defines, over
 * integers small enough that every width computes them exactly. */
enum class ComplexOp { add, multiply_accumulate };

struct ComplexCase final {
	ComplexOp operation;
	/* The rotation in units of 90 degrees (FCADD has 1 and 3). */
	unsigned rotation;
	bool by_element;
	/* The pair of the multiplier that every pair of the vector uses. */
	unsigned index;
	bool full;
	/* 1 half, 2 single, 3 double. */
	unsigned size;
};

[[nodiscard]] std::uint32_t complex_word(const ComplexCase &c, unsigned rd,
					 unsigned rn, unsigned rm)
{
	const std::uint32_t common = (c.full ? 0x4000'0000U : 0U) | (c.size << 22) |
				     (rn << 5) | rd;
	if (c.by_element) {
		const unsigned h = c.size == 1U ? (c.index >> 1) & 1U : c.index & 1U;
		const unsigned l = c.size == 1U ? c.index & 1U : 0U;
		return 0x2f00'1000U | common | (l << 21) | ((rm >> 4) << 20) |
		       ((rm & 15U) << 16) | (c.rotation << 13) | (h << 11);
	}
	if (c.operation == ComplexOp::add)
		return 0x2e00'e400U | common | (rm << 16) | ((c.rotation == 3U ? 1U : 0U) << 12);
	return 0x2e00'c400U | common | (rm << 16) | (c.rotation << 11);
}

using Vector16 = std::array<std::byte, 16>;

template <typename T>
[[nodiscard]] Vector16 complex_result(const ComplexCase &c, const Vector16 &d,
				      const Vector16 &n, const Vector16 &m)
{
	constexpr std::size_t per_vector = 16 / sizeof(T);
	const std::size_t lanes = c.full ? per_vector : per_vector / 2;
	std::array<T, per_vector> dd{}, nn{}, mm{}, rr{};
	std::memcpy(dd.data(), d.data(), 16);
	std::memcpy(nn.data(), n.data(), 16);
	std::memcpy(mm.data(), m.data(), 16);
	for (std::size_t pair = 0; pair < lanes / 2; ++pair) {
		const T nre = nn[2 * pair], nim = nn[2 * pair + 1];
		const std::size_t multiplier = c.by_element ? c.index : pair;
		const T mre = mm[2 * multiplier], mim = mm[2 * multiplier + 1];
		T re = dd[2 * pair], im = dd[2 * pair + 1];
		if (c.operation == ComplexOp::add) {
			if (c.rotation == 1U) {
				re = static_cast<T>(nre - mim);
				im = static_cast<T>(nim + mre);
			} else {
				re = static_cast<T>(nre + mim);
				im = static_cast<T>(nim - mre);
			}
		} else {
			switch (c.rotation) {
			case 0:
				re = static_cast<T>(re + nre * mre);
				im = static_cast<T>(im + nre * mim);
				break;
			case 1:
				re = static_cast<T>(re - nim * mim);
				im = static_cast<T>(im + nim * mre);
				break;
			case 2:
				re = static_cast<T>(re - nre * mre);
				im = static_cast<T>(im - nre * mim);
				break;
			default:
				re = static_cast<T>(re + nim * mim);
				im = static_cast<T>(im - nim * mre);
				break;
			}
		}
		rr[2 * pair] = re;
		rr[2 * pair + 1] = im;
	}
	Vector16 result{};
	std::memcpy(result.data(), rr.data(), 16);
	return result;
}

template <typename T>
void put_small_integers(Vector16 &vector, int seed)
{
	std::array<T, 16 / sizeof(T)> lanes{};
	for (std::size_t lane = 0; lane < lanes.size(); ++lane)
		lanes[lane] = static_cast<T>(((static_cast<int>(lane) * 7 + seed * 3) % 9) - 4);
	std::memcpy(vector.data(), lanes.data(), 16);
}

template <typename T>
void check_complex(const ComplexCase &c)
{
	const unsigned rd = 0, rn = 1, rm = 2;
	auto cpu = fp_state(0);
	Vector16 d{}, n{}, m{};
	put_small_integers<T>(d, 1);
	put_small_integers<T>(n, 2);
	put_small_integers<T>(m, 5);
	std::memcpy(cpu.vectors[rd].bytes.data(), d.data(), 16);
	std::memcpy(cpu.vectors[rn].bytes.data(), n.data(), 16);
	std::memcpy(cpu.vectors[rm].bytes.data(), m.data(), 16);
	const auto word = complex_word(c, rd, rn, rm);
	const auto expected = complex_result<T>(c, d, n, m);
	const auto result = compare_case({add_x0_one, word, svc}, cpu);
	require(result.v2.event == Event::system_call);
	require_v2_ran(result.v2, 3);
	Vector16 got{};
	std::memcpy(got.data(), result.v2.cpu.vectors[rd].bytes.data(), 16);
	if (got != expected)
		std::fprintf(stderr, "complex word %08x\n", word);
	require(got == expected);
	for (const unsigned reg : {rn, rm})
		require(std::memcmp(result.v2.cpu.vectors[reg].bytes.data(),
				    reg == rn ? n.data() : m.data(), 16) == 0);
}

void fcadd_and_fcmla_give_the_complex_arithmetic()
{
	if (!host_has(ArmFeature::fcma))
		return;
	for (const bool full : {false, true}) {
		for (const unsigned size : {2U, 3U}) {
			if (size == 3U && !full)
				continue;
			const auto run = [&](const ComplexCase &c) {
				if (size == 2U)
					check_complex<float>(c);
				else
					check_complex<double>(c);
			};
			for (const unsigned rotation : {1U, 3U})
				run({ComplexOp::add, rotation, false, 0, full, size});
			for (const unsigned rotation : {0U, 1U, 2U, 3U})
				run({ComplexOp::multiply_accumulate, rotation, false, 0, full, size});
		}
		if (host_has(ArmFeature::fp16)) {
			for (const unsigned rotation : {1U, 3U})
				check_complex<_Float16>({ComplexOp::add, rotation, false, 0, full, 1});
			for (const unsigned rotation : {0U, 1U, 2U, 3U})
				check_complex<_Float16>(
					{ComplexOp::multiply_accumulate, rotation, false, 0, full, 1});
		}
	}
	/* By element: the one pair of the multiplier, for every pair. */
	for (const unsigned rotation : {0U, 1U, 2U, 3U}) {
		for (const unsigned index : {0U, 1U})
			check_complex<float>({ComplexOp::multiply_accumulate, rotation, true, index, true, 2});
		if (host_has(ArmFeature::fp16))
			for (const unsigned index : {0U, 1U, 2U, 3U})
				check_complex<_Float16>(
					{ComplexOp::multiply_accumulate, rotation, true, index, true, 1});
		if (host_has(ArmFeature::fp16))
			for (const unsigned index : {0U, 1U})
				check_complex<_Float16>(
					{ComplexOp::multiply_accumulate, rotation, true, index, false, 1});
	}
}

/* The lanes of the special-value rows of FCADD and FCMLA: the zeros, an
 * ordinary pair, quiet and signalling NaNs (one with a payload, one
 * negative), the infinities, a subnormal and the largest normal number, for
 * the lane width of `size` (1 half, 2 single, 3 double). */
[[nodiscard]] std::vector<std::uint64_t> special_lanes(unsigned size)
{
	switch (size) {
	case 3:
		return {0x0000'0000'0000'0000ULL, 0x8000'0000'0000'0000ULL, 0x3ff0'0000'0000'0000ULL,
			0xbff8'0000'0000'0000ULL, 0x7ff8'0000'0000'0000ULL, 0x7ff8'0000'0000'0abcULL,
			0x7ff0'0000'0000'0001ULL, 0xfff0'0000'0000'0001ULL, 0x7ff0'0000'0000'0000ULL,
			0xfff0'0000'0000'0000ULL, 0x0000'0000'0000'0001ULL, 0x7fef'ffff'ffff'ffffULL,
			0x4008'0000'0000'0000ULL};
	case 2:
		return {0x0000'0000U, 0x8000'0000U, 0x3f80'0000U, 0xbfc0'0000U, 0x7fc0'0000U,
			0x7fc0'0abcU, 0x7f80'0001U, 0xff80'0001U, 0x7f80'0000U, 0xff80'0000U,
			0x0000'0001U, 0x7f7f'ffffU, 0x4040'0000U};
	default:
		return {0x0000U, 0x8000U, 0x3c00U, 0xbe00U, 0x7e00U, 0x7e55U, 0x7c01U,
			0xfc01U, 0x7c00U, 0xfc00U, 0x0001U, 0x7bffU, 0x4200U};
	}
}

[[nodiscard]] unsigned lane_bytes(unsigned size)
{
	return size == 3U ? 8U : size == 2U ? 4U : 2U;
}

[[nodiscard]] Vector16 special_vector(unsigned size, std::size_t start, std::size_t stride)
{
	const auto pool = special_lanes(size);
	const auto bytes = lane_bytes(size);
	Vector16 vector{};
	for (std::size_t lane = 0; lane < 16U / bytes; ++lane) {
		const auto bits = pool[(start + lane * stride) % pool.size()];
		std::memcpy(vector.data() + lane * bytes, &bits, bytes);
	}
	return vector;
}

[[nodiscard]] Vector16 lanes_of(unsigned size, std::initializer_list<std::uint64_t> bits)
{
	const auto bytes = lane_bytes(size);
	Vector16 vector{};
	std::size_t lane = 0;
	for (const auto value : bits) {
		std::memcpy(vector.data() + lane * bytes, &value, bytes);
		++lane;
	}
	return vector;
}

[[nodiscard]] std::uint64_t lane_of(const arm64::CpuState &cpu, unsigned reg, unsigned size,
				    std::size_t lane)
{
	std::uint64_t bits = 0;
	std::memcpy(&bits, cpu.vectors[reg].bytes.data() + lane * lane_bytes(size), lane_bytes(size));
	return bits;
}

/* One complex word on the vectors d, n and m (v0, v1 and v2) under an FPCR
 * and an FPSR, on both backends, which must agree on everything. */
[[nodiscard]] Both run_complex(const ComplexCase &c, const Vector16 &d, const Vector16 &n,
			       const Vector16 &m, std::uint32_t fpcr, std::uint32_t fpsr)
{
	auto cpu = fp_state(fpcr, fpsr);
	std::memcpy(cpu.vectors[0].bytes.data(), d.data(), 16);
	std::memcpy(cpu.vectors[1].bytes.data(), n.data(), 16);
	std::memcpy(cpu.vectors[2].bytes.data(), m.data(), 16);
	auto result = compare_case({add_x0_one, complex_word(c, 0, 1, 2), svc}, cpu);
	require(result.v2.event == Event::system_call);
	require_v2_ran(result.v2, 3);
	return result;
}

/* FCADD and FCMLA on the values the exact-integer row avoids: the unit runs
 * the host's word under the guest's FPCR, so NaNs (quiet and signalling),
 * infinities, signed zeros, every rounding mode, flush to zero, the default
 * NaN and sticky FPSR flags are the legacy backend's, and the few results
 * the architecture fixes are checked by value. */
void fcadd_and_fcmla_give_the_special_values_and_flags()
{
	if (!host_has(ArmFeature::fcma))
		return;
	constexpr std::uint32_t round_up = 1U << 22;
	constexpr std::uint32_t round_down = 2U << 22;
	constexpr std::uint32_t round_zero = 3U << 22;
	constexpr std::uint32_t default_nan = 1U << 25;
	constexpr std::uint32_t flush = (1U << 24) | (1U << 19);
	/* Every word on rotating operands, under every environment. */
	const std::uint32_t fpcrs[] = {0U, round_up, round_down, round_zero,
				       default_nan | flush, default_nan | round_down};
	for (const unsigned size : {1U, 2U, 3U}) {
		if (size == 1U && !host_has(ArmFeature::fp16))
			continue;
		std::vector<ComplexCase> cases;
		for (const bool full : {false, true}) {
			if (size == 3U && !full)
				continue;
			for (const unsigned rotation : {1U, 3U})
				cases.push_back({ComplexOp::add, rotation, false, 0, full, size});
			for (const unsigned rotation : {0U, 1U, 2U, 3U}) {
				cases.push_back({ComplexOp::multiply_accumulate, rotation, false, 0, full, size});
				/* By element: half precision with the pair of a 64-bit
				 * vector, or of a 128-bit one; single only on 128 bits. */
				if (size == 1U)
					cases.push_back({ComplexOp::multiply_accumulate, rotation, true,
							 full ? 3U : 1U, full, size});
				if (size == 2U && full)
					cases.push_back({ComplexOp::multiply_accumulate, rotation, true, 1U,
							 true, size});
			}
		}
		for (const auto &c : cases) {
			for (std::size_t set = 0; set < 3; ++set) {
				const auto d = special_vector(size, 1 + set, 5);
				const auto n = special_vector(size, 2 * set + 3, 7);
				const auto m = special_vector(size, set + 5, 3);
				for (const auto fpcr : fpcrs)
					for (const std::uint32_t fpsr : {0U, 0x9fU}) {
						const auto result = run_complex(c, d, n, m, fpcr, fpsr);
						/* A flag that was set stays set. */
						require((result.v2.cpu.fpsr & fpsr) == fpsr);
					}
			}
		}
	}
	const auto one = 0x3ff0'0000'0000'0000ULL;
	const auto snan = 0x7ff0'0000'0000'0001ULL;
	const auto quiet_snan = 0x7ff8'0000'0000'0001ULL;
	const auto indefinite = 0x7ff8'0000'0000'0000ULL;
	const ComplexCase rotate_90{ComplexOp::add, 1, false, 0, true, 3};
	const ComplexCase rotate_270{ComplexOp::add, 3, false, 0, true, 3};
	const ComplexCase multiply_0{ComplexOp::multiply_accumulate, 0, false, 0, true, 3};
	for (const std::uint32_t fpsr : {0U, 0x9fU}) {
		/* A signalling NaN is quietened and raises Invalid Operation; with
		 * the default NaN enabled it is the default NaN. */
		const auto n = lanes_of(3, {snan, one});
		const auto m = lanes_of(3, {one, one});
		const auto d = lanes_of(3, {one, one});
		auto result = run_complex(rotate_90, d, n, m, 0, fpsr);
		require(lane_of(result.v2.cpu, 0, 3, 0) == quiet_snan);
		require((result.v2.cpu.fpsr & 1U) != 0U);
		require(lane_of(result.v2.cpu, 0, 3, 1) == 0x4000'0000'0000'0000ULL);
		result = run_complex(rotate_90, d, n, m, default_nan, fpsr);
		require(lane_of(result.v2.cpu, 0, 3, 0) == indefinite);
		require((result.v2.cpu.fpsr & 1U) != 0U);
		/* Infinity times zero is the default NaN and Invalid Operation; the
		 * other lane is infinity, with no flag of its own. */
		result = run_complex(multiply_0, lanes_of(3, {one, one}),
				     lanes_of(3, {0x7ff0'0000'0000'0000ULL, one}),
				     lanes_of(3, {0, one}), 0, fpsr);
		require(lane_of(result.v2.cpu, 0, 3, 0) == indefinite);
		require(lane_of(result.v2.cpu, 0, 3, 1) == 0x7ff0'0000'0000'0000ULL);
		require((result.v2.cpu.fpsr & 1U) != 0U);
		/* Signed zeros: minus zero plus plus zero is plus zero, and minus
		 * zero only where rounding is toward minus infinity; minus zero
		 * minus plus zero is minus zero in every mode. */
		const auto minus_zero = 0x8000'0000'0000'0000ULL;
		for (const auto fpcr : {0U, round_up, round_down, round_zero}) {
			result = run_complex(rotate_270, d, lanes_of(3, {minus_zero, minus_zero}),
					     lanes_of(3, {0, 0}), fpcr, fpsr);
			require(lane_of(result.v2.cpu, 0, 3, 0) ==
				(fpcr == round_down ? minus_zero : 0U));
			require(lane_of(result.v2.cpu, 0, 3, 1) == minus_zero);
			require((result.v2.cpu.fpsr & 0x1fU) == (fpsr & 0x1fU));
		}
		/* A sum that is not exact rounds as the mode says and sets Inexact:
		 * one plus a quarter of a unit of the last place. */
		const auto quarter_ulp = 0xbc90'0000'0000'0000ULL; /* minus 2^-54 */
		for (const auto fpcr : {0U, round_up, round_down, round_zero}) {
			result = run_complex(rotate_90, d, lanes_of(3, {one, 0}),
					     lanes_of(3, {0, quarter_ulp}), fpcr, fpsr);
			require(lane_of(result.v2.cpu, 0, 3, 0) ==
				(fpcr == round_up ? one + 1U : one));
			require((result.v2.cpu.fpsr & 0x10U) != 0U);
		}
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
	ROW(the_flag_format_words_run_in_the_unit_for_every_flag_state);
	ROW(rmif_moves_the_rotated_nibble_into_the_masked_flags);
	ROW(setf_sets_the_flags_from_the_low_byte_or_halfword);
	ROW(counter_reads_emit_once_except_when_discarded);
	ROW(the_counter_registers_are_the_hosts_inside_the_unit);
	ROW(dit_round_trips_between_the_register_bit_and_the_state_byte);
	ROW(daif_moves_the_mask_bits_and_is_illegal_where_el0_may_not_use_it);
	ROW(svc_and_brk_end_the_unit_and_retire_as_the_design_states);
	ROW(a_word_of_an_extension_is_lowered_where_the_host_has_it_and_illegal_where_not);
	ROW(ctz_cnt_and_abs_give_the_architectures_result);
	ROW(the_extrema_of_two_registers_give_the_architectures_result);
	ROW(the_extrema_keep_their_operands_when_the_registers_alias_or_live_in_the_frame);
	ROW(the_extrema_leave_every_flag_state_as_it_was);
	ROW(the_extrema_with_an_immediate_give_the_architectures_result);
	ROW(a_host_with_the_extension_runs_its_own_word_and_one_without_runs_none);
	ROW(the_neighbours_of_the_extension_are_not_lowered);
	ROW(fjcvtzs_gives_the_javascript_conversion_and_its_flags);
	ROW(fjcvtzs_under_flush_to_zero_reads_a_subnormal_as_zero);
	ROW(the_subnormal_correction_is_emitted_only_for_a_host_that_needs_it);
	ROW(fcadd_and_fcmla_give_the_complex_arithmetic);
	ROW(fcadd_and_fcmla_give_the_special_values_and_flags);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

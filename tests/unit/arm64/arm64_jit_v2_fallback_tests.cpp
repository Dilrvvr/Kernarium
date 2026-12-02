// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What the default JIT backend (v2) leaves to the legacy backend, and that
 * leaving it never turns a valid instruction into an illegal one. Every class
 * of word v2 does not lower is run first in a program, on a v2 executor and on
 * a legacy one: the two must leave the same registers, memory, event and
 * retired count, v2 must have compiled no unit and handed the word over, and
 * the event is an illegal instruction exactly for the words the table calls
 * undefined. The guest in an SME mode, which v2 never enters, is run the same
 * way. The other hand-offs (a single step, an enabled floating-point trap, a
 * store while a reservation is held, a unit the arena or the site table
 * refuses) have their rows in arm64-jit-v2_executor, _memory, _fp, _ordered
 * and _system; the AArch32 rows run on the default configuration.
 */
#include "arm64_jit_v2_rows.hpp"

#include "arm64_jit_sme_test_support.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/sme_profile.hpp"

#include <array>
#include <cstdio>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

constexpr const char *variable = "DARWIN_UML_A64_JIT_BACKEND";

/* Whether the guest takes a word as an illegal instruction at EL0: `valid`
 * words never do, `undefined` ones (a reserved encoding, a feature the guest
 * profile lacks, a privileged word) always do, and `by_host` ones depend on
 * the features of the host the test runs on (they are compared with the
 * legacy backend all the same). */
enum class Guest : std::uint8_t { valid, undefined, by_host };

/* A word of a class v2 leaves to the legacy backend. */
struct ClassWord final {
	std::uint32_t word;
	const char *what;
	Guest guest;
};

const std::vector<ClassWord> &classes()
{
	static const std::vector<ClassWord> words{
		/* Exceptions and returns. */
		{0xd400'0001U, "svc #0", Guest::valid},
		{0xd420'0000U, "brk #0", Guest::valid},
		{0xd440'0000U, "hlt #0", Guest::undefined},
		{0xd69f'03e0U, "eret", Guest::undefined},
		{0x0000'0000U, "udf #0", Guest::undefined},
		/* Barriers v2 does not lower and cache maintenance. */
		{0xd503'305fU, "clrex", Guest::valid},
		{0xd503'323fU, "dsb nxs", Guest::by_host},
		{0xd50b'7520U, "ic ivau, x0", Guest::valid},
		{0xd50b'7b20U, "dc cvau, x0", Guest::valid},
		{0xd50b'7e20U, "dc civac, x0", Guest::valid},
		{0xd50b'7a20U, "dc cvac, x0", Guest::valid},
		/* System registers it does not name. */
		{0xd53b'e05fU, "mrs xzr, cntvct_el0", Guest::valid},
		{0xd53b'e000U, "mrs x0, cntfrq_el0", Guest::valid},
		{0xd53b'4200U, "mrs x0, nzcv", Guest::valid},
		{0xd51b'4200U, "msr nzcv, x0", Guest::valid},
		{0xd53b'2400U, "mrs x0, rndr", Guest::undefined},
		{0xd53b'd0a0U, "mrs x0, tpidr2_el0", Guest::by_host},
		{0xd51b'4000U, "msr with an unnamed register", Guest::undefined},
		/* Exclusive and atomic forms outside a fused run. */
		{0xc85f'7c00U, "ldxr x0, [x0]", Guest::valid},
		{0xc802'7c23U, "stxr w2, x3, [x1]", Guest::valid},
		{0x4820'7c82U, "casp x0, x1, x2, x3, [x4]", Guest::by_host},
		{0xc8df'7c20U, "ldlar x0, [x1]", Guest::undefined},
		{0xf880'0c00U, "prfm pldl1keep, [x0, #0]!", Guest::undefined},
		{0xf880'0400U, "prfm pldl1keep, [x0], #0", Guest::undefined},
		{0xf8a2'0800U, "prfm pldl1keep, [x0, w2, uxtb]", Guest::undefined},
		/* Reserved and unpredictable load and store encodings. */
		{0xa940'0020U, "ldp x0, x0, [x1]", Guest::undefined},
		{0xe940'0000U, "ldp with opc 3", Guest::undefined},
		{0xf862'6c20U, "ldraa x0, [x1, #0]!", Guest::undefined},
		{0xf9c0'0000U, "load/store size 3, opc 3", Guest::undefined},
		/* Integer words of extensions. */
		{0x1ac0'4000U, "crc32b w0, w0, w0", Guest::by_host},
		{0x1ac0'6000U, "smax w0, w0, w0", Guest::by_host},
		{0x11c0'0000U, "smax w0, w0, #0", Guest::by_host},
		{0xdac0'2000U, "abs x0, x0", Guest::by_host},
		{0xdac0'1800U, "ctz x0, x0", Guest::by_host},
		{0xdac0'1c00U, "cnt x0, x0", Guest::by_host},
		{0xdac1'0020U, "pacia x0, x1", Guest::undefined},
		{0xdac1'43e0U, "xpaci x0", Guest::undefined},
		{0xd500'401fU, "cfinv", Guest::by_host},
		{0xba00'0400U, "rmif x0, #0, #0", Guest::by_host},
		/* Branches with an authenticated or hinted form. */
		{0xd61f'0800U, "braaz x0", Guest::undefined},
		{0xd65f'0bffU, "retaa", Guest::undefined},
		{0x5400'0010U, "bc.eq .", Guest::undefined},
		/* Floating point and Advanced SIMD v2 does not lower. */
		{0x1e7e'0000U, "fjcvtzs w0, d0", Guest::by_host},
		{0x6e82'e420U, "fcadd v0.4s, v1.4s, v2.4s, #90", Guest::by_host},
		{0x6e82'c420U, "fcmla v0.4s, v1.4s, v2.4s, #0", Guest::by_host},
		{0x1ea0'2800U, "fadd with type 2", Guest::undefined},
		{0x2e21'7800U, "fp8 conversion", Guest::by_host},
		/* Cryptography. */
		{0x4e28'4820U, "aese v0.16b, v1.16b", Guest::by_host},
		{0x5e02'4020U, "sha256h q0, q1, v2.4s", Guest::by_host},
		{0x0ee2'e020U, "pmull v0.1q, v1.1d, v2.1d", Guest::by_host},
		{0xce01'0c20U, "eor3 v0.16b, v1.16b, v1.16b, v3.16b", Guest::by_host},
		/* Words of the SVE and SME families, outside a streaming mode. */
		{0x04a0'0000U, "add z0.s, z0.s, z0.s", Guest::undefined},
		{0x2598'e3e0U, "ptrue p0.s", Guest::undefined},
		{0x04bf'5820U, "rdsvl x0, #1", Guest::by_host},
		{0xd503'467fU, "smstop", Guest::by_host},
		{0xd503'457fU, "smstart za", Guest::by_host},
		{0xc008'00ffU, "zero {za}", Guest::undefined},
		/* Copies and sets of memory. */
		{0x1901'0440U, "cpyfp [x0]!, [x1]!, x2!", Guest::by_host},
		{0x19c1'0440U, "setp [x0]!, x2!, x1", Guest::by_host},
		/* Reserved encodings of the classes v2 lowers. */
		{0x8bc2'0020U, "add x0, x1, x2, ror #0", Guest::undefined},
		{0x1240'0000U, "and w0, w0, #... with N = 1", Guest::undefined},
		{0x9a82'0820U, "csel with op2 bit 1", Guest::undefined},
		{0xd61f'0400U, "br with bits 15:10 set", Guest::undefined},
		{0x7300'0000U, "bitfield with opc 3", Guest::undefined},
	};
	return words;
}

/* Registers pointing into the data pages, so that a word which takes an
 * address from x0 to x4 finds mapped memory. */
[[nodiscard]] arm64::CpuState class_state()
{
	auto cpu = initial_state();
	for (unsigned index : {0U, 4U, 5U})
		cpu.registers[index] = data_base + 0x200 + 0x40 * index;
	cpu.registers[2] = 16;
	return cpu;
}

/* The program: the word, one more instruction, the system call. */
[[nodiscard]] std::vector<std::uint32_t> program_of(std::uint32_t word)
{
	return {word, add_x0_one, svc};
}

[[nodiscard]] const char *event_name(Event event)
{
	switch (event) {
	case Event::continued:
		return "continued";
	case Event::system_call:
		return "system_call";
	case Event::memory_fault:
		return "memory_fault";
	case Event::illegal_instruction:
		return "illegal_instruction";
	case Event::breakpoint:
		return "breakpoint";
	default:
		return "other";
	}
}

/* The default configuration: no backend named and the variable unset. */
[[nodiscard]] JitExecutor default_executor()
{
	require(::unsetenv(variable) == 0);
	require(uml::cpu::EngineConfiguration{}.jit_backend == JitBackend::v2);
	return JitExecutor{JitExecutorOptions{}, JitExecutorDiagnosticsOptions{}};
}

void every_word_v2_does_not_lower_runs_on_the_legacy_backend()
{
	std::size_t wrong = 0;
	for (const auto &entry : classes()) {
		const auto words = program_of(entry.word);
		/* A word of an extension may be one v2 lowers on a host that has the
		 * feature natively; then only the two backends' agreement is left to
		 * state. */
		const bool left_over = !v2::lowers(entry.word);
		require(left_over || entry.guest == Guest::by_host);
		const auto pair = both(words, class_state());
		const bool illegal = pair.legacy.event == Event::illegal_instruction;
		if ((entry.guest == Guest::valid && illegal) ||
		    (entry.guest == Guest::undefined && !illegal)) {
			std::fprintf(stderr, "%s: %s, the table says %s\n", entry.what,
				     event_name(pair.legacy.event),
				     entry.guest == Guest::valid ? "valid" : "undefined");
			++wrong;
		}
		if (!left_over)
			continue;
		/* The word is the first of its program: v2 handed its PC over. The
		 * legacy block it started may end at the word (a system word
		 * does), after which v2 takes the next dispatch, so that the one
		 * instruction after the word is the most v2 compiles. */
		if (pair.v2.v2_counts.zero_length == 0 ||
		    pair.v2.v2_counts.guest_instructions > 1)
			std::fprintf(stderr,
				     "%s: v2 ran %llu in %llu units, %llu dispatches, "
				     "hand-offs %llu, executed %zu\n",
				     entry.what,
				     static_cast<unsigned long long>(
					     pair.v2.v2_counts.guest_instructions),
				     static_cast<unsigned long long>(
					     pair.v2.v2_counts.units),
				     static_cast<unsigned long long>(
					     pair.v2.v2_counts.dispatches),
				     static_cast<unsigned long long>(
					     pair.v2.v2_counts.zero_length),
				     pair.v2.executed);
		require(pair.v2.v2_counts.zero_length >= 1);
		require(pair.v2.v2_counts.guest_instructions <= 1);
	}
	require(wrong == 0);
}

/* The same programs on the executor of the default configuration: it is v2,
 * and it leaves the legacy backend's registers, memory, event and count. */
void the_default_executor_leaves_what_the_legacy_backend_leaves()
{
	for (const auto &entry : classes()) {
		const auto words = program_of(entry.word);
		Both reference;
		{
			Machine machine{next_generation++, words};
			auto executor = make_executor(JitBackend::legacy);
			auto cpu = class_state();
			reference.legacy = run(executor, machine, cpu);
		}
		Machine machine{next_generation++, words};
		auto executor = default_executor();
		auto cpu = class_state();
		const auto result = run(executor, machine, cpu);
		require_same(reference.legacy, result);
		if (v2::lowers(entry.word))
			continue;
		require(result.v2_counts.zero_length >= 1);
		require(result.v2_counts.guest_instructions <= 1);
	}
}

/* A word v2 lowers, then one it does not, then a lowered one again: the unit
 * ends before the word, the legacy backend runs it, and v2 takes the next
 * dispatch. */
void a_class_word_in_the_middle_of_a_program_leaves_one_legacy_dispatch()
{
	for (const auto &entry : classes()) {
		if (entry.guest != Guest::valid || entry.word == 0xd400'0001U ||
		    entry.word == 0xd420'0000U)
			continue;
		const std::vector<std::uint32_t> words{add_x0_one, entry.word,
						       add_x0_one, svc};
		const auto pair = both(words, class_state());
		require(pair.legacy.event == pair.v2.event);
		/* The first unit is the add: v2 ran it, whatever the word does next. */
		require(pair.v2.v2_counts.units >= 1);
		require(pair.v2.v2_counts.guest_instructions >= 1);
		require(pair.v2.v2_counts.zero_length >= 1);
	}
}

namespace sme = uml::emulator::tests::jit_sme;

constexpr std::uint32_t add_x5_one = 0x9100'04a5U;

/* A guest in an SME mode runs on the legacy backend from the default
 * configuration: v2 compiles and enters no unit, whatever the program, and
 * counts each dispatch it handed over. The mode needs no SME hardware here:
 * ZA alone never puts the host in streaming mode. */
void a_guest_in_an_sme_mode_is_run_by_the_legacy_backend()
{
	constexpr std::uint64_t base = 0xd8'0000;
	const auto host = sme::injected_sme_host();
	const uml::cpu::HostCapabilitiesScope scope{host};
	for (const std::uint8_t mode : {std::uint8_t{0}, arm64::svcr_za}) {
		const unsigned long generation = next_generation++;
		JitBacking backing{1};
		backing.put32(0, add_x5_one);
		backing.put32(4, add_x5_one);
		backing.put32(8, svc);
		JitMapping mapping{generation, base, backing, 1};
		arm64::SmeRegisterFile registers{64};
		arm64::CpuState cpu{};
		cpu.bind_sme_registers(registers);
		require(::unsetenv(variable) == 0);
		JitExecutor executor{JitExecutorOptions{.host_capabilities = host},
				     JitExecutorDiagnosticsOptions{}};
		StaticGuestMemory memory;
		require(executor.begin_execution(generation, base));
		cpu.defer_sme_load(nullptr, mode, 0);
		cpu.pc = base;
		/* The blocks of the run, until the system call: the legacy backend
		 * runs all three words as one, v2 the two adds and then the call. */
		std::size_t executed = 0;
		auto event = Event::continued;
		for (unsigned block = 0; block < 4 && event == Event::continued;
		     ++block) {
			std::size_t retired = 0;
			event = executor.run_block(cpu, memory, generation, retired);
			executed += retired;
		}
		executor.end_execution();
		require(event == Event::system_call);
		require(cpu.registers[5] == 2 && executed == 3);
		const auto diagnostics = executor.cache_validation_diagnostics();
		if (mode == 0) {
			/* SM=0, ZA=0: v2's own unit of the two adds. */
			require(diagnostics.v2_units == 1 &&
				diagnostics.v2_dispatches >= 1);
			require(diagnostics.v2_handoffs_sme == 0);
		} else {
			require(diagnostics.v2_units == 0 &&
				diagnostics.v2_dispatches == 0);
			require(diagnostics.v2_handoffs_sme >= 1);
			require(diagnostics.translations >= 1);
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
	ROW(every_word_v2_does_not_lower_runs_on_the_legacy_backend);
	ROW(the_default_executor_leaves_what_the_legacy_backend_leaves);
	ROW(a_class_word_in_the_middle_of_a_program_leaves_one_legacy_dispatch);
	ROW(a_guest_in_an_sme_mode_is_run_by_the_legacy_backend);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}

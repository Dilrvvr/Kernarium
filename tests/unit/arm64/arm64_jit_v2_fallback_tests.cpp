// SPDX-License-Identifier: GPL-2.0-or-later
/* Compare the catch-all A64 exits and their retirement with the legacy
 * reference. Also exercise the default backend and ZA-only execution. */
#include "arm64_jit_gadget_reference.hpp"

#include "arm64_jit_sme_test_support.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/sme_profile.hpp"

#include <array>
#include <cstdio>
#include <utility>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;


/* Whether the guest takes a word as an illegal instruction at EL0: `valid`
 * words never do, `undefined` ones (a reserved encoding, a feature the guest
 * profile lacks, a privileged word) always do, and `by_host` ones depend on
 * the features of the host the test runs on (they are compared with the
 * legacy backend all the same). */
enum class Guest : std::uint8_t { valid, undefined, by_host };

/* A word in a class with potentially undefined encodings. */
struct ClassWord final {
	std::uint32_t word;
	const char *what;
	Guest guest;
};

const std::vector<ClassWord> &classes()
{
	static const std::vector<ClassWord> words{
		/* Exceptions and returns (SVC and BRK are v2's own). */
		{0xd440'0000U, "hlt #0", Guest::undefined},
		{0xd69f'03e0U, "eret", Guest::undefined},
		/* Barriers v2 does not lower and cache maintenance (IC IVAU is
		 * v2's own). */
		{0xd503'323fU, "dsb nxs", Guest::by_host},
		/* System registers it does not name (the counters, DIT and the
		 * interrupt masks are v2's own). */
		{0xd53b'2400U, "mrs x0, rndr", Guest::undefined},
		{0xd53b'd0a0U, "mrs x0, tpidr2_el0", Guest::by_host},
		{0xd51b'4000U, "msr with an unnamed register", Guest::undefined},
		/* Ordered forms the guest profile lacks, and the reserved forms of the
		 * exclusives. */
		{0xc8df'7c20U, "ldlar x0, [x1]", Guest::undefined},
		{0xc840'7c00U, "ldxr with Rs not 31", Guest::undefined},
		{0x887f'0000U, "ldxp w0, w0, [x0]", Guest::undefined},
		{0x4821'7c82U, "casp with an odd Rs", Guest::undefined},
		{0xf880'0c00U, "prfm pldl1keep, [x0, #0]!", Guest::undefined},
		{0xf880'0400U, "prfm pldl1keep, [x0], #0", Guest::undefined},
		{0xf8a2'0800U, "prfm pldl1keep, [x0, w2, uxtb]", Guest::undefined},
		/* Reserved and unpredictable load and store encodings. */
		{0xa940'0020U, "ldp x0, x0, [x1]", Guest::undefined},
		{0xe940'0000U, "ldp with opc 3", Guest::undefined},
		{0xf9c0'0000U, "load/store size 3, opc 3", Guest::undefined},
		/* Integer words of extensions. */
		{0xd500'401fU, "cfinv", Guest::by_host},
		{0xba00'0400U, "rmif x0, #0, #0", Guest::by_host},
		/* Authenticated branches. */
		{0xd61f'0800U, "BRAAZ with reserved Rm", Guest::undefined},
		/* Floating point and Advanced SIMD v2 does not lower. */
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

	return JitExecutor{JitExecutorOptions{}, JitExecutorDiagnosticsOptions{}};
}

void an_undefined_word_enters_an_illegal_v2_unit()
{
	std::size_t wrong = 0;
	for (const auto &entry : classes()) {
		const auto words = program_of(entry.word);
		/* A word of an extension may be one v2 lowers on a host that has the
		 * feature natively; then only the two backends' agreement is left to
		 * state. */
		const bool left_over = !v2::lowers(entry.word);
		require(left_over || entry.guest == Guest::by_host);

		const auto pair = compare_case(words, class_state());
		const bool illegal = pair.reference.event == Event::illegal_instruction;
		if ((entry.guest == Guest::valid && illegal) ||
		    (entry.guest == Guest::undefined && !illegal)) {
			std::fprintf(stderr, "%s: %s, the table says %s\n", entry.what,
				     event_name(pair.reference.event),
				     entry.guest == Guest::valid ? "valid" : "undefined");
			++wrong;
		}
		if (!left_over)
			continue;
		require(illegal && pair.v2.event == Event::illegal_instruction);
		require(pair.v2.executed == 0 && pair.v2.cpu.pc == code_base);
		require(pair.v2.v2_counts.units == 1 && pair.v2.v2_counts.dispatches == 1);
	}
	require(wrong == 0);
}

void undefined_words_leave_the_default_executor_state_unchanged()
{
	for (const auto &entry : classes()) {
		if (entry.guest != Guest::undefined)
			continue;
		Machine machine{next_generation++, program_of(entry.word)};
		auto executor = default_executor();
		auto baseline = machine.data();
		const auto initial = class_state();
		for (unsigned pass = 0; pass < 2; ++pass) {
			auto cpu = initial;
			const auto result = run(executor, machine, cpu);
			require(result.event == Event::illegal_instruction &&
				result.executed == 0 && result.cpu.pc == initial.pc,
				"undefined word did not exit at its own PC with zero retirement");
			require(result.v2_counts.dispatches == 1 &&result.v2_counts.units == (pass == 0 ? 1 : 0));
			require(result.cpu.registers == initial.registers &&
				result.cpu.sp == initial.sp &&
				result.cpu.nzcv == initial.nzcv &&
				result.cpu.fpcr == initial.fpcr &&
				result.cpu.fpsr == initial.fpsr &&
				result.cpu.svcr == initial.svcr);
			for (unsigned reg = 0; reg < initial.vectors.size(); ++reg)
				require(result.cpu.vectors[reg].bytes == initial.vectors[reg].bytes);
			require(result.data == baseline);
			const auto diagnostics = executor.cache_validation_diagnostics();
			require(diagnostics.v2_decoder_misses == 1 &&
				diagnostics.v2_lowering_failures == 0 &&
				diagnostics.v2_placement_failures == 0 &&
				diagnostics.v2_metadata_failures == 0,
				"the undefined word was not classified as a decoder miss");
		}
	}
}

namespace sme = uml::emulator::tests::jit_sme;

constexpr std::uint32_t add_x5_one = 0x9100'04a5U;

/* ZA alone keeps both the cached and stepped paths in v2. This
 * requires no SME hardware because the guest stays outside streaming mode. */
void za_only_executes_cached_and_stepped_units()
{
	constexpr std::uint64_t base = 0xd8'0000;
	const auto host = sme::injected_sme_host();
	const uml::cpu::HostCapabilitiesScope scope{host};
	using Case = std::pair<std::uint8_t, bool>;
	for (const auto &[mode, stepped] :
	     {Case{0, false}, Case{arm64::svcr_za, false}, Case{0, true},
	      Case{arm64::svcr_za, true}}) {
		const unsigned long generation = next_generation++;
		JitBacking backing{1};
		backing.put32(0, add_x5_one);
		backing.put32(4, add_x5_one);
		backing.put32(8, svc);
		JitMapping mapping{generation, base, backing, 1};
		arm64::SmeRegisterFile registers{64};
		arm64::CpuState cpu{};
		cpu.bind_sme_registers(registers);
			JitExecutor executor{JitExecutorOptions{.host_capabilities = host},
				     JitExecutorDiagnosticsOptions{}};
		executor.set_single_step(stepped);
		StaticGuestMemory memory;
		require(executor.begin_execution(generation, base));
		cpu.defer_sme_load(nullptr, mode, 0);
		cpu.pc = base;
		/* The blocks of the run, until the system call: the legacy backend
		 * runs all three words as one, v2 the two adds and then the call. */
		std::size_t executed = 0;
		auto event = Event::continued;
		for (unsigned block = 0; block < 8 && event == Event::continued;
		     ++block) {
			std::size_t retired = 0;
			event = executor.run_block(cpu, memory, generation, retired);
			executed += retired;
		}
		executor.end_execution();
		require(event == Event::system_call);
		require(cpu.registers[5] == 2 && executed == 3);
		const auto diagnostics = executor.cache_validation_diagnostics();
		if (stepped) {
			/* Each word is a unit of its own, none of them cached. */
			require(diagnostics.v2_units == 0 &&
				diagnostics.v2_single_units >= 2);
		} else {
			/* The two adds and SVC are one cached unit. */
			require(diagnostics.v2_units == 1 &&
				diagnostics.v2_dispatches >= 1);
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
	ROW(an_undefined_word_enters_an_illegal_v2_unit);
	ROW(undefined_words_leave_the_default_executor_state_unchanged);
	ROW(za_only_executes_cached_and_stepped_units);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
